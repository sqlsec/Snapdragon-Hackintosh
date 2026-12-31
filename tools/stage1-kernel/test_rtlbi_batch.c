// SPDX-License-Identifier: MIT
// Host ASan+UBSan+TSan unit & contract test for patches/xnu-x1e/0050-x1e-batched-refmod-clear.patch:
//  1. phys_attribute_clear_range() batched refmod clear (FEAT_TLBIRANGE)
//  2. flush_mmu_tlb_region_asid_async() non-overlapping chunked range TLBI
//     - < 128 pages -> per-page tlbi vae1is / vaae1is
//     - 128 .. ARM64_TLB_RANGE_MAX_PAGES -> chunked tlbi rvae1is / rvaale1is + <64 tail
//     - > ARM64_TLB_RANGE_MAX_PAGES -> fallback to tlbi aside1is / full TLB flush
//     - boot-arg x1e-range-tlbi-region=0 -> immediate rollback to >64-page tlbi aside1is
//     - read-only hit counter x1e_range_tlbi_region_hits (TSan concurrent stress)
//     - deterministic random fuzz across arbitrary start/end alignments & page counts
//  3. Repository 0050 patch contract audit (fails on unpatched baseline)
//
// Build & run:
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined \
//     tools/stage1-kernel/test_rtlbi_batch.c -o /tmp/test_rtlbi_batch && /tmp/test_rtlbi_batch .
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=thread \
//     tools/stage1-kernel/test_rtlbi_batch.c -o /tmp/test_rtlbi_batch_tsan && /tmp/test_rtlbi_batch_tsan .

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint32_t ppnum_t;
typedef uint64_t vm_offset_t;
typedef uint64_t vm_map_address_t;

#define X1E_RANGE_TLBI_MIN_PAGES 128ULL
#define ARM64_TLB_RANGE_MAX_PAGES (1ULL << 21)
/* Mirror xnu-12377.121.6/osfmk/arm/pmap/pmap.c compile-time invariant */
#define ARM64_FULL_TLB_FLUSH_THRESHOLD ARM64_TLB_RANGE_MAX_PAGES
_Static_assert(ARM64_FULL_TLB_FLUSH_THRESHOLD < (1ULL << (sizeof(ppnum_t) * 8)),
               "ARM64_FULL_TLB_FLUSH_THRESHOLD must remain a compile-time constant < 2^32");

#define TLBI_ASID_SHIFT   48ULL
#define RTLBI_TG_SHIFT    46ULL
#define RTLBI_SCALE_SHIFT 44ULL
#define RTLBI_NUM_SHIFT   39ULL
#define RTLBI_ADDR_MASK   ((1ULL << 37) - 1ULL)

static inline uint64_t tlbi_asid(uint32_t asid) { return ((uint64_t)asid) << TLBI_ASID_SHIFT; }
static inline uint64_t rtlbi_tg(uint64_t shift) {
    uint64_t tg = (shift == 12ULL) ? 1ULL : (shift == 14ULL ? 2ULL : 3ULL);
    return tg << RTLBI_TG_SHIFT;
}
static inline uint64_t rtlbi_scale(unsigned s) { return ((uint64_t)s) << RTLBI_SCALE_SHIFT; }
static inline uint64_t rtlbi_num(unsigned n)   { return ((uint64_t)n) << RTLBI_NUM_SHIFT; }
static inline uint64_t rtlbi_addr(vm_offset_t va, uint64_t shift) { return (va >> shift) & RTLBI_ADDR_MASK; }

/* Exact copy of XNU osfmk/arm64/tlb.h generate_rtlbi_param() */
static inline uint64_t
generate_rtlbi_param(ppnum_t npages, uint32_t asid, vm_offset_t va, uint64_t pmap_page_shift)
{
    assert(npages > 1);
    unsigned order = (unsigned)(sizeof(npages) * 8) - (unsigned)__builtin_clz(npages - 1) - 1;
    unsigned scale = ((order ? order : 1) - 1) / 5;
    unsigned granule = 1U << ((5 * scale) + 1);
    unsigned num = (((npages + granule - 1) & ~(granule - 1)) / granule) - 1;
    assert(scale <= 3);
    assert(num <= 31);
    return tlbi_asid(asid) | rtlbi_tg(pmap_page_shift) | rtlbi_scale(scale) | rtlbi_num(num) |
           rtlbi_addr(va, pmap_page_shift);
}

typedef enum {
    PMAP_TYPE_USER   = 0,
    PMAP_TYPE_KERNEL = 1,
    PMAP_TYPE_NESTED = 2,
} pmap_type_t;

typedef enum {
    FLUSH_KIND_NONE = 0,
    FLUSH_KIND_PER_PAGE,
    FLUSH_KIND_RANGE,
    FLUSH_KIND_FULL_ASID,
    FLUSH_KIND_FULL_ALL,
} flush_kind_t;

/* Hardware decoder for ARMv8.4 TLBI RVAE1IS / RVAALE1IS / VAE1IS / VAAE1IS operand */
typedef struct {
    uint64_t start_page;
    uint64_t end_page;
    uint32_t asid;
    bool     is_range;
    bool     is_all; /* nested (allrange / allentries) */
} flush_op_t;

typedef struct {
    flush_op_t   ops[64];
    size_t       count;
    bool         dsb_ishst_seen;
    bool         sync_seen;
    bool         fallback_called;
    flush_kind_t kind;
} flush_log_t;

static void
record_rtlbi_op(flush_log_t *log, uint64_t operand, uint64_t page_shift, bool is_all)
{
    assert(log->dsb_ishst_seen && "dsb ishst must precede TLBI");
    assert(!log->sync_seen && "TLBI after sync_tlb_flush");
    assert(log->count < 64);

    const uint32_t asid = (uint32_t)(operand >> TLBI_ASID_SHIFT);
    const unsigned scale = (unsigned)((operand >> RTLBI_SCALE_SHIFT) & 0x3ULL);
    const unsigned num = (unsigned)((operand >> RTLBI_NUM_SHIFT) & 0x1FULL);
    const uint64_t base_page = operand & RTLBI_ADDR_MASK;
    const uint64_t pages = ((uint64_t)num + 1ULL) * (1ULL << (5U * scale + 1U));
    (void)page_shift;

    log->ops[log->count++] = (flush_op_t){
        .start_page = base_page,
        .end_page   = base_page + pages,
        .asid       = asid,
        .is_range   = true,
        .is_all     = is_all,
    };
}

static void
record_entries_op(flush_log_t *log, uint32_t asid, vm_map_address_t start_va,
                  vm_map_address_t end_va, uint64_t page_shift, bool is_all)
{
    assert(!log->sync_seen && "TLBI after sync_tlb_flush");
    assert(log->count < 64);
    assert(end_va >= start_va);

    log->ops[log->count++] = (flush_op_t){
        .start_page = (start_va >> page_shift) & RTLBI_ADDR_MASK,
        .end_page   = (end_va >> page_shift) & RTLBI_ADDR_MASK,
        .asid       = asid,
        .is_range   = false,
        .is_all     = is_all,
    };
}

/* Exact chunking loop from 0050-x1e-batched-refmod-clear.patch */
static void
x1e_emit_batched_rtlbi(flush_log_t *log, uint32_t asid, vm_map_address_t fstart,
                       uint64_t npages, uint64_t page_shift, bool is_all, bool do_sync)
{
    log->dsb_ishst_seen = true;
    vm_map_address_t cur_va = fstart;
    uint64_t remaining = npages;
    while (remaining > 0ULL) {
        uint64_t granule;
        if (remaining >= (1ULL << 16)) {
            granule = (1ULL << 16);
        } else if (remaining >= (1ULL << 11)) {
            granule = (1ULL << 11);
        } else if (remaining >= (1ULL << 6)) {
            granule = (1ULL << 6);
        } else {
            record_entries_op(log, asid, cur_va, cur_va + (remaining << page_shift), page_shift, is_all);
            break;
        }
        uint64_t units = remaining / granule;
        if (units > 32ULL) {
            units = 32ULL;
        }
        const uint64_t chunk_pages = units * granule;
        const uint64_t param = generate_rtlbi_param((ppnum_t)chunk_pages, asid, cur_va, page_shift);
        record_rtlbi_op(log, param, page_shift, is_all);
        cur_va += chunk_pages << page_shift;
        remaining -= chunk_pages;
    }
    if (do_sync) {
        log->sync_seen = true;
    }
}

static void
sim_phys_attribute_clear_flush(flush_log_t *log, bool range_avail, pmap_type_t ptype,
                               uint32_t asid, vm_map_address_t outer_start, vm_map_address_t outer_end,
                               vm_map_address_t ptfr_start, vm_map_address_t ptfr_end,
                               uint64_t page_shift)
{
    (void)outer_start;
    (void)outer_end;
    const uint64_t npages = (ptfr_end > ptfr_start) ? ((ptfr_end - ptfr_start) >> page_shift) : 0ULL;
    if (range_avail && (ptype == PMAP_TYPE_USER) &&
        (npages >= X1E_RANGE_TLBI_MIN_PAGES) && (npages <= ARM64_TLB_RANGE_MAX_PAGES)) {
        log->kind = FLUSH_KIND_RANGE;
        x1e_emit_batched_rtlbi(log, asid, ptfr_start, npages, page_shift, false, true);
        return;
    }
    log->fallback_called = true;
}

/* Exact model of flush_mmu_tlb_region_asid_async() with 0050 upgraded BCM2837 path */
static void
sim_flush_mmu_tlb_region_asid_async(flush_log_t *log, bool range_avail, uint32_t region_enable,
                                    uint64_t *hits, pmap_type_t ptype, uint32_t asid,
                                    vm_offset_t va, size_t length, uint64_t page_shift)
{
    const size_t npages = length >> page_shift;
    const size_t full_threshold =
        (range_avail && region_enable) ? (size_t)ARM64_TLB_RANGE_MAX_PAGES : (size_t)64U;
    const size_t range_threshold = (size_t)(X1E_RANGE_TLBI_MIN_PAGES - 1ULL);

    if (npages > full_threshold) {
        if ((asid == 0U) || (ptype == PMAP_TYPE_NESTED)) {
            log->kind = FLUSH_KIND_FULL_ALL;
        } else {
            log->kind = FLUSH_KIND_FULL_ASID;
        }
        log->fallback_called = true;
        return;
    }
    if (range_avail && region_enable && npages > range_threshold) {
        log->kind = FLUSH_KIND_RANGE;
        x1e_emit_batched_rtlbi(log, asid, va, (uint64_t)npages, page_shift,
                               ptype == PMAP_TYPE_NESTED, false);
        __atomic_fetch_add(hits, 1ULL, __ATOMIC_RELAXED);
        return;
    }
    log->kind = FLUSH_KIND_PER_PAGE;
    if (npages > 0) {
        record_entries_op(log, asid, va, va + length, page_shift, ptype == PMAP_TYPE_NESTED);
    }
}

/* Verify that log->ops partitions [base_page, base_page + npages) contiguously
 * with 0 gaps, 0 overlaps, 0 under-flushed pages, and 0 over-flushed pages. */
static void
verify_exact_partition(const flush_log_t *log, uint32_t expected_asid,
                       uint64_t base_page, uint64_t npages, bool expect_sync, bool expect_all)
{
    if (expect_sync) {
        assert(log->dsb_ishst_seen);
        assert(log->sync_seen);
    }
    if (npages == 0ULL) {
        assert(log->count == 0);
        return;
    }
    assert(log->count > 0);

    uint64_t cursor = base_page;
    for (size_t i = 0; i < log->count; i++) {
        assert(log->ops[i].asid == expected_asid);
        assert(log->ops[i].is_all == expect_all);
        assert(log->ops[i].start_page == cursor);
        assert(log->ops[i].end_page > log->ops[i].start_page);
        cursor = log->ops[i].end_page;
    }
    assert(cursor == base_page + npages);
}

static uint64_t
xorshift64(uint64_t *state)
{
    uint64_t x = *state;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *state = x;
    return x;
}

static void
test_exact_coverage_sweep(void)
{
    const uint64_t page_shift = 12ULL; /* 4 KiB */
    const uint32_t asid = 0x42U;
    const uint64_t base_vas[] = {
        0x0000000100000000ULL,         /* 4 GiB aligned */
        0x0000000100001000ULL,         /* +1 page odd alignment */
        0x0000000123456000ULL,         /* arbitrary page-aligned VA */
    };
    const uint64_t test_counts[] = {
        1, 2, 3, 62, 63, 64, 65, 66,
        127, 128, 129, 130, 191, 192, 193, 255, 256, 257,
        512, 1023, 1024, 1025,
        2047, 2048, 2049, 2050, 2111, 2112, 2113,
        4095, 4096, 4097, 4160, 4161,
        65535, 65536, 65537, 65600, 67584, 67585,
        131072, 131073, 2097151, 2097152
    };

    for (size_t b = 0; b < sizeof(base_vas) / sizeof(base_vas[0]); b++) {
        const vm_map_address_t base = base_vas[b];
        const uint64_t base_page = base >> page_shift;
        for (size_t i = 0; i < sizeof(test_counts) / sizeof(test_counts[0]); i++) {
            flush_log_t log;
            memset(&log, 0, sizeof(log));
            x1e_emit_batched_rtlbi(&log, asid, base, test_counts[i], page_shift, false, true);
            verify_exact_partition(&log, asid, base_page, test_counts[i], true, false);
            assert(log.count <= 4);
        }
    }

    for (uint64_t n = 1; n <= 5000; n++) {
        flush_log_t log;
        memset(&log, 0, sizeof(log));
        const vm_map_address_t base = 0x0000000200003000ULL;
        x1e_emit_batched_rtlbi(&log, asid, base, n, page_shift, false, true);
        verify_exact_partition(&log, asid, base >> page_shift, n, true, false);
        assert(log.count <= 4);
    }

    const uint64_t tricky[] = { 1, 63, 64, 65, 127, 128, 129, 130, 512, 2048, 2050, 4096, 4097, 65536 };
    for (size_t t = 0; t < sizeof(tricky) / sizeof(tricky[0]); t++) {
        const uint64_t n = tricky[t];
        const uint64_t guard = 64ULL;
        uint8_t *seen = calloc(n + 2 * guard, 1);
        assert(seen != NULL);

        flush_log_t log;
        memset(&log, 0, sizeof(log));
        const vm_map_address_t base = (0x100000ULL + guard) << page_shift;
        x1e_emit_batched_rtlbi(&log, asid, base, n, page_shift, false, true);

        const uint64_t origin = 0x100000ULL;
        for (size_t k = 0; k < log.count; k++) {
            for (uint64_t p = log.ops[k].start_page; p < log.ops[k].end_page; p++) {
                assert(p >= origin && p < origin + n + 2 * guard);
                seen[p - origin]++;
            }
        }
        for (uint64_t i = 0; i < n + 2 * guard; i++) {
            if (i >= guard && i < guard + n) {
                assert(seen[i] == 1 && "every target page must be flushed exactly once");
            } else {
                assert(seen[i] == 0 && "adjacent pages outside target range must not be flushed");
            }
        }
        free(seen);
    }

    printf("[PASS] T1 Exact RTLBI chunk coverage (1..5000 + boundary & 65536 bitmap checks, 0 missed, 0 over-flushed)\n");
}

static void
test_policy_gates_and_ptfr_range(void)
{
    const uint64_t page_shift = 12ULL;
    const uint32_t asid = 0x17U;
    flush_log_t log;

    memset(&log, 0, sizeof(log));
    sim_phys_attribute_clear_flush(&log, true, PMAP_TYPE_USER, asid,
        0x100000000ULL, 0x101000000ULL,
        0x100010000ULL, 0x100014000ULL,
        page_shift);
    assert(log.fallback_called && log.count == 0);

    memset(&log, 0, sizeof(log));
    sim_phys_attribute_clear_flush(&log, true, PMAP_TYPE_KERNEL, asid,
        0x100000000ULL, 0x100100000ULL,
        0x100000000ULL, 0x100100000ULL,
        page_shift);
    assert(log.fallback_called && log.count == 0);

    memset(&log, 0, sizeof(log));
    sim_phys_attribute_clear_flush(&log, true, PMAP_TYPE_NESTED, asid,
        0x100000000ULL, 0x100100000ULL,
        0x100000000ULL, 0x100100000ULL,
        page_shift);
    assert(log.fallback_called && log.count == 0);

    memset(&log, 0, sizeof(log));
    sim_phys_attribute_clear_flush(&log, false, PMAP_TYPE_USER, asid,
        0x100000000ULL, 0x100100000ULL,
        0x100000000ULL, 0x100100000ULL,
        page_shift);
    assert(log.fallback_called && log.count == 0);

    memset(&log, 0, sizeof(log));
    sim_phys_attribute_clear_flush(&log, true, PMAP_TYPE_USER, asid,
        0x100000000ULL, 0x100000000ULL + ((ARM64_TLB_RANGE_MAX_PAGES + 1ULL) << page_shift),
        0x100000000ULL, 0x100000000ULL + ((ARM64_TLB_RANGE_MAX_PAGES + 1ULL) << page_shift),
        page_shift);
    assert(log.fallback_called && log.count == 0);

    memset(&log, 0, sizeof(log));
    sim_phys_attribute_clear_flush(&log, true, PMAP_TYPE_USER, asid,
        0x100000000ULL, 0x101000000ULL,
        0x100020000ULL, 0x100020000ULL + (130ULL << page_shift),
        page_shift);
    assert(!log.fallback_called);
    verify_exact_partition(&log, asid, 0x100020000ULL >> page_shift, 130ULL, true, false);
    assert(log.count == 2 && log.ops[0].is_range && !log.ops[1].is_range);

    printf("[PASS] T2 PMAP_TYPE_USER gate, sparse ptfr_start..ptfr_end filter & >max fallback\n");
}

static void
test_region_asid_async_thresholds_and_bootarg(void)
{
    const uint64_t page_shift = 12ULL;
    const uint32_t asid = 0x5AU;
    const vm_offset_t base = 0x0000000180005000ULL;
    uint64_t hits = 0ULL;
    flush_log_t log;

    /* Required boundary page counts: 0, 1, 63, 64, 65, 127 -> per-page tlbi vae1is */
    const uint64_t per_page_cases[] = { 0, 1, 63, 64, 65, 127 };
    for (size_t i = 0; i < sizeof(per_page_cases) / sizeof(per_page_cases[0]); i++) {
        memset(&log, 0, sizeof(log));
        sim_flush_mmu_tlb_region_asid_async(&log, true, 1U, &hits, PMAP_TYPE_USER, asid,
                                            base, (size_t)(per_page_cases[i] << page_shift), page_shift);
        assert(log.kind == FLUSH_KIND_PER_PAGE);
        assert(hits == 0ULL);
        verify_exact_partition(&log, asid, base >> page_shift, per_page_cases[i], false, false);
    }

    /* Range TLBI cases: 128, 129, 512, 4096, 65536, ARM64_TLB_RANGE_MAX_PAGES */
    const uint64_t range_cases[] = { 128, 129, 512, 4096, 65536, ARM64_TLB_RANGE_MAX_PAGES };
    for (size_t i = 0; i < sizeof(range_cases) / sizeof(range_cases[0]); i++) {
        memset(&log, 0, sizeof(log));
        const uint64_t before = hits;
        sim_flush_mmu_tlb_region_asid_async(&log, true, 1U, &hits, PMAP_TYPE_USER, asid,
                                            base, (size_t)(range_cases[i] << page_shift), page_shift);
        assert(log.kind == FLUSH_KIND_RANGE);
        assert(log.dsb_ishst_seen);
        assert(hits == before + 1ULL);
        assert(log.count >= 1 && log.count <= 4);
        assert(log.ops[0].is_range);
        verify_exact_partition(&log, asid, base >> page_shift, range_cases[i], false, false);
    }

    /* Nested pmap uses allrange / allentries */
    memset(&log, 0, sizeof(log));
    sim_flush_mmu_tlb_region_asid_async(&log, true, 1U, &hits, PMAP_TYPE_NESTED, asid,
                                        base, (size_t)(130ULL << page_shift), page_shift);
    assert(log.kind == FLUSH_KIND_RANGE);
    assert(log.count == 2 && log.ops[0].is_range && !log.ops[1].is_range);
    verify_exact_partition(&log, asid, base >> page_shift, 130ULL, false, true);

    /* Above ARM64_TLB_RANGE_MAX_PAGES -> fallback to tlbi aside1is (user) or full all (kernel/nested) */
    memset(&log, 0, sizeof(log));
    sim_flush_mmu_tlb_region_asid_async(&log, true, 1U, &hits, PMAP_TYPE_USER, asid,
                                        base, (size_t)((ARM64_TLB_RANGE_MAX_PAGES + 1ULL) << page_shift), page_shift);
    assert(log.kind == FLUSH_KIND_FULL_ASID && log.fallback_called && log.count == 0);

    memset(&log, 0, sizeof(log));
    sim_flush_mmu_tlb_region_asid_async(&log, true, 1U, &hits, PMAP_TYPE_KERNEL, 0U,
                                        base, (size_t)((ARM64_TLB_RANGE_MAX_PAGES + 1ULL) << page_shift), page_shift);
    assert(log.kind == FLUSH_KIND_FULL_ALL && log.fallback_called && log.count == 0);

    /* Boot-arg rollback: x1e-range-tlbi-region=0 -> 64 stays per-page, 65 & 128 revert to tlbi aside1is */
    const uint64_t hits_frozen = hits;
    memset(&log, 0, sizeof(log));
    sim_flush_mmu_tlb_region_asid_async(&log, true, 0U, &hits, PMAP_TYPE_USER, asid,
                                        base, (size_t)(64ULL << page_shift), page_shift);
    assert(log.kind == FLUSH_KIND_PER_PAGE && hits == hits_frozen);

    memset(&log, 0, sizeof(log));
    sim_flush_mmu_tlb_region_asid_async(&log, true, 0U, &hits, PMAP_TYPE_USER, asid,
                                        base, (size_t)(65ULL << page_shift), page_shift);
    assert(log.kind == FLUSH_KIND_FULL_ASID && hits == hits_frozen);

    memset(&log, 0, sizeof(log));
    sim_flush_mmu_tlb_region_asid_async(&log, true, 0U, &hits, PMAP_TYPE_USER, asid,
                                        base, (size_t)(128ULL << page_shift), page_shift);
    assert(log.kind == FLUSH_KIND_FULL_ASID && hits == hits_frozen);

    /* CPU without FEAT_TLBIRANGE -> same rollback even when boot-arg is 1 */
    memset(&log, 0, sizeof(log));
    sim_flush_mmu_tlb_region_asid_async(&log, false, 1U, &hits, PMAP_TYPE_USER, asid,
                                        base, (size_t)(128ULL << page_shift), page_shift);
    assert(log.kind == FLUSH_KIND_FULL_ASID && hits == hits_frozen);

    printf("[PASS] T3 flush_mmu_tlb_region_asid_async thresholds, nested allrange, >max & boot-arg=0 rollback\n");
}

static void
test_random_fuzz_arbitrary_alignments(void)
{
    const uint64_t page_shift = 12ULL;
    uint64_t rng = 0x58314530303530ULL;
    uint64_t hits = 0ULL;

    for (unsigned iter = 0; iter < 50000U; iter++) {
        const uint64_t base_page = 0x1000ULL + (xorshift64(&rng) % ((1ULL << 25) - ARM64_TLB_RANGE_MAX_PAGES));
        const vm_offset_t va = base_page << page_shift;
        const uint32_t asid = 1U + (uint32_t)(xorshift64(&rng) % 65535U);
        const pmap_type_t ptype = (iter % 7U == 0U) ? PMAP_TYPE_NESTED : PMAP_TYPE_USER;

        uint64_t npages;
        const unsigned bucket = iter % 5U;
        if (bucket == 0U) {
            npages = xorshift64(&rng) % 256ULL;
        } else if (bucket == 1U) {
            npages = 128ULL + (xorshift64(&rng) % 4096ULL);
        } else if (bucket == 2U) {
            npages = 128ULL + (xorshift64(&rng) % 131072ULL);
        } else if (bucket == 3U) {
            npages = 128ULL + (xorshift64(&rng) % (ARM64_TLB_RANGE_MAX_PAGES - 127ULL));
        } else {
            npages = ARM64_TLB_RANGE_MAX_PAGES + 1ULL + (xorshift64(&rng) % 4096ULL);
        }

        flush_log_t log;
        memset(&log, 0, sizeof(log));
        sim_flush_mmu_tlb_region_asid_async(&log, true, 1U, &hits, ptype, asid,
                                            va, (size_t)(npages << page_shift), page_shift);
        if (npages > ARM64_TLB_RANGE_MAX_PAGES) {
            assert(log.fallback_called && log.count == 0);
        } else if (npages >= X1E_RANGE_TLBI_MIN_PAGES) {
            assert(log.kind == FLUSH_KIND_RANGE);
            assert(log.count >= 1 && log.count <= 4);
            verify_exact_partition(&log, asid, base_page, npages, false, ptype == PMAP_TYPE_NESTED);
        } else {
            assert(log.kind == FLUSH_KIND_PER_PAGE);
            verify_exact_partition(&log, asid, base_page, npages, false, ptype == PMAP_TYPE_NESTED);
        }
    }
    assert(hits > 30000ULL);
    printf("[PASS] T4 50,000-iteration random alignment & page-count fuzz (0 gaps, 0 overlaps, 0 out-of-bounds)\n");
}

struct mt_rtlbi_ctx {
    uint64_t *hits;
    uint32_t  tid;
};

static void *
mt_rtlbi_worker(void *arg)
{
    struct mt_rtlbi_ctx *ctx = (struct mt_rtlbi_ctx *)arg;
    const uint64_t page_shift = 12ULL;
    const vm_offset_t base = (0x20000ULL + ((uint64_t)ctx->tid << 12)) << page_shift;

    for (uint64_t i = 0; i < 2500ULL; i++) {
        flush_log_t log;
        memset(&log, 0, sizeof(log));
        const uint64_t npages = 128ULL + (i % 512ULL);
        sim_flush_mmu_tlb_region_asid_async(&log, true, 1U, ctx->hits, PMAP_TYPE_USER,
                                            ctx->tid + 1U, base, (size_t)(npages << page_shift), page_shift);
        assert(log.kind == FLUSH_KIND_RANGE);
        verify_exact_partition(&log, ctx->tid + 1U, base >> page_shift, npages, false, false);
    }
    return NULL;
}

static void
test_concurrent_hits_counter(void)
{
    uint64_t shared_hits = 0ULL;
    pthread_t threads[8];
    struct mt_rtlbi_ctx ctxs[8];

    for (uint32_t i = 0; i < 8U; i++) {
        ctxs[i].hits = &shared_hits;
        ctxs[i].tid = i;
        assert(pthread_create(&threads[i], NULL, mt_rtlbi_worker, &ctxs[i]) == 0);
    }
    for (uint32_t i = 0; i < 8U; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
    }
    assert(__atomic_load_n(&shared_hits, __ATOMIC_RELAXED) == 20000ULL);
    printf("[PASS] T5 8-thread concurrent range TLBI & relaxed atomic hit counter (20,000 hits, 0 races)\n");
}

static char *
read_entire_file(const char *path)
{
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return NULL;
    }
    if (fseek(fp, 0, SEEK_END) != 0) {
        fclose(fp);
        return NULL;
    }
    long sz = ftell(fp);
    if (sz < 0 || fseek(fp, 0, SEEK_SET) != 0) {
        fclose(fp);
        return NULL;
    }
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (buf == NULL) {
        fclose(fp);
        return NULL;
    }
    size_t n = fread(buf, 1u, (size_t)sz, fp);
    fclose(fp);
    buf[n] = '\0';
    return buf;
}

static void
test_repo_0050_contract(const char *repo_root)
{
    char p50_path[1024];
    int n = snprintf(p50_path, sizeof(p50_path),
                     "%s/patches/xnu-x1e/0050-x1e-batched-refmod-clear.patch", repo_root);
    assert(n > 0 && (size_t)n < sizeof(p50_path));

    char *p50 = read_entire_file(p50_path);
    if (p50 == NULL) {
        fprintf(stderr, "FAIL: cannot open %s\n", p50_path);
        exit(1);
    }
    const char *req50[] = {
        "bsd/dev/arm64/sysctl.c",
        "x1e_sleep_max",
        "SYSCTL_QUAD(_debug, OID_AUTO, x1e_range_tlbi_region_hits,",
        "SYSCTL_UINT(_debug, OID_AUTO, x1e_range_tlbi_region_enable,",
        "CTLFLAG_RD | CTLFLAG_LOCKED",
        "x1e-range-tlbi-region",
        "PMAP_TYPE_USER",
        "__builtin_arm_dsb(DSB_ISHST);",
        "flush_mmu_tlb_allrange_async(param, last_level_only, strong);",
        "__atomic_fetch_add(&x1e_range_tlbi_region_hits, 1ULL, __ATOMIC_RELAXED);",
    };
    for (size_t i = 0; i < sizeof(req50) / sizeof(req50[0]); i++) {
        if (strstr(p50, req50[i]) == NULL) {
            fprintf(stderr, "FAIL: 0050 patch missing required token: %s\n", req50[i]);
            free(p50);
            exit(1);
        }
    }
    if (strstr(p50, "CTLFLAG_ANYBODY") != NULL) {
        fprintf(stderr, "FAIL: 0050 patch must not introduce CTLFLAG_ANYBODY\n");
        free(p50);
        exit(1);
    }
    free(p50);
    printf("[PASS] T6 repository 0050 FEAT_TLBIRANGE & read-only sysctl contract audit\n");
}

int
main(int argc, char **argv)
{
    const char *repo_root = (argc >= 2) ? argv[1] : ".";
    test_exact_coverage_sweep();
    test_policy_gates_and_ptfr_range();
    test_region_asid_async_thresholds_and_bootarg();
    test_random_fuzz_arbitrary_alignments();
    test_concurrent_hits_counter();
    test_repo_0050_contract(repo_root);
    printf("ALL X1E 0050 RTLBI BATCH & REGION HOST TESTS PASSED!\n");
    return 0;
}
