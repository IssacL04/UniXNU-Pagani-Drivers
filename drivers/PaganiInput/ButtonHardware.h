// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Buttons.h"
#include <PeripheralIO.h>

// Shared by the physical HID services on Darwin 23 and 24. Each probe reports
// its stage before issuing a bus transaction so an incomplete start can be diagnosed.
template <typename Observe>
static int paganiFindButtonChannels(peripheral_io core, peripheral_io config, peripheral_io observer,
                                   int &pon, int &gpio, uint32_t &sample, Observe observe) {
    observe("SPMI channels");
    pon = spmi_find(&core, &config, PAGANI_PON_PPID, PAGANI_SPMI_EE);
    gpio = spmi_find(&core, &config, PAGANI_GPIO_PPID, PAGANI_SPMI_EE);
    sample = (static_cast<uint32_t>(pon) << 16) | (static_cast<uint32_t>(gpio) & 0xffff);
    if (pon < 0 || gpio < 0) return -19;
    auto read = [&](const char *stage, int channel, unsigned reg) {
        observe(stage);
        uint8_t value = 0;
        int rc = spmi_read8(&observer, PAGANI_SPMI_EE, channel, reg, &value);
        sample = value;
        return rc;
    };
    int rc = read("PON subtype", pon, 5);
    if (rc || sample != 9) return rc ? rc : -19;
    rc = read("GPIO type", gpio, 4);
    if (rc || sample != 0x10) return rc ? rc : -19;
    rc = read("GPIO subtype", gpio, 5);
    if (rc || sample < 0x10 || sample > 0x13) return rc ? rc : -19;
    rc = read("GPIO mode", gpio, 0x40);
    if (rc || (sample & 3)) return rc ? rc : -19;
    rc = read("GPIO enable", gpio, 0x46);
    if (rc || !(sample & 0x80)) return rc ? rc : -19;
    return 0;
}

template <typename Window>
static void paganiReleasePlusKey(Window &line, bool &configured, uint32_t saved) {
    if (configured) Window::write(&line, 0, saved);
    configured = false;
    line.release();
}

template <typename Window>
static void paganiSetupPlusKey(Window &line, bool &configured, uint32_t &saved, uint32_t &sample) {
    if (!line.map(PAGANI_TLMM_GPIO(PAGANI_PLUS_KEY_GPIO), 0x1000)) return;
    saved = Window::read(&line, 0);
    uint32_t config = pagani_plus_key_config(saved);
    Window::write(&line, 0, config);
    configured = true;
    sample = Window::read(&line, 0);
    if ((sample & 0x3ff) != (config & 0x3ff)) paganiReleasePlusKey(line, configured, saved);
}

struct PaganiKeySample {
    uint8_t report;
    int status;
    uint32_t diagnostic;
};

template <typename Window>
static PaganiKeySample paganiReadButtons(peripheral_io bus, int pon, int gpio, Window &plus,
                                         bool configured, pagani_keys &keys, uint64_t ms) {
    uint8_t p = 0, g = 1;
    int rc = spmi_read8(&bus, PAGANI_SPMI_EE, pon, 0x10, &p);
    if (!rc) rc = spmi_read8(&bus, PAGANI_SPMI_EE, gpio, 0x10, &g);
    uint32_t level = configured ? Window::read(&plus, 4) & 1 : 1;
    uint8_t valid = (rc ? 0 : PAGANI_KEYS_PMIC) | (configured ? PAGANI_KEY_PLUS : 0);
    uint8_t report = pagani_keys_step(&keys, valid, pagani_buttons(p, g, level), ms);
    return {report, rc, pagani_keys_sample(p, g, level, keys.ringer.ring, configured)};
}
