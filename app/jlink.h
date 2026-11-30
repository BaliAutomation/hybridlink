/*
 * SEGGER J-Link compatible command set, reimplemented from USB behaviour
 * observed on a genuine J-Link. No SEGGER code, firmware or binaries.
 * SPDX-License-Identifier: MIT
 */
#ifndef JLINK_H
#define JLINK_H

#include <stdint.h>

/* All four modes' static buffers coexist in RAM (runtime mode switch), and
 * the F103 has only 20 KiB. Replies hold at most a small prefix here; large
 * blocks (the config area) are streamed as a fill byte, not buffered. */
#define JLINK_BUF 256

/* A reply can be larger than the prefix actually written to resp[]: the host
 * reads `first` bytes (a length/header), then the rest. Bytes at position
 * >= prefix are sent as `fill`, so an 8 KiB config block needs no buffer. */
struct jlink_reply {
    uint32_t total;        /* total reply length; 0 = no reply */
    uint16_t first;        /* bytes in the first IN transfer (length header) */
    uint16_t prefix;       /* real bytes placed in resp[]; rest is fill */
    uint8_t  fill;         /* byte used for reply positions >= prefix */
};

void jlink_init(void);
void jlink_execute(const uint8_t *req, uint16_t len, uint8_t *resp,
                   struct jlink_reply *r);

#endif
