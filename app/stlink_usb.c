/*
 * TinyUSB class driver for the ST-Link debug interface (IF0).
 *
 * The protocol is strictly request/response: a 16 byte command on the
 * OUT endpoint, an optional OUT data phase, an optional IN reply. Trace
 * (SWO) data goes out on its own IN endpoint when the host asks for it.
 *
 * SPDX-License-Identifier: MIT
 */
#include <string.h>
#include "tusb.h"
#include "device/usbd_pvt.h"
#include "stlink.h"
#include "target_query.h"
#include "hal.h"
#include "usb_desc.h"
#include "probe_buf.h"

enum state { ST_CMD, ST_DATA_OUT, ST_EXEC, ST_DATA_IN };

static uint8_t rhport_used;
static uint8_t cmd[64];
/* OUT data and IN replies share one buffer: the protocol is strictly
 * sequential and no command has both a data phase and a reply */
static uint8_t *const data = probe_buf;
static volatile enum state state;
static volatile bool opened;
static volatile bool cmd_ready;     /* command (ST_EXEC) or chunk (ST_DATA_OUT) */
static uint32_t xfer_total, xfer_done, chunk_len;
/* memory data in 256 byte pieces, alternating between two slots at the
 * start of data: one goes over USB while the other goes over SWD */
static bool split;                  /* OUT data phase received piece by piece */
static uint32_t out_armed, out_req; /* OUT bytes asked for, size of the last ask */
static uint32_t in_read;            /* IN bytes read over SWD */
static bool in_pending;             /* the last piece read is not queued yet */
static uint32_t in_pending_len;

static void arm_cmd(void)
{
    state = ST_CMD;
    usbd_edpt_xfer(rhport_used, EP_STLINK_OUT, cmd, sizeof(cmd), false);
}

static void drv_init(void)
{
    opened = false;
}

static bool drv_deinit(void)
{
    return true;
}

static void drv_reset(uint8_t rhport)
{
    (void)rhport;
    opened = false;
    cmd_ready = false;
}

static uint16_t drv_open(uint8_t rhport, const tusb_desc_interface_t *itf, uint16_t max_len)
{
    if (itf->bInterfaceClass != 0xFF || itf->bInterfaceNumber != ITF_STLINK)
        return 0;
    uint16_t len = sizeof(tusb_desc_interface_t);
    const uint8_t *p = tu_desc_next(itf);
    for (int i = 0; i < itf->bNumEndpoints; i++) {
        while (tu_desc_type(p) != TUSB_DESC_ENDPOINT) {
            len += tu_desc_len(p);
            p = tu_desc_next(p);
        }
        if (!usbd_edpt_open(rhport, (const tusb_desc_endpoint_t *)p))
            return 0;
        len += tu_desc_len(p);
        p = tu_desc_next(p);
    }
    if (len > max_len)
        return 0;
    rhport_used = rhport;
    opened = true;
    cmd_ready = false;
    arm_cmd();
    return len;
}

static bool drv_control(uint8_t rhport, uint8_t stage, const tusb_control_request_t *req)
{
    (void)rhport; (void)stage; (void)req;
    return false;
}

#define PIECE 256u
#define SLOT(off) (data + (((off) / PIECE) & 1u) * PIECE)

static void arm_out_piece(void)
{
    uint32_t k = xfer_total - out_armed;
    if (k > PIECE)
        k = PIECE;
    usbd_edpt_xfer(rhport_used, EP_STLINK_OUT, SLOT(out_armed), (uint16_t)k, false);
    out_req = k;
    out_armed += k;
}

static void arm_out_chunk(void)
{
    uint32_t n = xfer_total - xfer_done;
    if (n > STLINK_DATA_MAX)
        n = STLINK_DATA_MAX;
    usbd_edpt_xfer(rhport_used, EP_STLINK_OUT, data, (uint16_t)n, false);
}

static bool drv_xfer(uint8_t rhport, uint8_t ep, xfer_result_t result, uint32_t n)
{
    (void)rhport;
    (void)result;
    if (ep != EP_STLINK_OUT)
        return true;
    if (state == ST_CMD) {
        if (n < 2) {
            arm_cmd();
            return true;
        }
        xfer_total = stlink_out_len(cmd);
        xfer_done = 0;
        if (xfer_total) {
            state = ST_DATA_OUT;
            split = stlink_mem_splittable(cmd);
            out_armed = 0;
            if (split)
                arm_out_piece();
            else
                arm_out_chunk();
        } else {
            state = ST_EXEC;
            cmd_ready = true;
        }
    } else if (state == ST_DATA_OUT) {
        chunk_len = n;
        cmd_ready = true;
    }
    return true;
}

const usbd_class_driver_t stlink_driver = {
    .name = "STLINK",
    .init = drv_init,
    .deinit = drv_deinit,
    .reset = drv_reset,
    .open = drv_open,
    .control_xfer_cb = drv_control,
    .xfer_cb = drv_xfer,
    .sof = NULL,
};

/* Memory data is moved over SWD in pieces, one per main loop pass: a whole
 * 6 KB chunk at once keeps the loop away from the VCP for tens of ms, and
 * at 2 Mbit/s its receive buffer overflows. */

/* IN data: each piece goes out as soon as it is read, while the next one
 * is read into the other slot. Every piece but the last is whole packets,
 * so the host sees one transfer. */
static void in_queue(void)
{
    usbd_edpt_xfer(rhport_used, EP_STLINK_IN, SLOT(in_read - in_pending_len),
                   (uint16_t)in_pending_len, false);
    in_pending = false;
}

static void in_step(void)
{
    if (in_pending) {
        if (usbd_edpt_busy(rhport_used, EP_STLINK_IN))
            return;
        in_queue();
    }
    if (in_read >= xfer_total) {
        arm_cmd();
        return;
    }
    /* the other slot may still be going out; this one is free */
    uint32_t k = xfer_total - in_read;
    if (k > PIECE)
        k = PIECE;
    stlink_mem_in(cmd, in_read, SLOT(in_read), k);
    in_read += k;
    in_pending = true;
    in_pending_len = k;
    if (!usbd_edpt_busy(rhport_used, EP_STLINK_IN))
        in_queue();
    if (in_read >= xfer_total && !in_pending)
        arm_cmd();
}

/* ---- trace endpoint ---------------------------------------------------
 * Hosts read trace data in one of two ways:
 *  - polled (ST's gdbserver, OpenOCD): GET_TRACE_NB, then a bulk read of
 *    exactly that many bytes. The packets sent must add up to the count:
 *    an early short packet ends the read too soon, a packet larger than
 *    what is left overflows it. So once polled, only the bytes promised
 *    by the last count are sent.
 *  - streamed (no GET_TRACE_NB): full packets as soon as the host takes
 *    the previous one, a short packet once the line has been quiet.
 * Up to TRACE_XFER bytes go in one transfer, packet by packet from the USB
 * interrupt: queued one packet per main loop pass, a loop slowed down by
 * memory transfers delivered far less than 2 MHz SWO brings in. */

#define TRACE_PKT       32u             /* endpoint packet size */
#define TRACE_XFER      512u
#define TRACE_QUIET_MS  5u

static uint8_t trace_pkt[TRACE_XFER];
static uint32_t trace_inflight;         /* queued on the endpoint        */
static uint32_t trace_owed;             /* promised, not yet queued      */
static uint32_t trace_limit;            /* host buffer size, 0: none     */
static bool trace_polled;
static uint32_t trace_seen, trace_change;

static uint32_t trace_fill(uint32_t want)
{
    uint32_t n = 0;
    while (n < want) {
        const uint8_t *p;
        uint32_t c = hal_swo_peek(&p);
        if (!c)
            break;
        if (c > want - n)
            c = want - n;
        memcpy(trace_pkt + n, p, c);
        hal_swo_consume(c);
        n += c;
    }
    return n;
}

static bool trace_quiet(uint32_t avail)
{
    uint32_t now = hal_millis();
    if (avail != trace_seen) {
        trace_seen = avail;
        trace_change = now;
    }
    return now - trace_change >= TRACE_QUIET_MS;
}

static void trace_update_inflight(void)
{
    if (!usbd_edpt_busy(rhport_used, EP_TRACE_IN))
        trace_inflight = 0;
}

static void trace_queue(uint32_t n)
{
    if (n && usbd_edpt_xfer(rhport_used, EP_TRACE_IN, trace_pkt, (uint16_t)n, false))
        trace_inflight = n;
}

static void trace_task(void)
{
    trace_update_inflight();
    if (trace_inflight)
        return;
    if (trace_polled) {
        if (!trace_owed)
            return;
        uint32_t want = trace_owed < TRACE_XFER ? trace_owed : TRACE_XFER;
        uint32_t n = trace_fill(want);
        if (n < want)                   /* lost to an overrun: pad with */
            memset(trace_pkt + n, 0, want - n);    /* ITM sync bytes */
        trace_owed -= want;
        trace_queue(want);
        return;
    }
    uint32_t avail = hal_swo_available();
    bool quiet = trace_quiet(avail);
    if (!avail || (avail < TRACE_PKT && !quiet))
        return;
    /* whole packets while more is coming, the rest once quiet */
    uint32_t n = avail >= TRACE_XFER ? TRACE_XFER
               : avail >= TRACE_PKT && !quiet ? avail - avail % TRACE_PKT : avail;
    n = trace_fill(n);
    trace_seen = hal_swo_available();
    trace_queue(n);
}

void stlink_trace_reset(uint32_t host_buf)
{
    trace_owed = 0;
    trace_polled = false;
    trace_limit = host_buf;
}

uint32_t stlink_trace_count(void)
{
    if (!opened)
        return 0;
    trace_update_inflight();
    if (trace_polled && (trace_inflight || trace_owed))
        return trace_inflight + trace_owed;     /* not read yet */
    if (!trace_polled) {
        trace_polled = true;
        if (trace_inflight)             /* streamed before the first poll */
            return trace_inflight;
    }
    uint32_t n = hal_swo_available();
    if (trace_limit && n > trace_limit)
        n = trace_limit;
    if (n > 0xFFFFu)
        n = 0xFFFFu;
    trace_owed = n;
    trace_task();                       /* get the first packet going */
    return n;
}

/* called from the main loop */
void stlink_usb_task(void)
{
    if (!opened)
        return;
    trace_task();

    if (state == ST_DATA_IN) {
        in_step();
        return;
    }
    if (!cmd_ready)
        return;

    if (state == ST_DATA_OUT && split) {
        /* the next piece is received while this one goes over SWD */
        uint32_t n = chunk_len;
        bool last = n < out_req || out_armed >= xfer_total;
        uint8_t *src = SLOT(xfer_done);
        cmd_ready = false;
        if (!last)
            arm_out_piece();
        stlink_mem_out(cmd, xfer_done, src, n);
        xfer_done += n;
        if (last)
            arm_cmd();
        return;
    }

    if (state == ST_DATA_OUT) {
        /* not splittable (RW_MISC_OUT): the whole chunk at once */
        cmd_ready = false;
        stlink_mem_out(cmd, xfer_done, data, chunk_len);
        xfer_done += chunk_len;
        if (xfer_done >= xfer_total || chunk_len == 0 || (chunk_len % 64u))
            arm_cmd();
        else
            arm_out_chunk();
        return;
    }

    /* ST_EXEC: the previous reply must be gone before the buffer is reused */
    if (usbd_edpt_busy(rhport_used, EP_STLINK_IN))
        return;
    cmd_ready = false;

    xfer_total = stlink_in_len(cmd);
    if (xfer_total) {
        in_read = 0;
        in_pending = false;
        state = ST_DATA_IN;
        in_step();
        return;
    }

    uint32_t rlen = 0;
    stlink_execute(cmd, data, &rlen);
    tq_activity(stlink_debug_active());
    if (rlen)
        usbd_edpt_xfer(rhport_used, EP_STLINK_IN, data, (uint16_t)rlen, false);

    arm_cmd();
}
