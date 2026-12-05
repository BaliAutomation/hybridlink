/*
 * TinyUSB class driver for the CMSIS-DAP v2 interface (vendor class, bulk).
 *
 * Requests are queued (DAP_PACKET_COUNT packets, as reported to the host)
 * and executed in order from the main loop; every request gets exactly one
 * response packet.
 *
 * DAP packets are larger than the 64 byte USB packets, so one request or
 * response takes several USB packets:
 *  - a request is received USB packet by USB packet and ends once it is
 *    complete by its own length (dap_request_len()). Hosts that queue
 *    requests (OpenOCD) write exactly the request, without a zero length
 *    packet after one of whole USB packets, and the next request follows
 *    at once. After a complete request, the rest of its USB packet and
 *    any following zero bytes or zero length packet are padding (pyOCD
 *    adds a zero byte to a request of whole USB packets, other hosts pad
 *    with zeros); a packet that is not all zeros starts the next request.
 *  - a request whose length cannot be told (unknown commands) ends with a
 *    short packet, a zero length packet, a full DAP packet, or once no
 *    further packet has come for a few ms while the endpoint was ready.
 *  - a response of whole USB packets shorter than a DAP packet is followed
 *    by a zero length packet, as hosts read up to a DAP packet or more.
 *
 * A DAP_TransferBlock write that comes while nothing else is queued is
 * written over SWD as its data arrives, rather than once the whole
 * request is in; its response still follows the whole request.
 *
 * The request queue and the response live in the shared probe buffer.
 *
 * SPDX-License-Identifier: MIT
 */
#include <string.h>
#include "tusb.h"
#include "device/usbd_pvt.h"
#include "dap.h"
#include "target_query.h"
#include "hal.h"
#include "led.h"
#include "probe_buf.h"
#include "usb_desc.h"

#define USB_PKT         64u
#define RX_QUIET_MS     3u              /* > 2 ticks of hal_millis() */
#define REQ(i)          (probe_buf + (uint32_t)(i) * DAP_PACKET_SIZE)
#define RESP            REQ(DAP_PACKET_COUNT)
#define STAGE           (RESP + DAP_PACKET_SIZE)

_Static_assert((DAP_PACKET_COUNT + 1u) * DAP_PACKET_SIZE + USB_PKT <= PROBE_BUF_SIZE,
               "CMSIS-DAP buffers do not fit in the probe buffer");
_Static_assert(DAP_PACKET_SIZE % USB_PKT == 0, "DAP packets are whole USB packets");

static uint8_t rhport_used;
static bool opened;
static uint16_t req_len[DAP_PACKET_COUNT];
static uint8_t head, tail, used;
static bool out_armed;
static uint32_t rx_len;             /* bytes of the request being received */
static uint32_t rx_last;            /* hal_millis() at its last whole packet */
static bool stage_held;             /* a USB packet waits for a free request slot */
static uint32_t stage_len;
static bool zlp_owed;
static bool streaming;              /* the request at tail is a block write in progress */
static uint32_t xfer_len;           /* bytes of the current USB transfer */
static bool pad_maybe;              /* a request ended within a USB transfer that may go on */

static void arm_out(void)
{
    /* a packet needs a slot: the one being filled, or a free one */
    if (opened && !out_armed && !stage_held && (rx_len || used < DAP_PACKET_COUNT) &&
        usbd_edpt_xfer(rhport_used, EP_DAP_OUT, STAGE, USB_PKT, false))
        out_armed = true;
}

static void request_done(uint32_t len)
{
    req_len[head] = (uint16_t)len;
    head = (head + 1) % DAP_PACKET_COUNT;
    used++;
    rx_len = 0;
}

static bool all_zero(const uint8_t *p, uint32_t n)
{
    while (n--)
        if (*p++)
            return false;
    return true;
}

/* append a USB packet of n bytes from STAGE to the request being received */
static void take_packet(uint32_t n)
{
    if (pad_maybe) {
        /* a request ended while its USB transfer may go on: zeros or a zero
         * length packet are padding of that transfer, anything else is the
         * next request (no request is all zeros) */
        if (all_zero(STAGE, n)) {
            xfer_len += n;
            if (n < USB_PKT || xfer_len >= DAP_PACKET_SIZE) {
                pad_maybe = false;
                xfer_len = 0;
            }
            return;
        }
        pad_maybe = false;
        xfer_len = 0;
    }
    if (n == 0) {                       /* zero length packet */
        if (rx_len)
            request_done(rx_len);
        xfer_len = 0;
        return;
    }
    if (n > DAP_PACKET_SIZE - rx_len)
        n = DAP_PACKET_SIZE - rx_len;
    memcpy(REQ(head) + rx_len, STAGE, n);
    rx_len += n;
    xfer_len += n;
    /* nothing queued before it: a block write may start right away */
    if (!streaming && !used && rx_len >= 5 && dap_block_write_begin(REQ(head), rx_len)) {
        streaming = true;
        led_host();
    }
    bool xfer_end = n < USB_PKT || xfer_len >= DAP_PACKET_SIZE;
    uint32_t need = dap_request_len(REQ(head), rx_len);
    if (need != DAP_LEN_MORE && need != DAP_LEN_UNKNOWN && rx_len >= need) {
        /* complete by its own length: hosts that queue requests (OpenOCD)
         * send the next one right after, with no zero length packet */
        request_done(need);
        if (xfer_end)
            xfer_len = 0;
        else
            pad_maybe = true;
    } else if (xfer_end) {
        request_done(rx_len);
        xfer_len = 0;
    } else {
        rx_last = hal_millis();
    }
}

static void drv_init(void)
{
    opened = false;
}

static bool drv_deinit(void)
{
    return true;
}

static void reset_state(void)
{
    out_armed = false;
    stage_held = false;
    zlp_owed = false;
    streaming = false;
    head = tail = used = 0;
    rx_len = 0;
    xfer_len = 0;
    pad_maybe = false;
}

static void drv_reset(uint8_t rhport)
{
    (void)rhport;
    opened = false;
    reset_state();
}

static uint16_t drv_open(uint8_t rhport, const tusb_desc_interface_t *itf, uint16_t max_len)
{
    if (itf->bInterfaceClass != 0xFF || itf->bInterfaceNumber != ITF_DAP)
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
    reset_state();
    arm_out();
    return len;
}

static bool drv_control(uint8_t rhport, uint8_t stage, const tusb_control_request_t *r)
{
    (void)rhport; (void)stage; (void)r;
    return false;
}

static bool drv_xfer(uint8_t rhport, uint8_t ep, xfer_result_t result, uint32_t n)
{
    (void)rhport;
    if (ep == EP_DAP_IN) {
        if (zlp_owed && result == XFER_RESULT_SUCCESS) {
            zlp_owed = false;
            usbd_edpt_xfer(rhport_used, EP_DAP_IN, NULL, 0, false);
        }
        return true;
    }
    if (ep != EP_DAP_OUT)
        return true;
    out_armed = false;
    if (result == XFER_RESULT_SUCCESS) {
        if (!rx_len && used >= DAP_PACKET_COUNT) {
            stage_held = true;          /* ended by quiet time, queue full */
            stage_len = n;
        } else {
            take_packet(n);
        }
    }
    arm_out();
    return true;
}

const usbd_class_driver_t dap_driver = {
    .name = "CMSIS-DAP",
    .init = drv_init,
    .deinit = drv_deinit,
    .reset = drv_reset,
    .open = drv_open,
    .control_xfer_cb = drv_control,
    .xfer_cb = drv_xfer,
    .sof = NULL,
};

/* called from the main loop */
void dap_usb_task(void)
{
    if (!opened)
        return;
    /* whole packets, then nothing although the endpoint was ready: the host
     * wrote exactly the request. tud_task() ran just before, so a packet
     * that came during a long command has been taken already. */
    if (rx_len && out_armed && hal_millis() - rx_last >= RX_QUIET_MS) {
        request_done(rx_len);
        xfer_len = 0;
    }
    uint32_t n;
    if (streaming) {
        if (!used) {                    /* still arriving: write what is in */
            dap_block_write_run(REQ(tail), rx_len);
            return;
        }
        if (usbd_edpt_busy(rhport_used, EP_DAP_IN))
            return;
        n = dap_block_write_end(REQ(tail), req_len[tail], RESP);
        streaming = false;
    } else {
        if (!used || usbd_edpt_busy(rhport_used, EP_DAP_IN))
            return;
        n = dap_execute(REQ(tail), req_len[tail], RESP);
        tq_activity(dap_connected());
    }
    tail = (tail + 1) % DAP_PACKET_COUNT;
    used--;
    if (stage_held) {
        stage_held = false;
        take_packet(stage_len);
    }
    arm_out();
    if (n) {
        zlp_owed = n % USB_PKT == 0 && n < DAP_PACKET_SIZE;
        usbd_edpt_xfer(rhport_used, EP_DAP_IN, RESP, (uint16_t)n, false);
    }
}
