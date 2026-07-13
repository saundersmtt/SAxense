// SAdsx — DSX-protocol-compatible adaptive trigger bridge for DualSense

/*
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

/*
 * Listens on 127.0.0.1:6969 (DualSenseX's own UDP port) for the same
 * {"instructions":[{"type":"...","parameters":[...]}]} packets DSX's
 * Windows mods already send, and drives the real trigger-effect HID report
 * on Linux instead. Point any existing DSX-integrated game mod (run through
 * Proton, since it's just loopback UDP) at this and it should just work.
 *
 * Only "TriggerUpdate" is implemented for now. Everything else is logged
 * so it can be added once we've seen what a given mod actually sends.
 *
 * The trigger effect byte encodings (Off/Feedback/Weapon/Bow/Galloping/
 * Vibration/Machine) are taken from nowrep/dualsensectl, a known-working
 * Linux tool. The mapping from DSX's 19 named modes onto those seven HID
 * effects is this project's own best effort: most map directly, but
 * GameCube and Choppy have no official HID equivalent and are approximated.
 */

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <unistd.h>

#include "crc32.h"

#define DSX_UDP_PORT	6969

#define DS_BT_REPORT_ID	0x31
#define DS_OUTPUT_TAG	0x10

#define VF0_RIGHT_TRIGGER_ENABLE		(1 << 2)
#define VF0_LEFT_TRIGGER_ENABLE		(1 << 3)
#define VF1_LIGHTBAR_CONTROL_ENABLE		(1 << 2)
#define VF1_PLAYER_INDICATOR_CONTROL_ENABLE	(1 << 4)

#define TRIG_OFF	0x05
#define TRIG_FEEDBACK	0x21
#define TRIG_BOW	0x22
#define TRIG_GALLOPING	0x23
#define TRIG_WEAPON	0x25
#define TRIG_VIBRATION	0x26
#define TRIG_MACHINE	0x27

struct __attribute__((packed)) ds_output_common {
	uint8_t valid_flag0;
	uint8_t valid_flag1;
	uint8_t motor_right;
	uint8_t motor_left;
	uint8_t headphone_volume;
	uint8_t speaker_volume;
	uint8_t mic_volume;
	uint8_t audio_control;
	uint8_t mute_button_led;
	uint8_t power_save_control;
	uint8_t right_trigger_effect;
	uint8_t right_trigger_param[10];
	uint8_t left_trigger_effect;
	uint8_t left_trigger_param[10];
	uint8_t reserved2_tail[5];
	uint8_t audio_control2;
	uint8_t valid_flag2;
	uint8_t reserved3[2];
	uint8_t lightbar_setup;
	uint8_t led_brightness;
	uint8_t player_leds;
	uint8_t lightbar_red, lightbar_green, lightbar_blue;
};

struct __attribute__((packed)) ds_output_bt {
	uint8_t report_id;
	uint8_t seq_tag;
	uint8_t tag;
	struct ds_output_common common;
	uint8_t reserved[24];
	uint32_t crc32;
};

typedef struct {
	uint8_t right_effect, right_param[10];
	uint8_t left_effect, left_param[10];
	uint8_t lightbar_red, lightbar_green, lightbar_blue;
	uint8_t player_leds;
} ds_state_t;

// DSX's own trigger mode enumeration (shared by its UDP and text-file APIs)
enum {
	MODE_NORMAL = 0, MODE_CUSTOM, MODE_GAMECUBE, MODE_RESISTANCE,
	MODE_BOW, MODE_GALLOPING, MODE_SEMI_AUTO_GUN, MODE_AUTO_GUN,
	MODE_MACHINE, MODE_CHOPPY, MODE_VERY_SOFT, MODE_SOFT, MODE_MEDIUM,
	MODE_HARD, MODE_VERY_HARD, MODE_HARDEST, MODE_RIGID,
	MODE_VIBRATE_PULSE, MODE_VIBRATE,
};

static const char* const mode_names[] = {
	"Normal", "CustomTriggerValue", "GameCube", "Resistance", "Bow",
	"Galloping", "SemiAutomaticGun", "AutomaticGun", "Machine", "Choppy",
	"VerySoft", "Soft", "Medium", "Hard", "VeryHard", "Hardest", "Rigid",
	"VibrateTriggerPulse", "VibrateTrigger",
};
#define NUM_MODES ((int)(sizeof(mode_names) / sizeof(mode_names[0])))

static int mode_index_from_name(const char* name) {
	for (int i = 0; i < NUM_MODES; i++)
		if (!strcasecmp(name, mode_names[i])) return i;
	return -1;
}

/* ---- trigger effect byte builders (encodings verified against dualsensectl) ---- */

static void build_off(uint8_t* effect, uint8_t param[10]) {
	*effect = TRIG_OFF;
	memset(param, 0, 10);
}

static void build_bitpack(uint8_t* effect, uint8_t param[10], uint8_t mode,
                           const uint8_t strength[10], uint8_t last_byte) {
	uint32_t strength_zones = 0;
	uint16_t active_zones = 0;
	for (int i = 0; i < 10; i++) {
		uint8_t s = strength[i] > 8 ? 8 : strength[i];
		if (s > 0) {
			strength_zones |= (uint32_t)((s - 1) & 0x7) << (3 * i);
			active_zones |= (uint16_t)(1 << i);
		}
	}
	memset(param, 0, 10);
	param[0] = active_zones & 0xff;
	param[1] = (active_zones >> 8) & 0xff;
	param[2] = strength_zones & 0xff;
	param[3] = (strength_zones >> 8) & 0xff;
	param[4] = (strength_zones >> 16) & 0xff;
	param[5] = (strength_zones >> 24) & 0xff;
	param[9] = last_byte;
	*effect = mode;
}

static void build_feedback(uint8_t* effect, uint8_t param[10], int position, int strength) {
	uint8_t arr[10] = {0};
	if (position < 0) position = 0;
	if (position > 9) position = 9;
	if (strength < 1) strength = 1;
	if (strength > 8) strength = 8;
	for (int i = position; i < 10; i++) arr[i] = (uint8_t)strength;
	build_bitpack(effect, param, TRIG_FEEDBACK, arr, 0);
}

static void build_vibration(uint8_t* effect, uint8_t param[10], int position, int amplitude, int frequency) {
	uint8_t arr[10] = {0};
	if (position < 0) position = 0;
	if (position > 9) position = 9;
	if (amplitude < 1) amplitude = 1;
	if (amplitude > 8) amplitude = 8;
	for (int i = position; i < 10; i++) arr[i] = (uint8_t)amplitude;
	build_bitpack(effect, param, TRIG_VIBRATION, arr, (uint8_t)frequency);
}

static void build_zone_pair(uint8_t* effect, uint8_t param[10], uint8_t mode, int start, int end,
                             uint8_t p2, uint8_t p3, uint8_t p4, uint8_t p5) {
	if (start < 0) start = 0;
	if (start > 15) start = 15;
	if (end < 0) end = 0;
	if (end > 15) end = 15;
	uint16_t zones = (uint16_t)((1u << start) | (1u << end));
	memset(param, 0, 10);
	param[0] = zones & 0xff;
	param[1] = (zones >> 8) & 0xff;
	param[2] = p2;
	param[3] = p3;
	param[4] = p4;
	param[5] = p5;
	*effect = mode;
}

static void build_weapon(uint8_t* effect, uint8_t param[10], int start, int end, int strength) {
	if (strength < 1) strength = 1;
	if (strength > 8) strength = 8;
	build_zone_pair(effect, param, TRIG_WEAPON, start, end, (uint8_t)(strength - 1), 0, 0, 0);
}

static void build_bow(uint8_t* effect, uint8_t param[10], int start, int end, int strength, int snap) {
	if (strength < 1) strength = 1;
	if (strength > 8) strength = 8;
	if (snap < 1) snap = 1;
	if (snap > 8) snap = 8;
	uint8_t packed = (uint8_t)(((strength - 1) & 0x7) | (((snap - 1) & 0x7) << 3));
	build_zone_pair(effect, param, TRIG_BOW, start, end, packed, 0, 0, 0);
}

static void build_galloping(uint8_t* effect, uint8_t param[10], int start, int end,
                             int foot1, int foot2, int frequency) {
	uint8_t packed = (uint8_t)((foot2 & 0x7) | ((foot1 & 0x7) << 3));
	build_zone_pair(effect, param, TRIG_GALLOPING, start, end, packed, (uint8_t)frequency, 0, 0);
}

static void build_machine(uint8_t* effect, uint8_t param[10], int start, int end,
                           int strength_a, int strength_b, int frequency, int period) {
	uint8_t packed = (uint8_t)((strength_a & 0x7) | ((strength_b & 0x7) << 3));
	build_zone_pair(effect, param, TRIG_MACHINE, start, end, packed, (uint8_t)frequency, (uint8_t)period, 0);
}

/* ---- minimal JSON subset parser, just enough for DSX's packet shape ---- */

typedef struct {
	int is_str;
	long num;
	char str[128];
} jval_t;

typedef struct {
	char type[32];
	jval_t params[8];
	int nparams;
} instruction_t;

static const char* skip_ws(const char* p) {
	while (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') p++;
	return p;
}

static const char* skip_jstring_raw(const char* p) {
	p = skip_ws(p);
	if (*p != '"') return NULL;
	p++;
	while (*p && *p != '"') {
		if (*p == '\\' && p[1]) p++;
		p++;
	}
	if (*p != '"') return NULL;
	return p + 1;
}

static const char* parse_jstring(const char* p, char* out, size_t outsz) {
	p = skip_ws(p);
	if (*p != '"') return NULL;
	p++;
	size_t i = 0;
	while (*p && *p != '"') {
		char c = *p++;
		if (c == '\\' && *p) c = *p++;
		if (i + 1 < outsz) out[i++] = c;
	}
	if (*p != '"') return NULL;
	out[i] = 0;
	return p + 1;
}

static const char* skip_jvalue(const char* p) {
	p = skip_ws(p);
	if (!*p) return NULL;
	if (*p == '"') return skip_jstring_raw(p);
	if (*p == '{' || *p == '[') {
		char open = *p, close = (open == '{') ? '}' : ']';
		p = skip_ws(p + 1);
		if (*p == close) return p + 1;
		for (;;) {
			if (open == '{') {
				p = skip_jstring_raw(p);
				if (!p) return NULL;
				p = skip_ws(p);
				if (*p != ':') return NULL;
				p++;
			}
			p = skip_jvalue(p);
			if (!p) return NULL;
			p = skip_ws(p);
			if (*p == ',') { p = skip_ws(p + 1); continue; }
			if (*p == close) return p + 1;
			return NULL;
		}
	}
	while (*p && *p != ',' && *p != ']' && *p != '}' &&
	       *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') p++;
	return p;
}

static const char* parse_jvalue_scalar(const char* p, jval_t* v) {
	p = skip_ws(p);
	if (*p == '"') {
		v->is_str = 1;
		return parse_jstring(p, v->str, sizeof(v->str));
	}
	v->is_str = 0;
	char* end;
	v->num = strtol(p, &end, 10);
	if (end == p) return NULL;
	return end;
}

static const char* parse_params_array(const char* p, jval_t* out, int max, int* count) {
	*count = 0;
	p = skip_ws(p);
	if (*p != '[') return NULL;
	p = skip_ws(p + 1);
	if (*p == ']') return p + 1;
	for (;;) {
		jval_t v;
		const char* next = parse_jvalue_scalar(p, &v);
		if (!next) {
			next = skip_jvalue(p);
			if (!next) return NULL;
			v.is_str = 0;
			v.num = 0;
		}
		if (*count < max) out[(*count)++] = v;
		p = skip_ws(next);
		if (*p == ',') { p = skip_ws(p + 1); continue; }
		if (*p == ']') return p + 1;
		return NULL;
	}
}

static const char* parse_instruction(const char* p, instruction_t* ins) {
	ins->type[0] = 0;
	ins->nparams = 0;
	p = skip_ws(p);
	if (*p != '{') return NULL;
	p = skip_ws(p + 1);
	if (*p == '}') return p + 1;
	for (;;) {
		char key[32];
		const char* next = parse_jstring(p, key, sizeof(key));
		if (!next) return NULL;
		p = skip_ws(next);
		if (*p != ':') return NULL;
		p = skip_ws(p + 1);
		if (!strcmp(key, "type")) {
			next = parse_jstring(p, ins->type, sizeof(ins->type));
		} else if (!strcmp(key, "parameters")) {
			next = parse_params_array(p, ins->params, 8, &ins->nparams);
		} else {
			next = skip_jvalue(p);
		}
		if (!next) return NULL;
		p = skip_ws(next);
		if (*p == ',') { p = skip_ws(p + 1); continue; }
		if (*p == '}') return p + 1;
		return NULL;
	}
}

/* ---- DSX instruction -> HID trigger effect ---- */

static void get_force_ints(const instruction_t* ins, int start_idx, long* out, int max, int* count) {
	*count = 0;
	for (int i = start_idx; i < ins->nparams && *count < max; i++) {
		if (!ins->params[i].is_str) {
			out[(*count)++] = ins->params[i].num;
			continue;
		}
		char buf[128];
		strncpy(buf, ins->params[i].str, sizeof(buf) - 1);
		buf[sizeof(buf) - 1] = 0;
		for (char* tok = strtok(buf, ","); tok && *count < max; tok = strtok(NULL, ","))
			out[(*count)++] = strtol(tok, NULL, 10);
	}
}

static void apply_trigger_update(ds_state_t* st, const instruction_t* ins) {
	if (ins->nparams < 2) return;
	int side = ins->params[0].is_str ? -1 : (int)ins->params[0].num;  // 0 = left, 1 = right

	int mode_idx;
	if (ins->params[1].is_str) {
		mode_idx = mode_index_from_name(ins->params[1].str);
		if (mode_idx < 0) {
			fprintf(stderr, "SAdsx: unknown trigger mode '%s', ignoring\n", ins->params[1].str);
			return;
		}
	} else {
		mode_idx = (int)ins->params[1].num;
	}

	long f[8];
	int nf;
	get_force_ints(ins, 2, f, 8, &nf);
#define FV(i, def) ((i) < nf ? (int)f[i] : (def))

	uint8_t effect;
	uint8_t param[10];

	switch (mode_idx) {
	case MODE_NORMAL:
		build_off(&effect, param);
		break;
	case MODE_CUSTOM:
		// raw passthrough: f[0] = effect byte, f[1..] = up to 9 param bytes
		effect = (uint8_t)FV(0, TRIG_OFF);
		memset(param, 0, 10);
		for (int i = 1; i < nf && i <= 9; i++) param[i - 1] = (uint8_t)f[i];
		break;
	case MODE_GAMECUBE:  // no official HID effect for this; approximated
		build_feedback(&effect, param, 2, 3);
		break;
	case MODE_RESISTANCE:
		build_feedback(&effect, param, FV(0, 0), FV(1, 4));
		break;
	case MODE_BOW:
		build_bow(&effect, param, FV(0, 1), FV(1, 5), FV(2, 4), FV(3, 4));
		break;
	case MODE_GALLOPING:
		build_galloping(&effect, param, FV(0, 0), FV(1, 9), FV(2, 2), FV(3, 5), FV(4, 4));
		break;
	case MODE_SEMI_AUTO_GUN:
		build_weapon(&effect, param, FV(0, 2), FV(1, 7), FV(2, 8));
		break;
	case MODE_AUTO_GUN:
		build_vibration(&effect, param, FV(0, 0), FV(1, 8), FV(2, 5));
		break;
	case MODE_MACHINE:
		build_machine(&effect, param, FV(0, 1), FV(1, 9), FV(2, 2), FV(3, 7), FV(4, 5), FV(5, 0));
		break;
	case MODE_CHOPPY:  // no official HID effect for this; approximated
		build_vibration(&effect, param, 2, 6, FV(0, 8));
		break;
	case MODE_VERY_SOFT: build_feedback(&effect, param, 0, 2); break;
	case MODE_SOFT:       build_feedback(&effect, param, 0, 3); break;
	case MODE_MEDIUM:     build_feedback(&effect, param, 0, 4); break;
	case MODE_HARD:       build_feedback(&effect, param, 0, 6); break;
	case MODE_VERY_HARD:  build_feedback(&effect, param, 0, 7); break;
	case MODE_HARDEST:    build_feedback(&effect, param, 0, 8); break;
	case MODE_RIGID:      build_feedback(&effect, param, 0, 8); break;
	case MODE_VIBRATE_PULSE:
	case MODE_VIBRATE:
		build_vibration(&effect, param, FV(0, 0), FV(1, 8), FV(2, 5));
		break;
	default:
		fprintf(stderr, "SAdsx: unsupported trigger mode index %d, ignoring\n", mode_idx);
		return;
	}
#undef FV

	if (side != 0) {
		st->right_effect = effect;
		memcpy(st->right_param, param, 10);
	}
	if (side != 1) {
		st->left_effect = effect;
		memcpy(st->left_param, param, 10);
	}
}

static void dispatch_instruction(ds_state_t* st, const instruction_t* ins) {
	if (!strcmp(ins->type, "TriggerUpdate")) {
		apply_trigger_update(st, ins);
	} else {
		fprintf(stderr, "SAdsx: ignoring unhandled instruction type '%s' (%d params)\n",
		        ins->type, ins->nparams);
	}
}

static void send_report(const ds_state_t* st, int hidfd) {
	static uint8_t seq = 0;

	struct ds_output_bt rp;
	memset(&rp, 0, sizeof(rp));
	rp.report_id = DS_BT_REPORT_ID;
	rp.seq_tag = seq;
	if (++seq == 16) seq = 0;
	rp.tag = DS_OUTPUT_TAG;

	rp.common.valid_flag0 = VF0_RIGHT_TRIGGER_ENABLE | VF0_LEFT_TRIGGER_ENABLE;
	rp.common.valid_flag1 = VF1_LIGHTBAR_CONTROL_ENABLE | VF1_PLAYER_INDICATOR_CONTROL_ENABLE;

	rp.common.right_trigger_effect = st->right_effect;
	memcpy(rp.common.right_trigger_param, st->right_param, 10);
	rp.common.left_trigger_effect = st->left_effect;
	memcpy(rp.common.left_trigger_param, st->left_param, 10);

	rp.common.player_leds = st->player_leds;
	rp.common.lightbar_red = st->lightbar_red;
	rp.common.lightbar_green = st->lightbar_green;
	rp.common.lightbar_blue = st->lightbar_blue;

	rp.crc32 = ds_bt_crc32((uint8_t*)&rp, sizeof(rp) - sizeof(rp.crc32));

	if (write(hidfd, &rp, sizeof(rp)) != (ssize_t)sizeof(rp))
		perror("SAdsx: write hidraw");
}

static void handle_packet(char* buf, ds_state_t* st, int hidfd) {
	char* p = strstr(buf, "\"instructions\"");
	if (!p) return;
	p = (char*)skip_ws(p + strlen("\"instructions\""));
	if (*p != ':') return;
	p = (char*)skip_ws(p + 1);
	if (*p != '[') return;
	p = (char*)skip_ws(p + 1);

	if (*p != ']') {
		for (;;) {
			instruction_t ins;
			const char* next = parse_instruction(p, &ins);
			if (!next) {
				fprintf(stderr, "SAdsx: malformed instruction, dropping rest of packet\n");
				break;
			}
			dispatch_instruction(st, &ins);
			p = (char*)skip_ws(next);
			if (*p == ',') { p = (char*)skip_ws(p + 1); continue; }
			break;
		}
	}

	send_report(st, hidfd);
}

int main(int argc, char** argv) {
	if (argc < 2) {
		fprintf(stderr, "usage: %s /dev/hidrawN [udp_port=%d]\n", argv[0], DSX_UDP_PORT);
		return 1;
	}
	int port = argc > 2 ? atoi(argv[2]) : DSX_UDP_PORT;

	int hidfd = open(argv[1], O_WRONLY);
	if (hidfd < 0) { perror("open hidraw"); return 1; }

	int sock = socket(AF_INET, SOCK_DGRAM, 0);
	if (sock < 0) { perror("socket"); return 1; }

	struct sockaddr_in addr = {0};
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	addr.sin_port = htons(port);
	if (bind(sock, (struct sockaddr*)&addr, sizeof(addr)) < 0) { perror("bind"); return 1; }

	fprintf(stderr, "SAdsx: listening on 127.0.0.1:%d, driving %s\n", port, argv[1]);

	ds_state_t state;
	memset(&state, 0, sizeof(state));
	build_off(&state.right_effect, state.right_param);
	build_off(&state.left_effect, state.left_param);

	char buf[4096];
	for (;;) {
		ssize_t n = recv(sock, buf, sizeof(buf) - 1, 0);
		if (n <= 0) continue;
		buf[n] = 0;
		handle_packet(buf, &state, hidfd);
	}
}

// by Sdore, 2025
//  www.sdore.me
