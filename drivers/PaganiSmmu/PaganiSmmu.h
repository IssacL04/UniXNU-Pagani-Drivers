// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PAGANI_SMMU_H
#define PAGANI_SMMU_H

#include <IOKit/IOMapper.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include "PaganiSmmuCore.h"
#include "ArmSmmu4KMmio.h"

struct PaganiSmmuTablePage {
    IOBufferMemoryDescriptor *buffer;
    uint64_t physical;
    volatile uint64_t *mapping;
};

struct PaganiSmmuTablePool {
    PaganiSmmuTablePage *pages;
    size_t count;
    size_t capacity;
};

class PaganiAppsSmmu : public IOService {
    OSDeclareDefaultStructors(PaganiAppsSmmu)

public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
    void free() override;

    uint32_t phandle() const { return phandle_; }
    bool isCoherent() const { return controller_.dma_coherent != 0; }

    IOReturn attachDomain(
        PaganiSmmuDomain *domain,
        const PaganiSmmuAllocator *alloc,
        const ArmSmmu4KTablePages *tablePages,
        uint64_t rootPhysical,
        const PaganiSmmuStreamSpec *streams,
        unsigned streamCount,
        uint64_t apertureBase,
        uint64_t apertureSize,
        bool coherent);

private:
    static void globalFaultTrampoline(OSObject *target, void *refCon, IOService *nub, int source);
    static void contextFaultTrampoline(OSObject *target, void *refCon, IOService *nub, int source);

    void onGlobalFault();
    void onContextFault(unsigned bank);

    IOLock *lock_ = nullptr;
    IOMemoryMap *regMap_ = nullptr;
    ArmSmmu4KMmio mmio_{};
    ArmSmmu4KIo io_{};
    PaganiSmmuController controller_{};
    uint32_t phandle_ = 0;
    uint32_t globalInterrupts_ = 1;
    bool globalIrqRegistered_ = false;
    bool bankIrqRegistered_[PAGANI_SMMU_MAX_BANKS]{};
};

class PaganiSmmuMapper : public IOMapper {
    OSDeclareDefaultStructors(PaganiSmmuMapper)

protected:
    bool initHardware(IOService *provider) override;

public:
    bool start(IOService *provider) override;
    void free() override;

    uint64_t getPageSize(void) const override;

    IOReturn iovmMapMemory(
        IOMemoryDescriptor          *memory,
        uint64_t                     descriptorOffset,
        uint64_t                     length,
        uint32_t                     mapOptions,
        const IODMAMapSpecification *mapSpecification,
        IODMACommand                *dmaCommand,
        const IODMAMapPageList      *pageList,
        uint64_t                    *mapAddress,
        uint64_t                    *mapLength) override;

    IOReturn iovmUnmapMemory(
        IOMemoryDescriptor *memory,
        IODMACommand       *dmaCommand,
        uint64_t            mapAddress,
        uint64_t            mapLength) override;

    IOReturn iovmInsert(
        uint32_t options,
        uint64_t mapAddress,
        uint64_t offset,
        uint64_t physicalAddress,
        uint64_t length) override;

    uint64_t mapToPhysicalAddress(uint64_t mappedAddress) override;

private:
    static void *allocZero(void *cookie, size_t bytes);
    static void freeMem(void *cookie, void *ptr, size_t bytes);
    static int poolAllocate(void *cookie, uint64_t *physical, volatile uint64_t **mapping);
    static volatile uint64_t *poolFind(void *cookie, uint64_t physical);
    static int poolOverlaps(void *cookie, uint64_t physical, uint64_t bytes);
    static int publishTablePage(void *cookie, volatile uint64_t *page, size_t bytes);

    IOLock *domainLock_ = nullptr;
    PaganiAppsSmmu *coordinator_ = nullptr;
    PaganiSmmuTablePool tablePool_{};
    ArmSmmu4KTablePages tableCallbacks_{};
    ArmSmmu4KLiveVisibility visibility_{};
    PaganiSmmuDomain domain_{};
    bool domainReady_ = false;
};

#endif /* PAGANI_SMMU_H */
