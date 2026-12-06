// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef PAGANI_SMMU_CORE_H
#define PAGANI_SMMU_CORE_H

#include <stddef.h>
#include <stdint.h>
#include "ArmSmmu4KLive.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    PAGANI_SMMU_PAGE_SIZE    = 4096,
    PAGANI_SMMU_MAX_SMRS     = 128,
    PAGANI_SMMU_MAX_BANKS    = 128,
    PAGANI_SMMU_MAX_STREAMS  = 8,
    PAGANI_SMMU_MAX_HANDOFF  = 16,
    PAGANI_SMMU_MAX_ACTLR    = 64,
    PAGANI_SMMU_POLL_BUDGET  = 100000
};

typedef struct {
    uint16_t sid;
    uint16_t mask;
} PaganiSmmuStreamSpec;

typedef struct {
    uint16_t sid;
    uint16_t mask;
    uint32_t actlr;
} PaganiSmmuActlrRule;

typedef struct {
    uint32_t gfsr;
    uint32_t gfsynr0;
    uint32_t gfsynr1;
    uint64_t gfar;
    uint64_t count;
} PaganiSmmuGlobalFault;

typedef struct {
    uint32_t fsr;
    uint32_t fsynr0;
    uint32_t frsynra;
    uint64_t far;
    uint64_t count;
} PaganiSmmuContextFault;

typedef struct {
    void *cookie;
    void *(*alloc_zero)(void *cookie, size_t bytes);
    void (*free_mem)(void *cookie, void *ptr, size_t bytes);
} PaganiSmmuAllocator;

typedef struct {
    uint64_t physical;
    uint64_t bytes;
} PaganiSmmuPhysSeg;

typedef struct {
    uint64_t iova;
    uint64_t bytes;
    uint64_t page_offset;
    uint64_t requested_length;
    uint32_t permissions;
    uint8_t  reserved_only;
    uint8_t  quarantined;
} PaganiSmmuMapping;

typedef struct {
    const ArmSmmu4KIo *io;
    uint32_t id0, id1, id2, scr0;
    unsigned exids;
    unsigned num_smrs;
    unsigned num_banks;
    unsigned num_s2_banks;
    unsigned page_shift;
    unsigned num_pages;
    unsigned va_bits;
    unsigned pa_bits;
    uint16_t sid_mask;
    uint16_t mask_field_max;
    uint8_t  dma_coherent;
    uint8_t  use_3_lvl_tables;
    uint8_t  initialized;

    uint8_t  smr_reserved[PAGANI_SMMU_MAX_SMRS];
    uint8_t  smr_owned[PAGANI_SMMU_MAX_SMRS];
    uint8_t  active_smr_valid[PAGANI_SMMU_MAX_SMRS];
    PaganiSmmuStreamSpec active_smrs[PAGANI_SMMU_MAX_SMRS];

    uint8_t  bank_reserved[PAGANI_SMMU_MAX_BANKS];
    uint8_t  bank_owned[PAGANI_SMMU_MAX_BANKS];

    PaganiSmmuStreamSpec handoff[PAGANI_SMMU_MAX_HANDOFF];
    unsigned handoff_count;

    PaganiSmmuActlrRule actlr_rules[PAGANI_SMMU_MAX_ACTLR];
    unsigned actlr_count;

    PaganiSmmuGlobalFault  global_fault;
    PaganiSmmuContextFault bank_faults[PAGANI_SMMU_MAX_BANKS];
} PaganiSmmuController;

typedef struct {
    PaganiSmmuController *ctrl;
    PaganiSmmuAllocator   alloc;
    unsigned bank;
    unsigned asid;
    unsigned stream_count;
    unsigned slots[PAGANI_SMMU_MAX_STREAMS];
    PaganiSmmuStreamSpec streams[PAGANI_SMMU_MAX_STREAMS];
    uint64_t aperture_base;
    uint64_t aperture_size;
    uint8_t  coherent;
    uint8_t  attached;
    uint8_t  poisoned;

    ArmSmmu4KLiveArena    arena;
    ArmSmmu4KLiveState    live_state;
    ArmSmmu4KContextConfig ctx_cfg;

    PaganiSmmuMapping *mappings;
    size_t mapping_count;
    size_t mapping_cap;

    ArmSmmu4KRange *ranges;
    size_t range_count;
    size_t range_cap;

    uint32_t *alias_scratch;
    size_t alias_scratch_cap;
} PaganiSmmuDomain;

/* Pure stream overlap predicate: returns 1 if two (sid, mask) specs match any common SID. */
int pagani_smmu_streams_overlap(PaganiSmmuStreamSpec a, PaganiSmmuStreamSpec b, uint16_t sid_mask);

/* Initialize controller from live MMIO without resetting or altering firmware SMRs/CBs. */
ArmSmmu4KStatus pagani_smmu_init(
    PaganiSmmuController *ctrl,
    const ArmSmmu4KIo *io,
    unsigned dma_coherent,
    unsigned use_3_lvl_tables,
    const PaganiSmmuStreamSpec *handoff, unsigned handoff_count,
    const PaganiSmmuActlrRule *actlr_rules, unsigned actlr_count);

/* Allocate exclusive CB, non-zero ASID, and exact/masked SMR slots, enable CB, attach streams. */
ArmSmmu4KStatus pagani_smmu_domain_create(
    PaganiSmmuController *ctrl,
    PaganiSmmuDomain *domain,
    const PaganiSmmuAllocator *alloc,
    const ArmSmmu4KTablePages *table_pages,
    uint64_t root_physical,
    const PaganiSmmuStreamSpec *streams, unsigned stream_count,
    uint64_t aperture_base, uint64_t aperture_size,
    unsigned coherent,
    unsigned poll_budget);

/* Map physically segmented pages (coalesced 4K ranges) into a newly allocated contiguous IOVA. */
ArmSmmu4KStatus pagani_smmu_domain_map(
    PaganiSmmuDomain *domain,
    const PaganiSmmuPhysSeg *segs, size_t seg_count,
    uint64_t page_offset, uint64_t requested_length,
    uint64_t alignment, unsigned max_address_bits,
    unsigned permissions,
    const ArmSmmu4KLiveVisibility *visibility,
    unsigned poll_budget,
    uint64_t *out_iova);

/* Reserve an unmapped contiguous 4K-aligned IOVA span for subsequent pagani_smmu_domain_insert(). */
ArmSmmu4KStatus pagani_smmu_domain_reserve(
    PaganiSmmuDomain *domain,
    uint64_t bytes, uint64_t alignment, unsigned max_address_bits,
    unsigned permissions,
    uint64_t *out_iova);

/* Insert 4K-aligned physical pages into a previously reserved IOVA span. */
ArmSmmu4KStatus pagani_smmu_domain_insert(
    PaganiSmmuDomain *domain,
    uint64_t map_iova, uint64_t offset,
    uint64_t physical, uint64_t bytes,
    unsigned permissions,
    const ArmSmmu4KLiveVisibility *visibility,
    unsigned poll_budget);

/* Unmap an exact previously mapped or reserved IOVA. Poisons & retains on TLBSYNC failure. */
ArmSmmu4KStatus pagani_smmu_domain_unmap(
    PaganiSmmuDomain *domain,
    uint64_t iova, uint64_t expected_length,
    const ArmSmmu4KLiveVisibility *visibility,
    unsigned poll_budget);

/* Translate an active IOVA to its physical address (0 if unmapped). */
uint64_t pagani_smmu_domain_translate(const PaganiSmmuDomain *domain, uint64_t iova);

/* Fault IRQ service routines (read, count, W1C clear, terminate stalled CB transactions). */
int pagani_smmu_handle_global_fault(PaganiSmmuController *ctrl, PaganiSmmuGlobalFault *out);
int pagani_smmu_handle_context_fault(PaganiSmmuController *ctrl, unsigned bank, PaganiSmmuContextFault *out);

#ifdef __cplusplus
}
#endif

#endif /* PAGANI_SMMU_CORE_H */
