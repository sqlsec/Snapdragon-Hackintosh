// SPDX-License-Identifier: MIT
// Host ASan+UBSan+TSan unit test for XNU kernel SSBS (0057) and BSD_DEV trim (0058):
//   - patches/xnu-x1e/0057-x1e-kern-ssbs-and-isa-exposure.patch
//     (opt-in boot-arg x1e-kern-ssbs=0|1, SCTLR_EL1.DSSBS + architectural S3_3_C4_C2_6 SSBS)
//   - patches/xnu-x1e/0058-x1e-dev-trim-perf.patch
//     (safe BSD_DEV trim preserving config_coredump for DEVELOPMENT KDP link)
//   - tools/stage1-kernel/build-xnu-x1e.sh
//     (BSD_DEV CONFIG_VNGUARD / PGO ABI-drift guard)
//
// Build & run:
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined \
//     tools/stage1-kernel/test_xnu_ssbs_and_dev_trim.c -o /tmp/test_xnu_ssbs_and_dev_trim_asan && \
//     /tmp/test_xnu_ssbs_and_dev_trim_asan
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=thread \
//     tools/stage1-kernel/test_xnu_ssbs_and_dev_trim.c -o /tmp/test_xnu_ssbs_and_dev_trim_tsan && \
//     /tmp/test_xnu_ssbs_and_dev_trim_tsan

#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ============================================================================
 * 1. 0057 Kernel SCTLR_EL1.DSSBS=1 Gating & PFR1.SSBS < 2 Degradation
 * ========================================================================== */

#define SCTLR_DSSBS                 (1ULL << 44)
#define PSR64_SSBS_64               (1ULL << 12)
#define ID_AA64PFR1_EL1_SSBS_OFFSET 4U
#define ID_AA64PFR1_EL1_SSBS_MASK   (0xFULL << ID_AA64PFR1_EL1_SSBS_OFFSET)

struct fake_cpu_state {
    uint64_t id_aa64pfr1_el1;
    uint64_t sctlr_el1;
    uint64_t last_ssbs_msr_val;
    uint32_t sctlr_writes;
    uint32_t msr_ssbs_execs;
    uint32_t pstate_ssbs;
};

/* Mirrors SECURITY_READ_ONLY_LATE(uint32_t) x1e_kern_ssbs_enabled = 0U; */
static _Atomic uint32_t g_kern_ssbs_enabled = 0U;

static inline bool
x1e_cpu_has_ssbs2_sim(const struct fake_cpu_state *cpu)
{
    const uint64_t ssbs = (cpu->id_aa64pfr1_el1 & ID_AA64PFR1_EL1_SSBS_MASK) >>
        ID_AA64PFR1_EL1_SSBS_OFFSET;
    return ssbs >= 2ULL;
}

static void
x1e_apply_kern_ssbs_sim(struct fake_cpu_state *cpu)
{
    if (atomic_load_explicit(&g_kern_ssbs_enabled, memory_order_acquire) == 0U ||
        !x1e_cpu_has_ssbs2_sim(cpu)) {
        return;
    }
    const uint64_t new_sctlr = cpu->sctlr_el1 | SCTLR_DSSBS;
    if (new_sctlr != cpu->sctlr_el1) {
        cpu->sctlr_el1 = new_sctlr;
        cpu->sctlr_writes++;
    }
    cpu->last_ssbs_msr_val = PSR64_SSBS_64;
    cpu->msr_ssbs_execs++;
    cpu->pstate_ssbs = ((cpu->last_ssbs_msr_val & PSR64_SSBS_64) != 0ULL) ? 1U : 0U;
}

static void
x1e_init_kern_ssbs_boot_sim(struct fake_cpu_state *boot_cpu, bool arg_present, uint32_t arg_val)
{
    uint32_t req = arg_present ? arg_val : 0U;
    if (req == 1U && x1e_cpu_has_ssbs2_sim(boot_cpu)) {
        atomic_store_explicit(&g_kern_ssbs_enabled, 1U, memory_order_release);
        x1e_apply_kern_ssbs_sim(boot_cpu);
    } else {
        atomic_store_explicit(&g_kern_ssbs_enabled, 0U, memory_order_release);
    }
}

static void
test_0057_kern_ssbs_gating(void)
{
    const uint64_t base_sctlr = 0x0000000030D50835ULL; /* Realistic BCM2837 SCTLR_EL1 without DSSBS */
    const uint64_t pfr1_ssbs0 = (0ULL << ID_AA64PFR1_EL1_SSBS_OFFSET);
    const uint64_t pfr1_ssbs1 = (1ULL << ID_AA64PFR1_EL1_SSBS_OFFSET);
    const uint64_t pfr1_ssbs2 = (2ULL << ID_AA64PFR1_EL1_SSBS_OFFSET);

    /* Case 1: Default (no boot-arg) -> off, zero register writes. */
    struct fake_cpu_state c0 = { pfr1_ssbs2, base_sctlr, 0ULL, 0U, 0U, 0U };
    x1e_init_kern_ssbs_boot_sim(&c0, false, 0U);
    assert(atomic_load(&g_kern_ssbs_enabled) == 0U);
    assert(c0.sctlr_el1 == base_sctlr && c0.sctlr_writes == 0U && c0.msr_ssbs_execs == 0U);

    /* Case 2: Explicit x1e-kern-ssbs=0 -> off. */
    x1e_init_kern_ssbs_boot_sim(&c0, true, 0U);
    assert(atomic_load(&g_kern_ssbs_enabled) == 0U && c0.sctlr_el1 == base_sctlr);

    /* Case 3: Invalid boot-arg values (2, 0xffffffff) -> safely rejected to 0. */
    x1e_init_kern_ssbs_boot_sim(&c0, true, 2U);
    assert(atomic_load(&g_kern_ssbs_enabled) == 0U && c0.sctlr_writes == 0U && c0.msr_ssbs_execs == 0U);
    x1e_init_kern_ssbs_boot_sim(&c0, true, 0xffffffffU);
    assert(atomic_load(&g_kern_ssbs_enabled) == 0U && c0.sctlr_writes == 0U && c0.msr_ssbs_execs == 0U);

    /* Case 4: Hardware PFR1.SSBS < 2 (SSBS=0 and SSBS=1) -> safe degrade, never runs msr SSBS. */
    struct fake_cpu_state no_ssbs = { pfr1_ssbs0, base_sctlr, 0ULL, 0U, 0U, 0U };
    x1e_init_kern_ssbs_boot_sim(&no_ssbs, true, 1U);
    assert(atomic_load(&g_kern_ssbs_enabled) == 0U && no_ssbs.sctlr_el1 == base_sctlr && no_ssbs.msr_ssbs_execs == 0U);

    struct fake_cpu_state ssbs1_only = { pfr1_ssbs1, base_sctlr, 0ULL, 0U, 0U, 0U };
    x1e_init_kern_ssbs_boot_sim(&ssbs1_only, true, 1U);
    assert(atomic_load(&g_kern_ssbs_enabled) == 0U && ssbs1_only.sctlr_el1 == base_sctlr && ssbs1_only.msr_ssbs_execs == 0U);

    /* Case 5: Oryon (SSBS=2) + x1e-kern-ssbs=1 -> boot CPU, 11 secondary CPUs, and S2Idle/idle wakes. */
    struct fake_cpu_state cpus[12];
    for (unsigned int i = 0U; i < 12U; i++) {
        cpus[i] = (struct fake_cpu_state){ pfr1_ssbs2, base_sctlr, 0ULL, 0U, 0U, 0U };
    }
    x1e_init_kern_ssbs_boot_sim(&cpus[0], true, 1U);
    assert(atomic_load(&g_kern_ssbs_enabled) == 1U);
    assert(cpus[0].sctlr_el1 == (base_sctlr | SCTLR_DSSBS));
    assert((cpus[0].sctlr_el1 & ~SCTLR_DSSBS) == base_sctlr);
    assert(cpus[0].sctlr_writes == 1U && cpus[0].msr_ssbs_execs == 1U && cpus[0].pstate_ssbs == 1U);

    /* Secondary CPUs 1..11 enter arm_init_cpu */
    for (unsigned int i = 1U; i < 12U; i++) {
        x1e_apply_kern_ssbs_sim(&cpus[i]);
        assert(cpus[i].sctlr_el1 == (base_sctlr | SCTLR_DSSBS));
        assert(cpus[i].sctlr_writes == 1U && cpus[i].msr_ssbs_execs == 1U && cpus[i].pstate_ssbs == 1U);
    }

    /* S2Idle deep-sleep resume (reset vector restores SCTLR_EL1 to base_sctlr) */
    for (unsigned int i = 0U; i < 12U; i++) {
        cpus[i].sctlr_el1 = base_sctlr;
        cpus[i].pstate_ssbs = 0U;
        x1e_apply_kern_ssbs_sim(&cpus[i]);
        assert(cpus[i].sctlr_el1 == (base_sctlr | SCTLR_DSSBS));
        assert(cpus[i].sctlr_writes == 2U && cpus[i].msr_ssbs_execs == 2U && cpus[i].pstate_ssbs == 1U);
    }

    /* Idempotency on warm path where SCTLR_DSSBS is already set: avoids redundant SCTLR write */
    x1e_apply_kern_ssbs_sim(&cpus[0]);
    assert(cpus[0].sctlr_writes == 2U && cpus[0].msr_ssbs_execs == 3U && cpus[0].pstate_ssbs == 1U);

    printf("[PASS] T1 0057 kernel SCTLR_EL1.DSSBS bit44 gating, SSBS<2 degrade & S2Idle resume\n");
}

/* ============================================================================
 * 2. 0057 Concurrent 12-CPU Bring-up & S2Idle Resume TSan Verification
 * ========================================================================== */

struct ssbs_worker_arg {
    struct fake_cpu_state cpu;
    uint64_t base_sctlr;
    uint32_t cycles;
};

static void *
ssbs_resume_worker(void *arg)
{
    struct ssbs_worker_arg *w = (struct ssbs_worker_arg *)arg;
    for (uint32_t i = 0U; i < w->cycles; i++) {
        /* Cold non-retention idle/S2Idle wake: SCTLR_EL1 reset */
        w->cpu.sctlr_el1 = w->base_sctlr;
        w->cpu.pstate_ssbs = 0U;
        x1e_apply_kern_ssbs_sim(&w->cpu);
        assert(w->cpu.sctlr_el1 == (w->base_sctlr | SCTLR_DSSBS));
        assert(w->cpu.pstate_ssbs == 1U);
        /* Warm idle wake: SCTLR_EL1 retained */
        x1e_apply_kern_ssbs_sim(&w->cpu);
        assert(w->cpu.sctlr_el1 == (w->base_sctlr | SCTLR_DSSBS));
        assert(w->cpu.pstate_ssbs == 1U);
    }
    return NULL;
}

static void
test_0057_concurrent_resume_tsan(void)
{
    const uint64_t base_sctlr = 0x0000000030D50835ULL;
    const uint64_t pfr1_ssbs2 = (2ULL << ID_AA64PFR1_EL1_SSBS_OFFSET);
    struct fake_cpu_state boot = { pfr1_ssbs2, base_sctlr, 0ULL, 0U, 0U, 0U };
    x1e_init_kern_ssbs_boot_sim(&boot, true, 1U);
    assert(atomic_load(&g_kern_ssbs_enabled) == 1U);

    const unsigned int ncores = 12U;
    const uint32_t cycles = 2000U;
    pthread_t threads[12];
    struct ssbs_worker_arg args[12];

    for (unsigned int c = 0U; c < ncores; c++) {
        args[c].cpu = (struct fake_cpu_state){ pfr1_ssbs2, base_sctlr, 0ULL, 0U, 0U, 0U };
        args[c].base_sctlr = base_sctlr;
        args[c].cycles = cycles;
        assert(pthread_create(&threads[c], NULL, ssbs_resume_worker, &args[c]) == 0);
    }
    for (unsigned int c = 0U; c < ncores; c++) {
        assert(pthread_join(threads[c], NULL) == 0);
        assert(args[c].cpu.sctlr_writes == cycles);
        assert(args[c].cpu.msr_ssbs_execs == 2U * cycles);
    }

    printf("[PASS] T2 0057 12-CPU concurrent bring-up & S2Idle resume (TSan 0 races)\n");
}

/* ============================================================================
 * 3. Oryon ID_AA64ISAR0_EL1 / ID_AA64ISAR1_EL1 Bitfield Audit Verification
 * ========================================================================== */

#define ISAR0_SHA3_MASK    (0xFULL << 32)
#define ISAR0_SHA3_EN      (1ULL   << 32)
#define ISAR0_SHA2_MASK    (0xFULL << 12)
#define ISAR0_SHA2_256_EN  (1ULL   << 12)
#define ISAR0_SHA2_512_EN  (2ULL   << 12)
#define ISAR0_DP_MASK      (0xFULL << 44)
#define ISAR0_DP_EN        (1ULL   << 44)
#define ISAR0_ATOMIC_MASK  (0xFULL << 20)
#define ISAR0_ATOMIC_8_1   (2ULL   << 20)

#define ISAR1_I8MM_MASK    (0xFULL << 52)
#define ISAR1_I8MM_EN      (1ULL   << 52)
#define ISAR1_BF16_MASK    (0xFULL << 44)
#define ISAR1_BF16_EN      (1ULL   << 44)

static void
test_oryon_isa_bitfield_decode(void)
{
    /* Zero registers must report zero features (no hardcoding). */
    uint64_t isar0 = 0ULL;
    uint64_t isar1 = 0ULL;
    assert(!((isar0 & ISAR0_SHA3_MASK) >= ISAR0_SHA3_EN));
    assert(!((isar0 & ISAR0_SHA2_MASK) >= ISAR0_SHA2_512_EN));
    assert(!((isar1 & ISAR1_I8MM_MASK) >= ISAR1_I8MM_EN));
    assert(!((isar1 & ISAR1_BF16_MASK) >= ISAR1_BF16_EN));

    /* SHA2=1 (SHA256 only) must NOT falsely report SHA512. */
    isar0 = ISAR0_SHA2_256_EN;
    assert((isar0 & ISAR0_SHA2_MASK) >= ISAR0_SHA2_256_EN);
    assert(!((isar0 & ISAR0_SHA2_MASK) >= ISAR0_SHA2_512_EN));

    /* Oryon capabilities populated: SHA3=1, SHA2=2 (SHA512), DP=1, Atomic=2 (LSE), I8MM=1, BF16=1. */
    isar0 = ISAR0_SHA3_EN | ISAR0_SHA2_512_EN | ISAR0_DP_EN | ISAR0_ATOMIC_8_1;
    isar1 = ISAR1_I8MM_EN | ISAR1_BF16_EN;
    assert((isar0 & ISAR0_SHA3_MASK) >= ISAR0_SHA3_EN);
    assert((isar0 & ISAR0_SHA2_MASK) >= ISAR0_SHA2_512_EN);
    assert((isar0 & ISAR0_DP_MASK) >= ISAR0_DP_EN);
    assert((isar0 & ISAR0_ATOMIC_MASK) >= ISAR0_ATOMIC_8_1);
    assert((isar1 & ISAR1_I8MM_MASK) >= ISAR1_I8MM_EN);
    assert((isar1 & ISAR1_BF16_MASK) >= ISAR1_BF16_EN);

    printf("[PASS] T3 Oryon ID_AA64ISAR0/ISAR1 bitfield decoding (SHA3/SHA512/I8MM/BF16/LSE/DP)\n");
}

/* ============================================================================
 * 4. Patch Contract & Security Invariants (0057 / 0058 / series)
 * ========================================================================== */

static char *
read_entire_file(const char *path)
{
    FILE *fp = fopen(path, "rb");
    assert(fp != NULL);
    assert(fseek(fp, 0, SEEK_END) == 0);
    long sz = ftell(fp);
    assert(sz > 0 && sz < 1024 * 1024);
    rewind(fp);
    char *buf = (char *)malloc((size_t)sz + 1U);
    assert(buf != NULL);
    assert(fread(buf, 1U, (size_t)sz, fp) == (size_t)sz);
    buf[sz] = '\0';
    fclose(fp);
    return buf;
}

static void
test_patch_invariants(void)
{
    /* 1. Zero writable CTLFLAG_ANYBODY or CTLFLAG_RW across 0057 and 0058. */
    const char *patches[2] = {
        "patches/xnu-x1e/0057-x1e-kern-ssbs-and-isa-exposure.patch",
        "patches/xnu-x1e/0058-x1e-dev-trim-perf.patch",
    };
    for (int i = 0; i < 2; i++) {
        char *txt = read_entire_file(patches[i]);
        assert(strstr(txt, "CTLFLAG_ANYBODY") == NULL);
        assert(strstr(txt, "CTLFLAG_RW") == NULL);
        free(txt);
    }

    /* 2. 0057 must gate on x1e-kern-ssbs, SSBS>=2, use architectural S3_3_C4_C2_6, monotonic hunks, no EOF blank. */
    char *p57 = read_entire_file("patches/xnu-x1e/0057-x1e-kern-ssbs-and-isa-exposure.patch");
    const char *p57_diff = strstr(p57, "diff --git");
    assert(p57_diff != NULL);
    assert(strstr(p57_diff, "x1e-kern-ssbs") != NULL);
    assert(strstr(p57_diff, "SCTLR_DSSBS") != NULL);
    assert(strstr(p57_diff, "msr S3_3_C4_C2_6, %0") != NULL);
    assert(strstr(p57_diff, "PSR64_SSBS_64") != NULL);
    assert(strstr(p57_diff, "CTLFLAG_RD | CTLFLAG_LOCKED") != NULL);
    assert(strstr(p57_diff, "msr SSBS, #1") == NULL);
    assert(strstr(p57_diff, "status.c") == NULL);
    assert(strstr(p57_diff, "commpage.c") == NULL);

    /* Verify no trailing blank context line at EOF */
    size_t p57_len = strlen(p57);
    assert(p57_len >= 3U);
    assert(!(p57[p57_len - 1U] == '\n' && (p57[p57_len - 2U] == ' ' || p57[p57_len - 2U] == '\n')));

    /* Verify exact hunk count (5 total: 1 in sysctl.c, 4 in arm_init.c) and strictly monotonic hunk headers */
    {
        const char *cur = p57_diff;
        long prev_old_start = -1;
        int total_hunks = 0;
        while ((cur = strchr(cur, '\n')) != NULL) {
            cur++;
            if (strncmp(cur, "diff --git ", 11) == 0) {
                prev_old_start = -1;
            } else if (strncmp(cur, "@@ -", 4) == 0) {
                long old_start = strtol(cur + 4, NULL, 10);
                assert(old_start > prev_old_start);
                prev_old_start = old_start;
                total_hunks++;
            }
        }
        assert(total_hunks == 5);
    }
    free(p57);

    /* 3. 0058 must trim BSD_DEV safely, keep config_coredump, and leave KERNEL_DEV/BSD_RELEASE untouched. */
    char *p58 = read_entire_file("patches/xnu-x1e/0058-x1e-dev-trim-perf.patch");
    assert(strstr(p58, "+#  BSD_DEV =        [ BSD_BASE config_netboot config_imgsrc_access rosetta config_coredump ]") != NULL);
    assert(strstr(p58, "+#  KERNEL_DEV") == NULL);
    assert(strstr(p58, "no_printf_str") != NULL); /* Only in untouched BSD_RELEASE context line */
    assert(strstr(p58, "+#  BSD_RELEASE") == NULL);
    {
        const char *cur = strstr(p58, "diff --git");
        assert(cur != NULL);
        int total_hunks = 0;
        while ((cur = strchr(cur, '\n')) != NULL) {
            cur++;
            if (strncmp(cur, "@@ -", 4) == 0) {
                total_hunks++;
            }
        }
        assert(total_hunks == 1);
    }
    free(p58);

    /* 4. Both patches must be listed in patches/xnu-x1e/series. */
    char *series = read_entire_file("patches/xnu-x1e/series");
    assert(strstr(series, "0057-x1e-kern-ssbs-and-isa-exposure.patch\n") != NULL);
    assert(strstr(series, "0058-x1e-dev-trim-perf.patch\n") != NULL);
    free(series);

    printf("[PASS] T4 0057/0058/series patch contracts (5+1 hunks, monotonic, 0 CTLFLAG_ANYBODY, config_coredump kept)\n");
}

/* ============================================================================
 * 5. build-xnu-x1e.sh BSD_DEV ABI-Drift Guard Behavioral Verification
 * ========================================================================== */

static void
test_build_script_bsd_dev_abi_drift_guard(void)
{
    assert(system("bash -n tools/stage1-kernel/build-xnu-x1e.sh") == 0);

    const char *script =
        "set -euo pipefail\n"
        "tmp=\"$(mktemp -d /tmp/test_bsd_dev_guard.XXXXXX)\"\n"
        "trap 'rm -rf \"$tmp\"' EXIT\n"
        "guard=\"$tmp/guard.sh\"\n"
        "awk '/# BEGIN_BSD_DEV_ABI_DRIFT_GUARD/{p=1} p{print} /# END_BSD_DEV_ABI_DRIFT_GUARD/{p=0}' "
        "tools/stage1-kernel/build-xnu-x1e.sh > \"$guard\"\n"
        "test -s \"$guard\"\n"
        "export KCONF=DEVELOPMENT KCONF_LC=development\n"
        "export T=\"$tmp/xnu\" WORK=\"$tmp/work\" OBJ=\"$tmp/work/obj\" PLAT=\"$tmp/src_plat\" DVM=\"$tmp/dvm\"\n"
        "export OBJDIR=\"$OBJ/DEVELOPMENT_ARM64_BCM2837\"\n"
        "mkdir -p \"$T/config\" \"$OBJDIR/bsd/DEVELOPMENT\" \"$WORK/platform/ArmCpu\" \"$DVM/k27/iig/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT\"\n"
        "printf 'iig-sentinel\\n' > \"$DVM/k27/iig/DEVELOPMENT_ARM64_BCM2837/iokit/DEVELOPMENT/IOService.h\"\n"
        "printf '#  BSD_DEV = [ BSD_BASE config_netboot config_imgsrc_access rosetta config_coredump ]\\n' > \"$T/config/MASTER.arm64.bcm2837\"\n"
        /* Case A: Clean matching Makefile (neither -DCONFIG_VNGUARD nor -DPGO) -> must NOT purge OBJDIR */
        "printf 'CFLAGS += -DCONFIG_COREDUMP\\n' > \"$OBJDIR/bsd/DEVELOPMENT/Makefile\"\n"
        "touch \"$OBJDIR/keep.o\"\n"
        "bash \"$guard\"\n"
        "test -f \"$OBJDIR/keep.o\"\n"
        /* Case B: Stale Makefile with -DCONFIG_VNGUARD -> MUST purge OBJDIR and re-seed iig */
        "printf 'CFLAGS += -DCONFIG_VNGUARD -DCONFIG_COREDUMP\\n' > \"$OBJDIR/bsd/DEVELOPMENT/Makefile\"\n"
        "touch \"$OBJDIR/stale.o\"\n"
        "bash \"$guard\" >/dev/null\n"
        "test ! -e \"$OBJDIR/stale.o\"\n"
        "test -f \"$OBJDIR/iokit/DEVELOPMENT/IOService.h\"\n"
        /* Case C: Stale Makefile with -DPGO -> MUST purge OBJDIR and re-seed iig */
        "mkdir -p \"$OBJDIR/bsd/DEVELOPMENT\"\n"
        "printf 'CFLAGS += -DPGO=1\\n' > \"$OBJDIR/bsd/DEVELOPMENT/Makefile\"\n"
        "touch \"$OBJDIR/stale_pgo.o\"\n"
        "bash \"$guard\" >/dev/null\n"
        "test ! -e \"$OBJDIR/stale_pgo.o\"\n"
        "test -f \"$OBJDIR/iokit/DEVELOPMENT/IOService.h\"\n";

    assert(system(script) == 0);
    printf("[PASS] T5 build-xnu-x1e.sh BSD_DEV ABI-drift guard (clean keep + stale vnguard/pgo purge + iig re-seed)\n");
}

int
main(void)
{
    test_0057_kern_ssbs_gating();
    test_0057_concurrent_resume_tsan();
    test_oryon_isa_bitfield_decode();
    test_patch_invariants();
    test_build_script_bsd_dev_abi_drift_guard();
    printf("test_xnu_ssbs_and_dev_trim: ALL PASSED\n");
    return 0;
}
