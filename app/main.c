/*
 * hybridlink application: ST-Link/V2-1 compatible, CMSIS-DAP or WCH-Link
 * compatible debug probe
 * (SWD + virtual COM port + SWO) on TinyUSB. The mode is a setting in the
 * configuration page (see settings.h) and is fixed for one boot.
 * SPDX-License-Identifier: MIT
 */
#include "tusb.h"
#include "hal.h"
#include "layout.h"
#include "settings.h"
#include "target_query.h"
#include "stlink.h"
#include "dap.h"
#include "jlink.h"
#if WCH
#include "wch.h"
#endif

void stlink_usb_task(void);
void dap_usb_task(void);
void jlink_usb_task(void);
#if WCH
void wch_usb_task(void);
#endif
void vcp_init(void);
void vcp_task(void);

static void restart(bool dfu)
{
    uint32_t t = hal_millis();
    while (hal_millis() - t < 50)
        tud_task();
    hal_usb_disconnect();
    hal_delay_ms(50);
    if (dfu)
        boot_request_dfu();
    hal_system_reset();
}

int main(void)
{
    hal_init();
    settings_init();
    enum probe_mode mode = settings_mode();
    bool dap = mode == MODE_DAP, jl = mode == MODE_JLINK;
#if WCH
    bool wch = mode == MODE_WCH;
#else
    const bool wch = false;                 /* WCH-Link mode not built in */
#endif
    if (dap)
        dap_init();
#if WCH
    else if (wch)
        wch_init();
#endif
    else if (jl)
        jlink_init();
    else
        stlink_init();
    vcp_init();
#ifdef SWD_CALIBRATE
    void swd_calibrate(void);
    swd_calibrate();
#endif
    hal_usb_init();
    tusb_rhport_init_t dev_init = { .role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO };
    tusb_init(0, &dev_init);

    for (;;) {
        tud_task();
        if (dap)
            dap_usb_task();
#if WCH
        else if (wch)
            wch_usb_task();
#endif
        else if (jl)
            jlink_usb_task();
        else
            stlink_usb_task();
        vcp_task();
        settings_task();
        tq_task();
        enum settings_restart r = settings_restart_requested();
        if (r != RESTART_NONE)
            restart(r == RESTART_DFU);
        if (!dap && !wch && !jl && stlink_bootloader_requested())
            restart(true);
    }
}
