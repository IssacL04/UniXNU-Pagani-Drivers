// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/hid/IOHIDDevice.h>
#include "SensorsCore.h"

// A discovered SSC motion stream owns one device. Its provider supplies a
// work loop, attaches/starts the device, and consumes interval changes on the
// sensor manager's thread. Zero microseconds releases the stream.
class PaganiMotionDevice : public IOHIDDevice {
    OSDeclareDefaultStructors(PaganiMotionDevice)
public:
    // Wake the manager to read intervalMicroseconds(). Concurrent writes may
    // coalesce, as the SSC subscription represents the latest demand.
    using Demand = void (*)(IOService *provider, unsigned kind);
    static PaganiMotionDevice *withSensor(unsigned kind, Demand demand);
    uint32_t intervalMicroseconds() const;
    IOReturn submit(const SnsSample &sample, AbsoluteTime machTimestamp);
    OSString *newProductString() const override;
    OSString *newTransportString() const override;
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override;
    IOReturn getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override;
    IOReturn setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) override;
protected:
    bool handleStart(IOService *provider) override;
    void handleStop(IOService *provider) override;
private:
    unsigned sensorKind = 0;
    uint32_t interval = UINT32_MAX;
    Demand requestInterval = nullptr;
};
