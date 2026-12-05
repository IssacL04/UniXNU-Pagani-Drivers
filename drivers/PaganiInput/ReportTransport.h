// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <IOKit/IOBufferMemoryDescriptor.h>
#include "Reports.h"

// Include the selected kernel's IOHIDDevice declaration before this header.
static inline IOReturn paganiNewReportDescriptor(bool touch, IOMemoryDescriptor **out) {
    if (!out) return kIOReturnBadArgument;
    *out = IOBufferMemoryDescriptor::withBytes(touch ? touchDescriptor : buttonsDescriptor,
        touch ? sizeof touchDescriptor : sizeof buttonsDescriptor, kIODirectionNone);
    return *out ? kIOReturnSuccess : kIOReturnNoMemory;
}

static inline IOReturn paganiSubmitInput(IOHIDDevice &device, const void *bytes, size_t size) {
    auto buffer = IOBufferMemoryDescriptor::withBytes(bytes, size, kIODirectionNone);
    if (!buffer) return kIOReturnNoMemory;
    // Input is report type zero in both the 21H461 declaration and Apple's IOHIDReportType enum.
    IOReturn rc = device.handleReport(buffer, {}, 0);
    buffer->release();
    return rc;
}
