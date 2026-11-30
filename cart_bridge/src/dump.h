#ifndef CART_BRIDGE_DUMP_H
#define CART_BRIDGE_DUMP_H

#include <stdint.h>
#include "link.h"

enum {
    MAP_AUTO = -1,
    MAP_PLAIN = 0,
    MAP_ASCII8,
    MAP_ASCII16,
    MAP_KONAMI,
    MAP_KONAMI_SCC,
    MAP_COUNT
};

typedef struct {
    int      mapper;
    uint32_t size;          /* bytes in the image */
    /* plain */
    uint16_t base;          /* CPU address of image byte 0 (0x0000 or 0x4000) */
    uint8_t  fill_ff;       /* bit p: 16KB page p is absent -> send 0xFF */
    /* megarom */
    uint32_t bank_size;     /* 8KB or 16KB */
    uint16_t reg;           /* bank-select register address used for dumping */
    uint16_t win;           /* CPU window that register switches */
} dump_plan_t;

const char *dump_mapper_name(int m);
int  dump_mapper_from_name(const char *s);   /* MAP_AUTO for "auto", -2 if unknown */

/* Work out what is in the slot (mapper == MAP_AUTO probes for it) and how
 * big it is. Progress goes to l as "# ..." lines. 0 on success, else an
 * error message has already been sent. */
int  dump_plan(const link_t *l, int mapper, dump_plan_t *plan);

/* Stream the image with the chunk/ACK protocol (doc/cart_bridge.md §5). */
int  dump_send(const link_t *l, const dump_plan_t *plan);

#endif
