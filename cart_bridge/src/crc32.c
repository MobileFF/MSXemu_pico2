/* Standard CRC-32 (IEEE 802.3, same as zlib.crc32 / binascii.crc32). */
#include "crc32.h"

static uint32_t table[256];
static int ready;

static void init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
        table[i] = c;
    }
    ready = 1;
}

uint32_t crc32_update(uint32_t crc, const uint8_t *p, uint32_t len) {
    if (!ready) init();
    crc = ~crc;
    while (len--) crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
