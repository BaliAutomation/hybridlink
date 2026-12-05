/*
 * Read-only target queries for the host tool (hybridlink probe/target):
 * a short script of DP, AP and memory reads, run between debug sessions in
 * every SWD mode. The tool does the identification; the probe only reads.
 *
 * OUT TARGET_RUN (vendor request 0x0B, wIndex = HL_REQ_MAGIC), data = the
 * script, up to TQ_SCRIPT_MAX bytes of operations:
 *   0x01 a              DP read, a = bank << 4 | register
 *   0x02 ap a           AP read of register a on AP ap
 *   0x03 ap addr[4]     32-bit memory read through MEM-AP ap (little endian
 *                       address); the AP's CSW and TAR are restored after
 * IN  TARGET_RESULT (0x0C): state byte (TQ_*), then 9 bytes of connect
 * result (status, DPIDR, CTRL/STAT before connecting, little endian), then
 * 5 bytes per operation: ST-Link status byte (0x80 = ok), value.
 *
 * The probe refuses (TQ_BUSY_*) while a debugger may hold the SWD state:
 * a session left open (ST-Link debug mode, CMSIS-DAP connected, any J-Link
 * traffic, which has no disconnect) with a command in the last
 * TQ_SESSION_MS, or any host command in the last TQ_QUIET_MS. CMSIS-DAP
 * and J-Link hosts keep their own copy of SELECT and friends, so a query
 * inside their session would derail them.
 * SPDX-License-Identifier: MIT
 */
#ifndef TARGET_QUERY_H
#define TARGET_QUERY_H

#include <stdbool.h>
#include <stdint.h>

#define HL_REQ_TARGET_RUN     0x0B
#define HL_REQ_TARGET_RESULT  0x0C

#define TQ_SCRIPT_MAX   120u
#define TQ_RESULT_MAX   (1u + 9u + 5u * (TQ_SCRIPT_MAX / 2u))
#define TQ_QUIET_MS     1000u
#define TQ_SESSION_MS   10000u

enum tq_state {
    TQ_DONE = 0,
    TQ_PENDING = 1,
    TQ_BUSY_SESSION = 2,        /* a debug session is open */
    TQ_BUSY_HOST = 3,           /* a host sent commands just now: retry */
    TQ_BAD_MODE = 4,            /* not an SWD mode (WCH-Link) */
    TQ_BAD_SCRIPT = 5,
    TQ_NONE = 6,                /* nothing run yet */
};

/* a host command was executed; open = a debug session is open after it */
void tq_activity(bool open);

bool tq_start(const uint8_t *script, unsigned len);   /* from the USB stack */
unsigned tq_result(uint8_t *out, unsigned max);
void tq_task(void);                                   /* main loop */

#endif
