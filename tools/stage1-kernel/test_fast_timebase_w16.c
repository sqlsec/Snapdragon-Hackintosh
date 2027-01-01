// SPDX-License-Identifier: MIT
// Host AArch64 assembly & contract verification test for:
//   - patches/xnu-x1e/0049-x1e-fast-timebase-traps.patch (#150 hardening)
//   - patches/xnu-x1e/0052-x1e-sleh-irq-null-guard.patch (SLEH IRQ null guard hardening)
//
// Verifies on real Apple Silicon hardware that the exact 32-bit w16 trap dispatch
// (cmn w16, #3 / ccmn w16, #4, #4, ne / cmn w16, #4), full ESR_EL1 == 0x56000080 check,
// SPSR_EL1.SS (bit 21) fallback, and 5/4 shift scaling match Darwin libsystem_kernel.dylib
// ABI (mov w16, #-3 / mov w16, #-4 zero-extension), exercises concurrent dispatch + atomic
// SLEH null-guard counter under TSan, and audits the 0049/0052 patches in the repository.
//
// Build & run:
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined \
//     tools/stage1-kernel/test_fast_timebase_w16.c -o /tmp/test_fast_timebase_w16 && /tmp/test_fast_timebase_w16 .
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=thread \
//     tools/stage1-kernel/test_fast_timebase_w16.c -o /tmp/test_fast_timebase_w16_tsan && /tmp/test_fast_timebase_w16_tsan .

#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MACH_ARM_TRAP_ABSTIME_NEG  3
#define MACH_ARM_TRAP_CONTTIME_NEG 4

#define ESR_SVC64_SYSCALL 0x0000000056000080ULL
#define SPSR_SS_BIT       (1ULL << 21)

typedef struct {
    uint64_t value;
    uint64_t took_fast;
} trap_result_t;

#if defined(__aarch64__)
/*
 * Faithful execution of the 0049 locore.s fast-path instruction sequence on real AArch64 CPU:
 *   x0 = trap_x16 (caller's x16), x1 = esr_el1, x2 = spsr_el1, x3 = fast_en,
 *   x4 = cntvct, x5 = base_tb, x6 = asleep_tb, x7 = &out
 */
__attribute__((noinline))
static void
sim_0049_locore_dispatch(uint64_t trap_x16, uint64_t esr_el1, uint64_t spsr_el1,
                         uint32_t fast_en, uint64_t cntvct, uint64_t base_tb,
                         uint64_t asleep_tb, trap_result_t *out)
{
    uint64_t result = 0;
    uint64_t fast = 0;
    __asm__ volatile (
        "mov    x16, %[trap]\n\t"
        "cmn    w16, #3\n\t"
        "ccmn   w16, #4, #4, ne\n\t"
        "b.ne   2f\n\t"
        "mov    x0, %[esr]\n\t"
        "movz   w1, #0x0080\n\t"
        "movk   w1, #0x5600, lsl #16\n\t"
        "cmp    x0, x1\n\t"
        "b.ne   2f\n\t"
        "mov    x0, %[spsr]\n\t"
        "tbnz   x0, #21, 2f\n\t"
        "cbz    %w[en], 2f\n\t"
        "mov    x0, %[cnt]\n\t"
        "add    x0, x0, x0, lsr #2\n\t"
        "add    x0, x0, %[base]\n\t"
        "cmn    w16, #4\n\t"
        "b.ne   1f\n\t"
        "add    x0, x0, %[asleep]\n\t"
        "1:\n\t"
        "mov    %[res], x0\n\t"
        "mov    %[fast], #1\n\t"
        "b      3f\n\t"
        "2:\n\t"
        "mov    %[res], xzr\n\t"
        "mov    %[fast], xzr\n\t"
        "3:"
        : [res] "=&r" (result), [fast] "=&r" (fast)
        : [trap] "r" (trap_x16), [esr] "r" (esr_el1), [spsr] "r" (spsr_el1),
          [en] "r" (fast_en), [cnt] "r" (cntvct), [base] "r" (base_tb),
          [asleep] "r" (asleep_tb)
        : "x0", "x1", "x16", "cc"
    );
    out->value = result;
    out->took_fast = fast;
}

static uint64_t
make_libsystem_abstime_x16(void)
{
    uint64_t v;
    __asm__ volatile ("mov w16, #-3\n\tmov %0, x16" : "=r" (v) :: "x16");
    return v;
}

static uint64_t
make_libsystem_conttime_x16(void)
{
    uint64_t v;
    __asm__ volatile ("mov w16, #-4\n\tmov %0, x16" : "=r" (v) :: "x16");
    return v;
}

static uint64_t g_sleh_null_cnt = 0ULL;

static void *
concurrent_dispatch_worker(void *arg)
{
    const uint64_t tid = (uint64_t)(uintptr_t)arg;
    const uint64_t x16_abs = make_libsystem_abstime_x16();
    const uint64_t x16_cont = make_libsystem_conttime_x16();

    for (uint64_t i = 0; i < 5000ULL; i++) {
        const uint64_t cnt = 1000000ULL + tid * 10000ULL + i;
        const uint64_t ref = (cnt / 4ULL) * 5ULL + ((cnt % 4ULL) * 5ULL) / 4ULL;
        trap_result_t r = {0, 0};

        sim_0049_locore_dispatch(x16_abs, ESR_SVC64_SYSCALL, 0ULL, 1u, cnt, 77ULL, 99ULL, &r);
        assert(r.took_fast == 1 && r.value == ref + 77ULL);

        sim_0049_locore_dispatch(x16_cont, ESR_SVC64_SYSCALL, 0ULL, 1u, cnt, 77ULL, 99ULL, &r);
        assert(r.took_fast == 1 && r.value == ref + 77ULL + 99ULL);

        /* Exercise exact relaxed atomic counter pattern used in 0052 sleh_irq null guard */
        __atomic_fetch_add(&g_sleh_null_cnt, 1ULL, __ATOMIC_RELAXED);
    }
    return NULL;
}
#endif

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
test_repo_0049_and_0052_contract(const char *repo_root)
{
    char p49_path[1024];
    char p52_path[1024];
    int n1 = snprintf(p49_path, sizeof(p49_path),
                      "%s/patches/xnu-x1e/0049-x1e-fast-timebase-traps.patch", repo_root);
    int n2 = snprintf(p52_path, sizeof(p52_path),
                      "%s/patches/xnu-x1e/0052-x1e-sleh-irq-null-guard.patch", repo_root);
    assert(n1 > 0 && (size_t)n1 < sizeof(p49_path));
    assert(n2 > 0 && (size_t)n2 < sizeof(p52_path));

    char *p49 = read_entire_file(p49_path);
    if (p49 == NULL) {
        fprintf(stderr, "FAIL: cannot open %s\n", p49_path);
        exit(1);
    }
    const char *req49[] = {
        "movz\tw1, #0x0080",
        "movk\tw1, #0x5600, lsl #16",
        "cmp\t\tx0, x1",
        "mrs\t\tx0, SPSR_EL1",
        "tbnz\tx0, #21, Lel0_sync_timebase_slow",
        "cmn\t\tw16, #-(MACH_ARM_TRAP_ABSTIME)",
        "ccmn\tw16, #-(MACH_ARM_TRAP_CONTTIME), #4, ne",
        "cmn\t\tw16, #-(MACH_ARM_TRAP_CONTTIME)",
    };
    for (size_t i = 0; i < sizeof(req49) / sizeof(req49[0]); i++) {
        if (strstr(p49, req49[i]) == NULL) {
            fprintf(stderr, "FAIL: 0049 patch missing hardened token: %s\n", req49[i]);
            free(p49);
            exit(1);
        }
    }
    if (strstr(p49, "ESR_EC_SHIFT") != NULL) {
        fprintf(stderr, "FAIL: 0049 patch still uses partial ESR_EC_SHIFT check instead of full ESR_EL1 == 0x56000080\n");
        free(p49);
        exit(1);
    }
    free(p49);

    char *p52 = read_entire_file(p52_path);
    if (p52 == NULL) {
        fprintf(stderr, "FAIL: cannot open %s\n", p52_path);
        exit(1);
    }
    const char *req52[] = {
        "if (__probable(cdp->interrupt_handler != NULL))",
        "static uint64_t x1e_sleh_irq_null_cnt = 0;",
        "__atomic_fetch_add(&x1e_sleh_irq_null_cnt, 1ULL, __ATOMIC_RELAXED);",
        "#if defined(BCM2837)",
        "msr S3_0_C12_C12_7, xzr\\n\\tisb",
    };
    for (size_t i = 0; i < sizeof(req52) / sizeof(req52[0]); i++) {
        if (strstr(p52, req52[i]) == NULL) {
            fprintf(stderr, "FAIL: 0052 patch missing hardened token: %s\n", req52[i]);
            free(p52);
            exit(1);
        }
    }
    if (strstr(p52, "CTLFLAG_ANYBODY") != NULL) {
        fprintf(stderr, "FAIL: 0052 patch must not add CTLFLAG_ANYBODY\n");
        free(p52);
        exit(1);
    }
    free(p52);

    printf("[PASS] T2 repository 0049 & 0052 hardening contract audit\n");
}

int
main(int argc, char **argv)
{
    const char *repo_root = (argc >= 2) ? argv[1] : ".";
#if defined(__aarch64__)
    const uint64_t cnt = 1000003ULL;
    const uint64_t base = 50000ULL;
    const uint64_t asleep = 900000ULL;
    const uint64_t expected_abs = (cnt / 4ULL) * 5ULL + ((cnt % 4ULL) * 5ULL) / 4ULL + base;
    const uint64_t expected_cont = expected_abs + asleep;

    /* 1. Real Darwin libsystem_kernel.dylib ABI: mov w16, #-3 / mov w16, #-4 (zero-extended 32-bit) */
    const uint64_t x16_abs = make_libsystem_abstime_x16();
    const uint64_t x16_cont = make_libsystem_conttime_x16();
    assert(x16_abs == 0x00000000FFFFFFFDULL);
    assert(x16_cont == 0x00000000FFFFFFFCULL);

    trap_result_t r = {0, 0};
    sim_0049_locore_dispatch(x16_abs, ESR_SVC64_SYSCALL, 0ULL, 1u, cnt, base, asleep, &r);
    assert(r.took_fast == 1 && r.value == expected_abs);

    sim_0049_locore_dispatch(x16_cont, ESR_SVC64_SYSCALL, 0ULL, 1u, cnt, base, asleep, &r);
    assert(r.took_fast == 1 && r.value == expected_cont);

    /* 2. Sign-extended 64-bit -3 / -4 also match and distinguish ABSTIME vs CONTTIME */
    sim_0049_locore_dispatch(0xFFFFFFFFFFFFFFFDULL, ESR_SVC64_SYSCALL, 0ULL, 1u, cnt, base, asleep, &r);
    assert(r.took_fast == 1 && r.value == expected_abs);

    sim_0049_locore_dispatch(0xFFFFFFFFFFFFFFFCULL, ESR_SVC64_SYSCALL, 0ULL, 1u, cnt, base, asleep, &r);
    assert(r.took_fast == 1 && r.value == expected_cont);

    /* 3. Non-timebase trap numbers fall back to slow path */
    const uint64_t non_traps[] = {
        0ULL, 1ULL, 0x00000000FFFFFFFFULL, 0x00000000FFFFFFFEULL,
        0x00000000FFFFFFFBULL, 0xFFFFFFFFFFFFFFFFULL, 0x10000000ULL
    };
    for (size_t i = 0; i < sizeof(non_traps) / sizeof(non_traps[0]); i++) {
        sim_0049_locore_dispatch(non_traps[i], ESR_SVC64_SYSCALL, 0ULL, 1u, cnt, base, asleep, &r);
        assert(r.took_fast == 0);
    }

    /* 4. Non-0x80 SVC or wrong EC/IL ESR_EL1 falls back to slow path */
    const uint64_t bad_esrs[] = {
        0x0000000056000000ULL, /* svc #0 */
        0x0000000056000081ULL, /* svc #0x81 */
        0x0000000054000080ULL, /* IL=0 */
        0x0000000092000000ULL, /* data abort */
        0x0000000156000080ULL, /* non-zero upper 32 bits */
    };
    for (size_t i = 0; i < sizeof(bad_esrs) / sizeof(bad_esrs[0]); i++) {
        sim_0049_locore_dispatch(x16_abs, bad_esrs[i], 0ULL, 1u, cnt, base, asleep, &r);
        assert(r.took_fast == 0);
        sim_0049_locore_dispatch(x16_cont, bad_esrs[i], 0ULL, 1u, cnt, base, asleep, &r);
        assert(r.took_fast == 0);
    }

    /* 5. SPSR_EL1.SS (bit 21) single-step active falls back to slow path */
    sim_0049_locore_dispatch(x16_abs, ESR_SVC64_SYSCALL, SPSR_SS_BIT, 1u, cnt, base, asleep, &r);
    assert(r.took_fast == 0);
    sim_0049_locore_dispatch(x16_cont, ESR_SVC64_SYSCALL, SPSR_SS_BIT, 1u, cnt, base, asleep, &r);
    assert(r.took_fast == 0);

    /* 6. ml_timebase_fast_trap == 0 falls back to slow path */
    sim_0049_locore_dispatch(x16_abs, ESR_SVC64_SYSCALL, 0ULL, 0u, cnt, base, asleep, &r);
    assert(r.took_fast == 0);

    /* 7. Exact 5/4 shift equivalence for all residues mod 4 + large counters */
    const uint64_t samples[] = { 0, 1, 2, 3, 4, 5, 6, 7, 19200000ULL, 19200001ULL, 19200002ULL, 19200003ULL, (1ULL << 60) + 3ULL };
    for (size_t i = 0; i < sizeof(samples) / sizeof(samples[0]); i++) {
        const uint64_t c = samples[i];
        const uint64_t ref = (c / 4ULL) * 5ULL + ((c % 4ULL) * 5ULL) / 4ULL;
        sim_0049_locore_dispatch(x16_abs, ESR_SVC64_SYSCALL, 0ULL, 1u, c, 0ULL, 0ULL, &r);
        assert(r.took_fast == 1 && r.value == ref);
    }

    /* 8. Concurrent multi-threaded dispatch + relaxed atomic SLEH null-guard counter */
    __atomic_store_n(&g_sleh_null_cnt, 0ULL, __ATOMIC_RELAXED);
    pthread_t threads[4];
    for (size_t i = 0; i < 4; i++) {
        assert(pthread_create(&threads[i], NULL, concurrent_dispatch_worker, (void *)(uintptr_t)i) == 0);
    }
    for (size_t i = 0; i < 4; i++) {
        assert(pthread_join(threads[i], NULL) == 0);
    }
    assert(__atomic_load_n(&g_sleh_null_cnt, __ATOMIC_RELAXED) == 20000ULL);
    printf("[PASS] T1 AArch64 0049 w16/ESR/SPSR.SS dispatch & 4-thread concurrent stress\n");
#else
    fprintf(stderr, "SKIP: non-aarch64 host\n");
#endif

    test_repo_0049_and_0052_contract(repo_root);
    printf("ALL X1E 0049/0052 FAST TIMEBASE W16 & SLEH HARDENING TESTS PASSED!\n");
    return 0;
}
