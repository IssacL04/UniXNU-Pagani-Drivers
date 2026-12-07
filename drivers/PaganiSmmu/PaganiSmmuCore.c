// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "PaganiSmmuCore.h"
#include <string.h>

#define SMMU_GR0_SCR0      0x000u
#define SMMU_GR0_ID0       0x020u
#define SMMU_GR0_ID1       0x024u
#define SMMU_GR0_ID2       0x028u
#define SMMU_GR0_GFAR      0x040u
#define SMMU_GR0_GFSR      0x048u
#define SMMU_GR0_GFSYNR0   0x050u
#define SMMU_GR0_GFSYNR1   0x054u
#define SMMU_GR0_SMR(n)    (0x800u + 4u * (n))
#define SMMU_GR0_S2CR(n)   (0xc00u + 4u * (n))

#define SMMU_CB_SCTLR      0x000u
#define SMMU_CB_ACTLR      0x004u
#define SMMU_CB_RESUME     0x008u
#define SMMU_CB_FSR        0x058u
#define SMMU_CB_FAR        0x060u
#define SMMU_CB_FSYNR0     0x068u
#define SMMU_CB_FRSYNRA    0x070u

#define S2CR_TYPE_TRANS    0u
#define S2CR_TYPE_FAULT    (UINT32_C(2) << 16)
#define S2CR_EXIDVALID     (UINT32_C(1) << 10)
#define SMR_VALID_LEGACY   (UINT32_C(1) << 31)
#define FSR_SS_STALL       (UINT32_C(1) << 30)
#define FSR_FAULT_MASK     UINT32_C(0xc00001fe)

static unsigned decode_width_bits(unsigned code)
{
    switch (code) {
    case 0: return 32;
    case 1: return 36;
    case 2: return 40;
    case 3: return 42;
    case 4: return 44;
    case 5: return 48;
    default: return 0;
    }
}

static uint32_t smr_valid_bit(unsigned exids)
{
    return exids ? 0u : SMR_VALID_LEGACY;
}

static uint32_t s2cr_valid_bit(unsigned exids)
{
    return exids ? S2CR_EXIDVALID : 0u;
}

static int smr_is_valid(unsigned exids, uint32_t smr, uint32_t s2cr)
{
    return exids ? ((s2cr & S2CR_EXIDVALID) != 0) : ((smr & SMR_VALID_LEGACY) != 0);
}

static uint32_t encode_smr(unsigned exids, uint16_t mask_field_max, uint16_t sid_mask, PaganiSmmuStreamSpec spec)
{
    return smr_valid_bit(exids) |
           (((uint32_t)(spec.mask & mask_field_max)) << 16) |
           ((uint32_t)(spec.sid & sid_mask));
}

static size_t bank_cb_offset(const PaganiSmmuController *ctrl, unsigned bank)
{
    return ((size_t)ctrl->num_pages + (size_t)bank) << ctrl->page_shift;
}

int pagani_smmu_streams_overlap(PaganiSmmuStreamSpec a, PaganiSmmuStreamSpec b, uint16_t sid_mask)
{
    uint16_t care = (uint16_t)(~(uint16_t)(a.mask | b.mask) & sid_mask);
    return (((a.sid ^ b.sid) & care) == 0) ? 1 : 0;
}

ArmSmmu4KStatus pagani_smmu_init(
    PaganiSmmuController *ctrl,
    const ArmSmmu4KIo *io,
    unsigned dma_coherent,
    unsigned use_3_lvl_tables,
    const PaganiSmmuStreamSpec *handoff, unsigned handoff_count,
    const PaganiSmmuActlrRule *actlr_rules, unsigned actlr_count)
{
    if (!ctrl || !io || !io->read32 || !io->read64 || !io->write32 || !io->write64 || !io->barrier)
        return ArmSmmu4KArgument;
    if (handoff_count > PAGANI_SMMU_MAX_HANDOFF || (handoff_count && !handoff))
        return ArmSmmu4KArgument;
    if (actlr_count > PAGANI_SMMU_MAX_ACTLR || (actlr_count && !actlr_rules))
        return ArmSmmu4KArgument;
    if (io->register_bytes < 0x1000u)
        return ArmSmmu4KBadRange;

    memset(ctrl, 0, sizeof(*ctrl));
    ctrl->io = io;
    ctrl->dma_coherent = dma_coherent ? 1u : 0u;
    ctrl->use_3_lvl_tables = use_3_lvl_tables ? 1u : 0u;

    if (io->read32(io->cookie, SMMU_GR0_ID0, &ctrl->id0) ||
        io->read32(io->cookie, SMMU_GR0_ID1, &ctrl->id1) ||
        io->read32(io->cookie, SMMU_GR0_ID2, &ctrl->id2) ||
        io->read32(io->cookie, SMMU_GR0_SCR0, &ctrl->scr0))
        return ArmSmmu4KIoError;

    /* Require Stage-1 translation, Stream Matching Support, and AArch64 4 KiB tables. */
    if (!(ctrl->id0 & (UINT32_C(1) << 30)) ||
        !(ctrl->id0 & (UINT32_C(1) << 27)) ||
        !(ctrl->id2 & (UINT32_C(1) << 12)))
        return ArmSmmu4KUnsupported;

    ctrl->exids = (ctrl->id0 >> 8) & 1u;
    ctrl->num_smrs = ctrl->id0 & 0xffu;
    /* Qualcomm SM8750 SMMU-500 exposes 132 SMRs, where groups >= 128 have
     * firmware-dependent access semantics; cap to the 128 standard groups
     * (matching Linux arm-smmu-qcom qcom_smmu_cfg_probe). */
    if (ctrl->num_smrs > PAGANI_SMMU_MAX_SMRS)
        ctrl->num_smrs = PAGANI_SMMU_MAX_SMRS;
    ctrl->num_banks = ctrl->id1 & 0xffu;
    ctrl->num_s2_banks = (ctrl->id1 >> 16) & 0xffu;
    ctrl->page_shift = (ctrl->id1 >> 31) ? 16u : 12u;
    ctrl->num_pages = 1u << (((ctrl->id1 >> 28) & 7u) + 1u);
    ctrl->va_bits = decode_width_bits((ctrl->id2 >> 8) & 0xfu);
    ctrl->pa_bits = decode_width_bits((ctrl->id2 >> 4) & 0xfu);

    if (!ctrl->num_smrs || ctrl->num_smrs > PAGANI_SMMU_MAX_SMRS ||
        !ctrl->num_banks || ctrl->num_banks > PAGANI_SMMU_MAX_BANKS ||
        ctrl->num_s2_banks > ctrl->num_banks || ctrl->num_banks > ctrl->num_pages ||
        !ctrl->va_bits || !ctrl->pa_bits)
        return ArmSmmu4KUnsupported;

    size_t stride = (size_t)1u << ctrl->page_shift;
    if (io->register_bytes < 2u * (size_t)ctrl->num_pages * stride ||
        io->register_bytes < SMMU_GR0_S2CR(ctrl->num_smrs))
        return ArmSmmu4KBadRange;

    unsigned num_sidb = (ctrl->id0 >> 9) & 0xfu;
    if (ctrl->exids) {
        ctrl->sid_mask = 0xffffu;
        ctrl->mask_field_max = 0xffffu;
    } else {
        if (!num_sidb || num_sidb > 15u)
            return ArmSmmu4KUnsupported;
        ctrl->sid_mask = (uint16_t)((1u << num_sidb) - 1u);
        ctrl->mask_field_max = 0x7fffu;
    }

    /* Preserve every firmware/bootloader-programmed SMR and its target context bank. */
    for (unsigned slot = 0; slot < ctrl->num_smrs; ++slot) {
        uint32_t smr = 0, s2cr = 0;
        if (io->read32(io->cookie, SMMU_GR0_SMR(slot), &smr) ||
            io->read32(io->cookie, SMMU_GR0_S2CR(slot), &s2cr))
            return ArmSmmu4KIoError;
        if (smr_is_valid(ctrl->exids, smr, s2cr)) {
            ctrl->smr_reserved[slot] = 1u;
            ctrl->active_smr_valid[slot] = 1u;
            ctrl->active_smrs[slot].sid = (uint16_t)(smr & ctrl->sid_mask);
            ctrl->active_smrs[slot].mask = (uint16_t)((smr >> 16) & ctrl->mask_field_max);
            unsigned s2cr_type = (s2cr >> 16) & 3u;
            unsigned cb = s2cr & 0xffu;
            if (s2cr_type == S2CR_TYPE_TRANS && cb < ctrl->num_banks)
                ctrl->bank_reserved[cb] = 1u;
        }
    }

    /* Preserve Stage-2 banks and any bank already enabled by firmware/TZ. */
    for (unsigned bank = 0; bank < ctrl->num_banks; ++bank) {
        if (bank < ctrl->num_s2_banks) {
            ctrl->bank_reserved[bank] = 1u;
            continue;
        }
        uint32_t sctlr = 0;
        if (io->read32(io->cookie, bank_cb_offset(ctrl, bank) + SMMU_CB_SCTLR, &sctlr))
            return ArmSmmu4KIoError;
        if (sctlr & 1u)
            ctrl->bank_reserved[bank] = 1u;
    }

    for (unsigned i = 0; i < handoff_count; ++i)
        ctrl->handoff[i] = handoff[i];
    ctrl->handoff_count = handoff_count;

    for (unsigned i = 0; i < actlr_count; ++i)
        ctrl->actlr_rules[i] = actlr_rules[i];
    ctrl->actlr_count = actlr_count;

    ctrl->initialized = 1u;
    return ArmSmmu4KSuccess;
}

static int validate_stream_spec(const PaganiSmmuController *ctrl, PaganiSmmuStreamSpec spec)
{
    if ((spec.sid & ~ctrl->sid_mask) != 0)
        return 0;
    if ((spec.mask & ~ctrl->mask_field_max) != 0)
        return 0;
    if ((spec.sid & spec.mask) != 0)
        return 0;
    return 1;
}

static int find_matching_actlr(const PaganiSmmuController *ctrl,
                               const PaganiSmmuStreamSpec *streams, unsigned count,
                               uint32_t *out_actlr)
{
    for (unsigned i = 0; i < count; ++i) {
        for (unsigned j = 0; j < ctrl->actlr_count; ++j) {
            PaganiSmmuStreamSpec rule = { ctrl->actlr_rules[j].sid, ctrl->actlr_rules[j].mask };
            if (pagani_smmu_streams_overlap(streams[i], rule, ctrl->sid_mask)) {
                *out_actlr = ctrl->actlr_rules[j].actlr;
                return 1;
            }
        }
    }
    return 0;
}

static void quarantine_slots(const PaganiSmmuController *ctrl, const unsigned *slots, unsigned count)
{
    for (unsigned i = 0; i < count; ++i) {
        size_t s2cr_off = SMMU_GR0_S2CR(slots[i]);
        size_t smr_off = SMMU_GR0_SMR(slots[i]);
        (void)ctrl->io->write32(ctrl->io->cookie, s2cr_off, S2CR_TYPE_FAULT);
        (void)ctrl->io->barrier(ctrl->io->cookie);
        (void)ctrl->io->write32(ctrl->io->cookie, smr_off, 0u);
        (void)ctrl->io->barrier(ctrl->io->cookie);
    }
}

ArmSmmu4KStatus pagani_smmu_domain_create(
    PaganiSmmuController *ctrl,
    PaganiSmmuDomain *domain,
    const PaganiSmmuAllocator *alloc,
    const ArmSmmu4KTablePages *table_pages,
    uint64_t root_physical,
    const PaganiSmmuStreamSpec *streams, unsigned stream_count,
    uint64_t aperture_base, uint64_t aperture_size,
    unsigned coherent,
    unsigned poll_budget)
{
    if (!ctrl || !ctrl->initialized || !domain || !alloc || !alloc->alloc_zero || !alloc->free_mem ||
        !table_pages || !streams || !stream_count || stream_count > PAGANI_SMMU_MAX_STREAMS ||
        !aperture_size || ((aperture_base | aperture_size | root_physical) & (PAGANI_SMMU_PAGE_SIZE - 1u)) ||
        !poll_budget)
        return ArmSmmu4KArgument;

    unsigned input_bits = ctrl->va_bits;
    if (ctrl->use_3_lvl_tables && input_bits > 36u)
        input_bits = 36u;
    uint64_t va_limit = (input_bits >= 64u) ? UINT64_MAX : (UINT64_C(1) << input_bits);
    if (aperture_base >= va_limit || aperture_size > va_limit - aperture_base)
        return ArmSmmu4KBadRange;

    /* Validate all stream specs and check pairwise/handoff/active-hardware overlap. */
    for (unsigned i = 0; i < stream_count; ++i) {
        if (!validate_stream_spec(ctrl, streams[i]))
            return ArmSmmu4KArgument;
        for (unsigned j = 0; j < i; ++j) {
            if (pagani_smmu_streams_overlap(streams[i], streams[j], ctrl->sid_mask))
                return ArmSmmu4KOverlap;
        }
        for (unsigned h = 0; h < ctrl->handoff_count; ++h) {
            if (pagani_smmu_streams_overlap(streams[i], ctrl->handoff[h], ctrl->sid_mask))
                return ArmSmmu4KOverlap;
        }
    }

    /* Rescan live hardware SMRs so an external/firmware stream can never be silently overlapped.
     * Exception: unowned, non-handoff exact unmasked bootloader entries (such as Fastboot's
     * leftover USB SID 0x40) may be cleanly taken over and consolidated once the new context bank
     * is programmed and verified. */
    unsigned reuse_slots[PAGANI_SMMU_MAX_STREAMS];
    for (unsigned i = 0; i < PAGANI_SMMU_MAX_STREAMS; ++i)
        reuse_slots[i] = PAGANI_SMMU_MAX_SMRS;
    unsigned dup_slots[PAGANI_SMMU_MAX_SMRS];
    unsigned dup_count = 0;

    for (unsigned slot = 0; slot < ctrl->num_smrs; ++slot) {
        uint32_t smr = 0, s2cr = 0;
        if (ctrl->io->read32(ctrl->io->cookie, SMMU_GR0_SMR(slot), &smr) ||
            ctrl->io->read32(ctrl->io->cookie, SMMU_GR0_S2CR(slot), &s2cr))
            return ArmSmmu4KIoError;
        if (smr_is_valid(ctrl->exids, smr, s2cr)) {
            PaganiSmmuStreamSpec existing = {
                (uint16_t)(smr & ctrl->sid_mask),
                (uint16_t)((smr >> 16) & ctrl->mask_field_max)
            };
            for (unsigned i = 0; i < stream_count; ++i) {
                if (pagani_smmu_streams_overlap(streams[i], existing, ctrl->sid_mask)) {
                    if (ctrl->smr_owned[slot] || existing.mask != 0 || streams[i].mask != 0 ||
                        existing.sid != streams[i].sid)
                        return ArmSmmu4KOverlap;
                    if (reuse_slots[i] == PAGANI_SMMU_MAX_SMRS)
                        reuse_slots[i] = slot;
                    else if (dup_count < PAGANI_SMMU_MAX_SMRS)
                        dup_slots[dup_count++] = slot;
                }
            }
        }
    }

    /* Select stream_count SMR slots (reusing exact unowned bootloader slots where present). */
    unsigned chosen_slots[PAGANI_SMMU_MAX_STREAMS];
    unsigned next_free = 0;
    for (unsigned i = 0; i < stream_count; ++i) {
        if (reuse_slots[i] < ctrl->num_smrs) {
            chosen_slots[i] = reuse_slots[i];
            continue;
        }
        unsigned picked = PAGANI_SMMU_MAX_SMRS;
        for (; next_free < ctrl->num_smrs; ++next_free) {
            unsigned s = next_free;
            if (ctrl->smr_reserved[s] || ctrl->smr_owned[s] || ctrl->active_smr_valid[s])
                continue;
            uint32_t smr = 0, s2cr = 0;
            if (ctrl->io->read32(ctrl->io->cookie, SMMU_GR0_SMR(s), &smr) ||
                ctrl->io->read32(ctrl->io->cookie, SMMU_GR0_S2CR(s), &s2cr))
                return ArmSmmu4KIoError;
            if (smr_is_valid(ctrl->exids, smr, s2cr)) {
                ctrl->smr_reserved[s] = 1u;
                ctrl->active_smr_valid[s] = 1u;
                continue;
            }
            picked = s;
            next_free = s + 1u;
            break;
        }
        if (picked >= ctrl->num_smrs)
            return ArmSmmu4KCapacity;
        chosen_slots[i] = picked;
    }

    memset(domain, 0, sizeof(*domain));
    domain->ctrl = ctrl;
    domain->alloc = *alloc;
    domain->stream_count = stream_count;
    domain->aperture_base = aperture_base;
    domain->aperture_size = aperture_size;
    domain->coherent = (coherent || ctrl->dma_coherent) ? 1u : 0u;
    for (unsigned i = 0; i < stream_count; ++i) {
        domain->slots[i] = chosen_slots[i];
        domain->streams[i] = streams[i];
    }

    domain->arena.config.input_bits = input_bits;
    domain->arena.config.output_bits = ctrl->pa_bits;
    domain->arena.config.table_physical = root_physical;
    domain->arena.config.leaf_budget = (size_t)(aperture_size / PAGANI_SMMU_PAGE_SIZE);
    domain->arena.iova = aperture_base;
    domain->arena.bytes = aperture_size;
    domain->arena.upper_region = 0u;
    domain->arena.pages = table_pages;

    ArmSmmu4KStatus st = ArmSmmu4KLivePrepare(&domain->arena, &domain->live_state);
    if (st != ArmSmmu4KSuccess)
        return st;

    uint32_t actlr = 0;
    int has_actlr = find_matching_actlr(ctrl, streams, stream_count, &actlr);

    domain->ctx_cfg.lower = &domain->arena.config;
    domain->ctx_cfg.upper = NULL;
    domain->ctx_cfg.lower_tables = &domain->live_state.tables;
    domain->ctx_cfg.upper_tables = NULL;
    domain->ctx_cfg.id0 = ctrl->id0;
    domain->ctx_cfg.id2 = ctrl->id2;
    domain->ctx_cfg.coherent_walk = domain->coherent;
    domain->ctx_cfg.stall_on_fault = 0u;
    domain->ctx_cfg.continue_after_fault = 0u;
    domain->ctx_cfg.ttbr0_switched = 0u;

    /* Select an unused, HLOS-writable context bank; skip RAZ/WI TZ/hypervisor-protected banks. */
    unsigned chosen_bank = PAGANI_SMMU_MAX_BANKS;
    ArmSmmu4KStatus last_prog_st = ArmSmmu4KCapacity;
    for (unsigned b = ctrl->num_s2_banks; b < ctrl->num_banks; ++b) {
        if (ctrl->bank_reserved[b] || ctrl->bank_owned[b])
            continue;
        uint32_t sctlr = 0;
        if (ctrl->io->read32(ctrl->io->cookie, bank_cb_offset(ctrl, b) + SMMU_CB_SCTLR, &sctlr))
            return ArmSmmu4KIoError;
        if (sctlr & 1u) {
            ctrl->bank_reserved[b] = 1u;
            continue;
        }

        if (has_actlr) {
            (void)ctrl->io->write32(ctrl->io->cookie, bank_cb_offset(ctrl, b) + SMMU_CB_ACTLR, actlr);
            (void)ctrl->io->barrier(ctrl->io->cookie);
        }

        domain->bank = b;
        domain->asid = b + 1u; /* Unique non-zero ASID; safe even with ASIDPNE=0. */
        domain->ctx_cfg.asid = domain->asid;

        ArmSmmu4KProgramResult prog;
        st = ArmSmmu4KProgramDisabledContext(ctrl->io, b, &domain->ctx_cfg, poll_budget, &prog);
        if (st == ArmSmmu4KSuccess) {
            chosen_bank = b;
            break;
        }
        if (prog.must_retain_tables) {
            ctrl->bank_owned[b] = 1u;
            domain->poisoned = 1u;
            return st;
        }
        if (st == ArmSmmu4KStateMismatch || st == ArmSmmu4KBusy) {
            ctrl->bank_reserved[b] = 1u;
            last_prog_st = st;
            continue;
        }
        return st;
    }
    if (chosen_bank >= ctrl->num_banks)
        return last_prog_st;

    /* Detach any duplicate exact bootloader SMRs before activating the consolidated slot. */
    for (unsigned d = 0; d < dup_count; ++d) {
        unsigned slot = dup_slots[d];
        size_t s2cr_off = SMMU_GR0_S2CR(slot);
        size_t smr_off = SMMU_GR0_SMR(slot);
        uint32_t rb = 0;
        if (ctrl->io->write32(ctrl->io->cookie, s2cr_off, S2CR_TYPE_FAULT) ||
            ctrl->io->barrier(ctrl->io->cookie) ||
            ctrl->io->write32(ctrl->io->cookie, smr_off, 0u) ||
            ctrl->io->barrier(ctrl->io->cookie) ||
            ctrl->io->read32(ctrl->io->cookie, smr_off, &rb) ||
            smr_is_valid(ctrl->exids, rb, S2CR_TYPE_FAULT)) {
            return ArmSmmu4KStateMismatch;
        }
        ctrl->smr_reserved[slot] = 0u;
        ctrl->active_smr_valid[slot] = 0u;
    }

    /* Reserve bank & slots before publishing SMRs. */
    ctrl->bank_owned[chosen_bank] = 1u;
    unsigned touched = 0;
    for (unsigned i = 0; i < stream_count; ++i) {
        unsigned slot = chosen_slots[i];
        size_t smr_off = SMMU_GR0_SMR(slot);
        size_t s2cr_off = SMMU_GR0_S2CR(slot);
        uint32_t want_smr = encode_smr(ctrl->exids, ctrl->mask_field_max, ctrl->sid_mask, streams[i]);
        uint32_t want_s2cr_init = chosen_bank & 0xffu;
        uint32_t want_s2cr_final = want_s2cr_init | s2cr_valid_bit(ctrl->exids);
        uint32_t rb = 0;

        touched = i + 1u;
        /* Keep EXIDVALID clear while changing SMR so the slot never activates a stale SID. */
        if (ctrl->io->write32(ctrl->io->cookie, s2cr_off, want_s2cr_init) ||
            ctrl->io->barrier(ctrl->io->cookie) ||
            ctrl->io->read32(ctrl->io->cookie, s2cr_off, &rb)) {
            st = ArmSmmu4KIoError;
            goto attach_fail;
        }
        if (rb != want_s2cr_init) {
            st = ArmSmmu4KStateMismatch;
            goto attach_fail;
        }
        if (ctrl->io->write32(ctrl->io->cookie, smr_off, want_smr) ||
            ctrl->io->barrier(ctrl->io->cookie) ||
            ctrl->io->read32(ctrl->io->cookie, smr_off, &rb)) {
            st = ArmSmmu4KIoError;
            goto attach_fail;
        }
        if (rb != want_smr) {
            st = ArmSmmu4KStateMismatch;
            goto attach_fail;
        }
        if (ctrl->exids) {
            if (ctrl->io->write32(ctrl->io->cookie, s2cr_off, want_s2cr_final) ||
                ctrl->io->barrier(ctrl->io->cookie) ||
                ctrl->io->read32(ctrl->io->cookie, s2cr_off, &rb)) {
                st = ArmSmmu4KIoError;
                goto attach_fail;
            }
            if (rb != want_s2cr_final) {
                st = ArmSmmu4KStateMismatch;
                goto attach_fail;
            }
        }
        ctrl->smr_owned[slot] = 1u;
        ctrl->active_smr_valid[slot] = 1u;
        ctrl->active_smrs[slot] = streams[i];
    }

    domain->attached = 1u;
    return ArmSmmu4KSuccess;

attach_fail:
    quarantine_slots(ctrl, chosen_slots, touched);
    for (unsigned i = 0; i < touched; ++i)
        ctrl->smr_owned[chosen_slots[i]] = 1u;
    domain->poisoned = 1u;
    domain->attached = 0u;
    return st;
}

static int ensure_mapping_cap(PaganiSmmuDomain *d, size_t need)
{
    if (need <= d->mapping_cap)
        return 1;
    size_t cap = d->mapping_cap ? d->mapping_cap * 2u : 32u;
    while (cap < need) cap *= 2u;
    PaganiSmmuMapping *next = (PaganiSmmuMapping *)d->alloc.alloc_zero(d->alloc.cookie, cap * sizeof(*next));
    if (!next) return 0;
    if (d->mappings) {
        memcpy(next, d->mappings, d->mapping_count * sizeof(*next));
        d->alloc.free_mem(d->alloc.cookie, d->mappings, d->mapping_cap * sizeof(*next));
    }
    d->mappings = next;
    d->mapping_cap = cap;
    return 1;
}

static int ensure_range_cap(PaganiSmmuDomain *d, size_t need)
{
    if (need <= d->range_cap)
        return 1;
    size_t cap = d->range_cap ? d->range_cap * 2u : 64u;
    while (cap < need) cap *= 2u;
    ArmSmmu4KRange *next = (ArmSmmu4KRange *)d->alloc.alloc_zero(d->alloc.cookie, cap * sizeof(*next));
    if (!next) return 0;
    if (d->ranges) {
        memcpy(next, d->ranges, d->range_count * sizeof(*next));
        d->alloc.free_mem(d->alloc.cookie, d->ranges, d->range_cap * sizeof(*next));
    }
    d->ranges = next;
    d->range_cap = cap;

    if (cap > d->alias_scratch_cap) {
        uint32_t *scratch = (uint32_t *)d->alloc.alloc_zero(d->alloc.cookie, cap * sizeof(*scratch));
        if (scratch) {
            if (d->alias_scratch)
                d->alloc.free_mem(d->alloc.cookie, d->alias_scratch, d->alias_scratch_cap * sizeof(*scratch));
            d->alias_scratch = scratch;
            d->alias_scratch_cap = cap;
            d->arena.alias_scratch = scratch;
            d->arena.alias_scratch_entries = cap;
        }
    }
    return 1;
}

static uint64_t align_up_u64(uint64_t val, uint64_t align)
{
    uint64_t mask = align - 1u;
    if (val > UINT64_MAX - mask)
        return UINT64_MAX;
    return (val + mask) & ~mask;
}

/* First-fit aligned IOVA allocator across sorted domain->mappings[]. */
static ArmSmmu4KStatus alloc_iova(const PaganiSmmuDomain *d, uint64_t bytes, uint64_t alignment,
                                  unsigned max_bits, uint64_t *out_iova, size_t *insert_idx)
{
    if (!bytes || (bytes & (PAGANI_SMMU_PAGE_SIZE - 1u)))
        return ArmSmmu4KArgument;
    if (alignment < PAGANI_SMMU_PAGE_SIZE)
        alignment = PAGANI_SMMU_PAGE_SIZE;
    if ((alignment & (alignment - 1u)) != 0)
        return ArmSmmu4KArgument;

    uint64_t end = d->aperture_base + d->aperture_size;
    if (max_bits && max_bits < 64u) {
        uint64_t cap = UINT64_C(1) << max_bits;
        if (cap < end)
            end = cap;
    }
    if (end <= d->aperture_base || bytes > end - d->aperture_base)
        return ArmSmmu4KCapacity;

    uint64_t cursor = d->aperture_base;
    for (size_t i = 0; i < d->mapping_count; ++i) {
        uint64_t cand = align_up_u64(cursor, alignment);
        if (cand < cursor || cand > end || bytes > end - cand)
            return ArmSmmu4KCapacity;
        if (cand + bytes <= d->mappings[i].iova) {
            *out_iova = cand;
            *insert_idx = i;
            return ArmSmmu4KSuccess;
        }
        uint64_t m_end = d->mappings[i].iova + d->mappings[i].bytes;
        if (m_end > cursor)
            cursor = m_end;
    }
    uint64_t cand = align_up_u64(cursor, alignment);
    if (cand < cursor || cand > end || bytes > end - cand)
        return ArmSmmu4KCapacity;
    *out_iova = cand;
    *insert_idx = d->mapping_count;
    return ArmSmmu4KSuccess;
}

static size_t range_lower_bound(const ArmSmmu4KRange *ranges, size_t count, uint64_t iova)
{
    size_t lo = 0, hi = count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        if (ranges[mid].iova < iova) lo = mid + 1u;
        else hi = mid;
    }
    return lo;
}

static void insert_ranges(PaganiSmmuDomain *d, const ArmSmmu4KRange *add, size_t add_count)
{
    if (!add_count) return;
    size_t pos = range_lower_bound(d->ranges, d->range_count, add[0].iova);
    if (pos < d->range_count)
        memmove(&d->ranges[pos + add_count], &d->ranges[pos],
                (d->range_count - pos) * sizeof(ArmSmmu4KRange));
    memcpy(&d->ranges[pos], add, add_count * sizeof(ArmSmmu4KRange));
    d->range_count += add_count;
}

static void remove_ranges(PaganiSmmuDomain *d, size_t pos, size_t remove_count)
{
    if (!remove_count) return;
    size_t tail = d->range_count - (pos + remove_count);
    if (tail)
        memmove(&d->ranges[pos], &d->ranges[pos + remove_count], tail * sizeof(ArmSmmu4KRange));
    d->range_count -= remove_count;
}

static void insert_mapping(PaganiSmmuDomain *d, size_t idx, const PaganiSmmuMapping *m)
{
    if (idx < d->mapping_count)
        memmove(&d->mappings[idx + 1u], &d->mappings[idx],
                (d->mapping_count - idx) * sizeof(PaganiSmmuMapping));
    d->mappings[idx] = *m;
    d->mapping_count += 1u;
}

static void remove_mapping(PaganiSmmuDomain *d, size_t idx)
{
    size_t tail = d->mapping_count - (idx + 1u);
    if (tail)
        memmove(&d->mappings[idx], &d->mappings[idx + 1u], tail * sizeof(PaganiSmmuMapping));
    d->mapping_count -= 1u;
}

ArmSmmu4KStatus pagani_smmu_domain_map(
    PaganiSmmuDomain *domain,
    const PaganiSmmuPhysSeg *segs, size_t seg_count,
    uint64_t page_offset, uint64_t requested_length,
    uint64_t alignment, unsigned max_address_bits,
    unsigned permissions,
    const ArmSmmu4KLiveVisibility *visibility,
    unsigned poll_budget,
    uint64_t *out_iova)
{
    if (!domain || !domain->attached || !segs || !seg_count || !visibility || !out_iova || !poll_budget)
        return ArmSmmu4KArgument;
    if (domain->poisoned || domain->live_state.poisoned)
        return ArmSmmu4KFault;
    if (page_offset >= PAGANI_SMMU_PAGE_SIZE || !(permissions & ArmSmmu4KRead) || (permissions & ~15u))
        return ArmSmmu4KArgument;

    /* Validate segments & sum total 4 KiB-aligned bytes. */
    uint64_t total_bytes = 0;
    for (size_t i = 0; i < seg_count; ++i) {
        if (!segs[i].bytes || ((segs[i].physical | segs[i].bytes) & (PAGANI_SMMU_PAGE_SIZE - 1u)))
            return ArmSmmu4KBadRange;
        if (segs[i].bytes > UINT64_MAX - total_bytes)
            return ArmSmmu4KBadRange;
        total_bytes += segs[i].bytes;
    }
    if (requested_length && (page_offset + requested_length > total_bytes))
        return ArmSmmu4KBadRange;

    uint64_t iova = 0;
    size_t insert_idx = 0;
    ArmSmmu4KStatus st = alloc_iova(domain, total_bytes, alignment, max_address_bits, &iova, &insert_idx);
    if (st != ArmSmmu4KSuccess)
        return st;

    /* Preallocate capacity for mapping & ranges BEFORE mutating hardware tables. */
    if (!ensure_mapping_cap(domain, domain->mapping_count + 1u) ||
        !ensure_range_cap(domain, domain->range_count + seg_count))
        return ArmSmmu4KCapacity;

    ArmSmmu4KRange *changes = (ArmSmmu4KRange *)domain->alloc.alloc_zero(
        domain->alloc.cookie, seg_count * sizeof(*changes));
    if (!changes)
        return ArmSmmu4KCapacity;

    /* Coalesce physically adjacent segments to keep range table compact. */
    size_t change_count = 0;
    uint64_t cursor_iova = iova;
    unsigned wb = domain->coherent ? 1u : 0u;
    unsigned sh = domain->coherent ? 3u : 2u; /* ISH for coherent WB/WA, OSH for NC. */
    for (size_t i = 0; i < seg_count; ++i) {
        if (change_count &&
            changes[change_count - 1u].physical + changes[change_count - 1u].bytes == segs[i].physical) {
            changes[change_count - 1u].bytes += segs[i].bytes;
        } else {
            changes[change_count].iova = cursor_iova;
            changes[change_count].physical = segs[i].physical;
            changes[change_count].bytes = segs[i].bytes;
            changes[change_count].permissions = permissions;
            changes[change_count].writeback = wb;
            changes[change_count].shareability = sh;
            change_count += 1u;
        }
        cursor_iova += segs[i].bytes;
    }

    ArmSmmu4KLiveRegion lower = {
        &domain->arena, &domain->live_state, domain->ranges, domain->range_count
    };
    ArmSmmu4KLiveResult res;
    st = ArmSmmu4KLiveUpdateContextBatch(
        domain->ctrl->io, domain->bank, &domain->ctx_cfg,
        &lower, NULL, 0u, visibility,
        changes, change_count, 1u, poll_budget, &res);

    if (st != ArmSmmu4KSuccess) {
        if (domain->live_state.poisoned) {
            domain->poisoned = 1u;
            /* Pin IOVA as quarantined so it can never be reused. */
            PaganiSmmuMapping m = {
                iova, total_bytes, page_offset,
                requested_length ? requested_length : total_bytes,
                permissions, 0u, 1u
            };
            insert_mapping(domain, insert_idx, &m);
        }
        domain->alloc.free_mem(domain->alloc.cookie, changes, seg_count * sizeof(*changes));
        return st;
    }

    insert_ranges(domain, changes, change_count);
    PaganiSmmuMapping m = {
        iova, total_bytes, page_offset,
        requested_length ? requested_length : total_bytes,
        permissions, 0u, 0u
    };
    insert_mapping(domain, insert_idx, &m);
    domain->alloc.free_mem(domain->alloc.cookie, changes, seg_count * sizeof(*changes));
    *out_iova = iova + page_offset;
    return ArmSmmu4KSuccess;
}

ArmSmmu4KStatus pagani_smmu_domain_reserve(
    PaganiSmmuDomain *domain,
    uint64_t bytes, uint64_t alignment, unsigned max_address_bits,
    unsigned permissions,
    uint64_t *out_iova)
{
    if (!domain || !domain->attached || !bytes || !out_iova)
        return ArmSmmu4KArgument;
    if (domain->poisoned || domain->live_state.poisoned)
        return ArmSmmu4KFault;
    uint64_t aligned = align_up_u64(bytes, PAGANI_SMMU_PAGE_SIZE);
    if (aligned == UINT64_MAX)
        return ArmSmmu4KBadRange;

    uint64_t iova = 0;
    size_t insert_idx = 0;
    ArmSmmu4KStatus st = alloc_iova(domain, aligned, alignment, max_address_bits, &iova, &insert_idx);
    if (st != ArmSmmu4KSuccess)
        return st;
    if (!ensure_mapping_cap(domain, domain->mapping_count + 1u))
        return ArmSmmu4KCapacity;

    PaganiSmmuMapping m = { iova, aligned, 0u, bytes, permissions, 1u, 0u };
    insert_mapping(domain, insert_idx, &m);
    *out_iova = iova;
    return ArmSmmu4KSuccess;
}

static int find_mapping(const PaganiSmmuDomain *d, uint64_t iova, size_t *out_idx)
{
    size_t lo = 0, hi = d->mapping_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        uint64_t base = d->mappings[mid].iova;
        uint64_t exact = base + d->mappings[mid].page_offset;
        if (iova == exact || (d->mappings[mid].page_offset == 0 && iova == base)) {
            *out_idx = mid;
            return 1;
        }
        if (iova < base) hi = mid;
        else lo = mid + 1u;
    }
    return 0;
}

ArmSmmu4KStatus pagani_smmu_domain_insert(
    PaganiSmmuDomain *domain,
    uint64_t map_iova, uint64_t offset,
    uint64_t physical, uint64_t bytes,
    unsigned permissions,
    const ArmSmmu4KLiveVisibility *visibility,
    unsigned poll_budget)
{
    if (!domain || !domain->attached || !visibility || !bytes || !poll_budget)
        return ArmSmmu4KArgument;
    if (domain->poisoned || domain->live_state.poisoned)
        return ArmSmmu4KFault;
    if (((map_iova | offset | physical | bytes) & (PAGANI_SMMU_PAGE_SIZE - 1u)) != 0 ||
        !(permissions & ArmSmmu4KRead) || (permissions & ~15u))
        return ArmSmmu4KBadRange;

    size_t idx = 0;
    if (!find_mapping(domain, map_iova, &idx))
        return ArmSmmu4KBadRange;
    const PaganiSmmuMapping *m = &domain->mappings[idx];
    if (!m->reserved_only || m->quarantined || offset > m->bytes || bytes > m->bytes - offset)
        return ArmSmmu4KBadRange;
    if (!ensure_range_cap(domain, domain->range_count + 1u))
        return ArmSmmu4KCapacity;

    ArmSmmu4KRange change;
    change.iova = m->iova + offset;
    change.physical = physical;
    change.bytes = bytes;
    change.permissions = permissions;
    change.writeback = domain->coherent ? 1u : 0u;
    change.shareability = domain->coherent ? 3u : 2u;

    ArmSmmu4KLiveRegion lower = {
        &domain->arena, &domain->live_state, domain->ranges, domain->range_count
    };
    ArmSmmu4KLiveResult res;
    ArmSmmu4KStatus st = ArmSmmu4KLiveUpdateContextBatch(
        domain->ctrl->io, domain->bank, &domain->ctx_cfg,
        &lower, NULL, 0u, visibility,
        &change, 1u, 1u, poll_budget, &res);
    if (st != ArmSmmu4KSuccess) {
        if (domain->live_state.poisoned)
            domain->poisoned = 1u;
        return st;
    }
    insert_ranges(domain, &change, 1u);
    return ArmSmmu4KSuccess;
}

ArmSmmu4KStatus pagani_smmu_domain_unmap(
    PaganiSmmuDomain *domain,
    uint64_t iova, uint64_t expected_length,
    const ArmSmmu4KLiveVisibility *visibility,
    unsigned poll_budget)
{
    if (!domain || !domain->attached || !visibility || !poll_budget)
        return ArmSmmu4KArgument;
    if (domain->poisoned || domain->live_state.poisoned)
        return ArmSmmu4KFault;

    size_t idx = 0;
    if (!find_mapping(domain, iova, &idx))
        return ArmSmmu4KBadRange;

    PaganiSmmuMapping *m = &domain->mappings[idx];
    if (m->quarantined)
        return ArmSmmu4KFault;
    if (expected_length && expected_length != m->requested_length && expected_length != m->bytes)
        return ArmSmmu4KBadRange;

    uint64_t base = m->iova;
    uint64_t end = base + m->bytes;
    size_t first = range_lower_bound(domain->ranges, domain->range_count, base);
    size_t count = 0;
    while (first + count < domain->range_count &&
           domain->ranges[first + count].iova < end) {
        if (domain->ranges[first + count].iova + domain->ranges[first + count].bytes > end)
            return ArmSmmu4KStateMismatch;
        count += 1u;
    }

    if (count == 0) {
        if (!m->reserved_only)
            return ArmSmmu4KStateMismatch;
        remove_mapping(domain, idx);
        return ArmSmmu4KSuccess;
    }

    ArmSmmu4KRange *to_remove = (ArmSmmu4KRange *)domain->alloc.alloc_zero(
        domain->alloc.cookie, count * sizeof(*to_remove));
    if (!to_remove)
        return ArmSmmu4KCapacity;
    memcpy(to_remove, &domain->ranges[first], count * sizeof(*to_remove));

    ArmSmmu4KLiveRegion lower = {
        &domain->arena, &domain->live_state, domain->ranges, domain->range_count
    };
    ArmSmmu4KLiveResult res;
    ArmSmmu4KStatus st = ArmSmmu4KLiveUpdateContextBatch(
        domain->ctrl->io, domain->bank, &domain->ctx_cfg,
        &lower, NULL, 0u, visibility,
        to_remove, count, 0u, poll_budget, &res);

    domain->alloc.free_mem(domain->alloc.cookie, to_remove, count * sizeof(*to_remove));

    if (st != ArmSmmu4KSuccess || !res.translation_removed || res.must_retain_resources ||
        domain->live_state.poisoned) {
        /* Poison domain and pin the IOVA/ranges forever so backing cannot be reused prematurely. */
        domain->poisoned = 1u;
        m->quarantined = 1u;
        return st != ArmSmmu4KSuccess ? st : ArmSmmu4KFault;
    }

    remove_ranges(domain, first, count);
    remove_mapping(domain, idx);
    return ArmSmmu4KSuccess;
}

uint64_t pagani_smmu_domain_translate(const PaganiSmmuDomain *domain, uint64_t iova)
{
    if (!domain || !domain->attached || !domain->range_count)
        return 0u;
    size_t lo = 0, hi = domain->range_count;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2u;
        const ArmSmmu4KRange *r = &domain->ranges[mid];
        if (iova < r->iova) hi = mid;
        else if (iova - r->iova >= r->bytes) lo = mid + 1u;
        else return r->physical + (iova - r->iova);
    }
    return 0u;
}

int pagani_smmu_handle_global_fault(PaganiSmmuController *ctrl, PaganiSmmuGlobalFault *out)
{
    if (!ctrl || !ctrl->initialized)
        return 0;
    uint32_t gfsr = 0, gfsynr0 = 0, gfsynr1 = 0;
    uint64_t gfar = 0;
    if (ctrl->io->read32(ctrl->io->cookie, SMMU_GR0_GFSR, &gfsr) || !gfsr)
        return 0;
    (void)ctrl->io->read64(ctrl->io->cookie, SMMU_GR0_GFAR, &gfar);
    (void)ctrl->io->read32(ctrl->io->cookie, SMMU_GR0_GFSYNR0, &gfsynr0);
    (void)ctrl->io->read32(ctrl->io->cookie, SMMU_GR0_GFSYNR1, &gfsynr1);
    (void)ctrl->io->write32(ctrl->io->cookie, SMMU_GR0_GFSR, gfsr);
    (void)ctrl->io->barrier(ctrl->io->cookie);

    ctrl->global_fault.gfsr = gfsr;
    ctrl->global_fault.gfsynr0 = gfsynr0;
    ctrl->global_fault.gfsynr1 = gfsynr1;
    ctrl->global_fault.gfar = gfar;
    ctrl->global_fault.count += 1u;
    if (out)
        *out = ctrl->global_fault;
    return 1;
}

int pagani_smmu_handle_context_fault(PaganiSmmuController *ctrl, unsigned bank, PaganiSmmuContextFault *out)
{
    if (!ctrl || !ctrl->initialized || bank >= ctrl->num_banks || !ctrl->bank_owned[bank])
        return 0;
    size_t cb = bank_cb_offset(ctrl, bank);
    uint32_t fsr = 0, fsynr0 = 0, frsynra = 0;
    uint64_t far = 0;
    if (ctrl->io->read32(ctrl->io->cookie, cb + SMMU_CB_FSR, &fsr) || !(fsr & FSR_FAULT_MASK))
        return 0;
    (void)ctrl->io->read64(ctrl->io->cookie, cb + SMMU_CB_FAR, &far);
    (void)ctrl->io->read32(ctrl->io->cookie, cb + SMMU_CB_FSYNR0, &fsynr0);
    (void)ctrl->io->read32(ctrl->io->cookie, cb + SMMU_CB_FRSYNRA, &frsynra);
    (void)ctrl->io->write32(ctrl->io->cookie, cb + SMMU_CB_FSR, fsr);
    if (fsr & FSR_SS_STALL)
        (void)ctrl->io->write32(ctrl->io->cookie, cb + SMMU_CB_RESUME, 1u); /* Terminate stalled transaction. */
    (void)ctrl->io->barrier(ctrl->io->cookie);

    PaganiSmmuContextFault *slot = &ctrl->bank_faults[bank];
    slot->fsr = fsr;
    slot->fsynr0 = fsynr0;
    slot->frsynra = frsynra;
    slot->far = far;
    slot->count += 1u;
    if (out)
        *out = *slot;
    return 1;
}
