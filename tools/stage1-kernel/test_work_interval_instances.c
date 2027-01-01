// SPDX-License-Identifier: MIT
// Standalone host ASan+UBSan+TSan unit & contract test for
// patches/xnu-x1e/0059-x1e-work-interval-instances.patch:
//   - ABI layout of struct work_interval_instance_params (96 B, wiip_instance_id @ +8)
//   - 64-bit wraparound protection: work_interval_alloc_instance_id() NEVER returns 0
//   - Multi-threaded wraparound stress across UINT64_MAX -> 0 -> 1 (TSan clean)
//   - work_interval_instance_ctl() bounds, op 6/7/8 semantics, and 8-byte partial copyout
//   - Repository series & patch contract audit (fails on unpatched baseline)
//
// Build & run:
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=address,undefined \
//     tools/stage1-kernel/test_work_interval_instances.c -o /tmp/test_wi_asan && /tmp/test_wi_asan .
//   clang -std=c11 -O2 -g -Wall -Wextra -Werror -pthread -fsanitize=thread \
//     tools/stage1-kernel/test_work_interval_instances.c -o /tmp/test_wi_tsan && /tmp/test_wi_tsan .

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WORK_INTERVAL_OPERATION_INSTANCE_START  0x00000006u
#define WORK_INTERVAL_OPERATION_INSTANCE_UPDATE 0x00000007u
#define WORK_INTERVAL_OPERATION_INSTANCE_FINISH 0x00000008u

struct work_interval_instance_params {
    uint64_t wiip_work_interval_id;
    uint64_t wiip_instance_id;
    uint64_t wiip_start;
    uint64_t wiip_finish;
    uint64_t wiip_deadline;
    uint64_t wiip_complexity;
    uint32_t wiip_create_flags;
    uint32_t wiip_reserved;
    uint64_t wiip_telemetry[5];
};

_Static_assert(sizeof(struct work_interval_instance_params) == 96u,
               "work_interval_instance_params ABI size must be 96 bytes");
_Static_assert(offsetof(struct work_interval_instance_params, wiip_instance_id) == 8u,
               "wiip_instance_id offset must be 8 bytes");

struct kern_work_interval_args {
    uint64_t work_interval_id;
    uint64_t start;
    uint64_t finish;
    uint64_t deadline;
    uint32_t create_flags;
};

static _Atomic uint64_t work_interval_next_instance_id = 1ULL;
static struct kern_work_interval_args g_last_notify;
static int g_notify_rc = 0;

static inline uint64_t
work_interval_alloc_instance_id(void)
{
    uint64_t instance_id;
    do {
        instance_id = atomic_fetch_add_explicit(&work_interval_next_instance_id, 1ULL,
                                                memory_order_relaxed);
    } while (__builtin_expect(instance_id == 0ULL, 0));
    return instance_id;
}

static int
work_interval_instance_ctl_host(uint32_t operation, uint64_t work_interval_id,
                                uint8_t *user_buf, size_t len,
                                size_t *copyout_off, size_t *copyout_len)
{
    struct work_interval_instance_params instance;
    *copyout_off = 0;
    *copyout_len = 0;

    if (user_buf == NULL || work_interval_id == 0ULL || len < sizeof(instance)) {
        return EINVAL;
    }
    memcpy(&instance, user_buf, sizeof(instance));
    if (operation != WORK_INTERVAL_OPERATION_INSTANCE_START && instance.wiip_instance_id == 0ULL) {
        return EINVAL;
    }

    struct kern_work_interval_args kwi_args = {
        .work_interval_id = work_interval_id,
        .start            = instance.wiip_start,
        .finish           = (operation == WORK_INTERVAL_OPERATION_INSTANCE_FINISH) ? instance.wiip_finish : 0ULL,
        .deadline         = instance.wiip_deadline,
        .create_flags     = instance.wiip_create_flags,
    };
    g_last_notify = kwi_args;
    if (g_notify_rc != 0) {
        return EINVAL;
    }

    if (operation == WORK_INTERVAL_OPERATION_INSTANCE_START) {
        uint64_t instance_id = work_interval_alloc_instance_id();
        const size_t off = offsetof(struct work_interval_instance_params, wiip_instance_id);
        memcpy(user_buf + off, &instance_id, sizeof(instance_id));
        *copyout_off = off;
        *copyout_len = sizeof(instance_id);
    }
    return 0;
}

static void
test_wraparound_single_thread(void)
{
    /* Prove why an unguarded counter fails on 64-bit wraparound: it returns 0 (reserved). */
    _Atomic uint64_t unguarded = UINT64_MAX;
    uint64_t first = atomic_fetch_add_explicit(&unguarded, 1ULL, memory_order_relaxed);
    uint64_t wrapped = atomic_fetch_add_explicit(&unguarded, 1ULL, memory_order_relaxed);
    assert(first == UINT64_MAX && wrapped == 0ULL);

    /* Hardened allocator MUST skip 0 and advance directly from UINT64_MAX to 1. */
    atomic_store_explicit(&work_interval_next_instance_id, UINT64_MAX - 1ULL, memory_order_relaxed);
    assert(work_interval_alloc_instance_id() == UINT64_MAX - 1ULL);
    assert(work_interval_alloc_instance_id() == UINT64_MAX);
    assert(work_interval_alloc_instance_id() == 1ULL);
    assert(work_interval_alloc_instance_id() == 2ULL);

    printf("[PASS] T1 single-threaded 64-bit wraparound skips reserved ID 0\n");
}

struct stress_ctx {
    _Atomic uint64_t zero_seen;
    _Atomic uint64_t total_allocs;
};

static void *
stress_worker(void *arg)
{
    struct stress_ctx *ctx = (struct stress_ctx *)arg;
    for (int i = 0; i < 5000; i++) {
        uint64_t id = work_interval_alloc_instance_id();
        if (id == 0ULL) {
            atomic_fetch_add_explicit(&ctx->zero_seen, 1ULL, memory_order_relaxed);
        }
        atomic_fetch_add_explicit(&ctx->total_allocs, 1ULL, memory_order_relaxed);
    }
    return NULL;
}

static void
test_wraparound_concurrent_stress(void)
{
    atomic_store_explicit(&work_interval_next_instance_id, UINT64_MAX - 10000ULL, memory_order_relaxed);
    struct stress_ctx ctx = { .zero_seen = 0ULL, .total_allocs = 0ULL };
    pthread_t threads[8];

    for (size_t i = 0; i < 8; i++) {
        int rc = pthread_create(&threads[i], NULL, stress_worker, &ctx);
        assert(rc == 0);
    }
    for (size_t i = 0; i < 8; i++) {
        int rc = pthread_join(threads[i], NULL);
        assert(rc == 0);
    }

    assert(atomic_load_explicit(&ctx.zero_seen, memory_order_relaxed) == 0ULL);
    assert(atomic_load_explicit(&ctx.total_allocs, memory_order_relaxed) == 40000ULL);
    /* Counter started at UINT64_MAX - 10000, issued 40000 non-zero IDs + skipped 0 => 30000. */
    assert(atomic_load_explicit(&work_interval_next_instance_id, memory_order_relaxed) == 30000ULL);

    printf("[PASS] T2 8-thread concurrent wraparound stress (40,000 allocs across UINT64_MAX->0->1, 0 zeros)\n");
}

static void
test_instance_ctl_semantics(void)
{
    atomic_store_explicit(&work_interval_next_instance_id, 1ULL, memory_order_relaxed);
    g_notify_rc = 0;

    struct work_interval_instance_params req;
    memset(&req, 0, sizeof(req));
    req.wiip_work_interval_id = 0x1111222233334444ULL;
    req.wiip_instance_id      = 0ULL;
    req.wiip_start            = 1000ULL;
    req.wiip_finish           = 2000ULL;
    req.wiip_deadline         = 3000ULL;
    req.wiip_complexity       = 0xCAFEBABEULL;
    req.wiip_create_flags     = 0x55u;
    req.wiip_reserved         = 0xAAu;
    for (size_t i = 0; i < 5; i++) {
        req.wiip_telemetry[i] = 0xDEAD0000ULL + (uint64_t)i;
    }

    size_t co_off = 0, co_len = 0;
    /* Invalid arg / work_interval_id / short len */
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_START, 77ULL,
                                           NULL, sizeof(req), &co_off, &co_len) == EINVAL);
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_START, 0ULL,
                                           (uint8_t *)&req, sizeof(req), &co_off, &co_len) == EINVAL);
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_START, 77ULL,
                                           (uint8_t *)&req, sizeof(req) - 1u, &co_off, &co_len) == EINVAL);
    /* UPDATE/FINISH reject wiip_instance_id == 0 */
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_UPDATE, 77ULL,
                                           (uint8_t *)&req, sizeof(req), &co_off, &co_len) == EINVAL);
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_FINISH, 77ULL,
                                           (uint8_t *)&req, sizeof(req), &co_off, &co_len) == EINVAL);

    /* START: finish passed to notify is 0; ONLY wiip_instance_id copied out; telemetry preserved */
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_START, 77ULL,
                                           (uint8_t *)&req, sizeof(req), &co_off, &co_len) == 0);
    assert(g_last_notify.work_interval_id == 77ULL && g_last_notify.start == 1000ULL &&
           g_last_notify.finish == 0ULL && g_last_notify.deadline == 3000ULL &&
           g_last_notify.create_flags == 0x55u);
    assert(co_off == offsetof(struct work_interval_instance_params, wiip_instance_id) &&
           co_len == sizeof(uint64_t));
    assert(req.wiip_instance_id == 1ULL);
    assert(req.wiip_work_interval_id == 0x1111222233334444ULL);
    for (size_t i = 0; i < 5; i++) {
        assert(req.wiip_telemetry[i] == 0xDEAD0000ULL + (uint64_t)i);
    }

    /* Forward-compatible larger user buffer (len > sizeof(req)) succeeds */
    uint8_t big_buf[sizeof(req) + 32u];
    memset(big_buf, 0x5A, sizeof(big_buf));
    memcpy(big_buf, &req, sizeof(req));
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_START, 77ULL,
                                           big_buf, sizeof(big_buf), &co_off, &co_len) == 0);
    assert(co_off == 8u && co_len == 8u);
    uint64_t big_id = 0;
    memcpy(&big_id, big_buf + 8u, sizeof(big_id));
    assert(big_id == 2ULL);
    for (size_t i = sizeof(req); i < sizeof(big_buf); i++) {
        assert(big_buf[i] == 0x5A);
    }

    /* UPDATE passes finish == 0 and performs 0 copyouts */
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_UPDATE, 77ULL,
                                           (uint8_t *)&req, sizeof(req), &co_off, &co_len) == 0);
    assert(g_last_notify.finish == 0ULL && co_len == 0u);

    /* FINISH passes real wiip_finish and performs 0 copyouts */
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_FINISH, 77ULL,
                                           (uint8_t *)&req, sizeof(req), &co_off, &co_len) == 0);
    assert(g_last_notify.finish == 2000ULL && co_len == 0u);

    /* kern_work_interval_notify failure propagates EINVAL without copyout */
    g_notify_rc = 1;
    req.wiip_instance_id = 0x99ULL;
    assert(work_interval_instance_ctl_host(WORK_INTERVAL_OPERATION_INSTANCE_START, 77ULL,
                                           (uint8_t *)&req, sizeof(req), &co_off, &co_len) == EINVAL);
    assert(co_len == 0u && req.wiip_instance_id == 0x99ULL);

    printf("[PASS] T3 work_interval_instance_ctl ops 6-8 validation, copyout span & telemetry preservation\n");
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
test_repo_patch_and_series_contract(const char *repo_root)
{
    char series_path[1024];
    char patch_path[1024];
    int n1 = snprintf(series_path, sizeof(series_path), "%s/patches/xnu-x1e/series", repo_root);
    int n2 = snprintf(patch_path, sizeof(patch_path),
                      "%s/patches/xnu-x1e/0059-x1e-work-interval-instances.patch", repo_root);
    assert(n1 > 0 && (size_t)n1 < sizeof(series_path));
    assert(n2 > 0 && (size_t)n2 < sizeof(patch_path));

    char *series = read_entire_file(series_path);
    if (series == NULL) {
        fprintf(stderr, "FAIL: cannot open %s\n", series_path);
        exit(1);
    }
    bool in_series = false;
    char *saveptr = NULL;
    for (char *line = strtok_r(series, "\r\n", &saveptr);
         line != NULL;
         line = strtok_r(NULL, "\r\n", &saveptr)) {
        if (strcmp(line, "0059-x1e-work-interval-instances.patch") == 0) {
            in_series = true;
            break;
        }
    }
    free(series);
    if (!in_series) {
        fprintf(stderr, "FAIL: 0059-x1e-work-interval-instances.patch missing from patches/xnu-x1e/series\n");
        exit(1);
    }

    char *patch = read_entire_file(patch_path);
    if (patch == NULL) {
        fprintf(stderr, "FAIL: missing %s\n", patch_path);
        exit(1);
    }
    const char *required[] = {
        "WORK_INTERVAL_OPERATION_INSTANCE_START",
        "WORK_INTERVAL_OPERATION_INSTANCE_UPDATE",
        "WORK_INTERVAL_OPERATION_INSTANCE_FINISH",
        "struct work_interval_instance_params",
        "work_interval_alloc_instance_id",
        "while (__builtin_expect(instance_id == 0, 0))",
        "len < sizeof(instance)",
        "offsetof(struct work_interval_instance_params, wiip_instance_id)",
        "bsd/kern/sys_work_interval.c",
        "bsd/sys/work_interval.h",
    };
    for (size_t i = 0; i < sizeof(required) / sizeof(required[0]); i++) {
        if (strstr(patch, required[i]) == NULL) {
            fprintf(stderr, "FAIL: 0059 patch missing required token: %s\n", required[i]);
            free(patch);
            exit(1);
        }
    }
    if (strstr(patch, "CTLFLAG_ANYBODY") != NULL) {
        fprintf(stderr, "FAIL: 0059 patch must not introduce CTLFLAG_ANYBODY\n");
        free(patch);
        exit(1);
    }
    free(patch);

    printf("[PASS] T4 repository series & 0059 patch contract audit\n");
}

int
main(int argc, char **argv)
{
    const char *repo_root = (argc >= 2) ? argv[1] : ".";
    test_wraparound_single_thread();
    test_wraparound_concurrent_stress();
    test_instance_ctl_semantics();
    test_repo_patch_and_series_contract(repo_root);
    printf("ALL X1E 0059 WORK_INTERVAL_INSTANCES HOST TESTS PASSED!\n");
    return 0;
}
