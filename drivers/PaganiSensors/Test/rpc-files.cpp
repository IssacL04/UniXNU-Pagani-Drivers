// SPDX-License-Identifier: BSD-2-Clause-Patent
// Execute the Darwin worker against a modeled mapper, vnode and GLINK peer.
#include <algorithm>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <vector>
#include "../SensorsRpc.h"
#include "../../PaganiAdsp/PaganiAdsp.h"

using IOOptionBits = unsigned;
using IOReturn = int;
enum { kIOReturnSuccess, kIOReturnBadArgument, kIOReturnNoMemory, kIOReturnNotAligned };
enum { kernel_task, kIODirectionInOut = 3, kIOMemoryMapperNone = 4, kIODMAMapReadAccess = 1, kIODMAMapWriteAccess = 2 };
struct Ref {
    int refs = 1;
    virtual ~Ref() = default;
    void retain() { ++refs; }
    virtual void release() { assert(refs > 0); --refs; }
};
#define OSSafeReleaseNULL(p) do { if (p) (p)->release(); (p) = nullptr; } while (0)
#define OSDynamicCast(t, obj) dynamic_cast<t *>(obj)
#define OSDeclareDefaultStructors(t)
#define OSDefineMetaClassAndStructors(t, base)
#define __builtin_arm_dmb(n) __atomic_thread_fence(__ATOMIC_SEQ_CST)
struct OSData : Ref {
    std::vector<uint32_t> words;
    size_t getLength() const { return words.size() * sizeof(uint32_t); }
    const void *getBytesNoCopy() const { return words.data(); }
    bool isEqualTo(const void *p, size_t n) const { return n == getLength() && !memcmp(p, words.data(), n); }
    bool isEqualTo(const OSData *other) const { return other && words == other->words; }
};
static OSData routes, bank, handle, coherent, domainID, publishedID;
static const char *gIOMapperIDKey = "IOMapperID";
struct IORegistryEntry : Ref {
    OSData *iommuParent = nullptr;
    static IORegistryEntry *fromPath(const char *);
    virtual const char *getName() const { return "adsp-sensor-dma"; }
    Ref *getProperty(const char *s) {
        if (!strcmp(s, "iommus")) return &routes;
        if (!strcmp(s, "phandle")) return &handle;
        if (!strcmp(s, "AAPL,phandle")) return &domainID;
        if (!strcmp(s, gIOMapperIDKey)) return &publishedID;
        if (!strcmp(s, "qcom,fastrpc-context-bank")) return &bank;
        return !strcmp(s, "dma-coherent") ? &coherent : nullptr;
    }
    bool setProperty(const char *key, OSData *value) {
        assert(!strcmp(key, "iommu-parent")); iommuParent = value; return true;
    }
};
static IORegistryEntry smmu;
IORegistryEntry *IORegistryEntry::fromPath(const char *s) {
    assert(!strcmp(s, "IODeviceTree:/arm-io/apps-smmu"));
    smmu.retain();
    return &smmu;
}
struct IOService : IORegistryEntry {
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
};
static IOService nub;
static bool mapped, prepared, failUnmap;
static unsigned releases;
struct IOBufferMemoryDescriptor {
    void *data;
    static IOBufferMemoryDescriptor *inTaskWithOptions(int, unsigned, size_t n, unsigned align) {
        assert(n == SSR_ARENA_BYTES && align == 4096);
        return new IOBufferMemoryDescriptor{std::aligned_alloc(align, n)};
    }
    void *getBytesNoCopy() const { return data; }
    int prepare(int) { assert(!prepared); prepared = true; return 0; }
    int complete(int) { assert(prepared && !mapped); prepared = false; return 0; }
    void release() { assert(!prepared); ++releases; std::free(data); delete this; }
};
struct IODMAMapSpecification { IOService *device; unsigned alignment, numAddressBits; };
struct IOMapper : IOService {
    uint64_t base = 0x52000000, length = SSR_ARENA_BYTES;
    IOService *getProvider() { return &nub; }
    int getPageSize() { return 4096; }
    int iovmMapMemory(IOBufferMemoryDescriptor *, unsigned offset, unsigned size, unsigned flags,
                      IODMAMapSpecification *spec, void *, void *, uint64_t *addr, uint64_t *len) {
        assert(prepared && !mapped && !offset && size == SSR_ARENA_BYTES && flags == 3);
        assert(spec->device && spec->alignment == 4096 && spec->numAddressBits == 32);
        if (spec->device != &nub) assert(publishedID.isEqualTo(spec->device->iommuParent));
        mapped = true; *addr = base; *len = length; return 0;
    }
    int iovmUnmapMemory(IOBufferMemoryDescriptor *, void *, uint64_t addr, uint64_t len) {
        assert(addr == base && len == length && mapped && prepared);
        if (failUnmap) return 1;
        mapped = false; return 0;
    }
};

static std::vector<char> contents;
static size_t liveBytes;
static bool fileReady = true, regular = true, stalled;
static int opens, closes;
enum { FREAD = 1, FNONBLOCK = 2, O_NOFOLLOW_ANY = 4, VNODE_LOOKUP_NOFOLLOW_ANY, UIO_READ, UIO_SYSSPACE };
using vnode_t = void *;
using vfs_context_t = void *;
#define NULLVP nullptr
struct vnode_attr { size_t va_data_size; };
#define VATTR_INIT(a) (*(a) = {})
#define VATTR_WANTED(a, field) ((void)(a))
#define VATTR_IS_SUPPORTED(a, field) (true)
static vnode_t vfs_rootvnode() { return &contents; }
static void vnode_put(vnode_t) {}
static vfs_context_t vfs_context_create(void *) { return &contents; }
static void vfs_context_rele(vfs_context_t) {}
static void *vfs_context_ucred(void *c) { return c; }
static void *vfs_context_proc(void *c) { return c; }
static bool vnode_isreg(vnode_t) { return regular; }
static int vnode_getattr(vnode_t, vnode_attr *a, vfs_context_t) { a->va_data_size = contents.size(); return 0; }
static int vnode_open(const char *p, int flags, int, int lookup, vnode_t *v, vfs_context_t) {
    assert(!strcmp(p, "/private/var/ngpu/sensors/pack.bin") && flags == 7 && lookup == VNODE_LOOKUP_NOFOLLOW_ANY);
    if (!fileReady) return ENOENT;
    *v = &contents; ++opens; return 0;
}
static void vnode_close(vnode_t, int, vfs_context_t) { ++closes; }
static int vn_rdwr(int op, vnode_t, char *to, int n, size_t off, int segment, int, void *, int *resid, void *) {
    assert(op == UIO_READ && segment == UIO_SYSSPACE && off + n <= contents.size());
    int got = stalled ? 0 : std::min(n, 19);
    memcpy(to, contents.data() + off, got); *resid = n - got; return 0;
}
static void *IOMallocData(size_t size) { liveBytes += size; return std::malloc(size); }
static void IOFreeData(void *p, size_t size) { assert(p && size <= liveBytes); liveBytes -= size; std::free(p); }
static void IOLog(const char *, ...) {}
struct IOLock { bool locked = false; };
static IOLock *IOLockAlloc() { return new IOLock; }
static void IOLockFree(IOLock *l) { delete l; }
static void IOLockLock(IOLock *l) { assert(!l->locked); l->locked = true; }
static void IOLockUnlock(IOLock *l) { assert(l->locked); l->locked = false; }

using thread_t = int;
using wait_result_t = int;
using event_t = void *;
enum { THREAD_UNINT, kMillisecondScale, THREAD_AWAKENED, THREAD_CONTINUE_NULL, KERN_SUCCESS = 0 };
static uint64_t now;
static unsigned delay, enabled = 1;
static void (*entry)(void *, int);
static void *argument;
static int PE_parse_boot_argn(const char *name, void *out, size_t n) {
    assert(!strcmp(name, "pagani-adsp") && n == sizeof(enabled)); memcpy(out, &enabled, n); return 1;
}
static int kernel_thread_start(void (*fn)(void *, int), void *arg, thread_t *t) {
    entry = fn; argument = arg; *t = 1; return KERN_SUCCESS;
}
static void thread_deallocate(int) {}
static int current_thread() { return 1; }
static void thread_set_thread_name(int, const char *) {}
static void thread_terminate(int) {}
static void thread_wakeup(void *) {}
static void clear_wait(int, int) {}
static void assert_wait_timeout(event_t, int, unsigned ms, int) { delay = ms; }
static void thread_block(int);
static uint64_t mach_absolute_time() { return now * 1000000; }
static void absolutetime_to_nanoseconds(uint64_t ticks, uint64_t *ns) { *ns = ticks; }

#include "../PaganiSensorFiles.cpp"

static IOMapper domain;
struct PaganiAdspChannel { uint32_t generation; };
static PaganiAdspChannel link;
static PaganiAdspClient client;
static unsigned registrations, sends;
static bool requestedStop;
PaganiAdspChannel *pagani_adsp_channel_config(const PaganiAdspChannelConfig *cfg, const PaganiAdspClient *cb, void *) {
    assert(!strcmp(cfg->name, SSR_CHANNEL) && cfg->intent_size == 385 && cfg->intent_count == SSR_INTENT_COUNT);
    ++registrations; client = *cb; return &link;
}
uint32_t pagani_adsp_channel_generation(PaganiAdspChannel *ch) { return ch ? ch->generation : 0; }
int pagani_adsp_send_in_generation(PaganiAdspChannel *ch, uint32_t gen, const void *data, uint32_t n) {
    uint64_t address;
    memcpy(&address, static_cast<const char *>(data) + 24, sizeof(address));
    assert(mapped && prepared && ch == &link && gen && gen == link.generation && n == 40);
    assert(address == ((uint64_t{4} << 32) | domain.base));
    assert(++sends == 1);
    return PaganiAdspOk;
}
static void thread_block(int) {
    now += delay;
    assert(now < 30000 && mapped && prepared);
    if (requestedStop) {
        assert(link.generation && domain.refs == 2);
        link.generation = 0;
        client.state(nullptr, 0);
    } else if (now >= 12000) {
        assert(sends == 1);
        requestedStop = true;
        static_cast<PaganiSensorFiles *>(argument)->stop(&domain);
    }
}

int main(int argc, char **argv) {
    assert(argc == 2);
    std::ifstream input(argv[1], std::ios::binary);
    contents.assign(std::istreambuf_iterator<char>(input), {});
    assert(contents.size() > SSP_HEADER);
    SensorCalibrationFile pack;
    uint64_t size;
    fileReady = false;
    assert(pack.size(&size) == SsrPackNotYet);
    fileReady = true; regular = false;
    assert(pack.size(&size) == SsrPackError);
    regular = true; stalled = true;
    assert(pack.size(&size) == SsrPackError && !liveBytes);
    stalled = false;
    assert(pack.size(&size) == SsrPackOk && size == contents.size());
    char byte;
    contents[0] = 'X';
    assert(pack.read(0, &byte, 1) == 0 && byte == 'S');
    assert(pack.read(size, &byte, 1) && pack.read(UINT64_MAX, &byte, 1));
    contents[0] = 'S'; pack.release();
    for (uint64_t bad : {uint64_t{1}, uint64_t{0xfffff000}}) {
        SensorRpcMemory mem;
        domain.base = bad;
        assert(mem.allocate(&domain, &nub) == kIOReturnBadArgument);
        failUnmap = true;
        assert(mem.release(&domain) && mapped && prepared);
        failUnmap = false;
        assert(mem.release(&domain) == kIOReturnSuccess && !mapped && !prepared);
    }
    domain.base = 0x52000000;
    handle.words = {17}; routes.words = {17, 0x1004, 0x80, 17, 0x1044, 0x20};
    bank.words = {3};
    PaganiSensorFiles service;
    assert(!service.start(&domain));
    bank.words = {4}; domainID.words = {33}; publishedID.words = {42};
    assert(!service.start(&domain));
    publishedID.words = domainID.words; enabled = 0;
    assert(!service.start(&domain));
    enabled = 1;
    for (unsigned generation : {7u, 8u}) {
        PaganiSensorFiles instance;
        link.generation = generation; now = 0; sends = 0; requestedStop = false;
        assert(instance.start(&domain)); entry(argument, 0);
        assert(requestedStop && !link.generation && sends == 1 && registrations == 1);
        assert(!mapped && !prepared && !liveBytes && domain.refs == 1 && instance.refs == 1);
        client.receive(nullptr, nullptr, 0);
    }
    assert(opens == closes && releases == 4 && smmu.refs == 1);
    puts("PASS Darwin 24 sensor file worker: pack snapshot, translated DMA, late completion timeout, stop and rematch");
}
