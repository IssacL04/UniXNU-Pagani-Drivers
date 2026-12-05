// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMapper.h>
#include <PaganiPeripherals.h>
#include "TouchDmaCache.h"
extern "C" {
#include <GeniSpi.h>
}

// One prepared kernel page and its mapping in the QUP1 domain. The mapper
// gets a read-only TX page and a separate writable RX page. ARM stage-1
// writable leaves also permit reads, as in IOMemoryDescriptor::dmaMap.
struct TouchDmaPage {
    static constexpr size_t bytes = 4096;
    IOBufferMemoryDescriptor *buffer = nullptr;
    uint64_t address = 0, length = 0;
    bool prepared = false, mapped = false;

    IOReturn allocate(IOMapper *mapper, IOService *device, bool tx) {
        if (!mapper || mapper->getPageSize() != bytes || buffer) return kIOReturnBadArgument;
        const IODirection direction = tx ? kIODirectionOut : kIODirectionIn;
        buffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
            static_cast<IOOptionBits>(direction) | static_cast<IOOptionBits>(kIOMemoryMapperNone), bytes, bytes);
        if (!buffer) return kIOReturnNoMemory;
        auto cpu = buffer->getBytesNoCopy();
        if (!cpu || (reinterpret_cast<uintptr_t>(cpu) & (bytes - 1))) return kIOReturnNotAligned;
        bzero(cpu, bytes);
        IOReturn rc = buffer->prepare(direction);
        if (rc != kIOReturnSuccess) return rc;
        prepared = true;
        dmaCleanInval(nullptr, cpu, bytes);
        IODMAMapSpecification spec = {};
        spec.alignment = bytes;
        spec.numAddressBits = 32;
        spec.device = device;
        uint32_t access = kIODMAMapReadAccess;
        if (!tx) access |= kIODMAMapWriteAccess;
        rc = mapper->iovmMapMemory(buffer, 0, bytes, access,
                                   &spec, nullptr, nullptr, &address, &length);
        if (rc != kIOReturnSuccess) return rc;
        mapped = true;
        if (length != bytes || (address & (bytes - 1)) || address < PAGANI_TOUCH_IOVA_BASE ||
            address - PAGANI_TOUCH_IOVA_BASE > PAGANI_TOUCH_IOVA_BYTES - bytes) return kIOReturnBadArgument;
        return kIOReturnSuccess;
    }

    IOReturn release(IOMapper *mapper) {
        if (mapped) {
            IOReturn rc = mapper->iovmUnmapMemory(buffer, nullptr, address, length);
            if (rc != kIOReturnSuccess) return rc;
            mapped = false;
        }
        if (prepared) {
            IOReturn rc = buffer->complete();
            if (rc != kIOReturnSuccess) return rc;
            prepared = false;
        }
        OSSafeReleaseNULL(buffer);
        address = length = 0;
        return kIOReturnSuccess;
    }
};
