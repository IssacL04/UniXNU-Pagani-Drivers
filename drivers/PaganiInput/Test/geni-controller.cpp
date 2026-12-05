// SPDX-License-Identifier: BSD-2-Clause-Patent
// Run the production controller lifecycle with modeled IOKit resources and MMIO.
#include <array>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <PaganiPeripherals.h>
extern "C" {
#include <GeniSpi.h>
}

using IOReturn = int;
using IODirection = unsigned;
using IOOptionBits = unsigned;
enum { kIOReturnSuccess, kIOReturnNotAligned, kIOReturnBadArgument, kIOReturnNoMemory,
       kIOReturnNotFound, kIOReturnIOError, kIOReturnNotReady, kIOReturnUnsupported, kIOReturnBusy };
enum { kIODirectionOut = 1, kIODirectionIn = 2, kIOMemoryMapperNone = 16, kIOMapReadOnly = 32,
       kIODMAMapReadAccess = 1, kIODMAMapWriteAccess = 2, kernel_task = 1 };
#define OSDeclareAbstractStructors(t)
#define OSDeclareDefaultStructors(t)
#define OSDefineMetaClassAndStructors(t, base)
#define OSDynamicCast(t, obj) dynamic_cast<t *>(obj)
#define OSSafeReleaseNULL(obj) do { if (obj) { (obj)->release(); (obj) = nullptr; } } while (0)
#define IOLog(...) std::fprintf(stderr, __VA_ARGS__)

struct Object {
    unsigned refs = 1;
    virtual ~Object() = default;
    void retain() { ++refs; }
    void release() { assert(refs); if (--refs == 0) delete this; }
};
struct OSData : Object {
    uint32_t cells[4] = {17, 0xa3, 0};
    size_t size = 12;
    size_t getLength() { return size; }
    void *getBytesNoCopy() { return cells; }
    bool isEqualTo(const void *value, size_t n) { return size == n && !memcmp(cells, value, n); }
    bool isEqualTo(OSData *other) { return other && isEqualTo(other->cells, other->size); }
};
static const char *gIOMapperIDKey = "IOMapperID";
struct IORegistryEntry : Object {
    OSData data, geometry, mapperID;
    OSData *iommuParent = nullptr;
    Object *getProperty(const char *name) {
        if (!strcmp(name, "iommu-parent")) return iommuParent;
        if (!strcmp(name, gIOMapperIDKey)) return &mapperID;
        return !strcmp(name, "qcom,iommu-geometry") ? &geometry : &data;
    }
    bool setProperty(const char *name, OSData *obj) {
        assert(!strcmp(name, "iommu-parent")); iommuParent = obj; return true;
    }
    static IORegistryEntry *fromPath(const char *path) {
        static IORegistryEntry smmu, engine;
        if (!strcmp(path, "IODeviceTree:/arm-io/qup1-spi4")) {
            engine.mapperID.size = 4; engine.mapperID.cells[0] = 42;
            engine.iommuParent = &engine.mapperID; engine.retain(); return &engine;
        }
        assert(!strcmp(path, "IODeviceTree:/arm-io/apps-smmu"));
        smmu.data.size = 4;
        smmu.retain();
        return &smmu;
    }
};
struct IOService : IORegistryEntry {
    IOService *parent = nullptr, *owner = nullptr;
    const char *name = "qup1-dma";
    bool published = false;
    IOService *getProvider() { return parent; }
    const char *getName() { return name; }
    virtual bool start(IOService *p) { parent = p; return true; }
    virtual void free() {}
    virtual bool handleOpen(IOService *c, IOOptionBits, void *) {
        if (owner) return false;
        owner = c;
        return true;
    }
    virtual void handleClose(IOService *c, IOOptionBits) { if (owner == c) owner = nullptr; }
    bool handleIsOpen(IOService *c) { return c == owner; }
    bool open(IOService *c) { return handleOpen(c, 0, nullptr); }
    void close(IOService *c) { handleClose(c, 0); }
    void registerService() { published = true; }
};
static unsigned buffers;
struct IOBufferMemoryDescriptor : Object {
    alignas(4096) unsigned char page[4096];
    IODirection direction;
    bool wired = false;
    explicit IOBufferMemoryDescriptor(IODirection d) : direction(d) { ++buffers; }
    ~IOBufferMemoryDescriptor() override { assert(!wired); --buffers; }
    static IOBufferMemoryDescriptor *inTaskWithOptions(int, IOOptionBits opts, size_t len, size_t alignment) {
        assert((opts & kIOMemoryMapperNone) && len == 4096 && alignment == len);
        return new IOBufferMemoryDescriptor(opts & ~kIOMemoryMapperNone);
    }
    IOReturn prepare(IODirection dir) { assert(!wired && dir == direction); wired = true; return 0; }
    IOReturn complete() { assert(wired); wired = false; return 0; }
    void *getBytesNoCopy() { return page; }
};
struct IODMAMapSpecification { uint64_t alignment; IOService *device; unsigned numAddressBits; };
struct IOMapper : IOService {
    size_t pageSize = 4096;
    bool failRx = false, outside = false, failUnmap = false;
    std::map<uint64_t, IOBufferMemoryDescriptor *> pages;
    size_t getPageSize() { return pageSize; }
    IOReturn iovmMapMemory(IOBufferMemoryDescriptor *b, size_t off, size_t bytes, unsigned access,
                           IODMAMapSpecification *spec, void *cmd, void *list, uint64_t *addr, uint64_t *len) {
        assert(!off && bytes == 4096 && !cmd && !list && b->wired && spec->alignment == bytes && spec->device && spec->numAddressBits == 32);
        assert(mapperID.isEqualTo(spec->device->iommuParent));
        bool tx = b->direction == kIODirectionOut;
        assert(access == (tx ? kIODMAMapReadAccess : (kIODMAMapReadAccess | kIODMAMapWriteAccess)));
        if (!tx && failRx) return kIOReturnNoMemory;
        *addr = tx ? 0x40002000ULL : 0x40008000ULL;
        if (outside) *addr = PAGANI_TOUCH_IOVA_BASE + PAGANI_TOUCH_IOVA_BYTES;
        *len = bytes;
        assert(pages.emplace(*addr, b).second);
        return 0;
    }
    IOReturn iovmUnmapMemory(IOBufferMemoryDescriptor *b, void *, uint64_t addr, uint64_t len) {
        assert(len == 4096 && pages.at(addr) == b && b->wired);
        if (failUnmap) return kIOReturnIOError;
        pages.erase(addr);
        return 0;
    }
};

static std::map<uint64_t, std::map<unsigned, uint32_t>> registers;
static std::set<uint64_t> windows;
static uint64_t failMap;
static unsigned elapsedUs;
struct peripheral_io { uint64_t base; };
struct PeripheralWindow {
    uint64_t base = 0;
    bool map(uint64_t address, unsigned, unsigned = 0) {
        assert(address != PAGANI_TOUCH_SMMU && !base);
        if (address == failMap) return false;
        assert(windows.insert(address).second);
        base = address;
        return true;
    }
    void release() { if (base) { assert(windows.erase(base)); base = 0; } }
    peripheral_io io() { return {base}; }
    static uint32_t read(void *ctx, uint32_t reg) { return registers[static_cast<PeripheralWindow *>(ctx)->base][reg]; }
    static void write(void *ctx, uint32_t reg, uint32_t value) {
        registers[static_cast<PeripheralWindow *>(ctx)->base][reg] = value;
    }
    static void delay(void *, unsigned us) { elapsedUs += us; }
};
static int sm8750_touch_clock(peripheral_io *, unsigned *hz, unsigned *sel) { *hz = 19200000; *sel = 0; return 0; }
static int sm8750_spi_timing(peripheral_io *, unsigned, unsigned, uint32_t *) { return 0; }
struct rpmh_result { unsigned tcs, status; };
static int rpmh_vrm_address(const peripheral_io *, unsigned, const char *name, uint32_t *addr) {
    *addr = !strcmp(name, PAGANI_TOUCH_VDD) ? PAGANI_TOUCH_VDD_VRM : PAGANI_TOUCH_VCC_VRM;
    return 0;
}
static int sm8750_rpmh_vrm_enable(const peripheral_io *, uint32_t addr, unsigned mv, rpmh_result *) {
    assert((addr == PAGANI_TOUCH_VDD_VRM && mv == 1800) || (addr == PAGANI_TOUCH_VCC_VRM && mv == 3100));
    return 0;
}
static void IOSleep(unsigned) {}
static void IODelay(unsigned) {}
static void dmaClean(void *, void *, size_t) {}
static void dmaCleanInval(void *, void *, size_t) {}
static void dmaInval(void *, void *, size_t) {}

#include "PaganiGeniTouchController.cpp"

int main(int argc, char **argv) {
    assert(argc == 2);
    std::string mode(argv[1]);
    IOService nub, client, stranger;
    IOMapper mapper;
    mapper.parent = &nub;
    PaganiGeniTouchController driver;
    assert(!driver.start(&nub));
    nub.data.cells[0]++;
    assert(!driver.start(&mapper) && !driver.published);
    nub.data.cells[0]--;
    nub.data.cells[1]--;
    assert(!driver.start(&mapper));
    nub.data.cells[1]++;
    assert(!driver.start(&mapper));
    uint64_t geometry[] = {PAGANI_TOUCH_IOVA_BASE, PAGANI_TOUCH_IOVA_BYTES};
    memcpy(nub.geometry.cells, geometry, sizeof geometry);
    nub.geometry.size = sizeof geometry;
    mapper.mapperID.size = 4;
    assert(!driver.start(&mapper));
    mapper.mapperID.cells[0] = 42;
    assert(driver.start(&mapper) && driver.published && !driver.touchEngine());

    auto &se = registers[PAGANI_TOUCH_SE];
    se[GENI_FW_REVISION_RO] = GENI_PROTO_SPI << GENI_FW_PROTO_SHIFT;
    se[GENI_IF_DISABLE_RO] = GENI_FIFO_IF_DISABLE;
    se[SE_HW_PARAM_0] = (32u << 24) | (16u << 16);
    registers[PAGANI_TOUCH_WRAPPER][QUPV3_HW_VER_REG] = 0x300a0000;
    se[PaganiDmaDebug] = PaganiDmaActive;
    assert(!driver.open(&client) && !buffers && windows.empty());
    se[PaganiDmaDebug] = 0;
    mapper.failRx = true;
    assert(!driver.open(&client) && !buffers && mapper.pages.empty() && windows.empty());
    mapper.failRx = false;
    mapper.outside = true;
    assert(!driver.open(&client) && !buffers && mapper.pages.empty() && windows.empty());
    mapper.outside = false;
    failMap = PAGANI_TLMM_GPIO(PAGANI_TOUCH_ATTN);
    assert(!driver.open(&client) && !buffers && mapper.pages.empty() && windows.empty());
    failMap = 0;
    assert(driver.open(&client));
    auto spi = driver.touchEngine();
    assert(spi && spi->use_dma && spi->dma.tx_phys == 0x40002000ULL && spi->dma.rx_phys == 0x40008000ULL);
    assert(spi->cur_speed_hz == PAGANI_TOUCH_HZ && mapper.pages.size() == 2 && buffers == 2);
    assert(driver.touchAttentionAsserted());
    registers[PAGANI_TLMM_GPIO(PAGANI_TOUCH_ATTN)][4] = 1;
    assert(!driver.touchAttentionAsserted() && !driver.open(&stranger));
    driver.close(&stranger);
    assert(driver.owner == &client && mapper.pages.size() == 2);

    if (mode == "busy") se[PaganiDmaDebug] = 1;
    else if (mode == "reset") { spi->snap_valid = 1; se[SE_DMA_TX_IRQ_STAT] = GENI_DMA_RESET_DONE; }
    else if (mode == "unmap") mapper.failUnmap = true;
    else if (mode == "recovered") {
        spi->snap_valid = 1;
        se[SE_DMA_TX_IRQ_STAT] = se[SE_DMA_RX_IRQ_STAT] = GENI_DMA_RESET_DONE;
    } else assert(mode == "clean");
    driver.close(&client);
    assert(!driver.owner && !driver.touchEngine());
    if (mode == "clean" || mode == "recovered") {
        assert(windows.empty() && mapper.pages.empty() && !buffers);
        assert(registers[PAGANI_TLMM_GPIO(PAGANI_TOUCH_RESET)][0] == 0);
        assert(registers[PAGANI_TLMM_GPIO(PAGANI_TOUCH_RESET)][4] == 0);
        assert(driver.open(&client));
        driver.close(&client);
        driver.free();
        assert(mapper.refs == 1 && !buffers);
    } else {
        assert(buffers == 2 && mapper.pages.size() == 2 && !windows.empty() && driver.refs == 2);
        assert(!driver.open(&client));
        PaganiGeniTouchController next;
        assert(next.start(&mapper) && !next.open(&client));
        if (mode != "unmap") assert(elapsedUs >= 100000);
    }
}
