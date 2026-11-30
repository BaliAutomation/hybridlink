/* SPDX-License-Identifier: MIT */
#ifndef USB_SERIAL_H
#define USB_SERIAL_H
#include <stdint.h>
#include <stddef.h>

/* ST-Link/V2-1 style serial number: the three UID words as 24 hex digits.
 * Writes a NUL terminated string, returns its length. */
size_t usb_serial_string(char out[25]);

/* J-Link style serial: a per-device decimal number derived from the UID.
 * SEGGER's tools (and libjaylink, used by OpenOCD) read the USB iSerial
 * descriptor and parse it as a decimal J-Link serial, so J-Link mode must
 * present a number here, not the hex ST-Link form. */
uint32_t usb_jlink_serial(void);
/* 12-digit zero-padded decimal of usb_jlink_serial(), as a genuine J-Link OB
 * presents it (e.g. "000771099518"). Writes 12 chars + NUL, returns 12. */
size_t usb_jlink_serial_string(char out[13]);

/* Fill a USB string descriptor from ASCII. buf must hold 2 + 2*n bytes. */
const uint16_t *usb_string_desc(uint16_t *buf, size_t max_chars, const char *s);
#endif
