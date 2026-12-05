// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Drv2Lock.h"
#include <PaganiPeripherals.h>
#include <Rpmh.h>

template<class Observe, class Failure>
static int paganiTouchRails(const peripheral_io &db, const peripheral_io &power, uint32_t &sample,
                            void (*delay)(unsigned), void (*sleep)(unsigned), Observe observe, Failure failed) {
    uint32_t addresses[2] = {};
    observe("power VDD lookup");
    int rc = rpmh_vrm_address(&db, PAGANI_CMD_DB_SIZE, PAGANI_TOUCH_VDD, &addresses[0]);
    if (rc) return rc;
    observe("power VCC lookup");
    rc = rpmh_vrm_address(&db, PAGANI_CMD_DB_SIZE, PAGANI_TOUCH_VCC, &addresses[1]);
    if (rc) return rc;
    observe("power resource");
    if (addresses[0] != PAGANI_TOUCH_VDD_VRM || addresses[1] != PAGANI_TOUCH_VCC_VRM) return -71;
    const unsigned mv[] = {PAGANI_TOUCH_VDD_MV, PAGANI_TOUCH_VCC_MV};
    observe("power lock");
    rc = pagani_drv2_acquire(PaganiTouchDrv2Owner, delay, &sample);
    if (rc) return rc;
    for (unsigned i = 0; i < 2; ++i) {
        sample = addresses[i];
        observe(i ? "power VCC" : "power VDD");
        rpmh_result result = {};
        rc = sm8750_rpmh_vrm_enable(&power, addresses[i], mv[i], &result);
        if (rc) {
            pagani_drv2_release();
            failed(addresses[i], result);
            return rc;
        }
    }
    pagani_drv2_release();
    sleep(PAGANI_TOUCH_POWER_MS);
    return 0;
}

template<class Window, class Observe>
static int paganiResetTouchPanel(Window (&pins)[6], uint32_t (&saved)[6], uint32_t &savedReset,
                                 unsigned &configured, void (*sleep)(unsigned), Observe observe) {
    const unsigned gpios[] = PAGANI_TOUCH_PINS, drives[] = PAGANI_TOUCH_DRIVES;
    for (unsigned i = 0; i < 6; ++i) {
        observe(gpios[i]);
        if (!pins[i].map(PAGANI_TLMM_GPIO(gpios[i]), 0x1000)) return -12;
        saved[i] = Window::read(&pins[i], 0);
        uint32_t cfg = (saved[i] & ~0x3ffu) | (drives[i] << 6) | (i < 4 ? 4 : 0);
        if (i == 4) {
            savedReset = Window::read(&pins[i], 4) & 2;
            Window::write(&pins[i], 4, 2);
            cfg |= 1u << 9;
        }
        Window::write(&pins[i], 0, cfg);
        ++configured;
    }
    Window::write(&pins[4], 4, 0);
    sleep(PAGANI_TOUCH_RESET_MS);
    Window::write(&pins[4], 4, 2);
    sleep(PAGANI_TOUCH_STARTUP_MS);
    return 0;
}

template<class Window>
static void paganiRestoreTouchPins(Window (&pins)[6], const uint32_t (&saved)[6], uint32_t savedReset,
                                   unsigned &configured) {
    while (configured) {
        unsigned i = --configured;
        if (i == 4) Window::write(&pins[i], 4, savedReset);
        Window::write(&pins[i], 0, saved[i]);
    }
    for (auto &pin : pins) pin.release();
}
