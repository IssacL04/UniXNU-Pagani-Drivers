// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PaganiTouchController.h"
#include "Mapping.h"
#include "TouchDma.h"
#include "TouchGeniIdle.h"
#include "TouchBoard.h"
#include <PaganiPeripherals.h>
#include <Rpmh.h>
#include <libkern/c++/OSData.h>

// A failure to drain the engine or revoke an IOVA must outlive service
// termination. At most one instance can hold the physical SE and its pages.
static bool seOwned;

class PaganiGeniTouchController : public PaganiTouchController {
    OSDeclareDefaultStructors(PaganiGeniTouchController)
    IOMapper *mapper = nullptr;
    PeripheralWindow gcc, se, wrapper, rsc, cmddb, pins[6];
    TouchDmaPage tx, rx;
    geni_spi spi = {};
    uint32_t savedPins[6] = {}, savedReset = 0;
    unsigned configuredPins = 0;
    bool leased = false, exposed = false, programmed = false, quarantined = false;

    IOReturn powerOn() {
        if (!rsc.map(PAGANI_TOUCH_RSC, PAGANI_TOUCH_RSC_SIZE) ||
            !cmddb.map(PAGANI_CMD_DB, PAGANI_CMD_DB_SIZE, kIOMapReadOnly)) return kIOReturnNoMemory;
        uint32_t sample = 0;
        int rc = paganiTouchRails(cmddb.io(), rsc.io(), sample, IODelay, IOSleep, [](const char *) {},
            [](uint32_t address, const rpmh_result &result) {
                IOLog("PaganiGeniTouchController: rail 0x%x failed (TCS %u, status 0x%x)\n",
                      address, result.tcs, result.status);
            });
        return rc ? kIOReturnIOError : kIOReturnSuccess;
    }

    IOReturn setup() {
        if (!gcc.map(PAGANI_GCC_BASE, 0x60000) || !se.map(PAGANI_TOUCH_SE, 0x4000) ||
            !wrapper.map(PAGANI_TOUCH_WRAPPER, 0x1000, kIOMapReadOnly)) return kIOReturnNoMemory;
        auto clocks = gcc.io();
        unsigned hz = 0, select = 0;
        if (sm8750_touch_clock(&clocks, &hz, &select)) return kIOReturnNotReady;
        spi.se = {&se, PeripheralWindow::read, PeripheralWindow::write, PeripheralWindow::delay};
        spi.wrapper = {&wrapper, PeripheralWindow::read, PeripheralWindow::write, PeripheralWindow::delay};
        if (geni_spi_read_info(&spi) || spi.info.protocol != GENI_PROTO_SPI) return kIOReturnUnsupported;
        if (!pagani_spi_idle(&spi)) return kIOReturnBusy;
        spi.poll_limit = 20000;
        spi.poll_only = 1;
        if (spi.info.fifo_disabled) {
            IOReturn rc = tx.allocate(mapper, this, true);
            if (rc == kIOReturnSuccess) rc = rx.allocate(mapper, this, false);
            if (rc != kIOReturnSuccess) return rc;
            if (tx.address == rx.address) return kIOReturnBadArgument;
            spi.dma = {nullptr, dmaClean, dmaCleanInval, dmaInval,
                       static_cast<uint8_t *>(tx.buffer->getBytesNoCopy()),
                       static_cast<uint8_t *>(rx.buffer->getBytesNoCopy()), tx.address, rx.address, TouchDmaPage::bytes};
            spi.use_dma = 1;
            spi.poll_only = 2;
        }
        if (!pagani_spi_idle(&spi)) return kIOReturnBusy;
        programmed = true;
        if (geni_spi_init(&spi) || geni_spi_setup(&spi, 0, 0) ||
            geni_spi_set_clock(&spi, PAGANI_TOUCH_HZ, hz, select)) return kIOReturnIOError;
        if (spi.use_dma) {
            PeripheralWindow::write(&se, SE_DMA_TX_IRQ_EN_SET, GENI_DMA_RESET_DONE);
            PeripheralWindow::write(&se, SE_DMA_RX_IRQ_EN_SET, GENI_DMA_RESET_DONE);
        }
        auto serial = se.io();
        uint32_t timing = 0;
        if (sm8750_spi_timing(&serial, PAGANI_TOUCH_CS_DELAY, PAGANI_TOUCH_WORD_DELAY, &timing))
            return kIOReturnIOError;
        IOReturn rc = powerOn();
        if (rc != kIOReturnSuccess) return rc;
        return paganiResetTouchPanel(pins, savedPins, savedReset, configuredPins, IOSleep, [](unsigned) {})
            ? kIOReturnNoMemory : kIOReturnSuccess;
    }

    void quarantine() {
        quarantined = true;
        retain();
        IOLog("PaganiGeniTouchController: retaining SE, IOVAs and wired pages after failed DMA teardown\n");
    }

    void releaseHardware() {
        if (!leased || quarantined) return;
        if (exposed && !pagani_spi_drained(&spi)) {
            quarantine();
            return;
        }
        if (programmed) PeripheralWindow::write(&se, SE_IRQ_EN, 0);
        if (rx.release(mapper) != kIOReturnSuccess || tx.release(mapper) != kIOReturnSuccess) {
            quarantine();
            return;
        }
        paganiRestoreTouchPins(pins, savedPins, savedReset, configuredPins);
        cmddb.release();
        rsc.release();
        wrapper.release();
        se.release();
        gcc.release();
        spi = {};
        exposed = programmed = leased = false;
        __atomic_store_n(&seOwned, false, __ATOMIC_RELEASE);
    }

    bool handleOpen(IOService *client, IOOptionBits options, void *arg) override {
        if (quarantined || !PaganiTouchController::handleOpen(client, options, arg)) return false;
        bool expected = false;
        if (__atomic_compare_exchange_n(&seOwned, &expected, true, false, __ATOMIC_ACQUIRE, __ATOMIC_RELAXED)) {
            leased = true;
            IOReturn rc = setup();
            if (rc == kIOReturnSuccess) return true;
            IOLog("PaganiGeniTouchController: SPI setup failed (0x%x)\n", rc);
            releaseHardware();
        }
        PaganiTouchController::handleClose(client, options);
        return false;
    }

    void handleClose(IOService *client, IOOptionBits options) override {
        if (PaganiTouchController::handleIsOpen(client)) releaseHardware();
        PaganiTouchController::handleClose(client, options);
    }

public:
    bool start(IOService *provider) override {
        auto domain = OSDynamicCast(IOMapper, provider);
        auto nub = domain ? domain->getProvider() : nullptr;
        if (!nub || strcmp(nub->getName(), "qup1-dma") || domain->getPageSize() != TouchDmaPage::bytes) return false;
        auto route = OSDynamicCast(OSData, nub->getProperty("iommus"));
        if (!route || route->getLength() != 3 * sizeof(uint32_t)) return false;
        const uint64_t aperture[] = {PAGANI_TOUCH_IOVA_BASE, PAGANI_TOUCH_IOVA_BYTES};
        auto geometry = OSDynamicCast(OSData, nub->getProperty("qcom,iommu-geometry"));
        if (!geometry || !geometry->isEqualTo(aperture, sizeof aperture)) return false;
        uint32_t cells[3];
        memcpy(cells, route->getBytesNoCopy(), sizeof cells);
        if (!cells[0] || cells[1] != PAGANI_TOUCH_SMMU_SID || cells[2]) return false;
        IORegistryEntry *smmu = IORegistryEntry::fromPath("IODeviceTree:/arm-io/apps-smmu");
        auto handle = smmu ? OSDynamicCast(OSData, smmu->getProperty("phandle")) : nullptr;
        bool matches = handle && handle->isEqualTo(cells, sizeof cells[0]);
        OSSafeReleaseNULL(smmu);
        if (!matches) return false;
        IORegistryEntry *engine = IORegistryEntry::fromPath("IODeviceTree:/arm-io/qup1-spi4");
        auto parent = engine ? OSDynamicCast(OSData, engine->getProperty("iommu-parent")) : nullptr;
        auto id = OSDynamicCast(OSData, domain->getProperty(gIOMapperIDKey));
        // DMA requests name this controller as their device. Give it SE4's
        // native mapper identity so XNU can resolve that same shared domain.
        bool bound = parent && parent->getLength() == sizeof(uint32_t) && id && id->isEqualTo(parent)
                     && setProperty("iommu-parent", parent);
        OSSafeReleaseNULL(engine);
        if (!bound) return false;
        if (!PaganiTouchController::start(provider)) return false;
        domain->retain();
        mapper = domain;
        registerService();
        return true;
    }

    geni_spi *touchEngine() override {
        if (!leased || quarantined) return nullptr;
        exposed = true;
        return &spi;
    }

    bool touchAttentionAsserted() override {
        return leased && !quarantined && !(PeripheralWindow::read(&pins[5], 4) & 1);
    }

    void free() override {
        OSSafeReleaseNULL(mapper);
        PaganiTouchController::free();
    }
};

OSDefineMetaClassAndStructors(PaganiGeniTouchController, PaganiTouchController)
