// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// Host ASan/UBSan unit test for X1EBtH4 clean-room 2.4 GHz BLE scan duty-cycle
// coexistence & single-credit online reconfiguration (Bluetooth Core Spec v5.4).

#include "X1EBtH4.h"
#include "X1EBtCoexHold.h"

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
    uint64_t now_ms;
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

static int mock_emit_uart(void *ctx, const uint8_t *data, size_t len)
{
    struct mock_ctx *m = (struct mock_ctx *)ctx;
    CHECK(m->uart_tx.count < MAX_FRAMES);
    CHECK(len <= MAX_FRAME_LEN);
    memcpy(m->uart_tx.data[m->uart_tx.count], data, len);
    m->uart_tx.lens[m->uart_tx.count] = len;
    m->uart_tx.count++;
    return 0;
}

static int mock_emit_host(void *ctx, const uint8_t *data, size_t len)
{
    struct mock_ctx *m = (struct mock_ctx *)ctx;
    CHECK(m->host_rx.count < MAX_FRAMES);
    CHECK(len <= MAX_FRAME_LEN);
    memcpy(m->host_rx.data[m->host_rx.count], data, len);
    m->host_rx.lens[m->host_rx.count] = len;
    m->host_rx.count++;
    return 0;
}

static uint64_t mock_now_ms(void *ctx)
{
    return ((struct mock_ctx *)ctx)->now_ms;
}

static void feed_cc(struct x1e_bt_h4 *h4, uint16_t opcode, uint8_t status)
{
    uint8_t cc[7] = {
        0x04u, 0x0Eu, 0x04u, 0x01u,
        (uint8_t)(opcode & 0xFFu), (uint8_t)(opcode >> 8), status
    };
    x1e_bt_h4_feed_rx(h4, cc, sizeof(cc));
}

static uint16_t rd_le16(const uint8_t *p)
{
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void init_fixture(struct x1e_bt_h4 *h4, struct mock_ctx *ctx)
{
    memset(ctx, 0, sizeof(*ctx));
    struct x1e_bt_h4_ops ops = {
        .ctx = ctx,
        .emit_to_uart = mock_emit_uart,
        .emit_to_host = mock_emit_host,
        .now_ms = mock_now_ms,
        .trace = NULL,
        .lock_rules = NULL,
        .unlock_rules = NULL,
    };
    x1e_bt_h4_init(h4, &ops, true, true, false);
}

// Case 1: A0 real-machine capture [00 40 00 30 00 01 00] (passive 75%: 40ms/30ms) with random-addr injection
static void test_case1_a0_passive_clamp_and_2005(void)
{
    struct x1e_bt_h4 h4;
    struct mock_ctx ctx;
    init_fixture(&h4, &ctx);
    x1e_bt_h4_set_coex_2g(&h4, true);

    const uint8_t a0_cmd[11] = {
        0x01u, 0x0Bu, 0x20u, 0x07u,
        0x00u, 0x40u, 0x00u, 0x30u, 0x00u, 0x01u, 0x00u
    };
    x1e_bt_h4_feed_tx(&h4, a0_cmd, sizeof(a0_cmd));

    // Random address not set yet -> 0x2005 injected first
    CHECK(ctx.uart_tx.count == 1u);
    CHECK(rd_le16(ctx.uart_tx.data[0] + 1u) == 0x2005u);

    // Controller completes 0x2005 (suppressed from host) -> deferred clamped 0x200B flushed
    feed_cc(&h4, 0x2005u, 0x00u);
    CHECK(ctx.host_rx.count == 0u);
    CHECK(ctx.uart_tx.count == 2u);
    CHECK(ctx.uart_tx.lens[1] == 11u);
    CHECK(rd_le16(ctx.uart_tx.data[1] + 1u) == 0x200Bu);
    CHECK(ctx.uart_tx.data[1][4] == 0x00u);                  // Passive
    CHECK(rd_le16(ctx.uart_tx.data[1] + 5u) == 0x00A0u);     // 160 ticks = 100.0 ms (10% duty)
    CHECK(rd_le16(ctx.uart_tx.data[1] + 7u) == 0x0010u);     // 16 ticks  = 10.0 ms
    CHECK(h4.stats.coex_scan_clamped == 1u);
    CHECK(h4.stats.last_scan_int_raw == 0x0040u && h4.stats.last_scan_win_raw == 0x0030u);
    CHECK(h4.stats.last_scan_int_eff == 0x00A0u && h4.stats.last_scan_win_eff == 0x0010u);

    feed_cc(&h4, 0x200Bu, 0x00u);
    CHECK(ctx.host_rx.count == 1u);
}

// Case 2: Active scan clamped to <= 20% (window <= 16 ticks, interval >= 5 * window)
static void test_case2_active_scan_clamp(void)
{
    struct x1e_bt_h4 h4;
    struct mock_ctx ctx;
    init_fixture(&h4, &ctx);
    h4.random_addr_set = true;
    x1e_bt_h4_set_coex_2g(&h4, true);

    const uint8_t cmd[11] = {
        0x01u, 0x0Bu, 0x20u, 0x07u,
        0x01u, 0x20u, 0x00u, 0x18u, 0x00u, 0x01u, 0x00u // Active, int=32, win=24
    };
    x1e_bt_h4_feed_tx(&h4, cmd, sizeof(cmd));
    CHECK(ctx.uart_tx.count == 1u);
    CHECK(rd_le16(ctx.uart_tx.data[0] + 5u) == 80u);  // 16 * 5 = 80 (20%)
    CHECK(rd_le16(ctx.uart_tx.data[0] + 7u) == 16u);
    CHECK(h4.stats.coex_scan_clamped == 1u);
}

// Case 3: Extended Scan Parameters (0x2041) with 2 PHYs (LE 1M passive + LE Coded active)
static void test_case3_ext_scan_dual_phy(void)
{
    struct x1e_bt_h4 h4;
    struct mock_ctx ctx;
    init_fixture(&h4, &ctx);
    h4.random_addr_set = true;
    x1e_bt_h4_set_coex_2g(&h4, true);

    // plen = 3 + 2*5 = 13, Scanning_PHYs = 0x05 (1M + Coded)
    const uint8_t cmd[17] = {
        0x01u, 0x41u, 0x20u, 13u,
        0x01u, 0x00u, 0x05u,
        0x00u, 0x40u, 0x00u, 0x30u, 0x00u, // PHY 0: passive 64/48 -> 160/16
        0x01u, 0x20u, 0x00u, 0x18u, 0x00u  // PHY 1: active  32/24 -> 80/16
    };
    x1e_bt_h4_feed_tx(&h4, cmd, sizeof(cmd));
    CHECK(ctx.uart_tx.count == 1u);
    CHECK(ctx.uart_tx.lens[0] == 17u);
    CHECK(rd_le16(ctx.uart_tx.data[0] + 8u) == 160u);
    CHECK(rd_le16(ctx.uart_tx.data[0] + 10u) == 16u);
    CHECK(rd_le16(ctx.uart_tx.data[0] + 13u) == 80u);
    CHECK(rd_le16(ctx.uart_tx.data[0] + 15u) == 16u);
    CHECK(h4.stats.coex_scan_clamped == 1u);
}

static void sample_coex(struct x1e_bt_coex_hold *hold, struct x1e_bt_h4 *h4,
                        bool requested, uint64_t ms)
{
    bool target = x1e_bt_coex_target(hold, h4->coex_enabled, requested, h4->coex_2g_active, ms);
    if (target != h4->coex_2g_active)
        x1e_bt_h4_set_coex_2g(h4, target);
}

// Case 4: Online dynamic coex transition 0 -> 1 -> 0 with interleaved host HCI command
static void test_case4_online_reconfig_and_interleave(void)
{
    struct x1e_bt_h4 h4;
    struct mock_ctx ctx;
    init_fixture(&h4, &ctx);
    h4.random_addr_set = true;

    // 4a. coex_2g = 0: 75% scan passes untouched
    const uint8_t scan_params[11] = {
        0x01u, 0x0Bu, 0x20u, 0x07u,
        0x00u, 0x40u, 0x00u, 0x30u, 0x00u, 0x01u, 0x00u
    };
    const uint8_t scan_en[6] = {0x01u, 0x0Cu, 0x20u, 0x02u, 0x01u, 0x01u};
    x1e_bt_h4_feed_tx(&h4, scan_params, sizeof(scan_params));
    CHECK(ctx.uart_tx.count == 1u);
    CHECK(rd_le16(ctx.uart_tx.data[0] + 5u) == 0x0040u && rd_le16(ctx.uart_tx.data[0] + 7u) == 0x0030u);
    feed_cc(&h4, 0x200Bu, 0x00u);

    x1e_bt_h4_feed_tx(&h4, scan_en, sizeof(scan_en));
    CHECK(ctx.uart_tx.count == 2u);
    feed_cc(&h4, 0x200Cu, 0x00u);
    CHECK(ctx.host_rx.count == 2u);

    // 4b. coex_2g transitions 0 -> 1 while scan is active -> online 3-step reconfig
    struct x1e_bt_coex_hold hold = {0};
    sample_coex(&hold, &h4, true, 0u);
    CHECK(ctx.uart_tx.count == 3u);
    CHECK(rd_le16(ctx.uart_tx.data[2] + 1u) == 0x200Cu && ctx.uart_tx.data[2][4] == 0x00u); // step1: disable

    // Host sends an unrelated HCI command (0x0C01 Set Event Mask) mid-reconfig -> must be held!
    const uint8_t host_cmd[12] = {0x01u, 0x01u, 0x0Cu, 0x08u, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0xFFu, 0x3Fu};
    x1e_bt_h4_feed_tx(&h4, host_cmd, sizeof(host_cmd));
    CHECK(ctx.uart_tx.count == 3u); // NOT sent concurrently!

    feed_cc(&h4, 0x200Cu, 0x00u); // step1 CC (suppressed) -> step2: clamped 0x200B
    CHECK(ctx.host_rx.count == 2u);
    CHECK(ctx.uart_tx.count == 4u);
    CHECK(rd_le16(ctx.uart_tx.data[3] + 1u) == 0x200Bu);
    CHECK(rd_le16(ctx.uart_tx.data[3] + 5u) == 0x00A0u && rd_le16(ctx.uart_tx.data[3] + 7u) == 0x0010u);

    feed_cc(&h4, 0x200Bu, 0x00u); // step2 CC (suppressed) -> step3: re-enable with original Filter_Duplicates=1
    CHECK(ctx.host_rx.count == 2u);
    CHECK(ctx.uart_tx.count == 5u);
    CHECK(rd_le16(ctx.uart_tx.data[4] + 1u) == 0x200Cu && ctx.uart_tx.data[4][4] == 0x01u && ctx.uart_tx.data[4][5] == 0x01u);

    feed_cc(&h4, 0x200Cu, 0x00u); // step3 CC (suppressed) -> held host 0x0C01 flushed!
    CHECK(ctx.host_rx.count == 2u);
    CHECK(ctx.uart_tx.count == 6u);
    CHECK(rd_le16(ctx.uart_tx.data[5] + 1u) == 0x0C01u);

    feed_cc(&h4, 0x0C01u, 0x00u); // host command CC reaches host normally
    CHECK(ctx.host_rx.count == 3u);
    CHECK(rd_le16(ctx.host_rx.data[2] + 4u) == 0x0C01u);

    // Repeated short gaps must not inject any more HCI commands.
    for (uint64_t t = 0; t < 60000u; t += 1000u) {
        sample_coex(&hold, &h4, false, t + 200u);
        sample_coex(&hold, &h4, true, t + 1000u);
        CHECK(ctx.uart_tx.count == 6u);
    }
    CHECK(h4.stats.coex_reconfigs == 1u);

    // 4c. coex_2g transitions 1 -> 0 -> online restore to raw 0x0040 / 0x0030
    sample_coex(&hold, &h4, false, 60200u);
    sample_coex(&hold, &h4, false, 61449u);
    CHECK(ctx.uart_tx.count == 6u);
    sample_coex(&hold, &h4, false, 61450u);
    CHECK(ctx.uart_tx.count == 7u && rd_le16(ctx.uart_tx.data[6] + 1u) == 0x200Cu && ctx.uart_tx.data[6][4] == 0x00u);
    feed_cc(&h4, 0x200Cu, 0x00u);
    CHECK(ctx.uart_tx.count == 8u && rd_le16(ctx.uart_tx.data[7] + 1u) == 0x200Bu);
    CHECK(rd_le16(ctx.uart_tx.data[7] + 5u) == 0x0040u && rd_le16(ctx.uart_tx.data[7] + 7u) == 0x0030u);
    feed_cc(&h4, 0x200Bu, 0x00u);
    CHECK(ctx.uart_tx.count == 9u && rd_le16(ctx.uart_tx.data[8] + 1u) == 0x200Cu && ctx.uart_tx.data[8][4] == 0x01u);
    feed_cc(&h4, 0x200Cu, 0x00u);
    CHECK(ctx.host_rx.count == 3u); // all internal CCs hidden from host
    CHECK(h4.stats.coex_reconfigs == 2u);
}

// Case 5: HCI_RESET clears scan state; coex_enabled=false bypasses all clamping
static void test_case5_reset_and_bypass(void)
{
    struct x1e_bt_h4 h4;
    struct mock_ctx ctx;
    init_fixture(&h4, &ctx);
    h4.random_addr_set = true;
    x1e_bt_h4_set_coex_enabled(&h4, false);
    x1e_bt_h4_set_coex_2g(&h4, true);

    const uint8_t scan_params[11] = {
        0x01u, 0x0Bu, 0x20u, 0x07u,
        0x00u, 0x40u, 0x00u, 0x30u, 0x00u, 0x01u, 0x00u
    };
    x1e_bt_h4_feed_tx(&h4, scan_params, sizeof(scan_params));
    CHECK(ctx.uart_tx.count == 1u);
    CHECK(rd_le16(ctx.uart_tx.data[0] + 5u) == 0x0040u && rd_le16(ctx.uart_tx.data[0] + 7u) == 0x0030u);
    CHECK(h4.stats.coex_scan_clamped == 0u);

    const uint8_t hci_reset[4] = {0x01u, 0x03u, 0x0Cu, 0x00u};
    x1e_bt_h4_feed_tx(&h4, hci_reset, sizeof(hci_reset));
    CHECK(!h4.scan_active && !h4.have_legacy_scan_cmd && !h4.have_ext_scan_cmd);
}

static void test_release_reset(void)
{
    struct x1e_bt_coex_hold hold = {0};
    CHECK(!x1e_bt_coex_target(&hold, true, false, false, 0u));
    CHECK(x1e_bt_coex_target(&hold, true, false, true, 0u));
    CHECK(!x1e_bt_coex_target(&hold, true, false, true, 1250u));
    CHECK(x1e_bt_coex_target(&hold, true, false, true, 2000u));
    CHECK(x1e_bt_coex_target(&hold, true, false, true, 1900u)); // clock moved back
    CHECK(!x1e_bt_coex_target(&hold, false, true, true, 1950u));
    CHECK(!hold.pending);
    CHECK(!x1e_bt_coex_target(&hold, true, false, false, 2000u));
}

int main(void)
{
    test_case1_a0_passive_clamp_and_2005();
    test_case2_active_scan_clamp();
    test_case3_ext_scan_dual_phy();
    test_case4_online_reconfig_and_interleave();
    test_case5_reset_and_bypass();
    test_release_reset();
    printf("PASS: test_bt_h4_coex (%d checks)\n", g_checks);
    return 0;
}
