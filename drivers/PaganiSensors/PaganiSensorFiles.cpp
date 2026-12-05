// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PaganiAdsp.h"
#include "SensorCalibrationFile.h"
#include "SensorRpcMemory.h"
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>

class PaganiSensorFiles : public IOService {
    OSDeclareDefaultStructors(PaganiSensorFiles)
public:
    bool start(IOService *provider) override;
    void stop(IOService *provider) override;
private:
    IOMapper *mapper = nullptr;
    SensorRpcMemory memory;
    SensorCalibrationFile pack;
    SsrCore core{};
    SsrOps ops{};
    uint8_t *bounce = nullptr;
    void *table = nullptr;
    size_t tableBytes = 0;
    uint32_t epoch = 0, lastSend = 0;
    unsigned pending = 0, stopping = 0;

    static void channelState(void *, int up);
    static void channelReceive(void *, const uint8_t *, uint32_t);
    static void threadMain(void *, wait_result_t);
    static int send(void *, const uint8_t *, uint32_t);
    void wake();
    void wait(uint32_t ms);
    bool connect();
    bool run();
};
OSDefineMetaClassAndStructors(PaganiSensorFiles, IOService)

namespace {
// PaganiAdsp keeps channel registrations for the life of the kernel. Callbacks
// reference this endpoint and reach an instance only while it owns the channel.
IOLock *endpointLock;
PaganiAdspChannel *endpoint;
PaganiSensorFiles *owner;
bool initLock() {
    if (__atomic_load_n(&endpointLock, __ATOMIC_ACQUIRE)) return true;
    auto *lock = IOLockAlloc();
    if (!lock) return false;
    IOLock *expected = nullptr;
    if (!__atomic_compare_exchange_n(&endpointLock, &expected, lock, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        IOLockFree(lock);
    return true;
}
bool bindSensorDomain(IOMapper *mapper, IOService *client) {
    auto *nub = mapper ? mapper->getProvider() : nullptr;
    if (!nub || strcmp(nub->getName(), "adsp-sensor-dma") || !nub->getProperty("dma-coherent")) return false;
    const auto *routes = OSDynamicCast(OSData, nub->getProperty("iommus"));
    const auto *bank = OSDynamicCast(OSData, nub->getProperty("qcom,fastrpc-context-bank"));
    constexpr uint32_t bankID = SSR_CONTEXT_BANK;
    if (!bank || !bank->isEqualTo(&bankID, sizeof(bankID)) || !routes || routes->getLength() != 6 * sizeof(uint32_t))
        return false;
    uint32_t cells[6];
    memcpy(cells, routes->getBytesNoCopy(), sizeof(cells));
    if (!cells[0] || cells[0] != cells[3] || cells[1] != 0x1004 || cells[2] != 0x80 ||
        cells[4] != 0x1044 || cells[5] != 0x20) return false;
    IORegistryEntry *smmu = IORegistryEntry::fromPath("IODeviceTree:/arm-io/apps-smmu");
    auto *handle = smmu ? OSDynamicCast(OSData, smmu->getProperty("phandle")) : nullptr;
    bool matches = handle && handle->isEqualTo(cells, sizeof(cells[0]));
    OSSafeReleaseNULL(smmu);
    auto *parent = OSDynamicCast(OSData, nub->getProperty("AAPL,phandle"));
    auto *id = OSDynamicCast(OSData, mapper->getProperty(gIOMapperIDKey));
    return matches && parent && parent->getLength() == sizeof(uint32_t) && id && id->isEqualTo(parent)
           && client->setProperty("iommu-parent", parent);
}
}

void PaganiSensorFiles::wake() {
    __atomic_store_n(&pending, 1u, __ATOMIC_RELEASE);
    thread_wakeup((event_t)&pending);
}
void PaganiSensorFiles::wait(uint32_t ms) {
    if (__atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL)) return;
    assert_wait_timeout((event_t)&pending, THREAD_UNINT, ms ? ms : 1, kMillisecondScale);
    if (__atomic_exchange_n(&pending, 0u, __ATOMIC_ACQ_REL)) clear_wait(current_thread(), THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
}
void PaganiSensorFiles::channelState(void *, int up) {
    IOLockLock(endpointLock);
    if (owner) {
        owner->epoch = up ? pagani_adsp_channel_generation(endpoint) : 0;
        ssr_core_channel(&owner->core, owner->epoch != 0);
        owner->wake();
    }
    IOLockUnlock(endpointLock);
}
void PaganiSensorFiles::channelReceive(void *, const uint8_t *data, uint32_t length) {
    IOLockLock(endpointLock);
    if (owner && owner->epoch) {
        // Pair a coherent DSP write before its GLINK completion with the CPU reader.
        __builtin_arm_dmb(1); // OSHLD
        ssr_core_receive(&owner->core, data, length);
        owner->wake();
    }
    IOLockUnlock(endpointLock);
}

bool PaganiSensorFiles::connect() {
    IOLockLock(endpointLock);
    if (owner || __atomic_load_n(&stopping, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(endpointLock);
        return false;
    }
    owner = this;
    auto *channel = endpoint;
    IOLockUnlock(endpointLock);
    if (!channel) {
        static const PaganiAdspClient client = {channelState, channelReceive};
        const PaganiAdspChannelConfig config = {SSR_CHANNEL, SSR_INTENT_SIZE, SSR_INTENT_COUNT, 0, SSR_MESSAGE, 4};
        channel = pagani_adsp_channel_config(&config, &client, nullptr);
    }
    IOLockLock(endpointLock);
    endpoint = channel;
    // A peer may already be open, including across a driver re-match.
    epoch = pagani_adsp_channel_generation(channel);
    ssr_core_channel(&core, epoch != 0);
    IOLockUnlock(endpointLock);
    return channel != nullptr;
}

int PaganiSensorFiles::send(void *context, const uint8_t *data, uint32_t length) {
    auto *self = static_cast<PaganiSensorFiles *>(context);
    int rc = PaganiAdspDown;
    IOLockLock(endpointLock);
    if (owner == self && !__atomic_load_n(&self->stopping, __ATOMIC_ACQUIRE) &&
        __atomic_load_n(&self->core.link_changes, __ATOMIC_ACQUIRE) == self->core.seen_changes) {
        rc = pagani_adsp_send_in_generation(endpoint, self->epoch, data, length);
        if (rc == PaganiAdspOk) self->lastSend = self->epoch;
    }
    IOLockUnlock(endpointLock);
    return rc;
}

bool PaganiSensorFiles::run() {
    auto rc = memory.allocate(mapper, this);
    if (rc == kIOReturnSuccess) bounce = static_cast<uint8_t *>(IOMallocData(SSR_BOUNCE));
    if (bounce) {
        ops = {this,
            [](void *) -> uint64_t { uint64_t ns; absolutetime_to_nanoseconds(mach_absolute_time(), &ns); return ns / 1000000; },
            send,
            [](void *c, uint32_t ms) { static_cast<PaganiSensorFiles *>(c)->wait(ms); },
            [](void *, const char *msg) { IOLog("%s\n", msg); },
            [](void *) { __builtin_arm_dmb(2); }, // OSHST
            nullptr, // DMA mapping is ready before registering the channel.
            [](void *c, uint64_t *size) { return static_cast<PaganiSensorFiles *>(c)->pack.size(size); },
            [](void *c, uint64_t off, void *out, uint32_t len) { return static_cast<PaganiSensorFiles *>(c)->pack.read(off, out, len); },
            [](void *c, uint32_t size) {
                auto *self = static_cast<PaganiSensorFiles *>(c);
                if (self->table) return static_cast<void *>(nullptr);
                self->tableBytes = size;
                return self->table = IOMallocData(size);
            }
        };
        const SsrConfig config = {static_cast<uint8_t *>(memory.buffer->getBytesNoCopy()), memory.address,
                                  SSR_ARENA_BYTES, bounce, 4242, SSR_CONTEXT_BANK, 1};
        ssr_core_init(&core, &ops, &config);
        core.keep_dma_until_completion = 1;
        if (connect()) {
            while (!__atomic_load_n(&stopping, __ATOMIC_ACQUIRE) && ssr_core_step(&core)) {}
        } else IOLog("PaganiSensorFiles: FastRPC channel unavailable\n");
    } else IOLog("PaganiSensorFiles: DMA or bounce buffer allocation failed (0x%x)\n", rc);

    pack.release();
    if (table) IOFreeData(table, tableBytes);
    if (bounce) IOFreeData(bounce, SSR_BOUNCE);
    // The DSP can retain a heap mapping or an outstanding next2 until the
    // session closes. Never recycle that IOVA to a new arena during this epoch.
    while (lastSend && pagani_adsp_channel_generation(endpoint) == lastSend) wait(1000);
    rc = memory.release(mapper);
    if (rc != kIOReturnSuccess) {
        IOLog("PaganiSensorFiles: retaining DMA buffer and mapper after teardown failure (0x%x)\n", rc);
        return false;
    }
    IOLockLock(endpointLock);
    if (owner == this) owner = nullptr;
    IOLockUnlock(endpointLock);
    return true;
}

void PaganiSensorFiles::threadMain(void *context, wait_result_t) {
    auto *self = static_cast<PaganiSensorFiles *>(context);
    thread_set_thread_name(current_thread(), "pagani-sensor-files");
    if (self->run()) {
        OSSafeReleaseNULL(self->mapper);
        self->release();
    }
    thread_terminate(current_thread());
}

bool PaganiSensorFiles::start(IOService *provider) {
    auto *domain = OSDynamicCast(IOMapper, provider);
    unsigned enabled = 0;
    if (!PE_parse_boot_argn("pagani-adsp", &enabled, sizeof(enabled)) || enabled != 1 ||
        !bindSensorDomain(domain, this) || !initLock() || !IOService::start(provider)) return false;
    mapper = domain;
    mapper->retain();
    retain();
    thread_t worker;
    if (kernel_thread_start(threadMain, this, &worker) != KERN_SUCCESS) {
        OSSafeReleaseNULL(mapper);
        IOService::stop(provider);
        release();
        return false;
    }
    thread_deallocate(worker);
    return true;
}

void PaganiSensorFiles::stop(IOService *provider) {
    __atomic_store_n(&stopping, 1u, __ATOMIC_RELEASE);
    IOLockLock(endpointLock);
    if (owner == this) ssr_core_channel(&core, 0);
    IOLockUnlock(endpointLock);
    wake();
    IOService::stop(provider);
}
