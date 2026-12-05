// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/hid/IOHIDDevice.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <PaganiPeripherals.h>
extern "C" {
#include <GeniSpi.h>
}
#include "PaganiTouchController.h"
#include "ReportTransport.h"
#include "S3910Geni.h"

OSDefineMetaClassAndAbstractStructors(PaganiTouchController, IOService)

class PaganiTouch : public IOHIDDevice {
    OSDeclareDefaultStructors(PaganiTouch)
    PaganiTouchController *controller = nullptr;
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *timer = nullptr;
    bool scheduled = false, running = false;
    s3910_geni link = {};

    static constexpr unsigned pollMs = 8;
    static int submit(void *ctx, const uint8_t *bytes, size_t length) {
        return paganiSubmitInput(*static_cast<PaganiTouch *>(ctx), bytes, length);
    }

    static void poll(OSObject *owner, IOTimerEventSource *timer) {
        auto self = static_cast<PaganiTouch *>(owner);
        if (!__atomic_load_n(&self->running, __ATOMIC_ACQUIRE)) return;
        const bool ready = self->link.controller.ready;
        int rc = s3910_geni_poll(&self->link, ready && self->controller->touchAttentionAsserted());
        if (ready && !self->link.controller.ready)
            IOLog("PaganiTouch: TouchComm stopped at %s (%d)\n", self->link.controller.stage, rc);
        if (__atomic_load_n(&self->running, __ATOMIC_ACQUIRE)) timer->setTimeoutMS(pollMs);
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
        if (controller) {
            controller->close(this);
            controller = nullptr;
        }
    }

public:
    IOWorkLoop *getWorkLoop() const override { return loop; }
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newProductString() const override { return OSString::withCString("Pagani S3910"); }
    OSNumber *newReportIntervalNumber() const override { return OSNumber::withNumber(pollMs * 1000, 32); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        return paganiNewReportDescriptor(true, out);
    }

    bool start(IOService *provider) override {
        auto bus = OSDynamicCast(PaganiTouchController, provider);
        if (!bus || !bus->open(this)) return false;
        controller = bus;
        auto spi = bus->touchEngine();
        if (!spi || spi->cur_speed_hz > PAGANI_TOUCH_HZ) {
            releaseResources();
            return false;
        }
        loop = IOWorkLoop::workLoop();
        timer = IOTimerEventSource::timerEventSource(this, poll);
        scheduled = loop && timer && loop->addEventSource(timer) == kIOReturnSuccess;
        if (!scheduled || !setProperty("Built-In", true) || !setProperty("DisplayIntegrated", true) ||
            !setProperty("HIDDefaultBehavior", true)) {
            releaseResources();
            return false;
        }
        int rc = s3910_geni_start(&link, spi, this, IOSleep, submit);
        if (rc) {
            IOLog("PaganiTouch: TouchComm start failed (%d)\n", rc);
            releaseResources();
            return false;
        }
        if (!IOHIDDevice::start(provider)) {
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
        int rc = s3910_geni_release(&link);
        if (rc) IOLog("PaganiTouch: HID close report failed (%d)\n", rc);
        IOHIDDevice::stop(provider);
        releaseResources();
    }

    void free() override {
        releaseResources();
        IOHIDDevice::free();
    }
};
OSDefineMetaClassAndStructors(PaganiTouch, IOHIDDevice)
