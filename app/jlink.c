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
#include "usb_serial.h"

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
    EMU_INFO_0C     = 0x0c,
    EMU_INFO_0D     = 0x0d,
    EMU_INFO_0E     = 0x0e,
    EMU_FREE_MEM    = 0xd4,                     /* free command-buffer memory */
    EMU_READ_CONFIG = 0x16,                    /* JLinkExe config (IDSEGGER) */
    EMU_CFG_READ    = 0xf2,                    /* libjaylink 256-byte config */
    EMU_INFO_C1     = 0xc1,
    EMU_SELECT_IF   = 0xc7,
    EMU_GET_SPEEDS  = 0xc0,
    EMU_GET_CAPS    = 0xe8,
    EMU_GET_CAPS_EX = 0xed,
    EMU_GET_HW_VER  = 0xf0,
    /* transfer layer */
    EMU_HW_JTAG3    = 0xcf,
    EMU_DAP_XFER    = 0x1a,
    EMU_MEM_ACCESS  = 0xc5,
    /* fire-and-forget: the host sends these and reads no reply (confirmed
     * against the genuine probe). Replying to them shifts every following
     * reply one transfer behind and breaks the connect. */
    EMU_DAP_SETUP   = 0xc4,                    /* DAP/CoreSight access setup */
    EMU_HW_RESET0   = 0xdc,                    /* drive nRESET low */
    EMU_HW_RESET1   = 0xdd,                    /* release nRESET */
    EMU_HW_TRST0    = 0xde,                    /* drive nTRST low (JTAG) */
    EMU_HW_TRST1    = 0xdf,                    /* release nTRST (JTAG) */
};

/* Reported level of the target nRESET line (GET_STATE byte 6): 1 = released
 * (high), 0 = asserted (low). The host drives reset with 0xdc/0xdd and then
 * polls GET_STATE until the line reaches the expected level, so this must
 * track what we drive or the connect never completes. */
static uint8_t nrst_high = 1;

void jlink_init(void)
{
    hal_target_init();                         /* target-facing SWD hardware */
    swd_init();
    swd_set_clock(1000000);                    /* default until SET_SPEED */
    hal_target_nrst(false);                    /* nRESET released (high) */
    nrst_high = 1;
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

/* AP register read. AP reads are posted: the read is issued on one transfer
 * and the value is returned by the next. This host batches an AP read on its
 * own without a following RDBUFF read, so the probe settles the posted read
 * here and returns the real value (issue the AP read, then read DP RDBUFF). */
static unsigned jl_ap_read(unsigned a32, uint32_t *v)
{
    uint32_t dummy = 0;
    unsigned ack = jl_xfer(SWD_REQ(1, 1, a32), &dummy);
    if (ack != SWD_ACK_OK)
        return ack;
    return jl_xfer(SWD_REQ(0, 1, 3), v);       /* DP RDBUFF (A=0x0C) */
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
        resp[5] = 0x00; resp[6] = nrst_high;   /* byte 6 = nRESET pin level */
        resp[7] = 0xFF;
        reply(r, 8);
        break;
    case EMU_SELECT_IF:
        /* param 0xFF = query supported mask (bit1 SWD); else select an
         * interface and return the PREVIOUSLY selected one (0, as the genuine
         * probe does on the first SWD select). */
        put32(resp, (len > 1 && req[1] == 0xFF) ? 0x00000002u : 0x00000000u);
        reply(r, 4);
        break;
    case EMU_INFO_0C: {
        /* hardware/config info; fixed answers observed on the genuine probe */
        uint8_t sub = len > 1 ? req[1] : 0;
        if (sub == 0x02) {
            static const uint8_t s[20] = {
                0x01,0,0,0, 0x06,0,0,0, 0x01,0,0,0, 0x34,0x03,0,0, 0,0,0,0 };
            memcpy(resp, s, sizeof s);
            reply(r, sizeof s);
        } else {
            put32(resp, sub == 0x01 ? 0x000000DAu : 0x00001806u);
            reply(r, 4);
        }
        break;
    }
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
    case EMU_FREE_MEM:
        /* bytes of command buffer free. OpenOCD/libjaylink size their JTAG
         * transfers by this; keep it within what jlink_usb.c can buffer. */
        put32(resp, JLINK_BUF - 16u);
        reply(r, 4);
        break;
    case EMU_INFO_C1:
        /* the `c1 ff ff ff ff` form returns 128 bytes; any other returns 4 */
        if (len >= 5 && req[1] == 0xFF && req[2] == 0xFF &&
            req[3] == 0xFF && req[4] == 0xFF) {
            memset(resp, 0xFF, 128);
            reply(r, 128);
        } else {
            put32(resp, 0xFFFFFFFFu);
            reply(r, 4);
        }
        break;
    case EMU_STATUS_09: {
        /* 76-byte status struct: fixed prefix, echoed host pointer, VTref */
        static uint32_t ctr = 0x000175DAu;
        uint8_t sub = len > 1 ? req[1] : 0;
        static const uint8_t pre[8] = { 0x01,0x00,0x04,0x00,0x10,0x00,0x04,0x00 };
        memset(resp, 0, 76);
        memcpy(resp, pre, 8);
        if (len >= 6)
            memcpy(resp + 8, req + 2, 4);       /* echo the pointer */
        resp[18] = (sub == 0x64) ? 0x01 : 0x00;
        put32(resp + 20, ctr);
        ctr += 1u;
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
    case EMU_HW_RESET0:
        hal_target_nrst(true);                 /* drive target nRESET low */
        nrst_high = 0;
        break;                                 /* no reply */
    case EMU_HW_RESET1:
        hal_target_nrst(false);                /* release target nRESET */
        nrst_high = 1;
        break;                                 /* no reply */
    case EMU_DAP_SETUP:
    case EMU_HW_TRST0:                          /* nTRST is JTAG-only; for SWD */
    case EMU_HW_TRST1:                          /* these are no-ops, no reply */
        break;                                 /* fire-and-forget, no reply */
    case EMU_CFG_READ:
        /* libjaylink (OpenOCD) reads the 256-byte raw config with a bare 0xf2.
         * Serial at offset 0 (LE); the rest zero. OpenOCD takes the serial
         * from the USB iSerial, so the body need only be the right length. */
        memset(resp, 0, JLINK_BUF);
        put32(resp, usb_jlink_serial());
        r->first = r->prefix = r->total = JLINK_BUF;       /* 256 bytes */
        r->fill = 0;
        break;
    case EMU_READ_CONFIG: {
        /* JLinkExe sends `16 <idx> 00 00 00 00 "IDSEGGER"` and reads a 4-byte
         * header then a <size> block (short head, rest 0xFF). */
        uint8_t idx = len > 1 ? req[1] : 0;
        uint32_t size;
        resp[0] = 0x00; resp[2] = 0x00; resp[3] = 0x00;
        if (idx == 2) {
            size = 8192;                   /* a 512-byte block read stalls the
                                            * host; 8192 streams fine. The S/N
                                            * is in the first 4 bytes (LE), and
                                            * must match the USB iSerial. */
            resp[1] = 0x20;
            put32(resp + 4, usb_jlink_serial());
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
        /* cf <dummy> <numbits:u16 LE> <tms[]> <tdi[]>: a raw SWD line sequence
         * the host drives bit by bit (JTAG->SWD switch, line reset, and the DP
         * register transfers of the connect). tms = SWDIO direction (1 drive,
         * 0 sample), tdi = output data, reply = sampled tdo bytes + a 0x00
         * status byte. The host owns the SWD state machine; we just move the
         * bits faithfully onto the wire and sample what comes back. */
        unsigned nbits = len > 3 ? ((unsigned)req[2] | ((unsigned)req[3] << 8)) : 0;
        unsigned nbytes = (nbits + 7) / 8;
        if (nbits == 0 || 4u + 2u * nbytes > len || nbytes + 1u > JLINK_BUF) {
            resp[0] = 0;
            reply(r, 1);
            break;
        }
        const uint8_t *tms = req + 4;
        const uint8_t *tdi = req + 4 + nbytes;
        memset(resp, 0, nbytes);
        swd_raw_seq(tms, tdi, resp, nbits);
        resp[nbytes] = 0x00;                    /* trailing status = OK */
        reply(r, (uint16_t)(nbytes + 1));
        break;
    }
    case EMU_DAP_XFER: {
        /* Two forms share opcode 0x1a, told apart by req[2]:
         *  req[2]==0  (e.g. "1a 00 00 00 01 00 00 00 00"): connect/init. The
         *    host expects the probe to drive the JTAG->SWD switch, line reset
         *    and DPIDR read here (this host does not send a 0xcf switch), then
         *    reply with a 4-byte status (00 00 00 00). It issues the debug
         *    power-up itself through the batched form afterwards.
         *  req[2]==1  ("1a 00 01 00 <count:u32>" + count x 20-byte txns): a
         *    batch of raw DP/AP transfers. txn [0..4]=write data, [16]=A[3:2],
         *    [17]=APnDP, [18]=RnW. Reply = count x (4-byte status + 4-byte
         *    data), status 0 = OK, 0xFFFFFFFF = retry (matches the genuine
         *    probe). Each txn is exactly one SWD transfer: the host pipelines
         *    posted reads itself (it reads RDBUFF as its own transaction), so
         *    the probe must not insert extra transfers. */
        if (len < 4) { put32(resp, 0); reply(r, 4); break; }
        if (req[2] == 0) {
            uint32_t idcode = 0;
            swd_connect(&idcode);
            swd_invalidate();
            put32(resp, 0);
            reply(r, 4);
            break;
        }
        uint32_t count = u32(req + 4);
        if (count == 0 || 8u + count * 20u > len || count * 8u > JLINK_BUF) {
            put32(resp, 0); reply(r, 4); break;
        }
        uint16_t out = 0;
        for (uint32_t t = 0; t < count; t++) {
            const uint8_t *tx = req + 8 + t * 20;
            uint32_t data = u32(tx);
            uint8_t a32 = tx[16] & 3, apndp = tx[17] & 1, rnw = tx[18] & 1;
            unsigned ack = (rnw && apndp) ? jl_ap_read(a32, &data)
                                          : jl_xfer(SWD_REQ(apndp, rnw, a32), &data);
            put32(resp + out, ack == SWD_ACK_OK ? 0u : 0xFFFFFFFFu); out += 4;
            put32(resp + out, ack == SWD_ACK_OK ? data : 0u); out += 4;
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
