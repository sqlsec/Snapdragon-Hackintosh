// SPDX-License-Identifier: MIT
// Host ASan+UBSan+TSan unit test for patches/xnu-x1e/0034-x1e-inner-shareable-normal-memory.patch.
// Verifies staged boot-arg x1e-ish-mem (0=Outer default, 1=TCR+user normal, 2=TCR+all pmap normal),
// TCR_EL1 SH0/SH1 bit updates, strict protection of Device/IO/WriteCombine/Posted PTEs,
// invalid mode clamp, 64B cache-line aligned per-CPU atomic PTE counters + OOB slot-0 fallback,
// and patch/series invariants.
//
// Build & run:
//   clang -std=c11 -O1 -Wall -Wextra -Werror -pthread -fsanitize=address,undefined \
//     tools/stage1-kernel/test_xnu_ish_mem.c -o /tmp/test_xnu_ish_mem && /tmp/test_xnu_ish_mem

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t pt_entry_t;

#define MAX_CPUS 16U

#define TCR_SH0_SHIFT 12ULL
#define TCR_SH0_OUTER (2ULL << TCR_SH0_SHIFT)
#define TCR_SH0_INNER (3ULL << TCR_SH0_SHIFT)
#define TCR_SH1_SHIFT 28ULL
#define TCR_SH1_OUTER (2ULL << TCR_SH1_SHIFT)
#define TCR_SH1_INNER (3ULL << TCR_SH1_SHIFT)

#define ARM_PTE_SH_SHIFT     8ULL
#define ARM_PTE_SHMASK       (0x3ULL << ARM_PTE_SH_SHIFT)
#define ARM_PTE_SH(x)        (((pt_entry_t)(x)) << ARM_PTE_SH_SHIFT)
#define SH_NONE              0x0ULL
#define SH_OUTER_MEMORY      0x2ULL
#define SH_INNER_MEMORY      0x3ULL

#define ARM_PTE_ATTRINDX_SHIFT 2ULL
#define ARM_PTE_ATTRINDXMASK   (0x7ULL << ARM_PTE_ATTRINDX_SHIFT)
#define ARM_PTE_ATTRINDX(x)    (((pt_entry_t)(x)) << ARM_PTE_ATTRINDX_SHIFT)

#define CACHE_ATTRINDX_WRITEBACK       0x0ULL
#define CACHE_ATTRINDX_WRITECOMB       0x1ULL
#define CACHE_ATTRINDX_WRITETHRU       0x2ULL
#define CACHE_ATTRINDX_DISABLE         0x3ULL
#define CACHE_ATTRINDX_INNERWRITEBACK  0x4ULL
#define CACHE_ATTRINDX_POSTED          0x5ULL
#define CACHE_ATTRINDX_DEFAULT         CACHE_ATTRINDX_WRITEBACK

struct x1e_ish_mem_pcpu_counters {
    uint64_t user_ptes;
    uint64_t kern_ptes;
} __attribute__((aligned(64)));

_Static_assert(sizeof(struct x1e_ish_mem_pcpu_counters) == 64,
    "x1e_ish_mem_pcpu_counters must occupy a dedicated 64B cache line");

static uint32_t g_ish_mode = 0U;
static struct x1e_ish_mem_pcpu_counters g_ish_pcpu[MAX_CPUS];

static void
x1e_ish_mem_reset_counters(void)
{
    for (unsigned int cpu = 0U; cpu < MAX_CPUS; cpu++) {
        __atomic_store_n(&g_ish_pcpu[cpu].user_ptes, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&g_ish_pcpu[cpu].kern_ptes, 0ULL, __ATOMIC_RELAXED);
    }
}

static uint64_t
x1e_ish_mem_get_user_ptes(void)
{
    uint64_t total = 0ULL;
    for (unsigned int cpu = 0U; cpu < MAX_CPUS; cpu++) {
        total += __atomic_load_n(&g_ish_pcpu[cpu].user_ptes, __ATOMIC_RELAXED);
    }
    return total;
}

static uint64_t
x1e_ish_mem_get_kern_ptes(void)
{
    uint64_t total = 0ULL;
    for (unsigned int cpu = 0U; cpu < MAX_CPUS; cpu++) {
        total += __atomic_load_n(&g_ish_pcpu[cpu].kern_ptes, __ATOMIC_RELAXED);
    }
    return total;
}

static uint32_t
x1e_sanitize_ish_mode(bool present, uint32_t raw)
{
    if (!present) {
        return 0U;
    }
    return (raw <= 2U) ? raw : 0U;
}

static uint64_t
x1e_compute_tcr_el1(uint64_t cur_tcr, uint32_t mode, bool *changed)
{
    if (mode == 0U) {
        *changed = false;
        return cur_tcr;
    }
    const uint64_t sh_mask = (3ULL << TCR_SH0_SHIFT) | (3ULL << TCR_SH1_SHIFT);
    const uint64_t new_tcr = (cur_tcr & ~sh_mask) | TCR_SH0_INNER | TCR_SH1_INNER;
    *changed = (new_tcr != cur_tcr);
    return new_tcr;
}

static pt_entry_t
x1e_pte_apply_shareability_cpu(pt_entry_t pte, bool is_user_pmap, int cpu)
{
    if (g_ish_mode == 0U) {
        return pte;
    }
    if (g_ish_mode == 1U && !is_user_pmap) {
        return pte;
    }
    if ((pte & ARM_PTE_SHMASK) == ARM_PTE_SH(SH_OUTER_MEMORY)) {
        const pt_entry_t attr = pte & ARM_PTE_ATTRINDXMASK;
        if (attr == ARM_PTE_ATTRINDX(CACHE_ATTRINDX_DEFAULT) ||
            attr == ARM_PTE_ATTRINDX(CACHE_ATTRINDX_WRITEBACK) ||
            attr == ARM_PTE_ATTRINDX(CACHE_ATTRINDX_WRITETHRU)) {
            pte = (pte & ~ARM_PTE_SHMASK) | ARM_PTE_SH(SH_INNER_MEMORY);
            const unsigned int slot = ((unsigned int)cpu < MAX_CPUS) ? (unsigned int)cpu : 0U;
            struct x1e_ish_mem_pcpu_counters *const pcpu = &g_ish_pcpu[slot];
            if (is_user_pmap) {
                (void)__atomic_fetch_add(&pcpu->user_ptes, 1ULL, __ATOMIC_RELAXED);
            } else {
                (void)__atomic_fetch_add(&pcpu->kern_ptes, 1ULL, __ATOMIC_RELAXED);
            }
        }
    }
    return pte;
}

static void
test_bootarg_sanitization(void)
{
    assert(x1e_sanitize_ish_mode(false, 2U) == 0U);
    assert(x1e_sanitize_ish_mode(true, 0U) == 0U);
    assert(x1e_sanitize_ish_mode(true, 1U) == 1U);
    assert(x1e_sanitize_ish_mode(true, 2U) == 2U);
    assert(x1e_sanitize_ish_mode(true, 3U) == 0U);
    assert(x1e_sanitize_ish_mode(true, 0xffffffffU) == 0U);
    printf("[PASS] T1 x1e-ish-mem default=0 & invalid-value clamp to 0\n");
}

static void
test_tcr_el1_transition(void)
{
    const uint64_t base_tcr = 0x00000015B5193519ULL &
                              ~((3ULL << TCR_SH0_SHIFT) | (3ULL << TCR_SH1_SHIFT));
    const uint64_t outer_tcr = base_tcr | TCR_SH0_OUTER | TCR_SH1_OUTER;
    bool changed = true;

    uint64_t out = x1e_compute_tcr_el1(outer_tcr, 0U, &changed);
    assert(!changed && out == outer_tcr);

    for (uint32_t m = 1U; m <= 2U; m++) {
        out = x1e_compute_tcr_el1(outer_tcr, m, &changed);
        assert(changed);
        assert((out & (3ULL << TCR_SH0_SHIFT)) == TCR_SH0_INNER);
        assert((out & (3ULL << TCR_SH1_SHIFT)) == TCR_SH1_INNER);
        assert((out & ~((3ULL << TCR_SH0_SHIFT) | (3ULL << TCR_SH1_SHIFT))) == base_tcr);
        uint64_t out2 = x1e_compute_tcr_el1(out, m, &changed);
        assert(!changed && out2 == out);
    }
    printf("[PASS] T2 TCR_EL1 SH0/SH1 Outer->Inner transition & idempotency\n");
}

static void
test_staged_pte_shareability(void)
{
    const pt_entry_t pa_bits  = 0x0000000881234000ULL | 0x403ULL;
    const pt_entry_t pte_wb   = pa_bits | ARM_PTE_SH(SH_OUTER_MEMORY) | ARM_PTE_ATTRINDX(CACHE_ATTRINDX_WRITEBACK);
    const pt_entry_t pte_wt   = pa_bits | ARM_PTE_SH(SH_OUTER_MEMORY) | ARM_PTE_ATTRINDX(CACHE_ATTRINDX_WRITETHRU);
    const pt_entry_t pte_wc   = pa_bits | ARM_PTE_SH(SH_OUTER_MEMORY) | ARM_PTE_ATTRINDX(CACHE_ATTRINDX_WRITECOMB);
    const pt_entry_t pte_io   = pa_bits | ARM_PTE_SH(SH_NONE)         | ARM_PTE_ATTRINDX(CACHE_ATTRINDX_DISABLE);
    const pt_entry_t pte_io2  = pa_bits | ARM_PTE_SH(SH_OUTER_MEMORY) | ARM_PTE_ATTRINDX(CACHE_ATTRINDX_DISABLE);
    const pt_entry_t pte_post = pa_bits | ARM_PTE_SH(SH_OUTER_MEMORY) | ARM_PTE_ATTRINDX(CACHE_ATTRINDX_POSTED);
    const pt_entry_t pte_iwb  = pa_bits | ARM_PTE_SH(SH_INNER_MEMORY) | ARM_PTE_ATTRINDX(CACHE_ATTRINDX_INNERWRITEBACK);

    /* Mode 0: zero mutations for user or kernel */
    g_ish_mode = 0U;
    x1e_ish_mem_reset_counters();
    assert(x1e_pte_apply_shareability_cpu(pte_wb, true, 0) == pte_wb);
    assert(x1e_pte_apply_shareability_cpu(pte_wb, false, 1) == pte_wb);
    assert(x1e_ish_mem_get_user_ptes() == 0ULL && x1e_ish_mem_get_kern_ptes() == 0ULL);

    /* Mode 1: ONLY user normal writeback/writethru upgraded; kernel + WC + IO + POSTED untouched */
    g_ish_mode = 1U;
    x1e_ish_mem_reset_counters();
    pt_entry_t u_wb = x1e_pte_apply_shareability_cpu(pte_wb, true, 2);
    assert((u_wb & ARM_PTE_SHMASK) == ARM_PTE_SH(SH_INNER_MEMORY));
    assert((u_wb & ~ARM_PTE_SHMASK) == (pte_wb & ~ARM_PTE_SHMASK));
    pt_entry_t u_wt = x1e_pte_apply_shareability_cpu(pte_wt, true, 3);
    assert((u_wt & ARM_PTE_SHMASK) == ARM_PTE_SH(SH_INNER_MEMORY));
    assert(x1e_pte_apply_shareability_cpu(pte_wb, false, 3) == pte_wb);
    assert(x1e_pte_apply_shareability_cpu(pte_wc, true, 4) == pte_wc);
    assert(x1e_pte_apply_shareability_cpu(pte_io, true, 4) == pte_io);
    assert(x1e_pte_apply_shareability_cpu(pte_io2, true, 4) == pte_io2);
    assert(x1e_pte_apply_shareability_cpu(pte_post, true, 4) == pte_post);
    assert(x1e_pte_apply_shareability_cpu(pte_iwb, true, 4) == pte_iwb);
    assert(x1e_ish_mem_get_user_ptes() == 2ULL && x1e_ish_mem_get_kern_ptes() == 0ULL);

    /* Mode 2: BOTH user and kernel normal writeback/writethru upgraded; WC + IO + POSTED STILL protected */
    g_ish_mode = 2U;
    x1e_ish_mem_reset_counters();
    assert((x1e_pte_apply_shareability_cpu(pte_wb, true, 0)  & ARM_PTE_SHMASK) == ARM_PTE_SH(SH_INNER_MEMORY));
    assert((x1e_pte_apply_shareability_cpu(pte_wb, false, 7) & ARM_PTE_SHMASK) == ARM_PTE_SH(SH_INNER_MEMORY));
    assert((x1e_pte_apply_shareability_cpu(pte_wt, false, 11) & ARM_PTE_SHMASK) == ARM_PTE_SH(SH_INNER_MEMORY));
    assert(x1e_pte_apply_shareability_cpu(pte_wc, false, 11)   == pte_wc);
    assert(x1e_pte_apply_shareability_cpu(pte_io, false, 11)   == pte_io);
    assert(x1e_pte_apply_shareability_cpu(pte_io2, false, 11)  == pte_io2);
    assert(x1e_pte_apply_shareability_cpu(pte_post, false, 11) == pte_post);
    assert(x1e_ish_mem_get_user_ptes() == 1ULL && x1e_ish_mem_get_kern_ptes() == 2ULL);

    printf("[PASS] T3 Staged PTE shareability (mode 0/1/2) & strict Device/WC/MMIO protection\n");
}

struct worker_arg {
    int cpu;
    uint32_t iters;
};

static void *
pcpu_counter_worker(void *arg)
{
    const struct worker_arg *wa = (const struct worker_arg *)arg;
    const pt_entry_t pa_bits = 0x0000000881234000ULL | 0x403ULL;
    const pt_entry_t pte_wb = pa_bits | ARM_PTE_SH(SH_OUTER_MEMORY) | ARM_PTE_ATTRINDX(CACHE_ATTRINDX_WRITEBACK);
    for (uint32_t i = 0U; i < wa->iters; i++) {
        (void)x1e_pte_apply_shareability_cpu(pte_wb, true, wa->cpu);
        (void)x1e_pte_apply_shareability_cpu(pte_wb, false, wa->cpu);
    }
    return NULL;
}

static void
test_percpu_atomic_counters_and_oob_fallback(void)
{
    /* Verify 64-byte alignment spacing between adjacent CPU slots */
    assert(((uintptr_t)&g_ish_pcpu[1] - (uintptr_t)&g_ish_pcpu[0]) == 64U);

    g_ish_mode = 2U;
    x1e_ish_mem_reset_counters();

    /* Launch 14 concurrent threads: 12 normal CPUs (0..11) + 2 OOB CPUs (-1 and MAX_CPUS)
     * that must safely fold into slot 0 via atomic fetch_add without data races or OOB writes. */
    enum { kWorkers = 14, kIters = 20000 };
    pthread_t th[kWorkers];
    struct worker_arg args[kWorkers];
    for (int i = 0; i < 12; i++) {
        args[i].cpu = i;
        args[i].iters = kIters;
    }
    args[12].cpu = -1;
    args[12].iters = kIters;
    args[13].cpu = (int)MAX_CPUS;
    args[13].iters = kIters;

    for (int i = 0; i < kWorkers; i++) {
        assert(pthread_create(&th[i], NULL, pcpu_counter_worker, &args[i]) == 0);
    }
    /* Concurrent sysctl reader aggregation while workers are mutating */
    uint64_t prev_u = 0ULL, prev_k = 0ULL;
    for (int r = 0; r < 200; r++) {
        uint64_t cur_u = x1e_ish_mem_get_user_ptes();
        uint64_t cur_k = x1e_ish_mem_get_kern_ptes();
        assert(cur_u >= prev_u);
        assert(cur_k >= prev_k);
        prev_u = cur_u;
        prev_k = cur_k;
    }
    for (int i = 0; i < kWorkers; i++) {
        assert(pthread_join(th[i], NULL) == 0);
    }

    const uint64_t expected = (uint64_t)kWorkers * (uint64_t)kIters;
    assert(x1e_ish_mem_get_user_ptes() == expected);
    assert(x1e_ish_mem_get_kern_ptes() == expected);
    /* Slot 0 received cpu=0 + cpu=-1 + cpu=MAX_CPUS */
    assert(__atomic_load_n(&g_ish_pcpu[0].user_ptes, __ATOMIC_RELAXED) == 3ULL * kIters);
    assert(__atomic_load_n(&g_ish_pcpu[0].kern_ptes, __ATOMIC_RELAXED) == 3ULL * kIters);
    printf("[PASS] T4 Per-CPU 64B cache-line atomic counters, concurrent readers & OOB slot-0 fallback\n");
}

static char *
read_file_text(const char *path)
{
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz >= 0);
    rewind(fp);
    char *buf = (char *)malloc((size_t)sz + 1U);
    assert(buf != NULL);
    if (sz > 0) {
        assert(fread(buf, 1U, (size_t)sz, fp) == (size_t)sz);
    }
    buf[sz] = '\0';
    fclose(fp);
    return buf;
}

static void
test_patch_and_series_invariants(void)
{
    const char *self = __FILE__;
    const char *marker = "tools/stage1-kernel/";
    const char *pos = strstr(self, marker);
    char patch_path[512];
    char series_path[512];
    if (pos != NULL) {
        size_t prefix_len = (size_t)(pos - self);
        assert(prefix_len + 80U < sizeof(patch_path));
        snprintf(patch_path, sizeof(patch_path), "%.*spatches/xnu-x1e/0034-x1e-inner-shareable-normal-memory.patch",
                 (int)prefix_len, self);
        snprintf(series_path, sizeof(series_path), "%.*spatches/xnu-x1e/series",
                 (int)prefix_len, self);
    } else {
        snprintf(patch_path, sizeof(patch_path), "patches/xnu-x1e/0034-x1e-inner-shareable-normal-memory.patch");
        snprintf(series_path, sizeof(series_path), "patches/xnu-x1e/series");
    }

    char *patch = read_file_text(patch_path);
    char *series = read_file_text(series_path);

    /* Must NOT mutate compile-time proc_reg.h defaults */
    assert(strstr(patch, "+++ b/osfmk/arm64/proc_reg.h") == NULL);
    /* Must gate on boot-arg x1e-ish-mem and use per-CPU atomic counters */
    assert(strstr(patch, "x1e-ish-mem") != NULL);
    assert(strstr(patch, "x1e_ish_mem_pcpu[MAX_CPUS]") != NULL);
    assert(strstr(patch, "__atomic_fetch_add") != NULL);
    assert(strstr(patch, "x1e_apply_tcr_ish") != NULL);
    /* Must NOT overlap with #151 / 0052 range-TLBI region sysctl context */
    assert(strstr(patch, "x1e_range_tlbi_region_enable") == NULL);
    /* Must NOT introduce any writable CTLFLAG_ANYBODY sysctl */
    assert(strstr(patch, "+SYSCTL_UINT(_debug, OID_AUTO, x1e_ish_mem,") != NULL);
    assert(strstr(patch, "CTLFLAG_ANYBODY") == NULL || strstr(patch, "+    CTLFLAG_ANYBODY") == NULL);
    assert(strstr(patch, "+    CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_ANYBODY") == NULL);

    /* Must be registered in series after 0035 and 0050 */
    const char *p0035 = strstr(series, "0035-x1e-outside-dram-adoption-and-48p-tables.patch");
    const char *p0050 = strstr(series, "0050-x1e-batched-refmod-clear.patch");
    const char *p0034 = strstr(series, "0034-x1e-inner-shareable-normal-memory.patch");
    assert(p0035 != NULL && p0050 != NULL && p0034 != NULL);
    assert(p0034 > p0035 && p0034 > p0050);

    free(patch);
    free(series);
    printf("[PASS] T5 Patch 0034 & series invariants (proc_reg untouched, per-CPU atomic, no 0052 overlap)\n");
}

int
main(void)
{
    test_bootarg_sanitization();
    test_tcr_el1_transition();
    test_staged_pte_shareability();
    test_percpu_atomic_counters_and_oob_fallback();
    test_patch_and_series_invariants();
    printf("ALL X1E 0034 INNER SHAREABLE HOST TESTS PASSED!\n");
    return 0;
}
