/*
 * TinyUSB class driver for the J-Link vendor interface: commands on
 * EP 0x01, responses on EP 0x81. One command at a time; the full reply is
 * delivered before the next command is taken.
 *
 * A reply is sent as: one IN transfer of jlink_reply.first bytes (the length
 * header the host reads first), then the payload in 64-byte chunks. Payload
 * bytes below jlink_reply.prefix come from resp[], the rest are the fill byte
 * (so an 8 KiB config block streams without an 8 KiB buffer).
 *
 * SPDX-License-Identifier: MIT
 */
#include "tusb.h"
#include "device/usbd_pvt.h"
#include "jlink.h"
#include "target_query.h"
#include "usb_desc.h"

static uint8_t rhport_used;
static bool opened;
static uint8_t cmd[JLINK_BUF];
static uint16_t cmd_len;
static bool cmd_ready, out_armed;
static uint8_t resp[JLINK_BUF];
static uint8_t txbuf[64];
static struct jlink_reply rep;
static uint32_t sent;                          /* bytes of the reply sent */
static bool replying;

static void arm_out(void)
{
    if (opened && !out_armed && !cmd_ready && !replying &&
        usbd_edpt_xfer(rhport_used, EP_JLINK_OUT, cmd, sizeof cmd, false))
        out_armed = true;
}

static void send_chunk(void)
{
    uint32_t rem = rep.total - sent;
    uint16_t chunk = rem > sizeof txbuf ? sizeof txbuf : (uint16_t)rem;
    for (uint16_t i = 0; i < chunk; i++) {
        uint32_t pos = sent + i;
        txbuf[i] = pos < rep.prefix ? resp[pos] : rep.fill;
    }
    sent += chunk;
    usbd_edpt_xfer(rhport_used, EP_JLINK_IN, txbuf, chunk, false);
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
    opened = cmd_ready = out_armed = replying = false;
    sent = 0;
}

static uint16_t drv_open(uint8_t rhport, const tusb_desc_interface_t *itf, uint16_t max_len)
{
    if (itf->bInterfaceClass != 0xFF || itf->bInterfaceNumber != ITF_JLINK)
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
    cmd_ready = out_armed = replying = false;
    sent = 0;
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
    if (ep == EP_JLINK_OUT) {
        out_armed = false;
        if (result == XFER_RESULT_SUCCESS && n) {
            cmd_len = (uint16_t)n;
            cmd_ready = true;
        }
    } else if (ep == EP_JLINK_IN) {
        if (replying && sent < rep.total)
            send_chunk();                      /* next payload chunk */
        else
            replying = false;                  /* reply fully delivered */
    }
    arm_out();
    return true;
}

const usbd_class_driver_t jlink_driver = {
    .name = "J-Link",
    .init = drv_init,
    .deinit = drv_deinit,
    .reset = drv_reset,
    .open = drv_open,
    .control_xfer_cb = drv_control,
    .xfer_cb = drv_xfer,
    .sof = NULL,
};

/* called from the main loop */
void jlink_usb_task(void)
{
    if (!opened)
        return;
    if (cmd_ready && !replying && !usbd_edpt_busy(rhport_used, EP_JLINK_IN)) {
        jlink_execute(cmd, cmd_len, resp, &rep);
        tq_activity(true);                  /* J-Link hosts never disconnect */
        cmd_ready = false;
        if (rep.total) {
            if (rep.first == 0 || rep.first > rep.total)
                rep.first = (uint16_t)rep.total;
            replying = true;
            sent = rep.first;
            usbd_edpt_xfer(rhport_used, EP_JLINK_IN, resp, rep.first, false);
        }
    }
    arm_out();
}
