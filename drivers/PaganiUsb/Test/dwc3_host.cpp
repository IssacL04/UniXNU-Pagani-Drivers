// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan verification of Dwc3Core (Synopsys DWC3 peripheral engine) and PKX110 UsbHardware.h.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "Dwc3Core.h"
#include "UsbHardware.h"

namespace {

struct Dwc3Model {
    uint32_t regs[0x1000 / 4] = {};
    uint32_t eventRing[PAGANI_DWC3_EVENT_RING_BYTES / 4] = {};
    uint8_t  setupBuf[64] = {};
    PaganiDwc3Trb trbs[PAGANI_DWC3_MAX_PHYS_EPS] = {};

    static constexpr uint64_t kEventIova = 0x90001000ull;
    static constexpr uint64_t kSetupIova = 0x90002000ull;
    static constexpr uint64_t kTrbIova   = 0x90003000ull;

    uint32_t eventWrite = 0;
    uint32_t eventCount = 0;
    uint32_t nextRsc = 1;
    uint8_t  epRsc[PAGANI_DWC3_MAX_PHYS_EPS] = {};
    bool     epStalled[PAGANI_DWC3_MAX_PHYS_EPS] = {};
    bool     epConfigured[PAGANI_DWC3_MAX_PHYS_EPS] = {};
    uint16_t epMps[PAGANI_DWC3_MAX_PHYS_EPS] = {};
    uint32_t epCmdCount = 0;
    uint32_t endTransferCount = 0;
    uint32_t clearStallCount = 0;

    // Observed callbacks
    int disconnects = 0;
    int resets = 0;
    int connects = 0;
    int lastSpeed = PAGANI_USB_SPEED_DISCONNECTED;
    int suspends = 0;
    int setups = 0;
    uint8_t lastSetup[8] = {};
    struct Completion {
        uint8_t ep;
        int status;
        uint32_t actual;
    };
    std::vector<Completion> completions;

    Dwc3Model() {
        regs[PAGANI_DWC3_GSNPSID / 4] = 0x33313230u; // SM8750 DWC_usb31
        regs[PAGANI_DWC3_DSTS / 4] = PAGANI_DWC3_DSTS_DEVCTRLHLT | PAGANI_DWC3_DSTS_HIGHSPEED;
    }

    void pushEvent(uint32_t ev) {
        eventRing[eventWrite / 4] = ev;
        eventWrite = (eventWrite + 4u) % PAGANI_DWC3_EVENT_RING_BYTES;
        eventCount += 4u;
        regs[PAGANI_DWC3_GEVNTCOUNT(0) / 4] = eventCount;
    }

    static uint32_t rd(void *ctx, uint32_t reg) {
        auto *m = static_cast<Dwc3Model *>(ctx);
        assert((reg & 3u) == 0u && reg < sizeof(m->regs));
        return m->regs[reg / 4];
    }

    static void wr(void *ctx, uint32_t reg, uint32_t val) {
        auto *m = static_cast<Dwc3Model *>(ctx);
        assert((reg & 3u) == 0u && reg < sizeof(m->regs));
        if (reg == PAGANI_DWC3_GEVNTCOUNT(0)) {
            uint32_t ack = val & PAGANI_DWC3_GEVNTCOUNT_MASK;
            assert(ack <= m->eventCount);
            m->eventCount -= ack;
            m->regs[reg / 4] = m->eventCount;
            return;
        }
        m->regs[reg / 4] = val;
        if (reg == PAGANI_DWC3_DCTL) {
            if (val & PAGANI_DWC3_DCTL_RUN_STOP) {
                m->regs[PAGANI_DWC3_DSTS / 4] &= ~PAGANI_DWC3_DSTS_DEVCTRLHLT;
            } else {
                m->regs[PAGANI_DWC3_DSTS / 4] |= PAGANI_DWC3_DSTS_DEVCTRLHLT;
            }
            return;
        }
        if (reg >= PAGANI_DWC3_DEPCMD(0) && reg <= PAGANI_DWC3_DEPCMD(PAGANI_DWC3_MAX_PHYS_EPS - 1) &&
            ((reg - PAGANI_DWC3_DEPCMD(0)) % 0x10u) == 0u && (val & PAGANI_DWC3_DEPCMD_CMDACT)) {
            uint8_t phys = (uint8_t)((reg - PAGANI_DWC3_DEPCMD(0)) / 0x10u);
            uint32_t cmd = val & 0x3fu;
            uint32_t p0 = m->regs[PAGANI_DWC3_DEPCMDPAR0(phys) / 4];
            m->epCmdCount++;
            uint32_t resp = val & ~PAGANI_DWC3_DEPCMD_CMDACT;
            if (cmd == PAGANI_DWC3_DEPCMD_SETEPCONFIG) {
                m->epConfigured[phys] = true;
                m->epMps[phys] = (uint16_t)((p0 >> 3) & 0x7ffu);
            } else if (cmd == PAGANI_DWC3_DEPCMD_STARTTRANSFER) {
                uint8_t rsc = (uint8_t)(m->nextRsc++ & 0x7fu);
                if (!rsc) rsc = 1;
                m->epRsc[phys] = rsc;
                resp = (resp & ~(0x7fu << 16)) | ((uint32_t)rsc << 16);
            } else if (cmd == PAGANI_DWC3_DEPCMD_ENDTRANSFER) {
                m->endTransferCount++;
            } else if (cmd == PAGANI_DWC3_DEPCMD_SETSTALL) {
                m->epStalled[phys] = true;
            } else if (cmd == PAGANI_DWC3_DEPCMD_CLEARSTALL) {
                m->epStalled[phys] = false;
                m->clearStallCount++;
            }
            m->regs[reg / 4] = resp;
        }
    }

    static void delay(void *, uint32_t) {}
    static void onDisconn(void *ctx) { static_cast<Dwc3Model *>(ctx)->disconnects++; }
    static void onReset(void *ctx) { static_cast<Dwc3Model *>(ctx)->resets++; }
    static void onConnect(void *ctx, int spd) {
        auto *m = static_cast<Dwc3Model *>(ctx);
        m->connects++;
        m->lastSpeed = spd;
    }
    static void onSuspend(void *ctx) { static_cast<Dwc3Model *>(ctx)->suspends++; }
    static void onSetup(void *ctx, const uint8_t pkt[8]) {
        auto *m = static_cast<Dwc3Model *>(ctx);
        m->setups++;
        memcpy(m->lastSetup, pkt, 8);
    }
    static void onComplete(void *ctx, uint8_t ep, int st, uint32_t actual) {
        static_cast<Dwc3Model *>(ctx)->completions.push_back({ep, st, actual});
    }

    uint32_t devEvent(uint32_t type, uint32_t info = 0) {
        return PAGANI_DWC3_EVENT_TYPE_DEV | (type << 8) | (info << 16);
    }
    uint32_t epEvent(uint8_t phys, uint32_t type, uint32_t status = 0) {
        return ((uint32_t)phys << 1) | (type << 6) | (status << 12);
    }
};

void testDwc3LifecycleAndTransfers() {
    Dwc3Model m;
    PaganiDwc3Ops ops = {};
    ops.ctx = &m;
    ops.read32 = Dwc3Model::rd;
    ops.write32 = Dwc3Model::wr;
    ops.delay_us = Dwc3Model::delay;
    ops.on_disconnect = Dwc3Model::onDisconn;
    ops.on_reset = Dwc3Model::onReset;
    ops.on_connect_done = Dwc3Model::onConnect;
    ops.on_suspend = Dwc3Model::onSuspend;
    ops.on_setup = Dwc3Model::onSetup;
    ops.on_transfer_complete = Dwc3Model::onComplete;

    // 1. Reject bad GSNPSID
    m.regs[PAGANI_DWC3_GSNPSID / 4] = 0xdeadbeefu;
    PaganiDwc3 dwc = {};
    assert(pagani_dwc3_init(&dwc, &ops, m.eventRing, Dwc3Model::kEventIova, sizeof(m.eventRing),
                            m.setupBuf, Dwc3Model::kSetupIova, m.trbs, Dwc3Model::kTrbIova) == -2);

    // 2. Clean init on SM8750 DWC_usb31
    m.regs[PAGANI_DWC3_GSNPSID / 4] = 0x33313230u;
    assert(pagani_dwc3_init(&dwc, &ops, m.eventRing, Dwc3Model::kEventIova, sizeof(m.eventRing),
                            m.setupBuf, Dwc3Model::kSetupIova, m.trbs, Dwc3Model::kTrbIova) == 0);
    assert(m.regs[PAGANI_DWC3_GEVNTADRLO(0) / 4] == (uint32_t)Dwc3Model::kEventIova);
    assert(m.regs[PAGANI_DWC3_GEVNTSIZ(0) / 4] == sizeof(m.eventRing));
    assert((m.regs[PAGANI_DWC3_DEVTEN / 4] & PAGANI_DWC3_DEVTEN_USBRST) != 0);

    // 3. goOnBus(true) enables EP0/EP1, arms SETUP TRB, sets RUN_STOP
    assert(pagani_dwc3_go_on_bus(&dwc, true) == 0);
    assert(m.regs[PAGANI_DWC3_DALEPENA / 4] == 0x3u);
    assert((m.regs[PAGANI_DWC3_DCTL / 4] & PAGANI_DWC3_DCTL_RUN_STOP) != 0);
    assert(dwc.eps[0].active && dwc.ep0_phase == PAGANI_EP0_SETUP);
    assert((m.trbs[0].ctrl & PAGANI_DWC3_TRBCTL_CTRL_SETUP) == PAGANI_DWC3_TRBCTL_CTRL_SETUP);

    // 4. Bus Reset + High-Speed Connect Done
    m.regs[PAGANI_DWC3_DSTS / 4] = PAGANI_DWC3_DSTS_HIGHSPEED;
    m.pushEvent(m.devEvent(PAGANI_DWC3_DEVT_USBRST));
    m.pushEvent(m.devEvent(PAGANI_DWC3_DEVT_CONNECTDONE));
    assert(pagani_dwc3_poll_events(&dwc) == 2u);
    assert(m.resets == 1 && m.connects == 1 && m.lastSpeed == PAGANI_USB_SPEED_HIGH);
    assert(dwc.speed == PAGANI_USB_SPEED_HIGH);
    assert(m.eventCount == 0u);

    // 5. 2-stage EP0 SET_ADDRESS(7): SETUP -> pre-status DCFG write -> STATUS2 IN -> SETUP re-arm
    const uint8_t setAddr[8] = {0x00, 0x05, 0x07, 0x00, 0x00, 0x00, 0x00, 0x00};
    memcpy(m.setupBuf, setAddr, 8);
    m.trbs[0].size = 0;
    m.pushEvent(m.epEvent(0, PAGANI_DWC3_DEPEVT_XFERCOMPLETE));
    assert(pagani_dwc3_poll_events(&dwc) == 1u);
    assert(m.setups == 1 && memcmp(m.lastSetup, setAddr, 8) == 0);
    assert(!dwc.setup_has_data);
    assert(pagani_dwc3_set_address(&dwc, 7) == 0);
    assert(((m.regs[PAGANI_DWC3_DCFG / 4] & PAGANI_DWC3_DCFG_DEVADDR_MSK) >> 3) == 7u);
    assert(pagani_dwc3_queue_transfer(&dwc, 0x80, 0, 0) == 0);
    assert(dwc.ep0_phase == PAGANI_EP0_STATUS_2);
    assert((m.trbs[1].ctrl & PAGANI_DWC3_TRBCTL_CTRL_STATUS2) == PAGANI_DWC3_TRBCTL_CTRL_STATUS2);
    m.trbs[1].size = 0;
    m.pushEvent(m.epEvent(1, PAGANI_DWC3_DEPEVT_XFERCOMPLETE));
    assert(pagani_dwc3_poll_events(&dwc) == 1u);
    assert(dwc.ep0_phase == PAGANI_EP0_SETUP && dwc.eps[0].active);

    // 6. 3-stage EP0 GET_DESCRIPTOR (18 bytes IN): SETUP -> DATA IN -> STATUS3 OUT -> SETUP re-arm
    const uint8_t getDesc[8] = {0x80, 0x06, 0x00, 0x01, 0x00, 0x00, 18, 0};
    memcpy(m.setupBuf, getDesc, 8);
    m.trbs[0].size = 0;
    m.pushEvent(m.epEvent(0, PAGANI_DWC3_DEPEVT_XFERCOMPLETE));
    assert(pagani_dwc3_poll_events(&dwc) == 1u);
    assert(dwc.setup_has_data && dwc.setup_expects_in && dwc.setup_wlength == 18u);
    assert(pagani_dwc3_queue_transfer(&dwc, 0x80, 0x90010000ull, 18u) == 0);
    assert(dwc.ep0_phase == PAGANI_EP0_DATA_IN);
    m.trbs[1].size = 0; // all 18 bytes sent
    m.pushEvent(m.epEvent(1, PAGANI_DWC3_DEPEVT_XFERCOMPLETE));
    assert(pagani_dwc3_poll_events(&dwc) == 1u);
    assert(m.completions.back().ep == 0x80 && m.completions.back().actual == 18u && m.completions.back().status == 0);
    // Host advances to STATUS3 OUT via XFERNOTREADY
    m.pushEvent(m.epEvent(0, PAGANI_DWC3_DEPEVT_XFERNOTREADY, PAGANI_DWC3_DEPEVT_STATUS_CTRL_STATUS));
    assert(pagani_dwc3_poll_events(&dwc) == 1u);
    assert(dwc.ep0_phase == PAGANI_EP0_STATUS_3 && dwc.eps[0].active);
    m.trbs[0].size = 0;
    m.pushEvent(m.epEvent(0, PAGANI_DWC3_DEPEVT_XFERCOMPLETE));
    assert(pagani_dwc3_poll_events(&dwc) == 1u);
    assert(dwc.ep0_phase == PAGANI_EP0_SETUP && dwc.eps[0].active);

    // 7. Activate AppleUSBMux bulk endpoints (0x01 OUT, 0x81 IN, MPS 512)
    assert(pagani_dwc3_prepare_configuration(&dwc) == 0);
    assert(pagani_dwc3_activate_endpoint(&dwc, 0x01, 2, 512, 0) == 0);
    assert(pagani_dwc3_activate_endpoint(&dwc, 0x81, 2, 512, 0) == 0);
    assert((m.regs[PAGANI_DWC3_DALEPENA / 4] & 0xfu) == 0xfu);
    assert(m.epMps[2] == 512u && m.epMps[3] == 512u);

    // 8. Bulk OUT short packet (requested 4096, remaining 3968 -> actual 128) & Bulk IN 512 bytes
    assert(pagani_dwc3_queue_transfer(&dwc, 0x01, 0x90020000ull, 4096u) == 0);
    assert(pagani_dwc3_queue_transfer(&dwc, 0x81, 0x90030000ull, 512u) == 0);
    m.trbs[2].size = 3968u;
    m.trbs[3].size = 0u;
    m.pushEvent(m.epEvent(2, PAGANI_DWC3_DEPEVT_XFERCOMPLETE));
    m.pushEvent(m.epEvent(3, PAGANI_DWC3_DEPEVT_XFERCOMPLETE));
    assert(pagani_dwc3_poll_events(&dwc) == 2u);
    assert(m.completions[m.completions.size() - 2].ep == 0x01);
    assert(m.completions[m.completions.size() - 2].actual == 128u);
    assert(m.completions.back().ep == 0x81 && m.completions.back().actual == 512u);

    // 9. Stall / ClearStall / Data Toggle / Abort / TestMode / Suspend / Disconnect
    assert(pagani_dwc3_stall_endpoint(&dwc, 0x81, true) == 0);
    assert(pagani_dwc3_is_endpoint_stalled(&dwc, 0x81));
    assert(pagani_dwc3_reset_data_toggle(&dwc, 0x81) == 0);
    assert(!pagani_dwc3_is_endpoint_stalled(&dwc, 0x81));

    // Control stall always routes to phys EP0 and re-arms SETUP
    assert(pagani_dwc3_stall_endpoint(&dwc, 0x80, true) == 0);
    assert(m.epStalled[0] && dwc.ep0_phase == PAGANI_EP0_SETUP && dwc.eps[0].active);

    // Active bulk abort issues ENDTRANSFER
    assert(pagani_dwc3_queue_transfer(&dwc, 0x01, 0x90040000ull, 512u) == 0);
    uint32_t beforeEnd = m.endTransferCount;
    assert(pagani_dwc3_abort_endpoint(&dwc, 0x01) == 0);
    assert(m.endTransferCount == beforeEnd + 1 && !dwc.eps[2].active);

    // Test mode + suspend + disconnect + goOnBus(false)
    assert(pagani_dwc3_set_test_mode(&dwc, 4) == 0);
    assert(((m.regs[PAGANI_DWC3_DCTL / 4] & PAGANI_DWC3_DCTL_TSTCTL_MSK) >> 1) == 4u);
    m.pushEvent(m.devEvent(PAGANI_DWC3_DEVT_ULSTCHNG, 3));
    m.pushEvent(m.devEvent(PAGANI_DWC3_DEVT_DISCONN));
    assert(pagani_dwc3_poll_events(&dwc) == 2u);
    assert(m.suspends == 1 && m.disconnects == 1 && dwc.speed == PAGANI_USB_SPEED_DISCONNECTED);

    assert(pagani_dwc3_deactivate_endpoint(&dwc, 0x01) == 0);
    assert(pagani_dwc3_deactivate_endpoint(&dwc, 0x81) == 0);
    assert(pagani_dwc3_go_on_bus(&dwc, false) == 0);
    assert(m.regs[PAGANI_DWC3_DALEPENA / 4] == 0u);
    assert((m.regs[PAGANI_DWC3_DCTL / 4] & PAGANI_DWC3_DCTL_RUN_STOP) == 0u);
}

void testPkx110HardwareBringup() {
    struct MockHw {
        uint32_t gcc[0x60000 / 4] = {};
        uint32_t tcsr[0x1000 / 4] = {};
        uint32_t phy[0x1000 / 4] = {};
        uint32_t scratch[0x1000 / 4] = {};
        uint32_t core[0x1000 / 4] = {};

        MockHw() {
            core[0x120 / 4] = 0x33313230u; // DWC_usb31
        }
        uint32_t *bank(paganiusb::Window w, uint32_t reg) {
            assert((reg & 3u) == 0u);
            switch (w) {
            case paganiusb::Gcc:     assert(reg < sizeof(gcc)); return &gcc[reg / 4];
            case paganiusb::Tcsr:    assert(reg < sizeof(tcsr)); return &tcsr[reg / 4];
            case paganiusb::Phy:     assert(reg < sizeof(phy)); return &phy[reg / 4];
            case paganiusb::Scratch: assert(reg < sizeof(scratch)); return &scratch[reg / 4];
            case paganiusb::Core:    assert(reg < sizeof(core)); return &core[reg / 4];
            default: assert(false); return nullptr;
            }
        }
        static uint32_t rd(void *c, paganiusb::Window w, uint32_t r) {
            return *static_cast<MockHw *>(c)->bank(w, r);
        }
        static void wr(void *c, paganiusb::Window w, uint32_t r, uint32_t v) {
            auto *h = static_cast<MockHw *>(c);
            uint32_t *p = h->bank(w, r);
            if (w == paganiusb::Gcc && (r == 0x50018 || r == 0x39004)) {
                v |= (1u << 31); // GDSCR PWR_ON ack
            } else if (w == paganiusb::Gcc && (r == 0x39030 || r == 0x39048)) {
                v &= ~1u; // RCG UPDATE completes immediately
            } else if (w == paganiusb::Core && r == 0x704) {
                v &= ~(1u << 30); // CSFTRST self-clears
            }
            *p = v;
        }
        static void delay(unsigned) {}
    } hw;

    paganiusb::Io io = {&hw, MockHw::rd, MockHw::wr, MockHw::delay};
    assert(paganiusb::clocks(io));
    assert(paganiusb::phy(io));
    assert(paganiusb::core(io));
    assert((hw.core[0x110 / 4] & (3u << 12)) == (2u << 12)); // PRTCAP = Device
    paganiusb::vbus(io, true);
    assert((hw.scratch[0x830 / 4] & (1u << 24)) != 0);
    assert((hw.scratch[0x810 / 4] & ((1u << 20) | (1u << 28))) == ((1u << 20) | (1u << 28)));

    paganiusb::CableState cable;
    assert(!cable.update(1));
    assert(!cable.update(1));
    assert(cable.update(1)); // confirmed on 3rd consecutive poll
    assert(cable.connected == 1);
    assert(!cable.update(0));
    assert(!cable.update(-1)); // failed read resets debounce
    assert(!cable.update(0));
    assert(!cable.update(0));
    assert(cable.update(0));
    assert(cable.connected == 0);
}

} // namespace

int main() {
    testDwc3LifecycleAndTransfers();
    testPkx110HardwareBringup();
    puts("PASS: Dwc3Core + PKX110 UsbHardware ASan/UBSan suite (EP0 2/3-stage, SET_ADDRESS, Bulk IN/OUT, short packets, stall/abort/reset, M31 PHY/clocks/cable debounce)");
    return 0;
}
