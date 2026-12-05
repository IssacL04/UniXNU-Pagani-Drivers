// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOMapper.h>
#include "SensorsRpc.h"

// One contiguous device address. The mapper may back it with noncontiguous CPU pages.
struct SensorRpcMemory {
    IOBufferMemoryDescriptor *buffer = nullptr;
    uint64_t address = 0, length = 0;
    bool prepared = false, mapped = false;

    IOReturn allocate(IOMapper *mapper, IOService *owner) {
        constexpr unsigned page = 4096;
        if (buffer || mapper->getPageSize() != page) return kIOReturnBadArgument;
        buffer = IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,
            static_cast<IOOptionBits>(kIODirectionInOut) | static_cast<IOOptionBits>(kIOMemoryMapperNone),
            SSR_ARENA_BYTES, page);
        if (!buffer) return kIOReturnNoMemory;
        void *cpu = buffer->getBytesNoCopy();
        if (!cpu || (reinterpret_cast<uintptr_t>(cpu) & (page - 1))) return kIOReturnNotAligned;
        bzero(cpu, SSR_ARENA_BYTES);
        IOReturn rc = buffer->prepare(kIODirectionInOut);
        if (rc != kIOReturnSuccess) return rc;
        prepared = true;
        IODMAMapSpecification spec{};
        spec.device = owner;
        spec.alignment = page;
        spec.numAddressBits = 32;
        rc = mapper->iovmMapMemory(buffer, 0, SSR_ARENA_BYTES, kIODMAMapReadAccess | kIODMAMapWriteAccess,
                                   &spec, nullptr, nullptr, &address, &length);
        if (rc != kIOReturnSuccess) return rc;
        mapped = true;
        if (length != SSR_ARENA_BYTES || (address & (page - 1)) || address > (1ull << 32) - length)
            return kIOReturnBadArgument;
        return kIOReturnSuccess;
    }

    IOReturn release(IOMapper *mapper) {
        if (mapped) {
            IOReturn rc = mapper->iovmUnmapMemory(buffer, nullptr, address, length);
            if (rc != kIOReturnSuccess) return rc;
            mapped = false;
        }
        if (prepared) {
            IOReturn rc = buffer->complete(kIODirectionInOut);
            if (rc != kIOReturnSuccess) return rc;
            prepared = false;
        }
        OSSafeReleaseNULL(buffer);
        return kIOReturnSuccess;
    }
};
