// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "TouchCommModel.h"
#include "../S3910Geni.h"
extern "C" {
#include <GeniSpi.h>
}
#include <array>

struct TouchSpiModel {
    Tcm &tcm;
    uint32_t registers[0x1000 / 4] = {};
    uint8_t tx[S3910_PAYLOAD_MAX + 7] = {}, rx[sizeof tx] = {};
    geni_spi spi = {};
    explicit TouchSpiModel(Tcm &device) : tcm(device) {
        spi.se = {this, read, write, nullptr};
        spi.wrapper = {this, [](void *, uint32_t) { return 0x300a0000u; }, nullptr, nullptr};
        spi.use_dma = 1;
        spi.poll_limit = 4;
        // IOVAs intentionally differ from the CPU pointers.
        spi.dma = {this, nullptr, nullptr, nullptr, tx, rx, 0x100002000ULL, 0x100003000ULL, sizeof tx};
        registers[GENI_FW_REVISION_RO / 4] = GENI_PROTO_SPI << GENI_FW_PROTO_SHIFT;
        registers[GENI_IF_DISABLE_RO / 4] = GENI_FIFO_IF_DISABLE;
        registers[SE_HW_PARAM_0 / 4] = (32u << 24) | (16u << 16);
        assert(geni_spi_init(&spi) == 0 && spi.info.fifo_disabled);
        assert(geni_spi_setup(&spi, 0, 0) == 0 && geni_spi_set_clock(&spi, 19000000, 19200000, 0) == 0);
    }
    static uint32_t read(void *ctx, uint32_t reg) {
        auto &model = *static_cast<TouchSpiModel *>(ctx);
        assert(reg < sizeof model.registers && !(reg & 3));
        return model.registers[reg / 4];
    }
    static void write(void *ctx, uint32_t reg, uint32_t value) {
        auto &m = *static_cast<TouchSpiModel *>(ctx);
        assert(reg < sizeof m.registers && !(reg & 3));
        auto r = m.registers;
        r[reg / 4] = value;
        if (reg == SE_DMA_TX_IRQ_CLR) r[SE_DMA_TX_IRQ_STAT / 4] &= ~value;
        if (reg == SE_DMA_RX_IRQ_CLR) r[SE_DMA_RX_IRQ_STAT / 4] &= ~value;
        if (reg != SE_DMA_TX_LEN) return;
        assert(r[SE_GENI_DMA_MODE_EN / 4] & GENI_DMA_MODE_EN);
        assert(value && value <= sizeof m.tx && r[SE_SPI_TX_TRANS_LEN / 4] == value);
        assert(r[SE_DMA_TX_PTR_L / 4] == 0x2000 && r[SE_DMA_TX_PTR_H / 4] == 1);
        auto cmd = r[SE_GENI_M_CMD0 / 4];
        if (cmd == GENI_M_CMD_TX_RX << GENI_M_OPCODE_SHIFT) {
            assert(r[SE_DMA_RX_PTR_L / 4] == 0x3000 && r[SE_DMA_RX_PTR_H / 4] == 1);
            assert(r[SE_DMA_RX_LEN / 4] == value && r[SE_SPI_RX_TRANS_LEN / 4] == value);
            for (unsigned i = 0; i < value; ++i) assert(m.tx[i] == 0xff);
            assert(!Tcm::read(&m.tcm, m.rx, value));
            r[SE_DMA_RX_IRQ_STAT / 4] = GENI_DMA_DONE;
            r[SE_DMA_RX_LEN_IN / 4] = value;
        } else {
            assert(cmd == GENI_M_CMD_TX_ONLY << GENI_M_OPCODE_SHIFT);
            assert(!Tcm::write(&m.tcm, m.tx, value));
        }
        r[SE_DMA_TX_IRQ_STAT / 4] = GENI_DMA_DONE;
        r[SE_DMA_TX_LEN_IN / 4] = value;
    }
};

struct Sink {
    std::vector<std::array<uint8_t, 62>> reports;
    bool busy = false;
    static int submit(void *ctx, const uint8_t *p, size_t len) {
        auto &sink = *static_cast<Sink *>(ctx);
        if (sink.busy) return -16;
        assert(len == 62 && p[0] == 3);
        sink.reports.emplace_back();
        memcpy(sink.reports.back().data(), p, len);
        return 0;
    }
};

template<class Device, class Response>
static void exercise(Device &device, Response response, unsigned version) {
    device.startup();
    TouchSpiModel model(device);
    Sink sink;
    s3910_geni link = {};
    auto start = [&] { return s3910_geni_start(&link, &model.spi, &sink, [](unsigned) {}, Sink::submit); };
    model.spi.use_dma = 0;
    assert(start() == GENI_ERR_NOTSUP && !device.next);
    model.spi.use_dma = 1;
    model.spi.dma.size--;
    assert(start() == GENI_ERR_PARAM && !device.next);
    model.spi.dma.size++;
    assert(!start() && link.controller.version == version && link.controller.ready);
    std::vector<uint8_t> frame{S3910_CONTACTS};
    for (int i = 9; i >= 0; --i)
        frame.insert(frame.end(), {static_cast<uint8_t>(i), 1, static_cast<uint8_t>(i + 20), 0, 50, 0});
    response(0x11, frame);
    response(0x11, std::vector<uint8_t>{0});
    // GeniSpi issues two FSM resets on a DMA error. An early retry must not
    // clock the next report or overwrite its pages while either reset is pending.
    auto pos = device.next;
    uint8_t header[4];
    model.spi.snap_valid = 1;
    model.registers[SE_DMA_TX_IRQ_STAT / 4] = GENI_DMA_RESET_DONE;
    assert(link.controller.bus.read(link.controller.bus.context, header, sizeof header) == GENI_ERR_TIMEOUT);
    assert(device.next == pos && model.spi.snap_valid);
    model.registers[SE_DMA_RX_IRQ_STAT / 4] = GENI_DMA_RESET_DONE;
    assert(!s3910_geni_poll(&link, 0) && pos == device.next);
    sink.busy = true;
    assert(s3910_geni_poll(&link, 1) == -16 && link.has_pending && !model.spi.snap_valid);
    pos = device.next;
    assert(s3910_geni_poll(&link, 1) == -16 && device.next == pos);
    sink.busy = false;
    assert(!s3910_geni_poll(&link, 0) && pos == device.next);
    assert(!s3910_geni_poll(&link, 1) && sink.reports.size() == 2);
    for (unsigned id = 0; id < 10; ++id) {
        const auto down = sink.reports[0].data() + 1 + id * 6;
        const auto up = sink.reports[1].data() + 1 + id * 6;
        assert(down[0] == 7 && up[0] == 6 && down[1] == id && !memcmp(down + 1, up + 1, 5));
        assert((down[2] | down[3] << 8) == static_cast<int>((20 + id) * 32767 / 0x4c00));
    }
    assert(sink.reports[0][61] == 10 && sink.reports[1][61] == 10);
    response(0x11, frame);
    response(0x10, std::vector<uint8_t>{});
    assert(!s3910_geni_poll(&link, 1));
    sink.busy = true;
    assert(s3910_geni_poll(&link, 1) == -104 && !link.controller.ready && link.has_pending);
    sink.busy = false;
    assert(!s3910_geni_poll(&link, 0) && sink.reports[3] == sink.reports[1]);
    assert(!s3910_geni_release(&link) && sink.reports.size() == 4 && device.next == device.reads.size());
}

int main() {
    Tcm v1;
    exercise(v1, [&](uint8_t code, const auto &body) { v1.message(code, body); }, 1);
    Tcm2 v2;
    exercise(v2, [&](uint8_t code, const auto &body) { v2.response(code, body); }, 2);
    v2.checkPackets();
}
