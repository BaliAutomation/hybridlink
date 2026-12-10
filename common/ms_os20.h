/*
 * Microsoft OS 2.0 descriptor helpers: a function subset that binds WinUSB
 * to one interface of a composite device and gives it a device interface
 * GUID (libusb, dfu-util and Chromium's WebUSB find WinUSB functions by it).
 *
 * WinUSB is only a compatible-ID match, so a vendor driver whose INF names
 * the device's VID/PID (ST's, SEGGER's, WCH's) still wins where installed.
 * SPDX-License-Identifier: MIT
 */
#ifndef MS_OS20_H
#define MS_OS20_H

#include "tusb.h"

#define MS_OS_20_VENDOR_CODE    0x20
#define MS_OS_20_FUNC_LEN       (8 + 20 + 132)
#define MS_OS_20_SET_LEN(nfunc) (10 + 8 + (nfunc) * MS_OS_20_FUNC_LEN)

#define MS_OS_20_SET_HEADER(nfunc) \
    U16_TO_U8S_LE(10), U16_TO_U8S_LE(MS_OS_20_SET_HEADER_DESCRIPTOR), \
    U32_TO_U8S_LE(0x06030000), U16_TO_U8S_LE(MS_OS_20_SET_LEN(nfunc)), \
    U16_TO_U8S_LE(8), U16_TO_U8S_LE(MS_OS_20_SUBSET_HEADER_CONFIGURATION), \
    0, 0, U16_TO_U8S_LE(MS_OS_20_SET_LEN(nfunc) - 10)

#define MS_OS_20_U16S(c) c, 0

/* g: the GUID as 36 characters without braces, e.g. "CDB3B5AD-..." */
#define MS_OS_20_GUID_CHARS(g) \
    MS_OS_20_U16S(g[0]),  MS_OS_20_U16S(g[1]),  MS_OS_20_U16S(g[2]),  MS_OS_20_U16S(g[3]), \
    MS_OS_20_U16S(g[4]),  MS_OS_20_U16S(g[5]),  MS_OS_20_U16S(g[6]),  MS_OS_20_U16S(g[7]), \
    MS_OS_20_U16S(g[8]),  MS_OS_20_U16S(g[9]),  MS_OS_20_U16S(g[10]), MS_OS_20_U16S(g[11]), \
    MS_OS_20_U16S(g[12]), MS_OS_20_U16S(g[13]), MS_OS_20_U16S(g[14]), MS_OS_20_U16S(g[15]), \
    MS_OS_20_U16S(g[16]), MS_OS_20_U16S(g[17]), MS_OS_20_U16S(g[18]), MS_OS_20_U16S(g[19]), \
    MS_OS_20_U16S(g[20]), MS_OS_20_U16S(g[21]), MS_OS_20_U16S(g[22]), MS_OS_20_U16S(g[23]), \
    MS_OS_20_U16S(g[24]), MS_OS_20_U16S(g[25]), MS_OS_20_U16S(g[26]), MS_OS_20_U16S(g[27]), \
    MS_OS_20_U16S(g[28]), MS_OS_20_U16S(g[29]), MS_OS_20_U16S(g[30]), MS_OS_20_U16S(g[31]), \
    MS_OS_20_U16S(g[32]), MS_OS_20_U16S(g[33]), MS_OS_20_U16S(g[34]), MS_OS_20_U16S(g[35])

/* function subset: WinUSB on interface itf, DeviceInterfaceGUIDs = {g} */
#define MS_OS_20_WINUSB_FUNCTION(itf, g) \
    U16_TO_U8S_LE(8), U16_TO_U8S_LE(MS_OS_20_SUBSET_HEADER_FUNCTION), \
    itf, 0, U16_TO_U8S_LE(MS_OS_20_FUNC_LEN), \
    U16_TO_U8S_LE(20), U16_TO_U8S_LE(MS_OS_20_FEATURE_COMPATBLE_ID), \
    'W', 'I', 'N', 'U', 'S', 'B', 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, \
    U16_TO_U8S_LE(132), U16_TO_U8S_LE(MS_OS_20_FEATURE_REG_PROPERTY), \
    U16_TO_U8S_LE(0x0007), U16_TO_U8S_LE(42), \
    MS_OS_20_U16S('D'), MS_OS_20_U16S('e'), MS_OS_20_U16S('v'), MS_OS_20_U16S('i'), \
    MS_OS_20_U16S('c'), MS_OS_20_U16S('e'), MS_OS_20_U16S('I'), MS_OS_20_U16S('n'), \
    MS_OS_20_U16S('t'), MS_OS_20_U16S('e'), MS_OS_20_U16S('r'), MS_OS_20_U16S('f'), \
    MS_OS_20_U16S('a'), MS_OS_20_U16S('c'), MS_OS_20_U16S('e'), MS_OS_20_U16S('G'), \
    MS_OS_20_U16S('U'), MS_OS_20_U16S('I'), MS_OS_20_U16S('D'), MS_OS_20_U16S('s'), \
    MS_OS_20_U16S(0), \
    U16_TO_U8S_LE(80), \
    MS_OS_20_U16S('{'), MS_OS_20_GUID_CHARS(g), MS_OS_20_U16S('}'), \
    MS_OS_20_U16S(0), MS_OS_20_U16S(0)

#define MS_OS_20_BOS(nfunc) \
    TUD_BOS_DESCRIPTOR(TUD_BOS_DESC_LEN + TUD_BOS_MICROSOFT_OS_DESC_LEN, 1), \
    TUD_BOS_MS_OS_20_DESCRIPTOR(MS_OS_20_SET_LEN(nfunc), MS_OS_20_VENDOR_CODE)

/* answers the MS OS 2.0 descriptor request; true when it was one */
static inline bool ms_os_20_request(uint8_t rhport, uint8_t stage,
                                    tusb_control_request_t const *req,
                                    const uint8_t *set, uint16_t len)
{
    if (req->bRequest != MS_OS_20_VENDOR_CODE || req->wIndex != 7 ||
        req->bmRequestType_bit.direction != TUSB_DIR_IN)
        return false;
    if (stage != CONTROL_STAGE_SETUP)
        return true;
    return tud_control_xfer(rhport, req, (void *)(uintptr_t)set,
                            req->wLength < len ? req->wLength : len);
}

#endif
