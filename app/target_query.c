/*
 * Read-only target queries (see target_query.h).
 * SPDX-License-Identifier: MIT
 */
#include <string.h>
#include "hal.h"
#include "settings.h"
#include "swd.h"
#include "target_query.h"

#define TQ_CLOCK_HZ     1000000u

static uint8_t script[TQ_SCRIPT_MAX];
static unsigned script_len;
static uint8_t result[TQ_RESULT_MAX];
static unsigned result_len;
static volatile uint8_t state = TQ_NONE;
static volatile bool run_pending;
static uint32_t last_cmd;
static bool seen_cmd, session_open;

void tq_activity(bool open)
{
    last_cmd = hal_millis();
    seen_cmd = true;
    session_open = open;
}

static bool within(bool seen, uint32_t t, uint32_t ms)
{
    return seen && (uint32_t)(hal_millis() - t) < ms;
}

static unsigned script_results(const uint8_t *s, unsigned len)
{
    unsigned n = 0;
    for (unsigned i = 0; i < len; n++) {
        switch (s[i]) {
        case 0x01: i += 2; break;
        case 0x02: i += 3; break;
        case 0x03: i += 6; break;
        default: return 0;
        }
        if (i > len)
            return 0;
    }
    return n;
}

bool tq_start(const uint8_t *s, unsigned len)
{
    if (len == 0 || len > TQ_SCRIPT_MAX || script_results(s, len) == 0) {
        state = TQ_BAD_SCRIPT;
        return false;
    }
    memcpy(script, s, len);
    script_len = len;
    state = TQ_PENDING;
    run_pending = true;
    return true;
}

unsigned tq_result(uint8_t *out, unsigned max)
{
    out[0] = state;
    if (state != TQ_DONE)
        return 1;
    unsigned n = result_len < max ? result_len : max;
    memcpy(out, result, n);
    out[0] = TQ_DONE;
    return n;
}

static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}

static uint8_t mem_read_once(uint8_t ap, uint32_t addr, uint32_t *val)
{
    uint32_t csw, tar;
    uint8_t st = ap_read(ap, 0x00, &csw);
    if (st != STLINK_OK)
        return st;
    st = ap_read(ap, 0x04, &tar);
    if (st != STLINK_OK)
        return st;
    st = ap_write(ap, 0x00, (csw & ~0x37u) | 0x02u);  /* 32 bit, no increment */
    if (st == STLINK_OK)
        st = ap_write(ap, 0x04, addr);
    if (st == STLINK_OK)
        st = ap_read(ap, 0x0C, val);
    if (st != STLINK_OK)
        swd_clear_errors();
    ap_write(ap, 0x04, tar);
    ap_write(ap, 0x00, csw);
    return st;
}

static void run(void)
{
    uint32_t saved_delay = swd_get_delay();
    uint8_t saved_ap = mem_get_ap();
    uint32_t idcode = 0, cs_before = 0;
    uint8_t *r = result + 1;

    swd_set_clock_near(TQ_CLOCK_HZ);
    /* the debug power state before we ask for it, to put it back after */
    uint8_t st = swd_wakeup(&idcode);
    if (st == STLINK_OK)
        st = dp_read(0x04, &cs_before);
    if (st == STLINK_OK)
        st = swd_connect(&idcode);
    r[0] = st;
    put32(r + 1, idcode);
    put32(r + 5, cs_before);
    r += 9;
    if (st == STLINK_OK) {
        for (unsigned i = 0; i < script_len; r += 5) {
            uint32_t v = 0;
            const uint8_t *o = script + i;
            switch (o[0]) {
            case 0x01:
                st = dp_read(o[1], &v);
                i += 2;
                break;
            case 0x02:
                st = ap_read(o[1], o[2], &v);
                if (st != STLINK_OK)
                    swd_clear_errors();
                i += 3;
                break;
            default:
                st = mem_read_once(o[1], (uint32_t)o[2] | (uint32_t)o[3] << 8 |
                                   (uint32_t)o[4] << 16 | (uint32_t)o[5] << 24, &v);
                i += 6;
                break;
            }
            r[0] = st;
            put32(r + 1, v);
        }
    }
    if (result[1] == STLINK_OK && !(cs_before & (1u << 29)))
        dp_write(0x04, 0);                  /* debug power was off: off again */
    swd_disconnect();
    swd_invalidate();
    mem_set_ap(saved_ap);
    swd_set_delay(saved_delay);
    result_len = (unsigned)(r - result);
}

void tq_task(void)
{
    if (!run_pending)
        return;
    run_pending = false;
    enum probe_mode m = settings_mode();
    if (m == MODE_WCH)
        state = TQ_BAD_MODE;
    else if (session_open && within(seen_cmd, last_cmd, TQ_SESSION_MS))
        state = TQ_BUSY_SESSION;
    else if (within(seen_cmd, last_cmd, TQ_QUIET_MS))
        state = TQ_BUSY_HOST;
    else {
        run();
        state = TQ_DONE;
    }
}
