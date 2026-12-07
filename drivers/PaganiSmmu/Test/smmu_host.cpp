// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host regression test for PaganiSmmuCore + ArmSmmu4K against a Qualcomm MMU-500 model.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>
#include <unordered_map>

#include "PaganiSmmuCore.h"

namespace {

constexpr unsigned kNumSmrs  = 128;
constexpr unsigned kNumBanks = 112;
constexpr unsigned kNumPages = 128; // 1 << (NUMPAGENDXB=6 + 1) -> 2 * 128 * 4K = 1 MiB
constexpr size_t   kPageSize = 4096;
constexpr size_t   kRegBytes = 2 * kNumPages * kPageSize; // 0x100000

struct HostTablePool {
    uint64_t next_pa = 0x980100000ULL;
    std::vector<std::pair<uint64_t, uint64_t *>> pages;

    ~HostTablePool() {
        for (auto &kv : pages) free(kv.second);
    }

    static int allocate(void *cookie, uint64_t *physical, volatile uint64_t **mapping) {
        auto *self = static_cast<HostTablePool *>(cookie);
        void *mem = nullptr;
        if (posix_memalign(&mem, kPageSize, kPageSize) != 0 || !mem) return -1;
        memset(mem, 0, kPageSize);
        uint64_t pa = self->next_pa;
        self->next_pa += kPageSize;
        self->pages.push_back({pa, static_cast<uint64_t *>(mem)});
        *physical = pa;
        *mapping = reinterpret_cast<volatile uint64_t *>(mem);
        return 0;
    }

    static volatile uint64_t *find(void *cookie, uint64_t physical) {
        auto *self = static_cast<HostTablePool *>(cookie);
        for (auto &kv : self->pages)
            if (kv.first == physical) return reinterpret_cast<volatile uint64_t *>(kv.second);
        return nullptr;
    }

    static int overlaps(void *cookie, uint64_t physical, uint64_t bytes) {
        auto *self = static_cast<HostTablePool *>(cookie);
        uint64_t end = physical + bytes;
        for (auto &kv : self->pages)
            if (kv.first < end && physical < kv.first + kPageSize) return 1;
        return 0;
    }
};

struct Mmu500Model {
    uint32_t id0, id1, id2, scr0;
    uint32_t gfsr = 0, gfsynr0 = 0, gfsynr1 = 0;
    uint64_t gfar = 0;
    uint32_t smr[kNumSmrs]{};
    uint32_t s2cr[kNumSmrs]{};
    uint32_t cbar[kNumBanks]{};
    uint32_t cba2r[kNumBanks]{};

    struct Bank {
        uint32_t sctlr = 0, actlr = 0, resume = 0, tcr2 = 0, tcr = 0, mair0 = 0, mair1 = 0;
        uint32_t fsr = 0, fsynr0 = 0, frsynra = 0;
        uint64_t ttbr0 = 0, ttbr1 = 0, far = 0;
    } cb[kNumBanks]{};

    unsigned tlbival_count = 0;
    unsigned tlbiasid_count = 0;
    unsigned tlbsync_count = 0;
    bool inject_tlb_timeout = false;
    bool bank_raz_wi[kNumBanks]{};

    Mmu500Model() {
        // S1TS (1<<30), SMS (1<<27), NUMSIDB=15 (15<<9), EXIDS (1<<8), NUMSMRG=128
        id0 = (1u << 30) | (1u << 27) | (15u << 9) | (1u << 8) | kNumSmrs;
        // PAGESIZE=0 (4K), NUMPAGENDXB=6 (128 pages), NUMS2CB=0, NUMCB=112
        id1 = (6u << 28) | kNumBanks;
        // PTFSv8_4K (1<<12), IAS=1 (36-bit), OAS=1 (36-bit)
        id2 = (1u << 12) | (1u << 8) | (1u << 4);
        // CLIENTPD=0, GFRE=1, GFIE=1, EXIDENABLE=1, USFCFG=1
        scr0 = 0x002f040eu;

        // Pre-program firmware UFS handoff SMR slot 0: (sid=0x800, mask=0x2) -> CB 0 (enabled).
        smr[0] = (0x2u << 16) | 0x800u;
        s2cr[0] = (1u << 10) | 0u; // EXIDVALID=1, TYPE=TRANS, CBNDX=0
        cb[0].sctlr = 0x167u;      // Enabled firmware CB 0
        // Pre-program TZ-owned enabled CB 1 without visible SMR.
        cb[1].sctlr = 0x167u;
    }

    int routeStream(uint16_t sid) const {
        int matched = -1;
        const bool exids = ((id0 >> 8) & 1u) != 0;
        const uint16_t sidMask = exids ? 0xffffu : 0x7fffu;
        for (unsigned s = 0; s < kNumSmrs; ++s) {
            const bool valid = exids ? ((s2cr[s] & (1u << 10)) != 0) : ((smr[s] & (1u << 31)) != 0);
            if (!valid) continue;
            uint16_t id = static_cast<uint16_t>(smr[s] & sidMask);
            uint16_t mask = static_cast<uint16_t>((smr[s] >> 16) & sidMask);
            if (((sid ^ id) & ~mask & sidMask) == 0) {
                assert(matched == -1 && "hardware stream match conflict!");
                unsigned type = (s2cr[s] >> 16) & 3u;
                matched = (type == 0) ? static_cast<int>(s2cr[s] & 0xffu) : -2;
            }
        }
        return matched;
    }

    struct WalkResult {
        bool valid = false;
        uint64_t pa = 0;
        unsigned ap = 0;
        unsigned uxn_pxn = 0;
        unsigned sh = 0;
        unsigned attr_idx = 0;
        unsigned af = 0;
    };

    WalkResult hwWalk(unsigned bank, uint64_t iova, HostTablePool *pool) const {
        WalkResult r{};
        if (bank >= kNumBanks || !(cb[bank].sctlr & 1u)) return r;
        unsigned t0sz = cb[bank].tcr & 0x3fu;
        unsigned input_bits = 64u - t0sz;
        assert(input_bits == 36u);
        uint64_t l1_pa = cb[bank].ttbr0 & 0x0000fffffffff000ULL;
        const volatile uint64_t *l1 = HostTablePool::find(pool, l1_pa);
        if (!l1) return r;
        uint64_t d1 = l1[(iova >> 30) & 0x3fu];
        if ((d1 & 3u) != 3u) return r;
        const volatile uint64_t *l2 = HostTablePool::find(pool, d1 & 0x0000fffffffff000ULL);
        if (!l2) return r;
        uint64_t d2 = l2[(iova >> 21) & 0x1ffu];
        if ((d2 & 3u) != 3u) return r;
        const volatile uint64_t *l3 = HostTablePool::find(pool, d2 & 0x0000fffffffff000ULL);
        if (!l3) return r;
        uint64_t d3 = l3[(iova >> 12) & 0x1ffu];
        if ((d3 & 3u) != 3u) return r;
        r.valid = true;
        r.pa = (d3 & 0x0000fffffffff000ULL) | (iova & 0xfffu);
        r.ap = static_cast<unsigned>((d3 >> 6) & 3u);
        r.sh = static_cast<unsigned>((d3 >> 8) & 3u);
        r.af = static_cast<unsigned>((d3 >> 10) & 1u);
        r.attr_idx = static_cast<unsigned>((d3 >> 2) & 7u);
        r.uxn_pxn = static_cast<unsigned>((d3 >> 53) & 3u);
        return r;
    }

    static int rd32(void *cookie, size_t off, uint32_t *val) {
        auto *m = static_cast<Mmu500Model *>(cookie);
        if (off >= kRegBytes) return -1;
        if (off == 0x000) { *val = m->scr0; return 0; }
        if (off == 0x020) { *val = m->id0; return 0; }
        if (off == 0x024) { *val = m->id1; return 0; }
        if (off == 0x028) { *val = m->id2; return 0; }
        if (off == 0x048) { *val = m->gfsr; return 0; }
        if (off == 0x050) { *val = m->gfsynr0; return 0; }
        if (off == 0x054) { *val = m->gfsynr1; return 0; }
        if (off >= 0x800 && off < 0x800 + 4 * kNumSmrs) {
            *val = m->smr[(off - 0x800) / 4]; return 0;
        }
        if (off >= 0xc00 && off < 0xc00 + 4 * kNumSmrs) {
            *val = m->s2cr[(off - 0xc00) / 4]; return 0;
        }
        if (off >= kPageSize && off < kPageSize + 4 * kNumBanks) {
            *val = m->cbar[(off - kPageSize) / 4]; return 0;
        }
        if (off >= kPageSize + 0x800 && off < kPageSize + 0x800 + 4 * kNumBanks) {
            *val = m->cba2r[(off - kPageSize - 0x800) / 4]; return 0;
        }
        size_t cb_base = kNumPages * kPageSize;
        if (off >= cb_base) {
            unsigned b = static_cast<unsigned>((off - cb_base) / kPageSize);
            size_t r = (off - cb_base) % kPageSize;
            if (b >= kNumBanks) return -1;
            switch (r) {
            case 0x000: *val = m->cb[b].sctlr; return 0;
            case 0x004: *val = m->cb[b].actlr; return 0;
            case 0x010: *val = m->cb[b].tcr2; return 0;
            case 0x030: *val = m->cb[b].tcr; return 0;
            case 0x038: *val = m->cb[b].mair0; return 0;
            case 0x03c: *val = m->cb[b].mair1; return 0;
            case 0x058: *val = m->cb[b].fsr; return 0;
            case 0x068: *val = m->cb[b].fsynr0; return 0;
            case 0x070: *val = m->cb[b].frsynra; return 0;
            case 0x7f4: *val = m->inject_tlb_timeout ? 1u : 0u; return 0;
            default: *val = 0; return 0;
            }
        }
        *val = 0;
        return 0;
    }

    static int rd64(void *cookie, size_t off, uint64_t *val) {
        auto *m = static_cast<Mmu500Model *>(cookie);
        if (off == 0x040) { *val = m->gfar; return 0; }
        size_t cb_base = kNumPages * kPageSize;
        if (off >= cb_base) {
            unsigned b = static_cast<unsigned>((off - cb_base) / kPageSize);
            size_t r = (off - cb_base) % kPageSize;
            if (b >= kNumBanks) return -1;
            if (r == 0x020) { *val = m->cb[b].ttbr0; return 0; }
            if (r == 0x028) { *val = m->cb[b].ttbr1; return 0; }
            if (r == 0x060) { *val = m->cb[b].far; return 0; }
        }
        *val = 0;
        return 0;
    }

    static int wr32(void *cookie, size_t off, uint32_t val) {
        auto *m = static_cast<Mmu500Model *>(cookie);
        if (off == 0x048) { m->gfsr &= ~val; return 0; }
        if (off >= 0x800 && off < 0x800 + 4 * kNumSmrs) {
            m->smr[(off - 0x800) / 4] = val; return 0;
        }
        if (off >= 0xc00 && off < 0xc00 + 4 * kNumSmrs) {
            m->s2cr[(off - 0xc00) / 4] = val; return 0;
        }
        if (off >= kPageSize && off < kPageSize + 4 * kNumBanks) {
            unsigned b = static_cast<unsigned>((off - kPageSize) / 4);
            if (!m->bank_raz_wi[b]) m->cbar[b] = val;
            return 0;
        }
        if (off >= kPageSize + 0x800 && off < kPageSize + 0x800 + 4 * kNumBanks) {
            unsigned b = static_cast<unsigned>((off - kPageSize - 0x800) / 4);
            if (!m->bank_raz_wi[b]) m->cba2r[b] = val;
            return 0;
        }
        size_t cb_base = kNumPages * kPageSize;
        if (off >= cb_base) {
            unsigned b = static_cast<unsigned>((off - cb_base) / kPageSize);
            size_t r = (off - cb_base) % kPageSize;
            if (b >= kNumBanks) return -1;
            if (m->bank_raz_wi[b]) return 0;
            switch (r) {
            case 0x000:
                // Emulate Qualcomm MMU-500 quirk: SCTLR.ASIDPNE (bit 12) reads back 0.
                m->cb[b].sctlr = val & ~0x1000u;
                return 0;
            case 0x004: m->cb[b].actlr = val; return 0;
            case 0x008: m->cb[b].resume = val; return 0;
            case 0x010:
                // Emulate Qualcomm MMU-500 quirk: TCR2.TBI0/TBI1 (0x60) read back 1.
                m->cb[b].tcr2 = val | 0x60u;
                return 0;
            case 0x030: m->cb[b].tcr = val; return 0;
            case 0x038: m->cb[b].mair0 = val; return 0;
            case 0x03c: m->cb[b].mair1 = val; return 0;
            case 0x058: m->cb[b].fsr &= ~val; return 0;
            case 0x610: m->tlbiasid_count++; return 0;
            case 0x618: m->tlbiasid_count++; return 0;
            case 0x7f0: m->tlbsync_count++; return 0;
            default: return 0;
            }
        }
        return 0;
    }

    static int wr64(void *cookie, size_t off, uint64_t val) {
        auto *m = static_cast<Mmu500Model *>(cookie);
        size_t cb_base = kNumPages * kPageSize;
        if (off >= cb_base) {
            unsigned b = static_cast<unsigned>((off - cb_base) / kPageSize);
            size_t r = (off - cb_base) % kPageSize;
            if (b >= kNumBanks) return -1;
            if (m->bank_raz_wi[b]) return 0;
            if (r == 0x020) { m->cb[b].ttbr0 = val; return 0; }
            if (r == 0x028) { m->cb[b].ttbr1 = val; return 0; }
            if (r == 0x620) { m->tlbival_count++; return 0; }
        }
        return 0;
    }

    static int barrier(void *) { return 0; }
};

void *hostAlloc(void *, size_t n) { return calloc(1, n); }
void hostFree(void *, void *p, size_t) { free(p); }
int hostPublish(void *cookie, volatile uint64_t *, size_t bytes) {
    assert(bytes == kPageSize);
    ++(*static_cast<unsigned *>(cookie));
    return 0;
}

void cleanupDomain(PaganiSmmuDomain *d) {
    if (d->mappings) free(d->mappings);
    if (d->ranges) free(d->ranges);
    if (d->alias_scratch) free(d->alias_scratch);
}

} // namespace

int main() {
    Mmu500Model hw;
    ArmSmmu4KIo io = { &hw, kRegBytes, Mmu500Model::rd32, Mmu500Model::rd64,
                      Mmu500Model::wr32, Mmu500Model::wr64, Mmu500Model::barrier };
    PaganiSmmuAllocator alloc = { nullptr, hostAlloc, hostFree };
    unsigned pubCount = 0;
    ArmSmmu4KLiveVisibility vis = { &pubCount, hostPublish };

    PaganiSmmuStreamSpec handoff[1] = { { 0x800, 0x2 } };
    PaganiSmmuController ctrl{};
    assert(pagani_smmu_init(&ctrl, &io, 1, 1, handoff, 1, nullptr, 0) == ArmSmmu4KSuccess);
    assert(ctrl.num_smrs == 128 && ctrl.num_banks == 112 && ctrl.va_bits == 36 && ctrl.pa_bits == 36);
    assert(ctrl.smr_reserved[0] == 1 && ctrl.bank_reserved[0] == 1 && ctrl.bank_reserved[1] == 1);
    assert(ctrl.bank_reserved[2] == 0 && ctrl.smr_reserved[1] == 0);

    // T1: Reject overlaps with firmware handoff (0x800, mask 0x2 matches 0x800 and 0x802).
    for (uint16_t badSid : { uint16_t(0x800), uint16_t(0x802) }) {
        HostTablePool tmpPool;
        ArmSmmu4KTablePages tp = { &tmpPool, HostTablePool::allocate, HostTablePool::find, HostTablePool::overlaps };
        uint64_t rootPa = 0; volatile uint64_t *rootMap = nullptr;
        assert(HostTablePool::allocate(&tmpPool, &rootPa, &rootMap) == 0);
        PaganiSmmuStreamSpec s = { badSid, 0 };
        PaganiSmmuDomain d{};
        assert(pagani_smmu_domain_create(&ctrl, &d, &alloc, &tp, rootPa, &s, 1,
                                         0x40000000ULL, 0x10000000ULL, 1, 1000) == ArmSmmu4KOverlap);
    }

    // T2: Create qup1-dma, adsp-sensor-dma (masked!), and usb-device domains.
    HostTablePool qupPool, snsPool, usbPool;
    ArmSmmu4KTablePages qupTp = { &qupPool, HostTablePool::allocate, HostTablePool::find, HostTablePool::overlaps };
    ArmSmmu4KTablePages snsTp = { &snsPool, HostTablePool::allocate, HostTablePool::find, HostTablePool::overlaps };
    ArmSmmu4KTablePages usbTp = { &usbPool, HostTablePool::allocate, HostTablePool::find, HostTablePool::overlaps };
    uint64_t qupRoot = 0, snsRoot = 0, usbRoot = 0;
    volatile uint64_t *m0 = nullptr;
    assert(HostTablePool::allocate(&qupPool, &qupRoot, &m0) == 0);
    assert(HostTablePool::allocate(&snsPool, &snsRoot, &m0) == 0);
    assert(HostTablePool::allocate(&usbPool, &usbRoot, &m0) == 0);

    PaganiSmmuStreamSpec qupSid[1] = { { 0xa3, 0x0 } };
    PaganiSmmuDomain qupDom{};
    assert(pagani_smmu_domain_create(&ctrl, &qupDom, &alloc, &qupTp, qupRoot, qupSid, 1,
                                     0x40000000ULL, 0x10000000ULL, 1, 1000) == ArmSmmu4KSuccess);
    assert(qupDom.bank == 2 && qupDom.asid == 3 && qupDom.slots[0] == 1);
    assert(hw.routeStream(0xa3) == 2 && hw.routeStream(0xa4) == -1);
    assert(hw.routeStream(0x800) == 0 && hw.routeStream(0x802) == 0); // Firmware preserved!

    PaganiSmmuStreamSpec snsSids[2] = { { 0x1004, 0x80 }, { 0x1044, 0x20 } };
    PaganiSmmuDomain snsDom{};
    assert(pagani_smmu_domain_create(&ctrl, &snsDom, &alloc, &snsTp, snsRoot, snsSids, 2,
                                     0x40000000ULL, 0x80000000ULL, 1, 1000) == ArmSmmu4KSuccess);
    assert(snsDom.bank == 3 && snsDom.asid == 4);
    assert(hw.routeStream(0x1004) == 3 && hw.routeStream(0x1084) == 3);
    assert(hw.routeStream(0x1044) == 3 && hw.routeStream(0x1064) == 3);
    assert(hw.routeStream(0x1005) == -1);

    // Reject overlaps with masked sensor streams & non-canonical masked stream.
    for (PaganiSmmuStreamSpec bad : std::vector<PaganiSmmuStreamSpec>{{0x1084, 0}, {0x1064, 0}, {0x1000, 0xff}}) {
        PaganiSmmuDomain tmp{};
        assert(pagani_smmu_domain_create(&ctrl, &tmp, &alloc, &snsTp, snsRoot, &bad, 1,
                                         0x40000000ULL, 0x10000000ULL, 1, 1000) == ArmSmmu4KOverlap);
    }
    {
        PaganiSmmuStreamSpec nonCanon = { 0x1084, 0x80 };
        PaganiSmmuDomain tmp{};
        assert(pagani_smmu_domain_create(&ctrl, &tmp, &alloc, &snsTp, snsRoot, &nonCanon, 1,
                                         0x40000000ULL, 0x10000000ULL, 1, 1000) == ArmSmmu4KArgument);
    }

    PaganiSmmuStreamSpec usbSid[1] = { { 0x40, 0x0 } };
    PaganiSmmuDomain usbDom{};
    assert(pagani_smmu_domain_create(&ctrl, &usbDom, &alloc, &usbTp, usbRoot, usbSid, 1,
                                     0x90000000ULL, 0x60000000ULL, 1, 1000) == ArmSmmu4KSuccess);
    assert(usbDom.bank == 4 && usbDom.asid == 5 && hw.routeStream(0x40) == 4);

    // T3: QUP1 multi-client sibling isolation, RO/RW PTEs, and repeated touch open/close.
    PaganiSmmuPhysSeg txSeg = { 0x981000000ULL, 4096 };
    PaganiSmmuPhysSeg rxSeg = { 0x981004000ULL, 4096 };
    PaganiSmmuPhysSeg i2cSegs[4] = {
        { 0x982000000ULL, 4096 }, { 0x982010000ULL, 4096 },
        { 0x982020000ULL, 4096 }, { 0x982030000ULL, 4096 },
    };
    PaganiSmmuPhysSeg uartSeg = { 0x983000000ULL, 8192 };

    uint64_t txIova = 0, rxIova = 0, i2cIova = 0, uartIova = 0;
    assert(pagani_smmu_domain_map(&qupDom, &txSeg, 1, 0, 4096, 4096, 32,
                                  ArmSmmu4KRead, &vis, 1000, &txIova) == ArmSmmu4KSuccess);
    assert(pagani_smmu_domain_map(&qupDom, &rxSeg, 1, 0, 4096, 4096, 32,
                                  ArmSmmu4KRead | ArmSmmu4KWrite, &vis, 1000, &rxIova) == ArmSmmu4KSuccess);
    assert(pagani_smmu_domain_map(&qupDom, i2cSegs, 4, 0, 16384, 4096, 32,
                                  ArmSmmu4KRead | ArmSmmu4KWrite, &vis, 1000, &i2cIova) == ArmSmmu4KSuccess);
    assert(pagani_smmu_domain_map(&qupDom, &uartSeg, 1, 0, 8192, 4096, 32,
                                  ArmSmmu4KRead, &vis, 1000, &uartIova) == ArmSmmu4KSuccess);
    assert(txIova >= 0x40000000ULL && rxIova != txIova && i2cIova != rxIova);

    auto wTx = hw.hwWalk(qupDom.bank, txIova, &qupPool);
    auto wRx = hw.hwWalk(qupDom.bank, rxIova, &qupPool);
    assert(wTx.valid && wTx.pa == 0x981000000ULL && wTx.ap == 3u && wTx.uxn_pxn == 3u && wTx.sh == 3u && wTx.attr_idx == 1u && wTx.af == 1u);
    assert(wRx.valid && wRx.pa == 0x981004000ULL && wRx.ap == 1u && wRx.uxn_pxn == 3u && wRx.sh == 3u && wRx.attr_idx == 1u && wRx.af == 1u);
    for (unsigned k = 0; k < 4; ++k) {
        auto w = hw.hwWalk(qupDom.bank, i2cIova + k * 4096ULL, &qupPool);
        assert(w.valid && w.pa == i2cSegs[k].physical && w.ap == 1u);
    }

    // Cycle touch open/close 5 times; verify TLBIVAL (not TLBIASID) and sibling isolation.
    for (int cycle = 0; cycle < 5; ++cycle) {
        unsigned asidBefore = hw.tlbiasid_count;
        unsigned ivalBefore = hw.tlbival_count;
        assert(pagani_smmu_domain_unmap(&qupDom, txIova, 4096, &vis, 1000) == ArmSmmu4KSuccess);
        assert(pagani_smmu_domain_unmap(&qupDom, rxIova, 4096, &vis, 1000) == ArmSmmu4KSuccess);
        assert(hw.tlbival_count == ivalBefore + 2 && hw.tlbiasid_count == asidBefore);
        assert(!hw.hwWalk(qupDom.bank, txIova, &qupPool).valid);
        assert(!hw.hwWalk(qupDom.bank, rxIova, &qupPool).valid);
        // Siblings i2c and uart MUST remain completely valid and untouched!
        for (unsigned k = 0; k < 4; ++k)
            assert(hw.hwWalk(qupDom.bank, i2cIova + k * 4096ULL, &qupPool).pa == i2cSegs[k].physical);
        assert(hw.hwWalk(qupDom.bank, uartIova, &qupPool).pa == 0x983000000ULL);
        assert(hw.hwWalk(qupDom.bank, uartIova + 4096, &qupPool).pa == 0x983001000ULL);

        assert(pagani_smmu_domain_map(&qupDom, &txSeg, 1, 0, 4096, 4096, 32,
                                      ArmSmmu4KRead, &vis, 1000, &txIova) == ArmSmmu4KSuccess);
        assert(pagani_smmu_domain_map(&qupDom, &rxSeg, 1, 0, 4096, 4096, 32,
                                      ArmSmmu4KRead | ArmSmmu4KWrite, &vis, 1000, &rxIova) == ArmSmmu4KSuccess);
        assert(hw.hwWalk(qupDom.bank, txIova, &qupPool).pa == 0x981000000ULL);
        assert(hw.hwWalk(qupDom.bank, rxIova, &qupPool).pa == 0x981004000ULL);
    }

    // T4: ADSP sensor 8 MiB contiguous 32-bit scatter-gather (2048 scattered 36-bit pages).
    constexpr size_t kSensorPages = 2048; // 8 MiB
    std::vector<PaganiSmmuPhysSeg> snsSegs(kSensorPages);
    for (size_t i = 0; i < kSensorPages; ++i) {
        // Non-contiguous 36-bit PAs across 0x984000000..0xa84000000
        snsSegs[i].physical = 0x984000000ULL + i * 8192ULL;
        snsSegs[i].bytes = 4096;
    }
    uint64_t snsIova = 0;
    assert(pagani_smmu_domain_map(&snsDom, snsSegs.data(), kSensorPages, 0, kSensorPages * 4096ULL,
                                  4096, 32, ArmSmmu4KRead | ArmSmmu4KWrite, &vis, 1000, &snsIova) == ArmSmmu4KSuccess);
    assert(snsIova >= 0x40000000ULL && snsIova + kSensorPages * 4096ULL <= (1ULL << 32));
    for (size_t i = 0; i < kSensorPages; ++i) {
        auto w = hw.hwWalk(snsDom.bank, snsIova + i * 4096ULL, &snsPool);
        assert(w.valid && w.pa == snsSegs[i].physical && w.ap == 1u);
        assert(pagani_smmu_domain_translate(&snsDom, snsIova + i * 4096ULL + 0x123) == snsSegs[i].physical + 0x123);
    }
    unsigned asidBeforeLarge = hw.tlbiasid_count;
    assert(pagani_smmu_domain_unmap(&snsDom, snsIova, kSensorPages * 4096ULL, &vis, 1000) == ArmSmmu4KSuccess);
    assert(hw.tlbiasid_count == asidBeforeLarge + 1); // > 512 pages uses TLBIASID + TLBSYNC!
    for (size_t i = 0; i < kSensorPages; ++i)
        assert(!hw.hwWalk(snsDom.bank, snsIova + i * 4096ULL, &snsPool).valid);

    // T5: USB [0x90000000, 0xf0000000) aligned map, sub-page offset, reserve+insert.
    PaganiSmmuPhysSeg usbSeg = { 0x990000000ULL, 4096 };
    uint64_t usbIova = 0;
    assert(pagani_smmu_domain_map(&usbDom, &usbSeg, 1, 0x180, 512, 65536, 32,
                                  ArmSmmu4KRead | ArmSmmu4KWrite, &vis, 1000, &usbIova) == ArmSmmu4KSuccess);
    assert(usbIova == 0x90000180ULL);
    assert(pagani_smmu_domain_translate(&usbDom, usbIova) == 0x990000180ULL);
    assert(pagani_smmu_domain_unmap(&usbDom, usbIova, 512, &vis, 1000) == ArmSmmu4KSuccess);

    uint64_t resIova = 0;
    assert(pagani_smmu_domain_reserve(&usbDom, 16384, 4096, 32, ArmSmmu4KRead | ArmSmmu4KWrite, &resIova) == ArmSmmu4KSuccess);
    assert(pagani_smmu_domain_insert(&usbDom, resIova, 4096, 0x991000000ULL, 4096,
                                     ArmSmmu4KRead | ArmSmmu4KWrite, &vis, 1000) == ArmSmmu4KSuccess);
    assert(hw.hwWalk(usbDom.bank, resIova + 4096, &usbPool).pa == 0x991000000ULL);
    assert(pagani_smmu_domain_unmap(&usbDom, resIova, 16384, &vis, 1000) == ArmSmmu4KSuccess);
    assert(!hw.hwWalk(usbDom.bank, resIova + 4096, &usbPool).valid);

    // T6: Poison & retain on TLBSYNC timeout.
    hw.inject_tlb_timeout = true;
    assert(pagani_smmu_domain_unmap(&qupDom, txIova, 4096, &vis, 100) == ArmSmmu4KTimeout);
    assert(qupDom.poisoned == 1);
    hw.inject_tlb_timeout = false;
    uint64_t blockedIova = 0;
    assert(pagani_smmu_domain_map(&qupDom, &txSeg, 1, 0, 4096, 4096, 32,
                                  ArmSmmu4KRead, &vis, 1000, &blockedIova) == ArmSmmu4KFault);
    assert(pagani_smmu_domain_unmap(&qupDom, rxIova, 4096, &vis, 1000) == ArmSmmu4KFault);

    // T7: Global and per-CB fault IRQ service (including stalled CB termination).
    hw.gfsr = 0x2u; hw.gfar = 0xdeadbeefULL; hw.gfsynr0 = 0x11; hw.gfsynr1 = 0x22;
    PaganiSmmuGlobalFault gf{};
    assert(pagani_smmu_handle_global_fault(&ctrl, &gf) == 1);
    assert(gf.gfsr == 0x2u && gf.gfar == 0xdeadbeefULL && gf.count == 1 && hw.gfsr == 0u);

    hw.cb[snsDom.bank].fsr = (1u << 30) | 0x4u; // SS stall + TF
    hw.cb[snsDom.bank].far = 0x40001234ULL;
    hw.cb[snsDom.bank].fsynr0 = 0x55;
    PaganiSmmuContextFault cf{};
    assert(pagani_smmu_handle_context_fault(&ctrl, snsDom.bank, &cf) == 1);
    assert(cf.far == 0x40001234ULL && cf.count == 1 && hw.cb[snsDom.bank].fsr == 0u && hw.cb[snsDom.bank].resume == 1u);

    cleanupDomain(&qupDom);
    cleanupDomain(&snsDom);
    cleanupDomain(&usbDom);

    // T8: Real PKX110 / SM8750 Apps SMMU (IDR0=0x4c017e84 -> 132 SMRs, EXIDS=0, 83 CBs),
    // duplicate exact Fastboot USB SID 0x40 takeover, masked overlap refusal, and RAZ/WI TZ bank skip.
    {
        Mmu500Model pkx;
        pkx.id0 = 0x4c017e84u; // NUMSMRG=132, EXIDS=0, NUMSIDB=15
        pkx.id1 = 0x60000053u; // 128 global pages, 83 banks
        pkx.id2 = 0x00005111u; // PTFSv8_4K, 36-bit VA/PA
        pkx.scr0 = 0x002f0406u;
        memset(pkx.smr, 0, sizeof(pkx.smr));
        memset(pkx.s2cr, 0, sizeof(pkx.s2cr));
        memset(pkx.cb, 0, sizeof(pkx.cb));
        // Bootloader UFS SID 0x60 -> CB 0, Fastboot duplicate USB SID 0x40 -> CB 5,
        // masked firmware SMR on 0x120/0x10 -> CB 5, and TZ-protected RAZ/WI bank 1.
        pkx.smr[0] = 0x80000060u; pkx.s2cr[0] = 0u;
        pkx.smr[4] = 0x80000040u; pkx.s2cr[4] = 5u;
        pkx.smr[5] = 0x80000040u; pkx.s2cr[5] = 5u;
        pkx.smr[6] = 0x80100120u; pkx.s2cr[6] = 5u;
        pkx.cb[5].sctlr = 0x167u;
        pkx.bank_raz_wi[1] = true;

        ArmSmmu4KIo pkxIo = { &pkx, kRegBytes, Mmu500Model::rd32, Mmu500Model::rd64,
                              Mmu500Model::wr32, Mmu500Model::wr64, Mmu500Model::barrier };
        PaganiSmmuController pkxCtrl{};
        assert(pagani_smmu_init(&pkxCtrl, &pkxIo, 1, 1, handoff, 1, nullptr, 0) == ArmSmmu4KSuccess);
        assert(pkxCtrl.num_smrs == 128 && pkxCtrl.num_banks == 83 && pkxCtrl.exids == 0 && pkxCtrl.sid_mask == 0x7fffu);

        HostTablePool pkxPool;
        ArmSmmu4KTablePages pkxTp = { &pkxPool, HostTablePool::allocate, HostTablePool::find, HostTablePool::overlaps };
        uint64_t pkxRoot = 0; volatile uint64_t *pkxMap = nullptr;
        assert(HostTablePool::allocate(&pkxPool, &pkxRoot, &pkxMap) == 0);

        // Must refuse masked firmware SMR overlap.
        PaganiSmmuStreamSpec maskedHit = { 0x130, 0x0 };
        PaganiSmmuDomain badDom{};
        assert(pagani_smmu_domain_create(&pkxCtrl, &badDom, &alloc, &pkxTp, pkxRoot, &maskedHit, 1,
                                         0x40000000ULL, 0x10000000ULL, 1, 1000) == ArmSmmu4KOverlap);

        // Must skip CB 0 (UFS) and CB 1 (RAZ/WI TZ), take CB 2, consolidate USB slots 4 & 5 into slot 4.
        PaganiSmmuDomain pkxUsb{};
        assert(pagani_smmu_domain_create(&pkxCtrl, &pkxUsb, &alloc, &pkxTp, pkxRoot, usbSid, 1,
                                         0x90000000ULL, 0x60000000ULL, 1, 1000) == ArmSmmu4KSuccess);
        assert(pkxUsb.bank == 2 && pkxUsb.slots[0] == 4);
        assert(pkx.smr[4] == 0x80000040u && pkx.s2cr[4] == 2u);
        assert(pkx.smr[5] == 0u && pkx.smr[0] == 0x80000060u && pkx.s2cr[0] == 0u);
        assert(pkx.routeStream(0x40) == 2 && pkx.routeStream(0x60) == 0);

        // Once owned, SID 0x40 cannot be taken over again.
        PaganiSmmuDomain dupUsb{};
        assert(pagani_smmu_domain_create(&pkxCtrl, &dupUsb, &alloc, &pkxTp, pkxRoot, usbSid, 1,
                                         0x90000000ULL, 0x60000000ULL, 1, 1000) == ArmSmmu4KOverlap);
        cleanupDomain(&pkxUsb);
    }

    printf("PASS: PaganiSmmuCore + ArmSmmu4K ASan/UBSan suite (firmware handoff, masked streams, QUP1 sibling isolation, 8 MiB sensor scatter-gather, USB DMA, TLBSYNC poison, fault IRQs, PKX110 132-SMR/takeover/RAZ-WI)\n");
    return 0;
}
