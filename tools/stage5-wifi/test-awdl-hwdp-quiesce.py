# SPDX-License-Identifier: GPL-2.0-only
"""Host ASan/UBSan regression test for W16 AWDL HWDP quiesce & ath12k_mac_op_stop teardown.

Extracts the exact compiled functions from src/nw_awdl_bridge.c (either from build/ath12k/src or
directly from patches/drivers/Ath12kWifi-x1e-overlay.patch) and verifies under ASan/UBSan:
  1. nw_awdl_bridge_quiesce_p2p_device() tears down HWDP BEFORE p2p_wdev teardown and
     dev_close(primary) / ath12k_mac_op_stop() across ROAM (join), SLEEP (power-off), and CANCELLED.
  2. nw_awdl_bridge_preempt_roc() tears down HWDP on STA scan/roam/sleep preemption, while
     leaving HWDP intact on NW_ROC_END_CANCELLED (called inside nw_awdl_bridge_step()'s hwdp_want path).
  3. awdl_destroy_runtime() tears down HWDP before p2p_wdev teardown and resets HWDP state cleanly.
  4. ath12k_awdl_restart.patch() patches ath12k_mac_op_stop() to tear down any surviving out-of-band
     g_awdl_dp / ath12k_awdl_mon_vdev before ath12k_mac_stop() / ath12k_mac_start() clears
     ar->allocated_vdev_map = 0, preventing 13 s WMI completion timeouts and free_vdev_map leaks.

Pass --unpatched to verify that the test FAILS against the unpatched source.
"""

import argparse
import importlib.util
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
OVERLAY = ROOT / "patches/drivers/Ath12kWifi-x1e-overlay.patch"


def load_module(name, path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def load_raw_bridge(ath):
    src_path = ath.SRC / ath.AWDL_UNIT
    if src_path.is_file():
        return src_path.read_text()
    patch_text = OVERLAY.read_text()
    start = patch_text.index("+++ b/src/nw_awdl_bridge.c")
    end = patch_text.index("diff --color -ruN", start)
    return "\n".join(l[1:] for l in patch_text[start:end].splitlines()[2:] if l.startswith("+")) + "\n"


def extract(source, begin, end):
    start = source.index(begin)
    return source[start:source.index(end, start)]


def build_bridge_harness(source):
    helper = ""
    if "static void awdl_hw_teardown_hwdp(" in source:
        helper = extract(source, "static void awdl_hw_teardown_hwdp(", "static void awdl_destroy_runtime(")
    destroy = extract(source, "static void awdl_destroy_runtime(", "static void awdl_apply_config_if_needed(")
    preempt_and_quiesce = extract(
        source,
        "void nw_awdl_bridge_preempt_roc(",
        "/* Diagnostic: \"awdl: <tag>",
    )

    return r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define READ_ONCE(x) (x)
#define WRITE_ONCE(x, v) ((x) = (v))

enum nw_roc_state { NW_ROC_IDLE = 0, NW_ROC_ON_CHANNEL = 1 };
enum nw_roc_end_reason {
    NW_ROC_END_CANCELLED = 0,
    NW_ROC_END_PREEMPT_SCAN = 1,
    NW_ROC_END_PREEMPT_ROAM = 2,
    NW_ROC_END_PREEMPT_SLEEP = 3,
};

struct nw_roc_engine { enum nw_roc_state state; };
struct nw_awdl_hw_dp_ops { void (*teardown)(void *ctx); };
typedef int (*nw_awdl_hw_rx_filter_fn)(void *ctx, int mode);

struct nw_awdl_runtime {
    int mgmt_rx;
    bool p2p_started;
    int rx_filter_mode;
    bool mon_vdev_up;
    bool mon_vdev_created;
    bool hwdp_active;
    bool hwdp_vht80;
    uint32_t hwdp_freq_mhz;
    uint32_t hwdp_bw_mhz;
    uint8_t hwdp_peers[64];
    struct { bool hwdp_5g_lock; bool vht80_enabled; } proto;
    uint64_t sta_scan_hold_until_ms;
    uint32_t tx_head, tx_tail, tx_count;
    uint32_t af_tx_head, af_tx_tail, af_tx_count;
    bool tx_kick;
    void *rx_slots;
    void *tx_slots;
};

static struct nw_awdl_runtime *g_awdl_rt;
static int g_awdl_lock;
static struct nw_roc_engine g_roc;
static struct { unsigned vdev_active; unsigned peers; } g_awdl_dp_stats;

static int event_seq;
static int hwdp_teardown_calls, hwdp_teardown_seq;
static int p2p_teardown_calls, p2p_teardown_seq;
static int mon_delete_calls, rx_filter_reset_calls;
static int vht80_disable_calls;
static int mac_stopped, mac_allocated_vdev_map;
static int hwdp_vdev_alive_at_mac_stop;

static void mock_hwdp_teardown(void *ctx) {
    (void)ctx;
    assert(!g_awdl_lock);
    /* Must never tear down after ath12k_mac_start() wiped allocated_vdev_map! */
    assert(!mac_stopped && (mac_allocated_vdev_map & 1));
    hwdp_teardown_calls++;
    hwdp_teardown_seq = ++event_seq;
    mac_allocated_vdev_map &= ~1;
}

static const struct nw_awdl_hw_dp_ops mock_dp_ops = { .teardown = mock_hwdp_teardown };
static const struct nw_awdl_hw_dp_ops *g_awdl_dp_ops = &mock_dp_ops;
static void *g_awdl_dp_ctx = NULL;

static int mock_rx_filter(void *ctx, int mode) {
    (void)ctx;
    if (mode == 16) mon_delete_calls++;
    return 0;
}
static nw_awdl_hw_rx_filter_fn g_awdl_rx_filter_fn = mock_rx_filter;
static void *g_awdl_rx_filter_ctx = NULL;

static uint64_t lx_now_ms(void) { return 10000u; }
static void lx_shared_spin_lock(int *l) { assert(!*l); *l = 1; }
static void lx_shared_spin_unlock(int *l) { assert(*l); *l = 0; }
static void nw_awdl_rx_hook_unbind(int *r) { (void)r; }
static void nw_awdl_bridge_drain_scan_events(void) {}
static struct nw_roc_engine *nw_mainline_p2p_roc(void) { return &g_roc; }
static int nw_roc_preempt(struct nw_roc_engine *r, enum nw_roc_end_reason reason) {
    (void)reason;
    r->state = NW_ROC_IDLE;
    return 0;
}
static void nw_roc_on_scan_complete(struct nw_roc_engine *r, bool err) {
    (void)err;
    r->state = NW_ROC_IDLE;
}
static void nw_roc_init(struct nw_roc_engine *r, void *ops, void *ctx) {
    (void)ops; (void)ctx;
    r->state = NW_ROC_IDLE;
}
static void awdl_hw_set_rx_filter(struct nw_awdl_runtime *rt, int mode) {
    rt->rx_filter_mode = mode;
    if (mode == 0) rx_filter_reset_calls++;
}
static void awdl_hw_teardown_p2p_device(struct nw_awdl_runtime *rt) {
    (void)rt;
    p2p_teardown_calls++;
    p2p_teardown_seq = ++event_seq;
}
static void awdl_notify_bt_coex(int active) { (void)active; }
static void __attribute__((unused)) nw_awdl_proto_set_vht80(void *proto, bool en, bool lock) {
    (void)proto; (void)lock;
    if (!en) vht80_disable_calls++;
}
static void vfree(void *p) { free(p); }
static void kfree(void *p) { free(p); }

""" + helper + destroy + preempt_and_quiesce + r"""

static void arm_hwdp(struct nw_awdl_runtime *rt) {
    memset(rt, 0, sizeof(*rt));
    rt->p2p_started = true;
    rt->rx_filter_mode = 2;
    rt->mon_vdev_up = true;
    rt->mon_vdev_created = true;
    rt->hwdp_active = true;
    rt->hwdp_vht80 = true;
    rt->hwdp_freq_mhz = 5745u;
    rt->hwdp_bw_mhz = 80u;
    rt->hwdp_peers[0] = 0xAAu;
    rt->proto.hwdp_5g_lock = true;
    g_awdl_dp_stats.vdev_active = 1u;
    g_awdl_dp_stats.peers = 1u;
    g_roc.state = NW_ROC_ON_CHANNEL;
    mac_stopped = 0;
    mac_allocated_vdev_map = 1;
    hwdp_vdev_alive_at_mac_stop = 0;
    event_seq = 0;
    hwdp_teardown_calls = hwdp_teardown_seq = 0;
    p2p_teardown_calls = p2p_teardown_seq = 0;
    mon_delete_calls = rx_filter_reset_calls = vht80_disable_calls = 0;
}

static void simulate_dev_close_and_reopen(void) {
    /* Models nw_cfg80211_begin_attempt(): dev_close(primary) -> ath12k_mac_op_stop() ->
     * dev_open(primary) -> ath12k_mac_start() wiping ar->allocated_vdev_map = 0. */
    if (mac_allocated_vdev_map & 1) {
        hwdp_vdev_alive_at_mac_stop = 1;
    }
    mac_stopped = 1;
    mac_allocated_vdev_map = 0;
}

int main(void) {
    struct nw_awdl_runtime rt;
    g_awdl_rt = &rt;

    /* Case 1: JOIN/DISCONNECT (before_begin_attempt -> nw_awdl_bridge_quiesce_p2p_device(ROAM)). */
    arm_hwdp(&rt);
    nw_awdl_bridge_quiesce_p2p_device(NW_ROC_END_PREEMPT_ROAM);
    simulate_dev_close_and_reopen();
    assert(hwdp_teardown_calls == 1);
    assert(p2p_teardown_calls == 1);
    assert(hwdp_teardown_seq < p2p_teardown_seq);
    assert(hwdp_vdev_alive_at_mac_stop == 0);
    assert(!rt.hwdp_active && rt.hwdp_freq_mhz == 0u && rt.hwdp_bw_mhz == 0u);
    assert(!rt.hwdp_vht80 && !rt.proto.hwdp_5g_lock && vht80_disable_calls == 1);
    assert(rt.hwdp_peers[0] == 0u);
    assert(g_awdl_dp_stats.vdev_active == 0u && g_awdl_dp_stats.peers == 0u);
    assert(rx_filter_reset_calls == 1 && mon_delete_calls == 1);

    /* Case 2: Power-off / closed() (before_radio_stop -> nw_awdl_bridge_quiesce_p2p_device(SLEEP)). */
    arm_hwdp(&rt);
    rt.tx_count = 3u;
    nw_awdl_bridge_quiesce_p2p_device(NW_ROC_END_PREEMPT_SLEEP);
    simulate_dev_close_and_reopen();
    assert(hwdp_teardown_calls == 1 && hwdp_teardown_seq < p2p_teardown_seq);
    assert(hwdp_vdev_alive_at_mac_stop == 0 && !rt.hwdp_active && rt.tx_count == 0u);

    /* Case 3: Generic quiesce_p2p_device(CANCELLED) still tears down HWDP before p2p_wdev. */
    arm_hwdp(&rt);
    nw_awdl_bridge_quiesce_p2p_device(NW_ROC_END_CANCELLED);
    simulate_dev_close_and_reopen();
    assert(hwdp_teardown_calls == 1 && hwdp_teardown_seq < p2p_teardown_seq);
    assert(hwdp_vdev_alive_at_mac_stop == 0 && !rt.hwdp_active);

    /* Case 4: STA scan (before_sta_scan -> nw_awdl_bridge_preempt_roc(SCAN)) tears down HWDP & resets rx filter. */
    arm_hwdp(&rt);
    nw_awdl_bridge_preempt_roc(NW_ROC_END_PREEMPT_SCAN);
    assert(hwdp_teardown_calls == 1 && !rt.hwdp_active);
    assert(rx_filter_reset_calls == 1 && mon_delete_calls == 1);
    assert(rt.sta_scan_hold_until_ms == 11500u);

    /* Case 5: NW_ROC_END_CANCELLED inside nw_awdl_bridge_preempt_roc() (used by hwdp_want) MUST keep HWDP alive. */
    arm_hwdp(&rt);
    nw_awdl_bridge_preempt_roc(NW_ROC_END_CANCELLED);
    assert(hwdp_teardown_calls == 0 && rt.hwdp_active && (mac_allocated_vdev_map & 1));

    /* Case 6: awdl_destroy_runtime() tears down HWDP BEFORE p2p_wdev and clears vht80/5g_lock. */
    struct nw_awdl_runtime *heap_rt = calloc(1, sizeof(*heap_rt));
    assert(heap_rt != NULL);
    arm_hwdp(heap_rt);
    g_awdl_rt = heap_rt;
    awdl_destroy_runtime(heap_rt);
    assert(g_awdl_rt == NULL);
    assert(hwdp_teardown_calls == 1 && p2p_teardown_calls == 1);
    assert(hwdp_teardown_seq < p2p_teardown_seq);
    assert(g_awdl_dp_stats.vdev_active == 0u && g_awdl_dp_stats.peers == 0u);

    return 0;
}
"""


def build_mac_stop_harness(restart_mod, unpatched):
    # Minimal faithful excerpt of ath12k mac.c covering op_stop, remain_on_channel,
    # rx_filter_cb, awdl_dp_teardown_locked, awdl_dp_sync_vdev, and ath12k_mac_register.
    template = r"""
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

#define READ_ONCE(x) (x)
#define ESHUTDOWN 108
#define ATH12K_HW_STATE_ON 1
#define ATH12K_HW_STATE_OFF 0
#define ATH12K_FLAG_RECOVERY 0
#define ATH12K_FLAG_CRASH_FLUSH 1
#define RCU_INIT_POINTER(p, v) ((p) = (v))
#define EXPORT_SYMBOL(x)

struct wiphy { int locked; };
struct ieee80211_hw { struct wiphy *wiphy; void *priv; };
struct ath12k_base { unsigned long dev_flags; uint64_t free_vdev_map; uint64_t free_vdev_stats_id_map; };
struct ath12k_hw;
struct ath12k {
    struct ath12k_base *ab;
    struct ath12k_hw *ah;
    uint64_t allocated_vdev_map;
    int num_created_vdevs;
};
struct ath12k_hw {
    int state;
    int hw_mutex;
    struct ieee80211_hw *hw;
    struct ath12k radio[1];
};
struct ath12k_link_vif { int vdev_stats_id; };
struct ath12k_vif { void *vif; struct ath12k_link_vif *link[1]; unsigned links_map; };
struct ath12k_hw_group { int dummy; };
typedef uint8_t u8;
typedef uint32_t u32;

static struct {
    int vdev_id;
    struct ath12k *ar;
    void *vif;
} g_awdl_dp = { -1, NULL, NULL };

static int ath12k_awdl_mon_vdev = -1;
static u32 ath12k_awdl_mon_freq;

static int test_bit(int bit, const unsigned long *addr) { return (*addr >> bit) & 1; }
static struct ath12k_hw *ath12k_hw_to_ah(struct ieee80211_hw *hw) { return hw->priv; }
static struct ath12k *ath12k_ah_to_ar(struct ath12k_hw *ah, int idx) { return &ah->radio[idx]; }
static struct ieee80211_hw *ath12k_ar_to_hw(struct ath12k *ar) { return ar->ah->hw; }
static void lockdep_assert_wiphy(struct wiphy *w) { assert(w->locked); }
static void wiphy_lock(struct wiphy *w) { assert(!w->locked); w->locked = 1; }
static void wiphy_unlock(struct wiphy *w) { assert(w->locked); w->locked = 0; }
static void mutex_lock(int *m) { assert(!*m); *m = 1; }
static void mutex_unlock(int *m) { assert(*m); *m = 0; }
static void kfree(void *p) { free(p); }
#define for_each_ar(ah, ar, i) for ((i) = 0; (i) < 1 && ((ar) = &(ah)->radio[i]); (i)++)

static int stop_calls, dp_teardown_calls, mon_delete_calls, wmi_orphans;

static void ath12k_drain_tx(struct ath12k_hw *ah) { (void)ah; }
static void ath12k_mac_stop(struct ath12k *ar) {
    stop_calls++;
    /* Any surviving OOB vdev here would be orphaned on the next ath12k_mac_start(). */
    if (ar->allocated_vdev_map != 0) wmi_orphans++;
}

void ath12k_mac_op_stop(struct ieee80211_hw *hw, bool suspend)
{
	struct ath12k_hw *ah = ath12k_hw_to_ah(hw);
	struct ath12k *ar;
	int i;

	lockdep_assert_wiphy(hw->wiphy);

	ath12k_drain_tx(ah);

	mutex_lock(&ah->hw_mutex);

	ah->state = ATH12K_HW_STATE_OFF;

	for_each_ar(ah, ar, i)
		ath12k_mac_stop(ar);

	mutex_unlock(&ah->hw_mutex);
}
EXPORT_SYMBOL(ath12k_mac_op_stop);

int ath12k_mac_op_remain_on_channel(struct ieee80211_hw *hw,
				    struct ath12k_vif *ahvif)
{
	struct ath12k_hw *ah = ath12k_hw_to_ah(hw);
	lockdep_assert_wiphy(hw->wiphy);
	(void)ah; (void)ahvif;
	return 0;
}

static void ath12k_awdl_mon_vdev_delete(struct ath12k *ar)
{
	struct ath12k_base *ab = ar->ab;
	int vdev_id = ath12k_awdl_mon_vdev;
	if (vdev_id < 0) return;
	assert(ar->allocated_vdev_map & (1LL << vdev_id));
	ar->allocated_vdev_map &= ~(1LL << vdev_id);
	ab->free_vdev_map |= 1LL << vdev_id;
	ar->num_created_vdevs--;
	ath12k_awdl_mon_vdev = -1;
	ath12k_awdl_mon_freq = 0;
	mon_delete_calls++;
}

static int ath12k_awdl_rx_filter_cb(struct ath12k *ar, int mode)
{
	struct ieee80211_hw *hw;
	hw = ath12k_ar_to_hw(ar);
	wiphy_lock(hw->wiphy);
	switch (mode) {
	default: break;
	}
	wiphy_unlock(hw->wiphy);
	return 0;
}

static void ath12k_awdl_dp_teardown_locked(struct ath12k *ar)
{
	struct ath12k_base *ab = ar->ab;
	struct ath12k_vif *ahvif = g_awdl_dp.vif;
	struct ath12k_link_vif dummy_lv = { .vdev_stats_id = 0 };
	struct ath12k_link_vif *arvif = &dummy_lv;
	int vdev_id = g_awdl_dp.vdev_id;
	if (vdev_id < 0 || !ahvif) return;
	if (!(ar->allocated_vdev_map & (1LL << vdev_id))) wmi_orphans++;
	dp_teardown_calls++;
	ar->allocated_vdev_map &= ~(1LL << vdev_id);
	ab->free_vdev_map |= 1LL << vdev_id;
	ab->free_vdev_stats_id_map &= ~(1LL << arvif->vdev_stats_id);
	ar->num_created_vdevs--;

	RCU_INIT_POINTER(ahvif->link[0], NULL);
	ahvif->links_map = 0;
	kfree(g_awdl_dp.vif);
	g_awdl_dp.vif = NULL;
	g_awdl_dp.vdev_id = -1;
	g_awdl_dp.ar = NULL;
}

static int ath12k_awdl_dp_sync_vdev(void *hw_ctx, const u8 self_mac[6],
				    u32 freq_mhz, u8 bw_mhz)
{
	struct ath12k *ar = hw_ctx;
	struct ieee80211_hw *hw = ath12k_ar_to_hw(ar);
	(void)self_mac; (void)freq_mhz; (void)bw_mhz;
	wiphy_lock(hw->wiphy);
	wiphy_unlock(hw->wiphy);
	return 0;
}

int ath12k_mac_register(struct ath12k_hw_group *ag)
{
	(void)ag;
	return 0;
}

int main(void) {
	struct wiphy wiphy = {0};
	struct ieee80211_hw hw = { .wiphy = &wiphy };
	struct ath12k_base ab = { .free_vdev_map = 0xFULL };
	struct ath12k_hw ah = { .state = ATH12K_HW_STATE_ON, .hw = &hw };
	hw.priv = &ah;
	ah.radio[0].ab = &ab;
	ah.radio[0].ah = &ah;
	struct ath12k *ar = &ah.radio[0];
	(void)ath12k_awdl_rx_filter_cb;
	(void)ath12k_awdl_dp_sync_vdev;
	(void)ath12k_mac_register;

	/* Arm both out-of-band AWDL vdevs: g_awdl_dp on vdev=0 and mon_vdev on vdev=1. */
	g_awdl_dp.vif = calloc(1, sizeof(struct ath12k_vif));
	g_awdl_dp.vdev_id = 0;
	g_awdl_dp.ar = ar;
	ath12k_awdl_mon_vdev = 1;
	ath12k_awdl_mon_freq = 5745;
	ar->allocated_vdev_map = (1ULL << 0) | (1ULL << 1);
	ab.free_vdev_map &= ~ar->allocated_vdev_map;
	ar->num_created_vdevs = 2;

	/* Direct ath12k_mac_op_stop() must cleanly tear down BOTH OOB vdevs BEFORE ath12k_mac_stop(). */
	wiphy_lock(&wiphy);
	ath12k_mac_op_stop(&hw, false);
	wiphy_unlock(&wiphy);

	assert(dp_teardown_calls == 1);
	assert(mon_delete_calls == 1);
	assert(stop_calls == 1);
	assert(wmi_orphans == 0);
	assert(g_awdl_dp.vdev_id == -1 && g_awdl_dp.vif == NULL);
	assert(ath12k_awdl_mon_vdev == -1 && ath12k_awdl_mon_freq == 0);
	assert(ar->allocated_vdev_map == 0);
	assert(ab.free_vdev_map == 0xFULL);
	assert(ar->num_created_vdevs == 0);

	/* Recovery/crash state: ath12k_mac_op_stop() must NOT send WMI teardown to dead firmware. */
	ah.state = ATH12K_HW_STATE_ON;
	ab.dev_flags = 1UL << ATH12K_FLAG_RECOVERY;
	g_awdl_dp.vif = calloc(1, sizeof(struct ath12k_vif));
	g_awdl_dp.vdev_id = 2;
	g_awdl_dp.ar = ar;
	wiphy_lock(&wiphy);
	ath12k_mac_op_stop(&hw, false);
	wiphy_unlock(&wiphy);
	assert(dp_teardown_calls == 1);
	free(g_awdl_dp.vif);
	g_awdl_dp.vif = NULL;
	g_awdl_dp.vdev_id = -1;
	return 0;
}
"""
    return template if unpatched else restart_mod.patch(template)


def run_c(clang, code, name):
    with tempfile.TemporaryDirectory() as d:
        binary = Path(d) / name
        subprocess.run(
            [clang, "-std=gnu11", "-Wall", "-Werror", "-fsanitize=address,undefined", "-x", "c", "-", "-o", str(binary)],
            input=code,
            text=True,
            check=True,
        )
        subprocess.run([str(binary)], check=True)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--unpatched", action="store_true", help="Run against unpatched source (expected to fail)")
    args = parser.parse_args()

    ath = load_module("ath", Path(__file__).with_name("build-ath12k-objs.py"))
    quiesce_mod = load_module("ath12k_awdl_hwdp_quiesce", Path(__file__).with_name("ath12k_awdl_hwdp_quiesce.py"))
    restart_mod = load_module("ath12k_awdl_restart", Path(__file__).with_name("ath12k_awdl_restart.py"))

    raw_bridge = load_raw_bridge(ath)
    bridge_src = raw_bridge if args.unpatched else quiesce_mod.patch(raw_bridge)
    # Also check idempotency when patched.
    if not args.unpatched:
        assert quiesce_mod.patch(bridge_src) == bridge_src, "ath12k_awdl_hwdp_quiesce.patch is not idempotent"

    run_c(ath.CLANG, build_bridge_harness(bridge_src), "awdl-hwdp-quiesce")
    run_c(ath.CLANG, build_mac_stop_harness(restart_mod, args.unpatched), "ath12k-mac-op-stop")

    # If build/ath12k/src/out/ath12k-src/mac.c exists, verify ath12k_awdl_restart.patch applies cleanly & idempotently.
    mac_path = ath.SRC / "out/ath12k-src/mac.c"
    if mac_path.is_file() and not args.unpatched:
        patched = restart_mod.patch(mac_path.read_text())
        assert "W16 (X1E board build)" in patched
        assert restart_mod.patch(patched) == patched

    print("PASS AWDL HWDP quiesce (ROAM/SLEEP/SCAN/CANCELLED/destroy) and ath12k_mac_op_stop OOB vdev teardown (ASan+UBSan)")


if __name__ == "__main__":
    main()
