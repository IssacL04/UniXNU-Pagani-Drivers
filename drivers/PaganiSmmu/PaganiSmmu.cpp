// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PaganiSmmu.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <mach/vm_param.h>
#include <string.h>

namespace {

constexpr uint64_t kDefaultSensorIovaBase = 0x40000000ULL;
constexpr uint64_t kDefaultSensorIovaSize = 0x80000000ULL;

static void cleanTableCache(const volatile void *addr, size_t bytes)
{
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4ULL << ((ctr >> 16) & 15u));
    const uintptr_t start = reinterpret_cast<uintptr_t>(addr) & ~(line - 1u);
    const uintptr_t end = reinterpret_cast<uintptr_t>(addr) + bytes;
    for (uintptr_t at = start; at < end; at += line) {
        __asm__ volatile("dc cvac, %0" :: "r"(at) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static IOReturn statusToIOReturn(ArmSmmu4KStatus st)
{
    switch (st) {
    case ArmSmmu4KSuccess:       return kIOReturnSuccess;
    case ArmSmmu4KArgument:
    case ArmSmmu4KBadRange:      return kIOReturnBadArgument;
    case ArmSmmu4KOverlap:       return kIOReturnExclusiveAccess;
    case ArmSmmu4KCapacity:
    case ArmSmmu4KBudget:        return kIOReturnNoSpace;
    case ArmSmmu4KUnsupported:   return kIOReturnUnsupported;
    case ArmSmmu4KTimeout:       return kIOReturnTimeout;
    case ArmSmmu4KBusy:          return kIOReturnBusy;
    case ArmSmmu4KStateMismatch:
    case ArmSmmu4KIoError:
    case ArmSmmu4KFault:
    default:                     return kIOReturnIOError;
    }
}

static bool readU32Prop(IOService *provider, const char *name, uint32_t *out)
{
    auto *data = OSDynamicCast(OSData, provider->getProperty(name));
    if (!data || data->getLength() != sizeof(uint32_t))
        return false;
    memcpy(out, data->getBytesNoCopy(), sizeof(uint32_t));
    return true;
}

static bool parseStreamList(IOService *provider, uint32_t *outSmmuPhandle,
                            PaganiSmmuStreamSpec *outStreams, unsigned *outCount)
{
    auto *data = OSDynamicCast(OSData, provider->getProperty("iommus"));
    if (!data || data->getLength() == 0 || (data->getLength() % (3u * sizeof(uint32_t))) != 0)
        return false;
    const unsigned count = data->getLength() / (3u * sizeof(uint32_t));
    if (count == 0 || count > PAGANI_SMMU_MAX_STREAMS)
        return false;
    const auto *cells = static_cast<const uint32_t *>(data->getBytesNoCopy());
    uint32_t smmu = cells[0];
    if (!smmu)
        return false;
    for (unsigned i = 0; i < count; ++i) {
        if (cells[i * 3u] != smmu || cells[i * 3u + 1u] > 0xffffu || cells[i * 3u + 2u] > 0xffffu)
            return false;
        outStreams[i].sid = static_cast<uint16_t>(cells[i * 3u + 1u]);
        outStreams[i].mask = static_cast<uint16_t>(cells[i * 3u + 2u]);
    }
    *outSmmuPhandle = smmu;
    *outCount = count;
    return true;
}

static bool parseGeometry(IOService *provider, uint64_t *base, uint64_t *size)
{
    auto *data = OSDynamicCast(OSData, provider->getProperty("qcom,iommu-geometry"));
    if (!data) {
        *base = kDefaultSensorIovaBase;
        *size = kDefaultSensorIovaSize;
        return true;
    }
    if (data->getLength() != 2u * sizeof(uint64_t))
        return false;
    uint64_t pair[2];
    memcpy(pair, data->getBytesNoCopy(), sizeof(pair));
    if (!pair[1] || ((pair[0] | pair[1]) & (PAGANI_SMMU_PAGE_SIZE - 1u)))
        return false;
    *base = pair[0];
    *size = pair[1];
    return true;
}

static IOReturn collectDescriptorSegments(
    IOMemoryDescriptor *memory,
    uint64_t descriptorOffset,
    uint64_t length,
    PaganiSmmuPhysSeg **outSegs,
    size_t *outCount,
    size_t *outCap,
    uint64_t *outPageOffset)
{
    IOByteCount firstLen = 0;
    const addr64_t firstPhys = memory->getPhysicalSegment(descriptorOffset, &firstLen, kIOMemoryMapperNone);
    if (!firstPhys || !firstLen)
        return kIOReturnVMError;

    const uint64_t pageOff = firstPhys & (PAGANI_SMMU_PAGE_SIZE - 1u);
    const uint64_t alignedBytes = (pageOff + length + (PAGANI_SMMU_PAGE_SIZE - 1u)) &
                                  ~static_cast<uint64_t>(PAGANI_SMMU_PAGE_SIZE - 1u);
    const size_t maxSegs = static_cast<size_t>(alignedBytes / PAGANI_SMMU_PAGE_SIZE);
    if (!maxSegs)
        return kIOReturnBadArgument;

    auto *segs = static_cast<PaganiSmmuPhysSeg *>(IOMallocZeroData(maxSegs * sizeof(PaganiSmmuPhysSeg)));
    if (!segs)
        return kIOReturnNoMemory;

    size_t segCount = 0;
    uint64_t consumed = 0;
    while (consumed < length) {
        IOByteCount piece = 0;
        const addr64_t pa = memory->getPhysicalSegment(descriptorOffset + consumed, &piece, kIOMemoryMapperNone);
        if (!pa || !piece) {
            IOFreeData(segs, maxSegs * sizeof(PaganiSmmuPhysSeg));
            return kIOReturnVMError;
        }
        const uint64_t take = (piece > length - consumed) ? (length - consumed) : piece;
        if (consumed != 0 && (pa & (PAGANI_SMMU_PAGE_SIZE - 1u)) != 0) {
            IOFreeData(segs, maxSegs * sizeof(PaganiSmmuPhysSeg));
            return kIOReturnNotAligned;
        }
        const uint64_t segBase = pa & ~static_cast<uint64_t>(PAGANI_SMMU_PAGE_SIZE - 1u);
        const uint64_t segSpan = ((pa - segBase) + take + (PAGANI_SMMU_PAGE_SIZE - 1u)) &
                                 ~static_cast<uint64_t>(PAGANI_SMMU_PAGE_SIZE - 1u);
        if (segCount && segs[segCount - 1u].physical + segs[segCount - 1u].bytes == segBase) {
            segs[segCount - 1u].bytes += segSpan;
        } else {
            if (segCount >= maxSegs) {
                IOFreeData(segs, maxSegs * sizeof(PaganiSmmuPhysSeg));
                return kIOReturnNoSpace;
            }
            segs[segCount].physical = segBase;
            segs[segCount].bytes = segSpan;
            segCount += 1u;
        }
        consumed += take;
    }

    *outSegs = segs;
    *outCount = segCount;
    *outCap = maxSegs;
    *outPageOffset = pageOff;
    return kIOReturnSuccess;
}

static IOReturn collectPageListSegments(
    const IODMAMapPageList *pageList,
    uint64_t length,
    PaganiSmmuPhysSeg **outSegs,
    size_t *outCount,
    size_t *outCap,
    uint64_t *outPageOffset)
{
    if (!pageList || !pageList->pageList || !pageList->pageListCount)
        return kIOReturnBadArgument;

    const uint64_t vmPageSize = PAGE_SIZE;
    const uint64_t rawOff = pageList->pageOffset;
    const uint64_t pageOff = rawOff & (PAGANI_SMMU_PAGE_SIZE - 1u);
    const size_t maxSegs = pageList->pageListCount;

    auto *segs = static_cast<PaganiSmmuPhysSeg *>(IOMallocZeroData(maxSegs * sizeof(PaganiSmmuPhysSeg)));
    if (!segs)
        return kIOReturnNoMemory;

    size_t segCount = 0;
    uint64_t remaining = length;
    uint64_t curOff = rawOff;
    for (uint32_t i = 0; i < pageList->pageListCount && remaining > 0; ++i) {
        const uint64_t vmBase = ptoa_64(pageList->pageList[i].phys_addr);
        if (!vmBase) {
            IOFreeData(segs, maxSegs * sizeof(PaganiSmmuPhysSeg));
            return kIOReturnVMError;
        }
        const uint64_t inPage = (i == 0) ? curOff : 0u;
        if (inPage >= vmPageSize) {
            IOFreeData(segs, maxSegs * sizeof(PaganiSmmuPhysSeg));
            return kIOReturnBadArgument;
        }
        const uint64_t avail = vmPageSize - inPage;
        const uint64_t take = (remaining < avail) ? remaining : avail;
        const uint64_t startPa = vmBase + inPage;
        const uint64_t segBase = startPa & ~static_cast<uint64_t>(PAGANI_SMMU_PAGE_SIZE - 1u);
        const uint64_t segSpan = ((startPa - segBase) + take + (PAGANI_SMMU_PAGE_SIZE - 1u)) &
                                 ~static_cast<uint64_t>(PAGANI_SMMU_PAGE_SIZE - 1u);
        if (segCount && segs[segCount - 1u].physical + segs[segCount - 1u].bytes == segBase) {
            segs[segCount - 1u].bytes += segSpan;
        } else {
            segs[segCount].physical = segBase;
            segs[segCount].bytes = segSpan;
            segCount += 1u;
        }
        remaining -= take;
    }

    if (remaining > 0) {
        IOFreeData(segs, maxSegs * sizeof(PaganiSmmuPhysSeg));
        return kIOReturnUnderrun;
    }

    *outSegs = segs;
    *outCount = segCount;
    *outCap = maxSegs;
    *outPageOffset = pageOff;
    return kIOReturnSuccess;
}

} // namespace

// ============================================================================
// PaganiAppsSmmu
// ============================================================================

OSDefineMetaClassAndStructors(PaganiAppsSmmu, IOService)

void PaganiAppsSmmu::globalFaultTrampoline(OSObject *target, void *, IOService *, int)
{
    if (auto *self = OSDynamicCast(PaganiAppsSmmu, target))
        self->onGlobalFault();
}

void PaganiAppsSmmu::contextFaultTrampoline(OSObject *target, void *refCon, IOService *, int)
{
    if (auto *self = OSDynamicCast(PaganiAppsSmmu, target))
        self->onContextFault(static_cast<unsigned>(reinterpret_cast<uintptr_t>(refCon)));
}

void PaganiAppsSmmu::onGlobalFault()
{
    PaganiSmmuGlobalFault info{};
    if (pagani_smmu_handle_global_fault(&controller_, &info)) {
        IOLog("PaganiAppsSmmu: global fault #%llu GFSR=0x%x GFAR=0x%llx SYNR0=0x%x SYNR1=0x%x\n",
              static_cast<unsigned long long>(info.count), info.gfsr,
              static_cast<unsigned long long>(info.gfar), info.gfsynr0, info.gfsynr1);
    }
}

void PaganiAppsSmmu::onContextFault(unsigned bank)
{
    PaganiSmmuContextFault info{};
    if (pagani_smmu_handle_context_fault(&controller_, bank, &info)) {
        IOLog("PaganiAppsSmmu: CB %u fault #%llu FSR=0x%x FAR=0x%llx SYNR0=0x%x FRSYNRA=0x%x\n",
              bank, static_cast<unsigned long long>(info.count), info.fsr,
              static_cast<unsigned long long>(info.far), info.fsynr0, info.frsynra);
    }
}

bool PaganiAppsSmmu::start(IOService *provider)
{
    if (!IOService::start(provider))
        return false;

    lock_ = IOLockAlloc();
    if (!lock_)
        return false;

    if (!readU32Prop(provider, "phandle", &phandle_) || !phandle_) {
        IOLog("PaganiAppsSmmu: missing phandle\n");
        return false;
    }
    if (!readU32Prop(provider, "#global-interrupts", &globalInterrupts_) || !globalInterrupts_)
        globalInterrupts_ = 1;

    IODeviceMemory *mem = provider->getDeviceMemoryWithIndex(0);
    if (!mem || mem->getLength() < 0x100000u) {
        IOLog("PaganiAppsSmmu: missing or short register window\n");
        return false;
    }
    regMap_ = mem->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (!regMap_) {
        IOLog("PaganiAppsSmmu: failed to map register window\n");
        return false;
    }

    mmio_.mapping = reinterpret_cast<volatile unsigned char *>(regMap_->getVirtualAddress());
    mmio_.bytes = static_cast<size_t>(regMap_->getLength());
    if (ArmSmmu4KBindMmio(&mmio_, &io_) != ArmSmmu4KSuccess) {
        IOLog("PaganiAppsSmmu: ArmSmmu4KBindMmio failed\n");
        return false;
    }

    PaganiSmmuStreamSpec handoff[PAGANI_SMMU_MAX_HANDOFF]{};
    unsigned handoffCount = 0;
    if (auto *hData = OSDynamicCast(OSData, provider->getProperty("qcom,handoff-smrs"))) {
        if ((hData->getLength() % (2u * sizeof(uint32_t))) == 0) {
            const unsigned n = hData->getLength() / (2u * sizeof(uint32_t));
            const auto *cells = static_cast<const uint32_t *>(hData->getBytesNoCopy());
            for (unsigned i = 0; i < n && handoffCount < PAGANI_SMMU_MAX_HANDOFF; ++i) {
                handoff[handoffCount].sid = static_cast<uint16_t>(cells[i * 2u] & 0xffffu);
                handoff[handoffCount].mask = static_cast<uint16_t>(cells[i * 2u + 1u] & 0xffffu);
                handoffCount += 1u;
            }
        }
    }

    PaganiSmmuActlrRule actlr[PAGANI_SMMU_MAX_ACTLR]{};
    unsigned actlrCount = 0;
    if (auto *aData = OSDynamicCast(OSData, provider->getProperty("qcom,actlr"))) {
        if ((aData->getLength() % (3u * sizeof(uint32_t))) == 0) {
            const unsigned n = aData->getLength() / (3u * sizeof(uint32_t));
            const auto *cells = static_cast<const uint32_t *>(aData->getBytesNoCopy());
            for (unsigned i = 0; i < n && actlrCount < PAGANI_SMMU_MAX_ACTLR; ++i) {
                actlr[actlrCount].sid = static_cast<uint16_t>(cells[i * 3u] & 0xffffu);
                actlr[actlrCount].mask = static_cast<uint16_t>(cells[i * 3u + 1u] & 0xffffu);
                actlr[actlrCount].actlr = cells[i * 3u + 2u];
                actlrCount += 1u;
            }
        }
    }

    const unsigned coherent = provider->getProperty("dma-coherent") != nullptr ? 1u : 0u;
    const unsigned threeLvl = provider->getProperty("qcom,use-3-lvl-tables") != nullptr ? 1u : 0u;
    ArmSmmu4KStatus st = pagani_smmu_init(&controller_, &io_, coherent, threeLvl,
                                          handoff, handoffCount, actlr, actlrCount);
    if (st != ArmSmmu4KSuccess) {
        IOLog("PaganiAppsSmmu: hardware init failed (%d id0=0x%x id1=0x%x id2=0x%x scr0=0x%x)\n",
              static_cast<int>(st), controller_.id0, controller_.id1, controller_.id2, controller_.scr0);
        return false;
    }

    if (provider->registerInterrupt(0, this, globalFaultTrampoline, nullptr) == kIOReturnSuccess) {
        provider->enableInterrupt(0);
        globalIrqRegistered_ = true;
    }

    setProperty("smmu-phandle", phandle_, 32);
    setProperty("smmu-banks", controller_.num_banks, 32);
    setProperty("smmu-smrs", controller_.num_smrs, 32);
    IOLog("PaganiAppsSmmu: ready (phandle=%u SMRs=%u CBs=%u VA=%u PA=%u exids=%u coherent=%u)\n",
          phandle_, controller_.num_smrs, controller_.num_banks,
          controller_.va_bits, controller_.pa_bits, controller_.exids, coherent);
    registerService();
    return true;
}

IOReturn PaganiAppsSmmu::attachDomain(
    PaganiSmmuDomain *domain,
    const PaganiSmmuAllocator *alloc,
    const ArmSmmu4KTablePages *tablePages,
    uint64_t rootPhysical,
    const PaganiSmmuStreamSpec *streams,
    unsigned streamCount,
    uint64_t apertureBase,
    uint64_t apertureSize,
    bool coherent)
{
    if (!lock_ || !controller_.initialized)
        return kIOReturnNotReady;

    IOLockLock(lock_);
    ArmSmmu4KStatus st = pagani_smmu_domain_create(
        &controller_, domain, alloc, tablePages, rootPhysical,
        streams, streamCount, apertureBase, apertureSize,
        coherent ? 1u : 0u, PAGANI_SMMU_POLL_BUDGET);
    if (st == ArmSmmu4KSuccess) {
        const unsigned bank = domain->bank;
        const int irqSource = static_cast<int>(globalInterrupts_ + bank);
        if (bank < PAGANI_SMMU_MAX_BANKS && !bankIrqRegistered_[bank]) {
            IOService *prov = getProvider();
            if (prov && prov->registerInterrupt(irqSource, this, contextFaultTrampoline,
                                                reinterpret_cast<void *>(static_cast<uintptr_t>(bank))) == kIOReturnSuccess) {
                prov->enableInterrupt(irqSource);
                bankIrqRegistered_[bank] = true;
            }
        }
    }
    if (st != ArmSmmu4KSuccess) {
        IOLog("PaganiAppsSmmu: attachDomain failed (st=%d streams=%u sid0=0x%x mask0=0x%x)\n",
              static_cast<int>(st), streamCount,
              streamCount ? streams[0].sid : 0u,
              streamCount ? streams[0].mask : 0u);
    }
    IOLockUnlock(lock_);
    return statusToIOReturn(st);
}

void PaganiAppsSmmu::stop(IOService *provider)
{
    if (provider && globalIrqRegistered_) {
        provider->disableInterrupt(0);
        provider->unregisterInterrupt(0);
        globalIrqRegistered_ = false;
    }
    for (unsigned b = 0; b < PAGANI_SMMU_MAX_BANKS; ++b) {
        if (provider && bankIrqRegistered_[b]) {
            const int src = static_cast<int>(globalInterrupts_ + b);
            provider->disableInterrupt(src);
            provider->unregisterInterrupt(src);
            bankIrqRegistered_[b] = false;
        }
    }
    IOService::stop(provider);
}

void PaganiAppsSmmu::free()
{
    OSSafeReleaseNULL(regMap_);
    if (lock_) {
        IOLockFree(lock_);
        lock_ = nullptr;
    }
    IOService::free();
}

// ============================================================================
// PaganiSmmuMapper
// ============================================================================

OSDefineMetaClassAndStructors(PaganiSmmuMapper, IOMapper)

void *PaganiSmmuMapper::allocZero(void *, size_t bytes)
{
    return IOMallocZeroData(bytes);
}

void PaganiSmmuMapper::freeMem(void *, void *ptr, size_t bytes)
{
    if (ptr)
        IOFreeData(ptr, bytes);
}

int PaganiSmmuMapper::poolAllocate(void *cookie, uint64_t *physical, volatile uint64_t **mapping)
{
    auto *pool = static_cast<PaganiSmmuTablePool *>(cookie);
    if (!pool || !physical || !mapping)
        return -1;

    if (pool->count == pool->capacity) {
        const size_t nextCap = pool->capacity ? pool->capacity * 2u : 16u;
        auto *next = static_cast<PaganiSmmuTablePage *>(IOMallocZeroData(nextCap * sizeof(PaganiSmmuTablePage)));
        if (!next)
            return -1;
        if (pool->pages) {
            memcpy(next, pool->pages, pool->count * sizeof(PaganiSmmuTablePage));
            IOFreeData(pool->pages, pool->capacity * sizeof(PaganiSmmuTablePage));
        }
        pool->pages = next;
        pool->capacity = nextCap;
    }

    auto *buf = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task,
        static_cast<IOOptionBits>(kIODirectionInOut) |
        static_cast<IOOptionBits>(kIOMemoryMapperNone) |
        static_cast<IOOptionBits>(kIOMemoryPhysicallyContiguous),
        PAGANI_SMMU_PAGE_SIZE, PAGANI_SMMU_PAGE_SIZE);
    if (!buf)
        return -1;

    void *cpu = buf->getBytesNoCopy();
    if (!cpu || (reinterpret_cast<uintptr_t>(cpu) & (PAGANI_SMMU_PAGE_SIZE - 1u)) != 0) {
        buf->release();
        return -1;
    }
    bzero(cpu, PAGANI_SMMU_PAGE_SIZE);
    if (buf->prepare(kIODirectionInOut) != kIOReturnSuccess) {
        buf->release();
        return -1;
    }
    IOByteCount segLen = 0;
    const addr64_t phys = buf->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
    if (!phys || segLen < PAGANI_SMMU_PAGE_SIZE || (phys & (PAGANI_SMMU_PAGE_SIZE - 1u)) != 0) {
        buf->complete(kIODirectionInOut);
        buf->release();
        return -1;
    }

    cleanTableCache(cpu, PAGANI_SMMU_PAGE_SIZE);
    auto *mapped = reinterpret_cast<volatile uint64_t *>(cpu);
    pool->pages[pool->count].buffer = buf;
    pool->pages[pool->count].physical = phys;
    pool->pages[pool->count].mapping = mapped;
    pool->count += 1u;

    *physical = phys;
    *mapping = mapped;
    return 0;
}

volatile uint64_t *PaganiSmmuMapper::poolFind(void *cookie, uint64_t physical)
{
    auto *pool = static_cast<PaganiSmmuTablePool *>(cookie);
    if (!pool)
        return nullptr;
    for (size_t i = 0; i < pool->count; ++i) {
        if (pool->pages[i].physical == physical)
            return pool->pages[i].mapping;
    }
    return nullptr;
}

int PaganiSmmuMapper::poolOverlaps(void *cookie, uint64_t physical, uint64_t bytes)
{
    auto *pool = static_cast<PaganiSmmuTablePool *>(cookie);
    if (!pool || !bytes)
        return 0;
    const uint64_t end = physical + bytes;
    for (size_t i = 0; i < pool->count; ++i) {
        const uint64_t p = pool->pages[i].physical;
        if (p < end && physical < p + PAGANI_SMMU_PAGE_SIZE)
            return 1;
    }
    return 0;
}

int PaganiSmmuMapper::publishTablePage(void *, volatile uint64_t *page, size_t bytes)
{
    if (!page || !bytes)
        return -1;
    cleanTableCache(page, bytes);
    return 0;
}

bool PaganiSmmuMapper::initHardware(IOService *provider)
{
    fIsSystem = false;
    if (!provider)
        return false;

    uint32_t smmuPhandle = 0;
    PaganiSmmuStreamSpec streams[PAGANI_SMMU_MAX_STREAMS]{};
    unsigned streamCount = 0;
    if (!parseStreamList(provider, &smmuPhandle, streams, &streamCount)) {
        IOLog("PaganiSmmuMapper(%s): invalid iommus property\n", provider->getName());
        return false;
    }

    uint64_t base = 0, size = 0;
    if (!parseGeometry(provider, &base, &size)) {
        IOLog("PaganiSmmuMapper(%s): invalid qcom,iommu-geometry\n", provider->getName());
        return false;
    }

    OSDictionary *match = IOService::serviceMatching("PaganiAppsSmmu");
    if (!match)
        return false;
    IOService *found = IOService::waitForMatchingService(match);
    match->release();
    coordinator_ = OSDynamicCast(PaganiAppsSmmu, found);
    if (!coordinator_) {
        OSSafeReleaseNULL(found);
        IOLog("PaganiSmmuMapper(%s): PaganiAppsSmmu coordinator unavailable\n", provider->getName());
        return false;
    }
    if (coordinator_->phandle() != smmuPhandle) {
        IOLog("PaganiSmmuMapper(%s): SMMU phandle mismatch (%u != %u)\n",
              provider->getName(), coordinator_->phandle(), smmuPhandle);
        OSSafeReleaseNULL(coordinator_);
        return false;
    }

    domainLock_ = IOLockAlloc();
    if (!domainLock_)
        return false;

    tableCallbacks_.cookie = &tablePool_;
    tableCallbacks_.allocate = poolAllocate;
    tableCallbacks_.find = poolFind;
    tableCallbacks_.overlaps = poolOverlaps;

    visibility_.cookie = nullptr;
    visibility_.publish_table_page = publishTablePage;

    uint64_t rootPhys = 0;
    volatile uint64_t *rootMap = nullptr;
    if (poolAllocate(&tablePool_, &rootPhys, &rootMap) != 0) {
        IOLog("PaganiSmmuMapper(%s): failed to allocate root L1 table\n", provider->getName());
        return false;
    }

    const PaganiSmmuAllocator alloc = { nullptr, allocZero, freeMem };
    const bool coherent = (provider->getProperty("dma-coherent") != nullptr) || coordinator_->isCoherent();
    IOReturn rc = coordinator_->attachDomain(
        &domain_, &alloc, &tableCallbacks_, rootPhys,
        streams, streamCount, base, size, coherent);
    if (rc != kIOReturnSuccess) {
        IOLog("PaganiSmmuMapper(%s): attachDomain failed (0x%x)\n", provider->getName(), rc);
        return false;
    }

    domainReady_ = true;
    IOLog("PaganiSmmuMapper(%s): CB=%u ASID=%u streams=%u aperture=[0x%llx, 0x%llx) coherent=%u\n",
          provider->getName(), domain_.bank, domain_.asid, streamCount,
          static_cast<unsigned long long>(base), static_cast<unsigned long long>(base + size),
          static_cast<unsigned>(coherent));
    return true;
}

bool PaganiSmmuMapper::start(IOService *provider)
{
    if (!IOMapper::start(provider))
        return false;
    if (provider) {
        if (const char *pname = provider->getName())
            setProperty("pagani-smmu-provider", pname);
        if (!provider->getProperty("iommu-parent") && !provider->getProperty("AAPL,phandle"))
            provider->setProperty("iommu-parent", this);
    }
    registerService();
    return true;
}

void PaganiSmmuMapper::free()
{
    // Retain hardware tables/buffers if the domain was ever attached (or poisoned).
    if (!domainReady_ && !domain_.poisoned) {
        for (size_t i = 0; i < tablePool_.count; ++i) {
            if (tablePool_.pages[i].buffer) {
                tablePool_.pages[i].buffer->complete(kIODirectionInOut);
                tablePool_.pages[i].buffer->release();
            }
        }
        if (tablePool_.pages) {
            IOFreeData(tablePool_.pages, tablePool_.capacity * sizeof(PaganiSmmuTablePage));
            tablePool_.pages = nullptr;
        }
    }
    OSSafeReleaseNULL(coordinator_);
    if (domainLock_) {
        IOLockFree(domainLock_);
        domainLock_ = nullptr;
    }
    IOMapper::free();
}

uint64_t PaganiSmmuMapper::getPageSize(void) const
{
    return PAGANI_SMMU_PAGE_SIZE;
}

IOReturn PaganiSmmuMapper::iovmMapMemory(
    IOMemoryDescriptor          *memory,
    uint64_t                     descriptorOffset,
    uint64_t                     length,
    uint32_t                     mapOptions,
    const IODMAMapSpecification *mapSpecification,
    IODMACommand                *,
    const IODMAMapPageList      *pageList,
    uint64_t                    *mapAddress,
    uint64_t                    *mapLength)
{
    if (!domainReady_ || !domainLock_ || !mapAddress || !mapLength || !length || !mapOptions)
        return kIOReturnBadArgument;

    const uint64_t align = (mapSpecification && mapSpecification->alignment)
                               ? mapSpecification->alignment
                               : PAGANI_SMMU_PAGE_SIZE;
    const unsigned maxBits = (mapSpecification && mapSpecification->numAddressBits)
                                 ? mapSpecification->numAddressBits
                                 : 36u;
    unsigned perms = ArmSmmu4KRead;
    if ((mapOptions & kIODMAMapWriteAccess) != 0)
        perms |= ArmSmmu4KWrite;

    if (!memory && !pageList) {
        IOLockLock(domainLock_);
        uint64_t iova = 0;
        ArmSmmu4KStatus st = pagani_smmu_domain_reserve(&domain_, length, align, maxBits, perms, &iova);
        IOLockUnlock(domainLock_);
        if (st != ArmSmmu4KSuccess)
            return statusToIOReturn(st);
        *mapAddress = iova;
        *mapLength = (length + (PAGANI_SMMU_PAGE_SIZE - 1u)) & ~static_cast<uint64_t>(PAGANI_SMMU_PAGE_SIZE - 1u);
        return kIOReturnSuccess;
    }

    PaganiSmmuPhysSeg *segs = nullptr;
    size_t segCount = 0, segCap = 0;
    uint64_t pageOffset = 0;
    IOReturn collectRc = pageList
        ? collectPageListSegments(pageList, length, &segs, &segCount, &segCap, &pageOffset)
        : collectDescriptorSegments(memory, descriptorOffset, length, &segs, &segCount, &segCap, &pageOffset);
    if (collectRc != kIOReturnSuccess)
        return collectRc;

    IOLockLock(domainLock_);
    uint64_t mappedIova = 0;
    ArmSmmu4KStatus st = pagani_smmu_domain_map(
        &domain_, segs, segCount, pageOffset, length,
        align, maxBits, perms, &visibility_, PAGANI_SMMU_POLL_BUDGET, &mappedIova);
    IOLockUnlock(domainLock_);

    IOFreeData(segs, segCap * sizeof(PaganiSmmuPhysSeg));
    if (st != ArmSmmu4KSuccess)
        return statusToIOReturn(st);

    *mapAddress = mappedIova;
    *mapLength = length;
    return kIOReturnSuccess;
}

IOReturn PaganiSmmuMapper::iovmUnmapMemory(
    IOMemoryDescriptor *,
    IODMACommand *,
    uint64_t mapAddress,
    uint64_t mapLength)
{
    if (!domainReady_ || !domainLock_)
        return kIOReturnNotReady;
    IOLockLock(domainLock_);
    ArmSmmu4KStatus st = pagani_smmu_domain_unmap(
        &domain_, mapAddress, mapLength, &visibility_, PAGANI_SMMU_POLL_BUDGET);
    IOLockUnlock(domainLock_);
    return statusToIOReturn(st);
}

IOReturn PaganiSmmuMapper::iovmInsert(
    uint32_t options,
    uint64_t mapAddress,
    uint64_t offset,
    uint64_t physicalAddress,
    uint64_t length)
{
    if (!domainReady_ || !domainLock_ || !length)
        return kIOReturnBadArgument;
    unsigned perms = ArmSmmu4KRead;
    if ((options & kIODMAMapWriteAccess) != 0)
        perms |= ArmSmmu4KWrite;
    IOLockLock(domainLock_);
    ArmSmmu4KStatus st = pagani_smmu_domain_insert(
        &domain_, mapAddress, offset, physicalAddress, length,
        perms, &visibility_, PAGANI_SMMU_POLL_BUDGET);
    IOLockUnlock(domainLock_);
    return statusToIOReturn(st);
}

uint64_t PaganiSmmuMapper::mapToPhysicalAddress(uint64_t mappedAddress)
{
    if (!domainReady_ || !domainLock_)
        return 0;
    IOLockLock(domainLock_);
    uint64_t phys = pagani_smmu_domain_translate(&domain_, mappedAddress);
    IOLockUnlock(domainLock_);
    return phys;
}
