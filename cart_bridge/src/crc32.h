#ifndef CART_BRIDGE_CRC32_H
#define CART_BRIDGE_CRC32_H
#include <stdint.h>
/* crc32_update(0, buf, len) == zlib.crc32(buf); chain by passing the
 * previous result as crc. */
uint32_t crc32_update(uint32_t crc, const uint8_t *p, uint32_t len);
#endif
