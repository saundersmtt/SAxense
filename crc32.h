#ifndef SAXENSE_CRC32_H
#define SAXENSE_CRC32_H

#include <stddef.h>
#include <stdint.h>

/* DualSense Bluetooth output reports are CRC32'd over the report id onward,
 * with an implicit leading 0xA2 byte fed in first (that byte itself is never
 * transmitted). ~0xEADA2D49 is exactly the running CRC state after that one
 * byte, so seeding with it and continuing below reproduces the real thing
 * without having to special-case the seed byte on every call. */
static inline uint32_t ds_bt_crc32(const uint8_t* data, size_t size) {
	uint32_t crc = ~0xEADA2D49;  // 0xA2 seed

	while (size--) {
		crc ^= *data++;
		for (unsigned i = 0; i < 8; i++)
			crc = ((crc >> 1) ^ (0xEDB88320 & -(crc & 1)));
	}

	return ~crc;
}

#endif
