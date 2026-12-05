// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include "ButtonHardware.h"
#include "Mapping.h"
#include "ReportTransport.h"

class PaganiButtons : public IOHIDDevice {
    OSDeclareDefaultStructors(PaganiButtons)
    PeripheralWindow core, config, observer, plus;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    bool scheduled = false, running = false, plusConfigured = false;
    uint32_t savedPlus = 0;
    int pon = -1, gpio = -1;
    pagani_keys keys = pagani_keys_initial();
    uint8_t delivered = 0;

    static void poll(OSObject *owner, IOTimerEventSource *sender) {
        auto *self = static_cast<PaganiButtons *>(owner);
        if (!__atomic_load_n(&self->running, __ATOMIC_ACQUIRE)) return;
        uint64_t ns = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
        auto input = paganiReadButtons(self->observer.io(), self->pon, self->gpio, self->plus,
                                       self->plusConfigured, self->keys, ns / 1000000);
        if (input.report != self->delivered) {
            const uint8_t report[] = {2, input.report};
            if (paganiSubmitInput(*self, report, sizeof(report)) == kIOReturnSuccess)
                self->delivered = input.report;
        }
        if (__atomic_load_n(&self->running, __ATOMIC_ACQUIRE)) sender->setTimeoutMS(PAGANI_KEYS_POLL_MS);
    }

    void stopPolling() {
        __atomic_store_n(&running, false, __ATOMIC_RELEASE);
        if (scheduled) {
            timer->disable();
            timer->cancelTimeout();
            loop->removeEventSource(timer);
            scheduled = false;
        }
    }

    void releaseResources() {
        stopPolling();
        OSSafeReleaseNULL(timer);
        OSSafeReleaseNULL(loop);
        paganiReleasePlusKey(plus, plusConfigured, savedPlus);
        observer.release();
        config.release();
        core.release();
    }

public:
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPMI"); }
    OSString *newProductString() const override { return OSString::withCString("Pagani buttons"); }
    OSNumber *newReportIntervalNumber() const override { return OSNumber::withNumber(PAGANI_KEYS_POLL_MS * 1000, 32); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        return paganiNewReportDescriptor(false, out);
    }

    bool start(IOService *provider) override {
        keys = pagani_keys_initial();
        delivered = 0;
        loop = IOWorkLoop::workLoop();
        if (!loop || !core.map(PAGANI_SPMI_CORE, 0x3000, kIOMapReadOnly) ||
            !config.map(PAGANI_SPMI_CNFG, 0x4000, kIOMapReadOnly) || !observer.map(PAGANI_SPMI_OBS, 0x80000)) {
            releaseResources();
            return false;
        }
        const char *stage = nullptr;
        uint32_t sample = 0;
        int rc = paganiFindButtonChannels(core.io(), config.io(), observer.io(), pon, gpio, sample,
                                         [&](const char *step) { stage = step; });
        if (rc) {
            IOLog("PaganiButtons: %s failed (%d, sample %x)\n", stage, rc, sample);
            releaseResources();
            return false;
        }
        paganiSetupPlusKey(plus, plusConfigured, savedPlus, sample);
        timer = IOTimerEventSource::timerEventSource(this, poll);
        scheduled = timer && loop->addEventSource(timer) == kIOReturnSuccess;
        if (!scheduled || !setProperty("Built-In", true) || !setProperty("HIDDefaultBehavior", true) ||
            !IOHIDDevice::start(provider)) {
            releaseResources();
            return false;
        }
        __atomic_store_n(&running, true, __ATOMIC_RELEASE);
        if (timer->setTimeoutMS(1) != kIOReturnSuccess) {
            stop(provider);
            return false;
        }
        return true;
    }

    void stop(IOService *provider) override {
        stopPolling();
        if (delivered & PAGANI_KEYS_PMIC) {
            const uint8_t release[] = {2, static_cast<uint8_t>(delivered & PAGANI_REPORT_RING)};
            paganiSubmitInput(*this, release, sizeof(release));
        }
        IOHIDDevice::stop(provider);
        releaseResources();
    }

    void free() override {
        releaseResources();
        IOHIDDevice::free();
    }
};

OSDefineMetaClassAndStructors(PaganiButtons, IOHIDDevice)
