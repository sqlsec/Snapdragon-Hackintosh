// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host ASan/UBSan replay test for X1EBtH4's Apple/Broadcom LE-meta VSC shim.
// Issue #40: bluetoothd logged status 701 (Unknown HCI Command) for
// BD_VSC_LE_META_{ENA_FEATURES,ADD_ADV_MATCHING_RULE,ADV_PCF_FEATURE_SEL,
// RESET_ADV_MATCHING_RULES,ADV_PCF_SERVICE_UUID} and retried every ~20 s.
// Responses below match Apple/Broadcom controller captures documented in
// AsahiLinux/docs#85 (0xFCE9 subcommands and return payloads).

#include "X1EBtH4.h"

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_FRAMES 32
#define MAX_FRAME_LEN 256

struct frame_log {
    size_t count;
    size_t lens[MAX_FRAMES];
    uint8_t data[MAX_FRAMES][MAX_FRAME_LEN];
};

struct mock_ctx {
    struct frame_log uart_tx;
    struct frame_log host_rx;
};

static int g_checks = 0;
#define CHECK(cond)                                                               \
    do {                                                                          \
        g_checks++;                                                               \
        if (!(cond)) {                                                            \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);       \
            exit(1);                                                              \
        }                                                                         \
    } while (0)

static int emit_uart(void *ctx, const uint8_t *data, size_t len)
{
    struct mock_ctx *m = ctx;
    CHECK(m->uart_tx.count < MAX_FRAMES && len <= MAX_FRAME_LEN);
    memcpy(m->uart_tx.data[m->uart_tx.count], data, len);
    m->uart_tx.lens[m->uart_tx.count++] = len;
    return 0;
}

static int emit_host(void *ctx, const uint8_t *data, size_t len)
{
    struct mock_ctx *m = ctx;
    CHECK(m->host_rx.count < MAX_FRAMES && len <= MAX_FRAME_LEN);
    memcpy(m->host_rx.data[m->host_rx.count], data, len);
    m->host_rx.lens[m->host_rx.count++] = len;
    return 0;
}

static void init_fixture(struct x1e_bt_h4 *h4, struct mock_ctx *ctx, bool vsc_shim)
{
    memset(ctx, 0, sizeof(*ctx));
    memset(h4, 0, sizeof(*h4));
    const struct x1e_bt_h4_ops ops = { .ctx = ctx, .emit_to_uart = emit_uart, .emit_to_host = emit_host };
    x1e_bt_h4_init(h4, &ops, true, vsc_shim, false);
}

static void send_cmd(struct x1e_bt_h4 *h4, uint16_t opcode, const uint8_t *params, uint8_t plen)
{
    uint8_t frame[4u + 32u];
    CHECK(plen <= 32u);
    frame[0] = 0x01u;
    frame[1] = (uint8_t)(opcode & 0xFFu);
    frame[2] = (uint8_t)(opcode >> 8);
    frame[3] = plen;
    if (plen && params)
        memcpy(frame + 4u, params, plen);
    x1e_bt_h4_feed_tx(h4, frame, 4u + plen);
}

static void expect_cc(const struct mock_ctx *ctx, size_t index, uint16_t opcode,
                      uint8_t status, const uint8_t *payload, size_t payload_len)
{
    const uint8_t *f = ctx->host_rx.data[index];
    const size_t n = ctx->host_rx.lens[index];
    CHECK(n == 7u + payload_len);
    CHECK(f[0] == 0x04u && f[1] == 0x0Eu);
    CHECK(f[2] == 4u + payload_len && f[3] == 0x01u);
    CHECK(f[4] == (uint8_t)(opcode & 0xFFu) && f[5] == (uint8_t)(opcode >> 8));
    CHECK(f[6] == status);
    if (payload_len)
        CHECK(memcmp(f + 7u, payload, payload_len) == 0);
}

static void test_le_meta_replies(void)
{
    struct x1e_bt_h4 h4;
    struct mock_ctx ctx;
    init_fixture(&h4, &ctx, true);

    // 0x01 ENA_FEATURES -> status 0 + echoed sub-opcode (no 701).
    const uint8_t ena[5] = { 0x01u, 0xABu, 0x10u, 0x84u, 0x00u };
    send_cmd(&h4, 0xFCE9u, ena, sizeof(ena));
    CHECK(ctx.uart_tx.count == 0u && ctx.host_rx.count == 1u);
    expect_cc(&ctx, 0, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x01u }, 1u);

    // 0x02 ADD rule: remaining starts at 0x7F and decrements per rule.
    const uint8_t rule[21] = { 0x02u };
    send_cmd(&h4, 0xFCE9u, rule, sizeof(rule));
    send_cmd(&h4, 0xFCE9u, rule, sizeof(rule));
    send_cmd(&h4, 0xFCE9u, rule, sizeof(rule));
    CHECK(ctx.uart_tx.count == 0u && ctx.host_rx.count == 4u);
    expect_cc(&ctx, 1, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x02u, 0x7Fu }, 2u);
    expect_cc(&ctx, 2, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x02u, 0x7Eu }, 2u);
    expect_cc(&ctx, 3, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x02u, 0x7Du }, 2u);

    // 0x05 ADV_PCF_FEATURE_SEL -> status 0, sub, 0.
    const uint8_t sel[13] = { 0x05u, 0x00u, 0, 0, 0, 0, 0, 0, 0x02u, 0x04u, 0, 0, 0 };
    send_cmd(&h4, 0xFCE9u, sel, sizeof(sel));
    expect_cc(&ctx, 4, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x05u, 0x00u }, 2u);

    // 0x07 ADV_PCF_SERVICE_UUID -> status 0 with real controller's 02 08 suffix.
    const uint8_t uuid[11] = { 0x07u, 0, 0, 0, 0, 0, 0, 0, 0x02u, 0x00u, 0x12u };
    send_cmd(&h4, 0xFCE9u, uuid, sizeof(uuid));
    expect_cc(&ctx, 5, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x07u, 0x02u, 0x08u }, 3u);

    // 0x1E RESET_ADV_MATCHING_RULES -> status 0, sub, capacity 0x64, remaining 0x64.
    const uint8_t reset[1] = { 0x1Eu };
    send_cmd(&h4, 0xFCE9u, reset, sizeof(reset));
    expect_cc(&ctx, 6, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x1Eu, 0x64u, 0x64u }, 3u);
    send_cmd(&h4, 0xFCE9u, rule, sizeof(rule));
    expect_cc(&ctx, 7, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x02u, 0x64u }, 2u);

    // 0x32 is rejected with Unsupported Feature/Parameter Value, not 0x01 Unknown Command.
    const uint8_t unsupported[2] = { 0x32u, 0x02u };
    send_cmd(&h4, 0xFCE9u, unsupported, sizeof(unsupported));
    expect_cc(&ctx, 8, 0xFCE9u, 0x11u, (const uint8_t[]){ 0x32u }, 1u);
    CHECK(ctx.uart_tx.count == 0u && h4.stats.le_meta_shimmed == 9u);

    // Unrelated VSC still returns the existing default 0x01 Unknown Command.
    const uint8_t other[2] = { 0x51u, 0x00u };
    send_cmd(&h4, 0xFC1Cu, other, sizeof(other));
    expect_cc(&ctx, 9, 0xFC1Cu, 0x01u, NULL, 0u);
    CHECK(h4.stats.le_meta_shimmed == 9u);
}

static void test_reset_and_override(void)
{
    struct x1e_bt_h4 h4;
    struct mock_ctx ctx;
    init_fixture(&h4, &ctx, true);
    const uint8_t rule[4] = { 0x02u, 0x00u, 0x00u, 0x00u };
    send_cmd(&h4, 0xFCE9u, rule, sizeof(rule));
    expect_cc(&ctx, 0, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x02u, 0x7Fu }, 2u);

    // HCI Reset restores the initial rule budget and forwards reset to the controller.
    send_cmd(&h4, 0x0C03u, NULL, 0u);
    CHECK(ctx.uart_tx.count == 1u && h4.le_meta_adv_remaining == 0x7Fu);
    send_cmd(&h4, 0xFCE9u, rule, sizeof(rule));
    expect_cc(&ctx, 1, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x02u, 0x7Fu }, 2u);

    // An explicit user rule (PASS) overrides the built-in FCE9 adapter and forwards to UART.
    CHECK(x1e_bt_h4_set_vsc_rule(&h4, 0xFCE9u, X1E_BT_VSC_ACT_PASS, 0u, NULL, 0u) == 0);
    send_cmd(&h4, 0xFCE9u, rule, sizeof(rule));
    CHECK(ctx.uart_tx.count == 2u);
    CHECK(ctx.uart_tx.lens[1] == 8u && ctx.uart_tx.data[1][0] == 0x01u &&
          ctx.uart_tx.data[1][1] == 0xE9u && ctx.uart_tx.data[1][2] == 0xFCu);
    CHECK(ctx.host_rx.count == 2u);

    // Reloading defaults and disabling vsc_shim both behave as expected.
    x1e_bt_h4_load_default_vsc_rules(&h4);
    send_cmd(&h4, 0xFCE9u, rule, sizeof(rule));
    expect_cc(&ctx, 2, 0xFCE9u, 0x00u, (const uint8_t[]){ 0x02u, 0x7Fu }, 2u);

    init_fixture(&h4, &ctx, false);
    send_cmd(&h4, 0xFCE9u, rule, sizeof(rule));
    CHECK(ctx.uart_tx.count == 1u && ctx.host_rx.count == 0u && h4.stats.le_meta_shimmed == 0u);
}

int main(void)
{
    test_le_meta_replies();
    test_reset_and_override();
    printf("PASS: test_bt_h4_vsc (%d checks)\n", g_checks);
    return 0;
}
