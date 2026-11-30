/*
 * SEGGER J-Link compatible command set, reimplemented from USB behaviour
 * observed on a genuine J-Link (EMU_CMD_* framing, bulk EP OUT 0x01 /
 * IN 0x81). No SEGGER code, firmware or binaries are used.
 *
 * Milestone 1 (this file): identity / capabilities / config area, enough for
 * the host to recognise the probe and not flag it as a clone. The SWD
 * transfer commands (0xcf line sequences, 0x1a DP/AP transactions, 0xc5 block
 * memory) are stubbed and wired to the swd.h engine next.
 *
 * SPDX-License-Identifier: MIT
 */
#include <string.h>
#include "jlink.h"
#include "swd.h"
#include "hal.h"

/* Capabilities reported by the probe (GET_CAPS / GET_CAPS_EX). A capability
 * bitmask, not a signature; reporting the same values keeps the host happy. */
#define JLINK_CAPS        0x98EA5A33u
#define JLINK_HW_VERSION  0x00002710u          /* V1.00.00 */

static const uint8_t caps_ex[32] = {
    0x33, 0x5a, 0xea, 0x98, 0x0c, 0x7c, 0xb1, 0x52, 0x21, /* rest zero */
};

/* EMU_CMD_* opcodes seen in the captures */
enum {
    EMU_VERSION     = 0x01,
    EMU_SET_SPEED   = 0x05,
    EMU_GET_STATE   = 0x07,
    EMU_STATUS_09   = 0x09,
    EMU_INFO_0D     = 0x0d,
    EMU_INFO_0E     = 0x0e,
    EMU_READ_CONFIG = 0x16,
    EMU_INFO_C1     = 0xc1,
    EMU_SELECT_IF   = 0xc7,
    EMU_GET_SPEEDS  = 0xc0,
    EMU_GET_CAPS    = 0xe8,
    EMU_GET_CAPS_EX = 0xed,
    EMU_GET_HW_VER  = 0xf0,
    /* transfer layer (TODO: wire to swd.h) */
    EMU_HW_JTAG3    = 0xcf,
    EMU_DAP_XFER    = 0x1a,
    EMU_MEM_ACCESS  = 0xc5,
};

void jlink_init(void)
{
    hal_target_init();                         /* target-facing SWD hardware */
    swd_init();
    swd_set_clock(1000000);                    /* default until SET_SPEED */
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

/* a plain one-shot reply of n bytes already in resp[] */
static void reply(struct jlink_reply *r, uint16_t n)
{
    r->total = r->first = r->prefix = n;
    r->fill = 0;
}

static uint32_t u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---- SWD transfer layer: J-Link cf/1a/c5 over the swd.h engine --------- */

/* SWD request: APnDP (bit0), RnW (bit1), A[3:2] (bits 2..3) */
#define SWD_REQ(apndp, rnw, a32) \
    (((apndp) & 1u) | (((rnw) & 1u) << 1) | (((a32) & 3u) << 2))

/* Establish SWD with hybridlink's proven connect (JTAG->SWD switch, line
 * reset, DPIDR read, debug power-up), then invalidate the cached high-level
 * state so the host's raw 0x1a transfers start clean. */
static void jl_swd_switch(void)
{
    uint32_t idcode = 0;
    swd_connect(&idcode);
    swd_invalidate();
}

/* one DP/AP transfer with WAIT retries and trailing idle clocks (the SWD
 * line must be clocked after each transfer or the next one desyncs) */
static unsigned jl_xfer(unsigned req, uint32_t *data)
{
    for (int i = 0; i < 20; i++) {
        unsigned ack = swd_raw_transfer(req, data);
        swd_raw_idle(8);
        if (ack != SWD_ACK_WAIT)
            return ack;
    }
    return SWD_ACK_WAIT;
}

/* AP register read: posted read, value fetched from DP RDBUFF (A=0x0C) */
static unsigned jl_ap_read(unsigned a32, uint32_t *v)
{
    uint32_t dummy = 0;
    jl_xfer(SWD_REQ(1, 1, a32), &dummy);
    return jl_xfer(SWD_REQ(0, 1, 3), v);
}

void jlink_execute(const uint8_t *req, uint16_t len, uint8_t *resp,
                   struct jlink_reply *r)
{
    r->total = 0; r->first = 0; r->prefix = 0; r->fill = 0;
    if (len == 0)
        return;

    switch (req[0]) {
    case EMU_VERSION: {
        /* u16 length (read first) then that many bytes of version text */
        static const char ver[] = "J-Link hybridlink compatible";
        resp[0] = 112;
        resp[1] = 0;
        memset(resp + 2, 0, 112);
        memcpy(resp + 2, ver, sizeof ver - 1);
        r->first = 2;
        r->prefix = 114;
        r->total = 114;
        break;
    }
    case EMU_GET_CAPS:
        put32(resp, JLINK_CAPS);
        reply(r, 4);
        break;
    case EMU_GET_CAPS_EX:
        memcpy(resp, caps_ex, sizeof caps_ex);
        reply(r, sizeof caps_ex);
        break;
    case EMU_GET_HW_VER:
        put32(resp, JLINK_HW_VERSION);
        reply(r, 4);
        break;
    case EMU_GET_STATE:
        /* VTref (mV, LE) then state bytes, matching the observed reply */
        resp[0] = 0xE4; resp[1] = 0x0C;        /* 3300 mV */
        resp[2] = 0x00; resp[3] = 0x80; resp[4] = 0x40;
        resp[5] = 0x00; resp[6] = 0x00; resp[7] = 0xFF;
        reply(r, 8);
        break;
    case EMU_SELECT_IF:
        /* param 0xFF = query supported mask (bit1 SWD); else select -> 1 */
        put32(resp, (len > 1 && req[1] == 0xFF) ? 0x00000002u : 0x00000001u);
        reply(r, 4);
        break;
    case EMU_GET_SPEEDS:
        /* base clock (Hz, LE) + min divider, as observed */
        resp[0] = 0x00; resp[1] = 0xa2; resp[2] = 0x4a; resp[3] = 0x04;
        resp[4] = 0x12; resp[5] = 0x00;
        reply(r, 6);
        break;
    case EMU_INFO_0E: {
        /* config/capability query; sub = req[1], fixed answers observed */
        uint8_t sub = len > 1 ? req[1] : 0;
        uint32_t v = (sub == 0x0b) ? 1u
                   : (sub == 0x0f || sub == 0x11) ? 0xFFFFFFFEu   /* -2 */
                   : 0u;
        put32(resp, v);
        reply(r, 4);
        break;
    }
    case EMU_INFO_0D:
        put32(resp, 0x00044710u);
        reply(r, 4);
        break;
    case EMU_INFO_C1:
        put32(resp, 0xFFFFFFFFu);
        reply(r, 4);
        break;
    case EMU_STATUS_09: {
        /* 76-byte status struct: fixed prefix, echoed host pointer, VTref */
        static uint32_t ctr = 0x000AB0BCu;
        uint8_t sub = len > 1 ? req[1] : 0;
        static const uint8_t pre[8] = { 0x03,0x00,0x04,0x00,0x10,0x00,0x04,0x00 };
        memset(resp, 0, 76);
        memcpy(resp, pre, 8);
        if (len >= 6)
            memcpy(resp + 8, req + 2, 4);       /* echo the pointer */
        resp[18] = (sub == 0x64) ? 0x03 : 0x00;
        put32(resp + 20, ctr);
        ctr += 0x40u;
        put32(resp + 72, 3300u);                /* VTref */
        reply(r, 76);
        break;
    }
    case EMU_SET_SPEED:
        if (len >= 3) {
            unsigned khz = (unsigned)req[1] | ((unsigned)req[2] << 8);
            if (khz && khz != 0xFFFF)
                swd_set_clock(khz * 1000u);
        }
        break;                                 /* no reply (total stays 0) */
    case EMU_READ_CONFIG: {
        /* 0x16 <idx> ... "IDSEGGER". Reply: 4-byte header [00, size/256, 0, 0]
         * read first, then a <size> block. The genuine probe's blocks are a
         * short head then all 0xFF: idx2 -> 512 (head 7e 0b f6 2d), idx0 and
         * others -> 8192 (head 00 01). Reproduced here, FF streamed as fill. */
        uint8_t idx = len > 1 ? req[1] : 0;
        uint32_t size;
        resp[0] = 0x00; resp[2] = 0x00; resp[3] = 0x00;
        if (idx == 2) {
            size = 8192;                   /* a 512-byte block read stalls the
                                            * host; 8192 streams fine. S/N is in
                                            * the first 4 bytes either way. */
            resp[1] = 0x20;
            resp[4] = 0x7e; resp[5] = 0x0b; resp[6] = 0xf6; resp[7] = 0x2d;
            r->prefix = 8;
        } else {
            size = 8192;
            resp[1] = 0x20;
            resp[4] = 0x00; resp[5] = 0x01;
            r->prefix = 6;
        }
        r->first = 4;
        r->fill = 0xFF;
        r->total = 4 + size;
        break;
    }
    case EMU_HW_JTAG3: {
        /* cf <dummy> <numbits:u16 LE> <bits...>: JTAG->SWD switch / line
         * reset. We perform a real switch via swd.h; the host reads registers
         * via 0x1a, not from the TDO, so a zero TDO is returned. */
        unsigned nbits = len > 3 ? ((unsigned)req[2] | ((unsigned)req[3] << 8)) : 0;
        unsigned tdo = (nbits + 7) / 8 + 1;
        if (nbits > 64)
            jl_swd_switch();
        if (tdo > JLINK_BUF)
            tdo = JLINK_BUF;
        memset(resp, 0, tdo);
        reply(r, (uint16_t)tdo);
        break;
    }
    case EMU_DAP_XFER: {
        /* 1a 00 01 00 <count:u32> then count x 20-byte transactions.
         * txn: [0..4] data (write) ; [16]=A[3:2] [17]=APnDP [18]=RnW.
         * Reply: count x (4-byte status + 4-byte read data). */
        if (len < 8) { put32(resp, 0); reply(r, 4); break; }
        uint32_t count = u32(req + 4);
        if (count == 0 || 8u + count * 20u > len || count * 8u > JLINK_BUF) {
            put32(resp, 0); reply(r, 4); break;
        }
        uint16_t out = 0;
        for (uint32_t t = 0; t < count; t++) {
            const uint8_t *tx = req + 8 + t * 20;
            uint32_t data = u32(tx), rd = 0;
            uint8_t a32 = tx[16] & 3, apndp = tx[17] & 1, rnw = tx[18] & 1;
            unsigned ack = rnw ? (apndp ? jl_ap_read(a32, &rd)
                                        : jl_xfer(SWD_REQ(0, 1, a32), &rd))
                               : jl_xfer(SWD_REQ(apndp, 0, a32), &data);
            put32(resp + out, ack == SWD_ACK_OK ? 0u : 1u); out += 4;
            put32(resp + out, rd); out += 4;
        }
        reply(r, out);
        break;
    }
    case EMU_MEM_ACCESS: {
        /* c5 <flag> <rw> <addr32> <len32> [data]: word block access.
         * Reply: <data> (read) then a 4-byte trailer = bytes transferred. */
        if (len < 11) { put32(resp, 0); reply(r, 4); break; }
        uint8_t rw = req[2];
        uint32_t addr = u32(req + 3), n = u32(req + 7);
        mem_set_ap(0);
        mem_ap_init(0);
        if (rw == 0) {
            if (n > JLINK_BUF - 4u)
                n = JLINK_BUF - 4u;
            mem_read(addr, resp, n, 4, true);
            put32(resp + n, n);
            reply(r, (uint16_t)(n + 4));
        } else {
            if (11u + n <= len)
                mem_write(addr, req + 11, n, 4, true);
            put32(resp, n);
            reply(r, 4);
        }
        break;
    }
    default:
        put32(resp, 0);
        reply(r, 4);
        break;
    }
}
