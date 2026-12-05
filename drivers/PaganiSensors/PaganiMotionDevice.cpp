// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PaganiMotionDevice.h"
#include <IOKit/IOBufferMemoryDescriptor.h>

OSDefineMetaClassAndStructors(PaganiMotionDevice, IOHIDDevice)

namespace {
struct MotionUsage {
    uint8_t application;
    uint8_t firstAxis; // Three consecutive sensor usages on page 0x20, high byte 0x04.
    const char *product;
};
constexpr MotionUsage usages[] = {
    {0x73, 0x53, "Pagani Accelerometer"},
    {0x76, 0x57, "Pagani Gyroscope"},
    {0x83, 0x85, "Pagani Compass"},
};
static_assert(PaganiSensorAccel == 0 && PaganiSensorGyro == 1 && PaganiSensorMag == 2);
constexpr uint8_t intervalID = 1, axesID = 2;
// Logical ±2^30 maps to physical ±16384. Apple's fixed-point scaler can
// multiply the two ranges in SInt64 and return each in-range IOFixed exactly.
constexpr int32_t axisLimit = 1 << 30;

void put32(uint8_t *out, uint32_t value) {
    for (unsigned i = 0; i < 4; ++i) out[i] = static_cast<uint8_t>(value >> (8 * i));
}
}

PaganiMotionDevice *PaganiMotionDevice::withSensor(unsigned kind, Demand demand) {
    if (kind > PaganiSensorMag || !demand) return nullptr;
    auto *device = new PaganiMotionDevice;
    if (!device) return nullptr;
    if (!device->init() || !device->setProperty("Built-In", true)) {
        device->release();
        return nullptr;
    }
    device->sensorKind = kind;
    device->requestInterval = demand;
    return device;
}

bool PaganiMotionDevice::handleStart(IOService *provider) {
    if (!requestInterval || !IOHIDDevice::handleStart(provider)) return false;
    __atomic_store_n(&interval, 0, __ATOMIC_RELEASE);
    return true;
}

void PaganiMotionDevice::handleStop(IOService *provider) {
    uint32_t previous = __atomic_exchange_n(&interval, UINT32_MAX, __ATOMIC_ACQ_REL);
    if (previous && previous != UINT32_MAX) requestInterval(provider, sensorKind);
    IOHIDDevice::handleStop(provider);
}

uint32_t PaganiMotionDevice::intervalMicroseconds() const {
    uint32_t value = __atomic_load_n(&interval, __ATOMIC_ACQUIRE);
    return value == UINT32_MAX ? 0 : value;
}

OSString *PaganiMotionDevice::newProductString() const {
    return OSString::withCString(usages[sensorKind].product);
}

OSString *PaganiMotionDevice::newTransportString() const {
    return OSString::withCString("QRTR");
}

IOReturn PaganiMotionDevice::newReportDescriptor(IOMemoryDescriptor **out) const {
    if (!out) return kIOReturnBadArgument;
    const auto &usage = usages[sensorKind];
    const uint8_t descriptor[] = {
        0x05, 0x20, 0x09, usage.application, 0xa1, 0x01,   // Sensor application
        0x85, intervalID, 0x0a, 0x0e, 0x03,                // Report interval in microseconds
        0x15, 0, 0x27, 0xff, 0xff, 0xff, 0x7f,
        0x75, 32, 0x95, 1, 0xb1, 2,
        0x85, axesID,
        0x17, 0, 0, 0, 0xc0, 0x27, 0, 0, 0, 0x40,        // Logical range
        0x36, 0, 0xc0, 0x46, 0, 0x40,                    // Physical range
        // One absolute input per axis, each with its own element and bit offset.
        0x0a, usage.firstAxis, 0x04, 0x81, 2,
        0x0a, static_cast<uint8_t>(usage.firstAxis + 1), 0x04, 0x81, 2,
        0x0a, static_cast<uint8_t>(usage.firstAxis + 2), 0x04, 0x81, 2, 0xc0,
    };
    *out = IOBufferMemoryDescriptor::withBytes(descriptor, sizeof descriptor, kIODirectionNone);
    return *out ? kIOReturnSuccess : kIOReturnNoMemory;
}

IOReturn PaganiMotionDevice::getReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) {
    if (type != kIOHIDReportTypeFeature || (options & 0xff) != intervalID) return kIOReturnUnsupported;
    uint8_t bytes[5] = {intervalID};
    put32(bytes + 1, intervalMicroseconds());
    if (!report || report->getLength() < sizeof bytes) return kIOReturnBadArgument;
    if (report->getLength() > sizeof bytes) {
        auto *buffer = OSDynamicCast(IOBufferMemoryDescriptor, report);
        if (!buffer) return kIOReturnBadArgument;
        buffer->setLength(sizeof bytes);
    }
    return report->writeBytes(0, bytes, sizeof bytes) == sizeof bytes ? kIOReturnSuccess : kIOReturnError;
}

IOReturn PaganiMotionDevice::setReport(IOMemoryDescriptor *report, IOHIDReportType type, IOOptionBits options) {
    if (type != kIOHIDReportTypeFeature || (options & 0xff) != intervalID) return kIOReturnUnsupported;
    uint8_t bytes[5];
    if (!report || report->getLength() != sizeof bytes || report->readBytes(0, bytes, sizeof bytes) != sizeof bytes ||
        bytes[0] != intervalID || (bytes[4] & 0x80)) return kIOReturnBadArgument;
    auto *provider = getProvider();
    if (!provider || !requestInterval || isInactive()) return kIOReturnOffline;
    uint32_t value = 0;
    for (unsigned i = 0; i < 4; ++i) value |= uint32_t(bytes[1 + i]) << (8 * i);
    uint32_t previous = __atomic_load_n(&interval, __ATOMIC_ACQUIRE);
    do {
        if (previous == UINT32_MAX) return kIOReturnOffline;
    } while (!__atomic_compare_exchange_n(&interval, &previous, value, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE));
    requestInterval(provider, sensorKind);
    return kIOReturnSuccess;
}

IOReturn PaganiMotionDevice::submit(const SnsSample &sample, AbsoluteTime machTimestamp) {
    if (sample.kind != sensorKind || !machTimestamp) return kIOReturnBadArgument;
    if (__atomic_load_n(&interval, __ATOMIC_ACQUIRE) == UINT32_MAX) return kIOReturnOffline;
    uint8_t bytes[13] = {axesID};
    for (unsigned i = 0; i < 3; ++i) {
        int32_t value = sample.value[i];
        if (value > axisLimit) value = axisLimit;
        if (value < -axisLimit) value = -axisLimit;
        put32(bytes + 1 + 4 * i, static_cast<uint32_t>(value));
    }
    auto *buffer = IOBufferMemoryDescriptor::withBytes(bytes, sizeof bytes, kIODirectionNone);
    if (!buffer) return kIOReturnNoMemory;
    auto rc = handleReportWithTime(machTimestamp, buffer, kIOHIDReportTypeInput, 0);
    buffer->release();
    return rc;
}
