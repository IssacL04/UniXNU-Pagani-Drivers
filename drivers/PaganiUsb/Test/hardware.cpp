// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../UsbHardware.h"
#include <cassert>
#include <map>
#include <cstdio>
static unsigned waits;
static void IOSleep(unsigned) { ++waits; }
#include "AppsSmmuLock.h"
using namespace paganiusb;
struct Model {
    std::map<uint64_t,uint32_t> regs;
    uint64_t refused = ~0ull;
    unsigned coreReads = 0;
    bool clocked = false, stuckReset = false;
    static uint64_t key(Window w,uint32_t r) { return uint64_t(w) << 32 | r; }
    static uint32_t read(void *p,Window w,uint32_t r) {
        auto &m = *static_cast<Model *>(p);
        if (w == Core || w == Phy || w == Scratch) { assert(m.clocked); if (w == Core) ++m.coreReads; }
        return m.regs[key(w,r)];
    }
    static void write(void *p,Window w,uint32_t r,uint32_t v) {
        auto &m = *static_cast<Model *>(p);
        if (key(w,r) == m.refused) return;
        if (w == Gcc && (r == 0x50018 || r == 0x39004) && !(v & 1)) v |= 1u << 31;
        if (w == Gcc && (r == 0x39030 || r == 0x39048)) v &= ~1u;
        if (w == Gcc && (r == 0x39018 || r == 0x39090 || r == 0x3908c || r == 0x3902c || r == 0x39028)) v &= ~(1u << 31);
        if (w == Core && r == 0x704 && !m.stuckReset) v &= ~(1u << 30);
        m.regs[key(w,r)] = v;
    }
    static void delay(unsigned) {}
    Io io() { return {this,read,write,delay}; }
};
#include "../UsbLogHold.h"
static unsigned holdWaits;
static volatile uint32_t holdWord;
static void holdSleep(unsigned ms) {
    assert(ms == (holdWaits % 2 ? 1000u : 3500u));
    assert(bool(holdWord & (1u << 7)) == bool(holdWaits % 2));
    ++holdWaits;
}
int main() {
    static_assert(smmuFaults(0x400) == 0 && smmuFaults(0x402) == 2 && smmuFaults(0xc0000480) == 0xc0000080);
    static_assert(dstsState(0x83f698) == dstsState(0x82f1a8));
    for (unsigned bit = 0; bit < 32; ++bit)
        assert(dstsState(1u << bit) == (bit >= 3 && bit <= 16 ? 0 : 1u << bit));
    CableState cable;
    assert(!cable.update(-1) && cable.connected == -1);
    assert(!cable.update(1) && !cable.update(1));
    assert(cable.update(1) && cable.connected == 1);
    // IO9's isolated absent/undervoltage samples must not tear down an active bus.
    for (int value : {1,0,1,0,0,1,-1,1}) assert(!cable.update(value) && cable.connected == 1);
    assert(!cable.update(0) && !cable.update(0));
    assert(!cable.update(-1));
    assert(!cable.update(0) && !cable.update(0));
    assert(cable.update(0) && cable.connected == 0);
    for (int value : {0,-1,0,1,0,1,-1,1,0}) assert(!cable.update(value) && cable.connected == 0);
    assert(!cable.update(1) && !cable.update(1));
    assert(cable.update(1) && cable.connected == 1 && !cable.update(1));
    CableState absent;
    assert(!absent.update(0) && !absent.update(0));
    assert(absent.update(0) && absent.connected == 0);
    holdWord = 1u << 3;
    { LogHold hold(holdWord, holdSleep, 0); hold.begin(); }
    assert(!holdWaits && holdWord == (1u << 3));
    { LogHold hold(holdWord, holdSleep, 3000); hold.begin(); hold.begin(); assert(holdWord == ((1u << 3) | (1u << 7))); }
    assert(holdWaits == 4 && holdWord == (1u << 3));
    Model m;
    assert(clocks(m.io())); assert(!m.coreReads);
    m.clocked = true;
    assert(phy(m.io()));
    assert((m.regs[Model::key(Phy,0x54)] & 0x77) == 0x63);
    assert(!(m.regs[Model::key(Phy,0x50)] & 2));
    assert((m.regs[Model::key(Scratch,0x808)] & 0x109) == 9);
    assert(!core(m.io()));
    m.regs[Model::key(Core,0x120)] = 0x33313000;
    assert(core(m.io()));
    assert((m.regs[Model::key(Core,0x110)] & 0x3800) == 0x2000);
    vbus(m.io(),true); assert(m.regs[Model::key(Scratch,0x810)] & (1u << 20));
    vbus(m.io(),false); assert(!(m.regs[Model::key(Scratch,0x810)] & (1u << 20)));
    m.stuckReset = true; assert(!core(m.io()));
    Model bad; bad.refused = Model::key(Gcc,0x39018); assert(!clocks(bad.io())); assert(!bad.coreReads);
    m.refused = Model::key(Phy,0x50); assert(!phy(m.io()));
    std::map<uint32_t,uint32_t> smmu = {{0x20,(1u << 30)|8u},{0x24,8},{0x28,(1u << 12)|0x222}};
    auto read = [&](uint32_t r) { return smmu[r]; };
    auto p = smmuPlan(read); assert(p.slot == 0 && p.bank == 6 && p.pages == 2);
    smmu[0x800] = 0x80000060; smmu[0xc00] = 6;
    p = smmuPlan(read); assert(p.slot == 1 && p.bank == 5);
    smmu[(2+5)*4096] = 1;
    p = smmuPlan(read); assert(p.bank == 4);
    smmu[0x804] = 0x80000040; smmu[0xc04] = 0;
    p = smmuPlan(read); assert(p.slot == 1 && p.bank == 4);
    smmu[0x808] = 0x80000040;
    p = smmuPlan(read); assert(p.slot == 1 && p.bank == 4 && p.matches == 2 && !p.error);
    smmu[0x808] = 0; smmu[0x804] |= 1u << 16;
    p = smmuPlan(read); assert(p.slot == ~0u && p.error == 5 && p.reg == 0x804 && p.value == 0x80010040);
    smmu[0x804] = 0; smmu[0x28] = 0x1000;
    p = smmuPlan(read); assert(p.bank == ~0u && p.error == 3 && p.reg == 0x28 && p.value == 0x1000);
    // PKX110 mode-7 capture: 36-bit IAS/OAS/UBS, 128 global pages, 83 banks.
    static_assert(dmaLimit == 0x1000000000ull && (smmuTcr2 & 7u) == 1u);
    smmu = {{0x20,0x4c017e84},{0x24,0x60000053},{0x28,0x5111},
            {0x800,0x80000060},{0xc00,0}};
    p = smmuPlan(read); assert(p.slot == 1 && p.bank == 81 && p.pages == 128 && !p.error);
    smmu[(128+81)*4096] = 1;
    p = smmuPlan(read); assert(p.bank == 80);
    for (unsigned shift : {0u,4u,8u}) {
        smmu[0x28] = 0x5111 & ~(15u << shift);
        p = smmuPlan(read); assert(p.bank == ~0u && p.error == 3 && p.other == shift);
    }
    smmu[0x28] = 0x5111; smmu[0xc00] = 83;
    p = smmuPlan(read); assert(p.error == 4 && p.reg == 0xc00 && p.value == 83 && p.other == 0x80000060);
    smmu[0xc00] = 0; smmu[0x20] &= ~(1u << 30);
    p = smmuPlan(read); assert(p.error == 1 && p.reg == 0x20 && p.other == 0x5111);
    smmu[0x20] |= 1u << 30; smmu[0x24] |= 1u << 31;
    p = smmuPlan(read); assert(p.error == 2 && p.reg == 0x24);
    smmu = {{0x20,(1u << 30)|2u},{0x24,2},{0x28,0x5111},
            {0x800,0x80000060},{0x804,0x80000061}};
    p = smmuPlan(read); assert(p.error == 7 && p.slot == ~0u && p.bank == ~0u);
    smmu[0x804] = 0;
    p = smmuPlan(read); assert(p.error == 8 && p.bank == ~0u);
    // Phone p6/r814/v80000040/x5: duplicate exact USB routes; UFS and a shared old bank must survive takeover.
    smmu = {{0x20,0x4c017e84},{0x24,0x60000053},{0x28,0x5111},
            {0x800,0x80000060},{0xc00,0},{0x810,0x80000040},{0xc10,5},
            {0x814,0x80000040},{0xc14,5},{0x818,0x80000041},{0xc18,5},
            {(128+5)*4096,1},{0xa00,0x80000040}};
    auto before = smmu;
    auto safeRead = [&](uint32_t r) { auto it = smmu.find(r); return it == smmu.end() ? 0u : it->second; };
    p = smmuPlan(safeRead); assert(!p.error && p.slot == 4 && p.matches == 2 && p.groups == 128 && p.bank == 81);
    unsigned writes = 0;
    auto write = [&](uint32_t r,uint32_t v) { ++writes; assert((r == 0x810 || r == 0x814) && v == 0); smmu[r] = v; };
    assert(smmuDetachUsb(p,safeRead,write) && writes == 2);
    before[0x810] = before[0x814] = 0; assert(smmu == before);
    smmu[0x810] = smmu[0x814] = 0x80000040;
    writes = 0;
    assert(!smmuDetachUsb(p,safeRead,[&](uint32_t,uint32_t) { ++writes; }) && writes == 1);
    smmu[0x818] = 0x80010040; p = smmuPlan(safeRead); assert(p.error == 5);
    writes = 0; assert(!smmuDetachUsb(p,safeRead,write) && !writes);
    { AppsSmmuLock first; assert(first.ready()); AppsSmmuLock second; assert(!second.ready() && waits == 2000); }
    { AppsSmmuLock next; assert(next.ready()); }
    assert(!sm8750_apps_smmu_busy);
    puts("PASS: USB cable debounce/read failures, clocks, PHY, reset failure, VBUS, SMMU ownership and shared lock");
}
