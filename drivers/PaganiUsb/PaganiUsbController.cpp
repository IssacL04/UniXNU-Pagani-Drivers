// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native Darwin 24 (iOS 18.7.11 / 22H384) DWC3 USB 2.0 High-Speed device controller
// for OnePlus 13T (PKX110 / SM8750), subclassing donor IOUSBDeviceController and
// using PaganiSmmuMapper on the usb-device IOPlatformDevice nub.
#include "OriginalUsbControllerABI.h"
#include "Dwc3Core.h"
#include "UsbHardware.h"

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODMACommand.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMapper.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <Rpmh.h>
#include <kern/task.h>
#include <libkern/c++/OSArray.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
volatile uint32_t pagani_usb_darwin24_stage = 0;
volatile uint32_t pagani_usb_darwin24_irqs = 0;
volatile uint32_t pagani_usb_darwin24_events = 0;

// Verified 22H384 com.apple.iokit.IOUSBDeviceFamily donor helpers bound via .original stubs.
void pagani_usb_complete_io(IOUSBDeviceController *ctrl, PaganiUsbIoParam *param);
void pagani_usb_ctrl_reset(void *ctrlReq);
IOReturn pagani_usb_ctrl_setup_packet(void *ctrlReq, const uint8_t *setup8);
IOReturn pagani_usb_ctrl_process_setup(void *ctrlReq);
IOReturn pagani_usb_ctrl_input_data(void *ctrlReq, const void *data, uint32_t length);
int pagani_usb_iface_alt_count(const OSObject *iface);
int pagani_usb_iface_ep_count(const OSObject *iface, uint8_t alt);
const void *pagani_usb_iface_get_ep(const OSObject *iface, uint8_t epIdx, uint8_t alt);
uint32_t pagani_usb_ep_direction(const void *ep);
}

namespace {

struct MmioRegion {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;

    bool open(uint64_t base, uint32_t bytes, IOOptionBits cache = kIOMapInhibitCache) {
        IODeviceMemory *mem = IODeviceMemory::withRange(base, bytes);
        map = mem ? mem->map(kIOMapAnywhere | cache) : nullptr;
        OSSafeReleaseNULL(mem);
        va = map ? reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()) : nullptr;
        return va != nullptr;
    }

    void close() {
        va = nullptr;
        OSSafeReleaseNULL(map);
    }

    uint32_t read(uint32_t reg) const {
        uint32_t val = va[reg / 4u];
        __asm__ volatile("dmb oshld" ::: "memory");
        return val;
    }

    void write(uint32_t reg, uint32_t value) const {
        va[reg / 4u] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

static uint32_t periphRead(void *ctx, uint32_t reg) {
    return static_cast<const MmioRegion *>(ctx)->read(reg);
}

static void periphWrite(void *ctx, uint32_t reg, uint32_t val) {
    static_cast<const MmioRegion *>(ctx)->write(reg, val);
}

static void periphDelay(void *, uint32_t us) {
    if (us >= 1000u) {
        IOSleep(us / 1000u);
    } else if (us > 0u) {
        IODelay(us);
    }
}

static void usbDelayUs(unsigned us) {
    periphDelay(nullptr, us);
}

static int spmiFindApid(const MmioRegion &spmi, const MmioRegion &owners, uint16_t ppid, bool writable) {
    const uint32_t count = spmi.read(4u) & 0x7ffu;
    if (!count || count > 1024u) {
        return -1;
    }
    int found = -1;
    for (uint32_t n = 0; n < count; ++n) {
        if (((spmi.read(0x2000u + n * 4u) >> 8) & 0xfffu) != ppid) {
            continue;
        }
        if (!(owners.read(n * 4u) & 7u)) {
            return static_cast<int>(n);
        }
        if (!writable) {
            found = static_cast<int>(n);
        }
    }
    return found;
}

#ifndef SM8750_SPMI_OBS_OWNER_DEFINED
#define SM8750_SPMI_OBS_OWNER_DEFINED 1
extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_spmi_obs_owner;
}
#endif

static bool spmiObserverRead(const MmioRegion &observer, int apid, uint8_t reg, uint8_t &out) {
    if (apid < 0 || !observer.va) {
        return false;
    }
    const uint32_t tag = 0x55534243u;
    bool locked = false;
    for (unsigned step = 0; step < 5000u; ++step) {
        uint32_t expected = 0;
        if (__atomic_compare_exchange_n(&sm8750_spmi_obs_owner, &expected, tag, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            locked = true;
            break;
        }
        IODelay(10u);
    }
    if (!locked) {
        return false;
    }
    const uint32_t offset = static_cast<uint32_t>(apid) * 0x20u;
    bool ok = false;
    observer.write(offset, (1u << 27) | (static_cast<uint32_t>(reg) << 4));
    for (unsigned n = 0; n < 100u; ++n) {
        const uint32_t status = observer.read(offset + 8u);
        if (status) {
            if (status == 1u) {
                out = static_cast<uint8_t>(observer.read(offset + 0x18u));
                ok = true;
            }
            break;
        }
        IODelay(10u);
    }
    uint32_t expected = tag;
    __atomic_compare_exchange_n(&sm8750_spmi_obs_owner, &expected, 0u, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    return ok;
}

static bool spmiChannelWrite(const MmioRegion &channel, uint8_t reg, uint8_t value) {
    if (!channel.va) {
        return false;
    }
    channel.write(0x10u, value);
    channel.write(0u, static_cast<uint32_t>(reg) << 4);
    for (unsigned n = 0; n < 100u; ++n) {
        const uint32_t status = channel.read(8u);
        if (status) {
            return status == 1u;
        }
        IODelay(10u);
    }
    return false;
}

struct PendingTransfer {
    PaganiUsbIoParam *param = nullptr;
    IODMACommand *dmaCmd = nullptr;
    bool prepared = false;
};

} // namespace

class PaganiUsbController : public IOUSBDeviceController {
    OSDeclareDefaultStructors(PaganiUsbController)

    MmioRegion windows[paganiusb::WindowCount];
    MmioRegion spmiCore, spmiOwners, spmiObserver, spmiRepeater;
    int cableApid = -1;
    paganiusb::CableState cableState;

    IOMapper *mapper = nullptr;
    IOBufferMemoryDescriptor *arenaMem = nullptr;
    IODMACommand *arenaDma = nullptr;
    uint64_t arenaIova = 0;
    uint8_t *arenaVa = nullptr;

    IOInterruptEventSource *irqSource = nullptr;
    IOTimerEventSource *cableTimer = nullptr;
    bool hwReady = false;
    bool running = false;

    PaganiDwc3 dwc = {};
    PendingTransfer pending[PAGANI_DWC3_MAX_PHYS_EPS];

    static constexpr uint32_t kArenaBytes = 32u * 1024u;
    static constexpr uint32_t kEventRingOff = 0x0000u; // 4 KiB
    static constexpr uint32_t kSetupBufOff  = 0x1000u; // 4 KiB
    static constexpr uint32_t kTrbPoolOff   = 0x2000u; // 4 KiB (16 * 16 B)

    void *controlRequestObject() const {
        void *req = nullptr;
        memcpy(&req, reinterpret_cast<const uint8_t *>(this) + 312u, sizeof(req));
        return req;
    }

    static uint32_t hwRead(void *ctx, paganiusb::Window w, uint32_t reg) {
        return static_cast<PaganiUsbController *>(ctx)->windows[w].read(reg);
    }

    static void hwWrite(void *ctx, paganiusb::Window w, uint32_t reg, uint32_t val) {
        static_cast<PaganiUsbController *>(ctx)->windows[w].write(reg, val);
    }

    static uint32_t dwcRead32(void *ctx, uint32_t reg) {
        return static_cast<PaganiUsbController *>(ctx)->windows[paganiusb::Core].read(reg);
    }

    static void dwcWrite32(void *ctx, uint32_t reg, uint32_t val) {
        static_cast<PaganiUsbController *>(ctx)->windows[paganiusb::Core].write(reg, val);
    }

    static void dwcDelayUs(void *, uint32_t us) {
        periphDelay(nullptr, us);
    }

    static void dwcDisconnect(void *ctx) {
        auto *self = static_cast<PaganiUsbController *>(ctx);
        if (void *ctrlReq = self->controlRequestObject()) {
            pagani_usb_ctrl_reset(ctrlReq);
        }
        self->abortAllPending(kIOReturnNotResponding);
        self->handleUSBCableDisconnect();
    }

    static void dwcReset(void *ctx) {
        auto *self = static_cast<PaganiUsbController *>(ctx);
        if (void *ctrlReq = self->controlRequestObject()) {
            pagani_usb_ctrl_reset(ctrlReq);
        }
        self->abortAllPending(kIOReturnAborted);
        self->handleUSBReset();
    }

    static void dwcConnectDone(void *, int) {
        // Speed is recorded inside dwc.speed and returned by getConnectionSpeed().
    }

    static void dwcSuspend(void *ctx) {
        static_cast<PaganiUsbController *>(ctx)->handleUSBSuspend();
    }

    static void dwcSetup(void *ctx, const uint8_t pkt[8]) {
        auto *self = static_cast<PaganiUsbController *>(ctx);
        void *ctrlReq = self->controlRequestObject();
        if (!ctrlReq) {
            pagani_dwc3_stall_endpoint(&self->dwc, 0x00u, true);
            return;
        }
        IOReturn rc = pagani_usb_ctrl_setup_packet(ctrlReq, pkt);
        if (rc == kIOReturnSuccess) {
            rc = pagani_usb_ctrl_process_setup(ctrlReq);
        }
        if (rc != kIOReturnSuccess) {
            pagani_dwc3_stall_endpoint(&self->dwc, 0x00u, true);
        }
    }

    static void dwcTransferComplete(void *ctx, uint8_t epAddr, int status, uint32_t actual) {
        auto *self = static_cast<PaganiUsbController *>(ctx);
        uint8_t phys = pagani_dwc3_addr_to_phys(epAddr);
        if (phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
            return;
        }
        PendingTransfer &slot = self->pending[phys];
        PaganiUsbIoParam *param = slot.param;
        IODMACommand *cmd = slot.dmaCmd;
        bool wasPrepared = slot.prepared;
        slot.param = nullptr;
        slot.dmaCmd = nullptr;
        slot.prepared = false;

        if (cmd) {
            if (wasPrepared) {
                cmd->complete();
            }
            cmd->clearMemoryDescriptor();
            cmd->release();
        }
        if (!param) {
            return;
        }
        param->status = (status == 0) ? kIOReturnSuccess : kIOReturnIOError;
        param->bytesTransferred = actual;
        if (phys == 0u && status == 0 && actual > 0u && param->mem) {
            void *ctrlReq = self->controlRequestObject();
            if (ctrlReq) {
                uint8_t buf[64];
                uint32_t copyLen = actual > sizeof(buf) ? static_cast<uint32_t>(sizeof(buf)) : actual;
                if (param->mem->readBytes(0u, buf, copyLen) == copyLen) {
                    pagani_usb_ctrl_input_data(ctrlReq, buf, copyLen);
                }
            }
        }
        pagani_usb_complete_io(self, param);
    }

    void abortEndpointPending(uint8_t phys, IOReturn status) {
        if (phys >= PAGANI_DWC3_MAX_PHYS_EPS) {
            return;
        }
        PendingTransfer &slot = pending[phys];
        PaganiUsbIoParam *param = slot.param;
        IODMACommand *cmd = slot.dmaCmd;
        bool wasPrepared = slot.prepared;
        slot.param = nullptr;
        slot.dmaCmd = nullptr;
        slot.prepared = false;
        if (cmd) {
            if (wasPrepared) {
                cmd->complete();
            }
            cmd->clearMemoryDescriptor();
            cmd->release();
        }
        if (param) {
            param->status = status;
            param->bytesTransferred = 0u;
            pagani_usb_complete_io(this, param);
        }
    }

    void abortAllPending(IOReturn status) {
        for (uint8_t phys = 0u; phys < PAGANI_DWC3_MAX_PHYS_EPS; ++phys) {
            abortEndpointPending(phys, status);
        }
    }

    bool enableRails() {
        MmioRegion db, rsc;
        if (!db.open(0x81c60000ull, 0x20000u, kIOMapReadOnly) || !rsc.open(0x16520000ull, 0x10000u)) {
            db.close();
            rsc.close();
            return false;
        }
        const struct peripheral_io dbIo = {&db, periphRead, nullptr, periphDelay};
        const struct peripheral_io rscIo = {&rsc, periphRead, periphWrite, periphDelay};
        const struct {
            const char *name;
            unsigned mv;
        } rails[] = {
            {"ldod2", 880u}, {"ldog3", 1200u}, {"ldof1", 880u}, {"ldob15", 1800u}, {"ldob5", 3104u},
        };
        bool ok = true;
        for (const auto &r : rails) {
            uint32_t addr = 0u;
            struct rpmh_result res = {};
            if (rpmh_vrm_address(&dbIo, 0x20000u, r.name, &addr) != 0 ||
                sm8750_rpmh_vrm_enable(&rscIo, addr, r.mv, &res) != 0) {
                ok = false;
                break;
            }
        }
        rsc.close();
        db.close();
        return ok;
    }

    bool initRepeater() {
        if (!spmiCore.open(0xc400000ull, 0x3000u, kIOMapReadOnly) ||
            !spmiOwners.open(0xc42d000ull, 0x4000u, kIOMapReadOnly) ||
            !spmiObserver.open(0xc440000ull, 0x8000u)) {
            return false;
        }
        const int repIndex = spmiFindApid(spmiCore, spmiOwners, 0x7fdu, true);
        cableApid = spmiFindApid(spmiCore, spmiOwners, 0x729u, false);
        if (repIndex < 0 || cableApid < 0 ||
            !spmiRepeater.open(0xc500000ull + static_cast<uint64_t>(repIndex) * 0x1000ull, 0x1000u)) {
            return false;
        }
        const uint8_t tune[][2] = {
            {0x46u, 0x80u}, {0x51u, 0x0fu}, {0x52u, 0x01u}, {0x53u, 0x07u},
            {0x54u, 0x04u}, {0x55u, 0x03u}, {0x57u, 0x03u}, {0xe8u, 0x00u}, {0xedu, 0x00u},
        };
        for (const auto &v : tune) {
            if (!spmiChannelWrite(spmiRepeater, v[0], v[1])) {
                return false;
            }
        }
        for (unsigned n = 0; n < 100u; ++n) {
            uint8_t status = 0u;
            if (!spmiObserverRead(spmiObserver, repIndex, 8u, status)) {
                return false;
            }
            if (status & 0x80u) {
                return true;
            }
            IODelay(10u);
        }
        return false;
    }

    bool initHardwareAndDma(IOService *provider) {
        pagani_usb_darwin24_stage = 1u;
        for (unsigned n = 0; n < paganiusb::WindowCount; ++n) {
            if (!windows[n].open(paganiusb::bases[n], paganiusb::sizes[n])) {
                return false;
            }
        }
        pagani_usb_darwin24_stage = 2u;
        if (!enableRails()) {
            IOLog("PaganiUsbController: RPMh rails failed\n");
            return false;
        }
        pagani_usb_darwin24_stage = 3u;
        const paganiusb::Io io = {this, hwRead, hwWrite, usbDelayUs};
        if (!paganiusb::clocks(io)) {
            IOLog("PaganiUsbController: GCC clocks failed\n");
            return false;
        }
        pagani_usb_darwin24_stage = 4u;
        if (!initRepeater()) {
            IOLog("PaganiUsbController: eUSB2 repeater init failed\n");
            return false;
        }
        pagani_usb_darwin24_stage = 5u;
        if (!paganiusb::phy(io) || !paganiusb::core(io)) {
            IOLog("PaganiUsbController: M31 PHY or DWC3 core reset failed\n");
            return false;
        }
        pagani_usb_darwin24_stage = 6u;
        mapper = IOMapper::copyMapperForDevice(provider);
        if (!mapper && provider && provider->getName()) {
            if (OSDictionary *match = IOService::serviceMatching("PaganiSmmuMapper")) {
                if (OSString *pname = OSString::withCString(provider->getName())) {
                    match->setObject("pagani-smmu-provider", pname);
                    pname->release();
                    if (IOService *svc = IOService::waitForMatchingService(match, 15ULL * kSecondScale)) {
                        mapper = OSDynamicCast(IOMapper, svc);
                        if (!mapper) {
                            svc->release();
                        }
                    }
                }
                match->release();
            }
        }
        if (!mapper) {
            IOLog("PaganiUsbController: PaganiSmmuMapper absent on usb-device\n");
            return false;
        }
        arenaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, kArenaBytes, 0xfffffffffull);
        if (!arenaMem || arenaMem->prepare(kIODirectionInOut) != kIOReturnSuccess) {
            IOLog("PaganiUsbController: arenaMem alloc/prepare failed\n");
            return false;
        }
        arenaDma = IODMACommand::withSpecification(
            IODMACommand::OutputHost64, 36, 0, IODMACommand::kMapped, kArenaBytes, 1, mapper);
        if (!arenaDma || arenaDma->setMemoryDescriptor(arenaMem, false) != kIOReturnSuccess ||
            arenaDma->prepare(0, kArenaBytes) != kIOReturnSuccess) {
            IOLog("PaganiUsbController: arenaDma prepare failed\n");
            return false;
        }
        IODMACommand::Segment64 seg = {};
        UInt32 numSegs = 1u;
        UInt64 offset = 0u;
        if (arenaDma->gen64IOVMSegments(&offset, &seg, &numSegs) != kIOReturnSuccess ||
            numSegs != 1u || seg.fLength < kArenaBytes) {
            IOLog("PaganiUsbController: failed contiguous SMMU arena mapping\n");
            return false;
        }
        arenaIova = seg.fIOVMAddr;
        arenaVa = static_cast<uint8_t *>(arenaMem->getBytesNoCopy());
        bzero(arenaVa, kArenaBytes);

        PaganiDwc3Ops ops = {};
        ops.ctx = this;
        ops.read32 = dwcRead32;
        ops.write32 = dwcWrite32;
        ops.delay_us = dwcDelayUs;
        ops.on_disconnect = dwcDisconnect;
        ops.on_reset = dwcReset;
        ops.on_connect_done = dwcConnectDone;
        ops.on_suspend = dwcSuspend;
        ops.on_setup = dwcSetup;
        ops.on_transfer_complete = dwcTransferComplete;

        if (pagani_dwc3_init(&dwc, &ops,
                             reinterpret_cast<uint32_t *>(arenaVa + kEventRingOff), arenaIova + kEventRingOff,
                             PAGANI_DWC3_EVENT_RING_BYTES,
                             arenaVa + kSetupBufOff, arenaIova + kSetupBufOff,
                             reinterpret_cast<PaganiDwc3Trb *>(arenaVa + kTrbPoolOff), arenaIova + kTrbPoolOff) != 0) {
            IOLog("PaganiUsbController: DWC3 init failed\n");
            return false;
        }
        pagani_usb_darwin24_stage = 7u;
        hwReady = true;
        return true;
    }

    static void interruptOccurred(OSObject *owner, IOInterruptEventSource *, int) {
        auto *self = static_cast<PaganiUsbController *>(owner);
        pagani_usb_darwin24_irqs = pagani_usb_darwin24_irqs + 1u;
        if (!self->hwReady) {
            return;
        }
        uint32_t count = pagani_dwc3_poll_events(&self->dwc);
        if (count) {
            pagani_usb_darwin24_events = pagani_usb_darwin24_events + count;
        }
    }

    static void cablePollTimer(OSObject *owner, IOTimerEventSource *sender) {
        auto *self = static_cast<PaganiUsbController *>(owner);
        if (!self->running || !self->hwReady) {
            return;
        }
        uint8_t raw = 0u;
        int sample = -1;
        if (spmiObserverRead(self->spmiObserver, self->cableApid, 0x10u, raw)) {
            sample = ((raw & 0x14u) == 0x10u) ? 1 : 0;
        }
        if (self->cableState.update(sample)) {
            IOLog("PaganiUsbController: cable=%d (rt=0x%02x)\n", self->cableState.connected, raw);
            const paganiusb::Io io = {self, hwRead, hwWrite, usbDelayUs};
            paganiusb::vbus(io, self->cableState.connected == 1);
            if (self->cableState.connected == 1) {
                self->handleUSBCableConnect();
            } else {
                self->handleUSBCableDisconnect();
            }
        }
        if (self->running) {
            sender->setTimeoutMS(200u);
        }
    }

    void releaseHardwareResources() {
        running = false;
        if (IOWorkLoop *wl = getWorkLoop()) {
            if (cableTimer) {
                cableTimer->disable();
                cableTimer->cancelTimeout();
                wl->removeEventSource(cableTimer);
            }
            if (irqSource) {
                irqSource->disable();
                wl->removeEventSource(irqSource);
            }
        }
        OSSafeReleaseNULL(cableTimer);
        OSSafeReleaseNULL(irqSource);
        if (hwReady) {
            pagani_dwc3_go_on_bus(&dwc, false);
            const paganiusb::Io io = {this, hwRead, hwWrite, usbDelayUs};
            paganiusb::vbus(io, false);
            hwReady = false;
        }
        abortAllPending(kIOReturnAborted);
        if (arenaDma) {
            arenaDma->complete();
            arenaDma->clearMemoryDescriptor();
            OSSafeReleaseNULL(arenaDma);
        }
        if (arenaMem) {
            arenaMem->complete(kIODirectionInOut);
            OSSafeReleaseNULL(arenaMem);
        }
        arenaVa = nullptr;
        arenaIova = 0u;
        OSSafeReleaseNULL(mapper);
        spmiRepeater.close();
        spmiObserver.close();
        spmiOwners.close();
        spmiCore.close();
        for (unsigned n = 0; n < paganiusb::WindowCount; ++n) {
            windows[n].close();
        }
    }

public:
    bool start(IOService *provider) override {
        unsigned usbArg = 1u;
        PE_parse_boot_argn("pagani-usb", &usbArg, sizeof(usbArg));
        if (usbArg == 0u) {
            IOLog("PaganiUsbController: disabled by pagani-usb=0\n");
            return false;
        }
        if (!initHardwareAndDma(provider)) {
            releaseHardwareResources();
            return false;
        }
        setProperty("ConfigurationType", "iPhone");
        if (!IOUSBDeviceController::start(provider)) {
            releaseHardwareResources();
            return false;
        }
        IOWorkLoop *wl = getWorkLoop();
        if (!wl) {
            IOUSBDeviceController::stop(provider);
            releaseHardwareResources();
            return false;
        }
        irqSource = IOInterruptEventSource::interruptEventSource(this, interruptOccurred, provider, 0);
        cableTimer = IOTimerEventSource::timerEventSource(this, cablePollTimer);
        if (!irqSource || !cableTimer ||
            wl->addEventSource(irqSource) != kIOReturnSuccess ||
            wl->addEventSource(cableTimer) != kIOReturnSuccess) {
            IOUSBDeviceController::stop(provider);
            releaseHardwareResources();
            return false;
        }
        running = true;
        irqSource->enable();
        cableTimer->setTimeoutMS(100u);
        pagani_usb_darwin24_stage = 8u;
        IOLog("PaganiUsbController: DWC3 0x%08x ready on usb-device (SMMU IOVA 0x%llx)\n",
              dwc.gsnpsid, static_cast<unsigned long long>(arenaIova));
        return true;
    }

    void stop(IOService *provider) override {
        releaseHardwareResources();
        IOUSBDeviceController::stop(provider);
    }

    void free() override {
        releaseHardwareResources();
        IOUSBDeviceController::free();
    }

    // ---- 18 pure virtuals of 22H384 IOUSBDeviceController ----

    void USB_DETACH_FROM_BUS() override {
        if (hwReady) {
            pagani_dwc3_go_on_bus(&dwc, false);
        }
    }

    IOReturn goOnBus(bool on) override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        const paganiusb::Io io = {this, hwRead, hwWrite, usbDelayUs};
        if (on) {
            paganiusb::vbus(io, true);
        }
        int rc = pagani_dwc3_go_on_bus(&dwc, on);
        if (!on) {
            paganiusb::vbus(io, false);
        }
        IOLog("PaganiUsbController: goOnBus(%u) rc=%d dsts=0x%08x\n",
              on ? 1u : 0u, rc, dwcRead32(this, PAGANI_DWC3_DSTS));
        return rc == 0 ? kIOReturnSuccess : kIOReturnIOError;
    }

    bool USB_KEEP_CONFIGURATIONS() override {
        return false;
    }

    IOReturn handleStallEndpoint(int endpoint, bool stall) override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        return pagani_dwc3_stall_endpoint(&dwc, static_cast<uint8_t>(endpoint), stall) == 0
                   ? kIOReturnSuccess : kIOReturnIOError;
    }

    IOReturn handleAbortEndpoint(int endpoint) override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        uint8_t addr = static_cast<uint8_t>(endpoint);
        int rc = pagani_dwc3_abort_endpoint(&dwc, addr);
        abortEndpointPending(pagani_dwc3_addr_to_phys(addr), kIOReturnAborted);
        return rc == 0 ? kIOReturnSuccess : kIOReturnIOError;
    }

    IOReturn handleSetAddressPreStatusPhase(int address) override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        return pagani_dwc3_set_address(&dwc, static_cast<uint8_t>(address)) == 0
                   ? kIOReturnSuccess : kIOReturnBadArgument;
    }

    IOReturn handleSetAddressPostStatusPhase(int) override {
        return kIOReturnSuccess;
    }

    int getConnectionSpeed() override {
        return hwReady ? dwc.speed : PAGANI_USB_SPEED_DISCONNECTED;
    }

    IOReturn USB_PROVIDE_ENDPOINT_IDS(OSArray *interfaces, uint8_t *endpointIDs) override {
        if (!interfaces || !endpointIDs) {
            return kIOReturnBadArgument;
        }
        uint8_t nextIn = 1u;
        uint8_t nextOut = 1u;
        uint32_t outIndex = 0u;
        const unsigned ifaceCount = interfaces->getCount();
        for (unsigned i = 0u; i < ifaceCount; ++i) {
            const OSObject *iface = interfaces->getObject(i);
            if (!iface) {
                continue;
            }
            const int altCount = pagani_usb_iface_alt_count(iface);
            uint8_t maxInUsed = 0u;
            uint8_t maxOutUsed = 0u;
            for (int alt = 0; alt < altCount; ++alt) {
                const int epCount = pagani_usb_iface_ep_count(iface, static_cast<uint8_t>(alt));
                uint8_t altIn = 0u;
                uint8_t altOut = 0u;
                for (int e = 0; e < epCount; ++e) {
                    const void *ep = pagani_usb_iface_get_ep(iface, static_cast<uint8_t>(e), static_cast<uint8_t>(alt));
                    if (!ep) {
                        return kIOReturnError;
                    }
                    const uint32_t dir = pagani_usb_ep_direction(ep);
                    if (dir == 1u) {
                        uint8_t id = static_cast<uint8_t>(nextIn + altIn);
                        if (id >= (PAGANI_DWC3_MAX_PHYS_EPS / 2u)) {
                            return kIOReturnNoResources;
                        }
                        endpointIDs[outIndex++] = static_cast<uint8_t>(id | 0x80u);
                        altIn++;
                    } else if (dir == 0u) {
                        uint8_t id = static_cast<uint8_t>(nextOut + altOut);
                        if (id >= (PAGANI_DWC3_MAX_PHYS_EPS / 2u)) {
                            return kIOReturnNoResources;
                        }
                        endpointIDs[outIndex++] = id;
                        altOut++;
                    } else {
                        return kIOReturnBadArgument;
                    }
                }
                if (altIn > maxInUsed) {
                    maxInUsed = altIn;
                }
                if (altOut > maxOutUsed) {
                    maxOutUsed = altOut;
                }
            }
            nextIn = static_cast<uint8_t>(nextIn + maxInUsed);
            nextOut = static_cast<uint8_t>(nextOut + maxOutUsed);
        }
        return kIOReturnSuccess;
    }

    IOReturn prepareConfiguration(OSArray *) override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        return pagani_dwc3_prepare_configuration(&dwc) == 0 ? kIOReturnSuccess : kIOReturnIOError;
    }

    IOReturn USB_ACTIVATE_ENDPOINT(int endpoint, int type, int mps, int interval) override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        return pagani_dwc3_activate_endpoint(
                   &dwc, static_cast<uint8_t>(endpoint), static_cast<uint8_t>(type),
                   static_cast<uint16_t>(mps), static_cast<uint8_t>(interval)) == 0
                   ? kIOReturnSuccess : kIOReturnIOError;
    }

    IOReturn deactivateEndpoint(int endpoint) override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        uint8_t addr = static_cast<uint8_t>(endpoint);
        abortEndpointPending(pagani_dwc3_addr_to_phys(addr), kIOReturnAborted);
        return pagani_dwc3_deactivate_endpoint(&dwc, addr) == 0 ? kIOReturnSuccess : kIOReturnIOError;
    }

    IOBufferMemoryDescriptor *USB_ALLOC_BUFFER(IOOptionBits options, mach_vm_size_t capacity) override {
        if (capacity > 1048576u) {
            return nullptr;
        }
        return IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, options | kIOMemoryPhysicallyContiguous, capacity, 0xfffffffffull);
    }

    bool isEndpointStalled(int endpoint) override {
        return hwReady && pagani_dwc3_is_endpoint_stalled(&dwc, static_cast<uint8_t>(endpoint));
    }

    IOReturn resetEndpointDataToggle(int endpoint) override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        return pagani_dwc3_reset_data_toggle(&dwc, static_cast<uint8_t>(endpoint)) == 0
                   ? kIOReturnSuccess : kIOReturnIOError;
    }

    IOReturn handleTestMode(uint8_t mode) override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        return pagani_dwc3_set_test_mode(&dwc, mode) == 0 ? kIOReturnSuccess : kIOReturnBadArgument;
    }

    void USB_HALT_HARDWARE() override {
        if (hwReady) {
            pagani_dwc3_go_on_bus(&dwc, false);
        }
    }

    IOReturn doRemoteWakeGated() override {
        if (!hwReady) {
            return kIOReturnNotReady;
        }
        return pagani_dwc3_remote_wakeup(&dwc) == 0 ? kIOReturnSuccess : kIOReturnNotReady;
    }

    IOReturn USB_IO_GATED(PaganiUsbIoParam *param) override {
        if (!hwReady || !param) {
            return kIOReturnBadArgument;
        }
        const uint8_t epAddr = static_cast<uint8_t>(param->endpoint);
        const uint8_t phys = pagani_dwc3_addr_to_phys(epAddr);
        if (phys >= PAGANI_DWC3_MAX_PHYS_EPS || pending[phys].param != nullptr) {
            return kIOReturnBusy;
        }
        const uint32_t length = static_cast<uint32_t>(param->requestLength);
        uint64_t dataIova = 0u;
        IODMACommand *cmd = nullptr;
        bool prepared = false;
        if (length > 0u) {
            if (!param->mem || !mapper) {
                return kIOReturnBadArgument;
            }
            cmd = IODMACommand::withSpecification(
                IODMACommand::OutputHost64, 36, 0, IODMACommand::kMapped, length, 1, mapper);
            if (!cmd) {
                return kIOReturnNoMemory;
            }
            if (cmd->setMemoryDescriptor(param->mem, false) != kIOReturnSuccess ||
                cmd->prepare(0, length) != kIOReturnSuccess) {
                cmd->clearMemoryDescriptor();
                cmd->release();
                return kIOReturnNoMemory;
            }
            prepared = true;
            IODMACommand::Segment64 seg = {};
            UInt32 numSegs = 1u;
            UInt64 offset = 0u;
            if (cmd->gen64IOVMSegments(&offset, &seg, &numSegs) != kIOReturnSuccess || numSegs != 1u) {
                cmd->complete();
                cmd->clearMemoryDescriptor();
                cmd->release();
                return kIOReturnMessageTooLarge;
            }
            dataIova = seg.fIOVMAddr;
        }
        pending[phys].param = param;
        pending[phys].dmaCmd = cmd;
        pending[phys].prepared = prepared;

        if (pagani_dwc3_queue_transfer(&dwc, epAddr, dataIova, length) != 0) {
            pending[phys].param = nullptr;
            pending[phys].dmaCmd = nullptr;
            pending[phys].prepared = false;
            if (cmd) {
                if (prepared) {
                    cmd->complete();
                }
                cmd->clearMemoryDescriptor();
                cmd->release();
            }
            return kIOReturnIOError;
        }
        return kIOReturnSuccess;
    }
};

OSDefineMetaClassAndStructors(PaganiUsbController, IOUSBDeviceController)
