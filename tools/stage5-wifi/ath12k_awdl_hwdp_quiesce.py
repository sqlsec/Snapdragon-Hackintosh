# SPDX-License-Identifier: GPL-2.0-only
"""W16: Tear down the out-of-band AWDL HW datapath vdev before STA preemption or radio stop.

Measured on Yoga Slim 7x (WCN7850, x1e-awdl=1 x1e-awdl-dp=4):
While unassociated, nw_awdl_bridge_step() brings up g_awdl_dp (an out-of-band STA vdev not
registered with mac80211). When airportd triggers JOIN/DISCONNECT/power-off,
nw_cfg80211_begin_attempt() / nw_cfg80211_set_power(0) calls nw_awdl_bridge_quiesce_p2p_device(),
which tore down p2p_wdev and mon_vdev but left rt->hwdp_active alive across dev_close(primary) ->
ath12k_mac_op_stop() -> dev_open(primary) -> ath12k_mac_start() (which clears
ar->allocated_vdev_map = 0). Subsequent ath12k_awdl_dp_teardown_locked() WMI responses then
missed ath12k_mac_get_ar_by_vdev_id(), freezing the Wi-Fi worker thread for 13.00 s (3 s peer
delete + 5 s vdev stop + 5 s vdev delete), killing x1e-wpa_supplicant on its 3 s RPC timeout,
and permanently leaking the vdev bit in ab->free_vdev_map.
"""


def patch(s):
    if "W16 (X1E board build)" in s:
        return s

    def rep(old, new, count=1):
        nonlocal s
        if s.count(old) != count:
            raise ValueError("unexpected nw_awdl_bridge.c layout at " + old.splitlines()[0])
        s = s.replace(old, new)

    helper = (
        "/* W16 (X1E board build): release the out-of-band AWDL HW datapath vdev before\n"
        " * STA scan/roam preemption, radio stop (dev_close -> ath12k_mac_op_stop), or teardown. */\n"
        "static void awdl_hw_teardown_hwdp(struct nw_awdl_runtime *rt) {\n"
        "  if (!rt) return;\n"
        "  if (rt->hwdp_active || rt->proto.hwdp_5g_lock) {\n"
        "    lx_shared_spin_lock(&g_awdl_lock);\n"
        "    rt->proto.hwdp_5g_lock = false;\n"
        "    lx_shared_spin_unlock(&g_awdl_lock);\n"
        "  }\n"
        "  if (rt->hwdp_active) {\n"
        "    const struct nw_awdl_hw_dp_ops *dp_ops = READ_ONCE(g_awdl_dp_ops);\n"
        "    void *dp_ctx = READ_ONCE(g_awdl_dp_ctx);\n"
        "    if (dp_ops && dp_ops->teardown) dp_ops->teardown(dp_ctx);\n"
        "    rt->hwdp_active = false;\n"
        "    rt->hwdp_freq_mhz = 0u;\n"
        "    rt->hwdp_bw_mhz = 0u;\n"
        "    memset(rt->hwdp_peers, 0, sizeof(rt->hwdp_peers));\n"
        "    __atomic_store_n(&g_awdl_dp_stats.vdev_active, 0u, __ATOMIC_RELAXED);\n"
        "    __atomic_store_n(&g_awdl_dp_stats.peers, 0u, __ATOMIC_RELAXED);\n"
        "    rt->rx_filter_mode = -1;\n"
        "  }\n"
        "  if (rt->hwdp_vht80) {\n"
        "    lx_shared_spin_lock(&g_awdl_lock);\n"
        "    nw_awdl_proto_set_vht80(&rt->proto, false, false);\n"
        "    rt->hwdp_vht80 = false;\n"
        "    lx_shared_spin_unlock(&g_awdl_lock);\n"
        "  }\n"
        "}\n\n"
    )

    rep(
        "static void awdl_destroy_runtime(struct nw_awdl_runtime *rt) {\n"
        "  if (!rt) return;\n"
        "  nw_awdl_rx_hook_unbind(&rt->mgmt_rx);\n"
        "  nw_awdl_bridge_drain_scan_events();\n"
        "  struct nw_roc_engine *roc = nw_mainline_p2p_roc();\n"
        "  if (roc) {\n"
        "    nw_roc_preempt(roc, NW_ROC_END_CANCELLED);\n"
        "    nw_awdl_bridge_drain_scan_events();\n"
        "    nw_roc_init(roc, NULL, NULL);\n"
        "  }\n"
        "  awdl_hw_teardown_p2p_device(rt);\n"
        "  if (rt->hwdp_active) {\n"
        "    const struct nw_awdl_hw_dp_ops *dp_ops = READ_ONCE(g_awdl_dp_ops);\n"
        "    void *dp_ctx = READ_ONCE(g_awdl_dp_ctx);\n"
        "    if (dp_ops && dp_ops->teardown) dp_ops->teardown(dp_ctx);\n"
        "    rt->hwdp_active = false;\n"
        "    __atomic_store_n(&g_awdl_dp_stats.vdev_active, 0u, __ATOMIC_RELAXED);\n"
        "    __atomic_store_n(&g_awdl_dp_stats.peers, 0u, __ATOMIC_RELAXED);\n"
        "  }\n",
        helper
        + "static void awdl_destroy_runtime(struct nw_awdl_runtime *rt) {\n"
        "  if (!rt) return;\n"
        "  nw_awdl_rx_hook_unbind(&rt->mgmt_rx);\n"
        "  nw_awdl_bridge_drain_scan_events();\n"
        "  struct nw_roc_engine *roc = nw_mainline_p2p_roc();\n"
        "  if (roc) {\n"
        "    nw_roc_preempt(roc, NW_ROC_END_CANCELLED);\n"
        "    nw_awdl_bridge_drain_scan_events();\n"
        "    nw_roc_init(roc, NULL, NULL);\n"
        "  }\n"
        "  awdl_hw_teardown_hwdp(rt);\n"
        "  awdl_hw_teardown_p2p_device(rt);\n",
    )

    rep(
        "    if (rt->mon_vdev_up || rt->mon_vdev_created) {\n"
        "      nw_awdl_hw_rx_filter_fn fn = READ_ONCE(g_awdl_rx_filter_fn);\n"
        "      void *ctx = READ_ONCE(g_awdl_rx_filter_ctx);\n"
        "      if (fn) (void)fn(ctx, 16);\n"
        "      rt->mon_vdev_up = false;\n"
        "      rt->mon_vdev_created = false;\n"
        "    }\n"
        "  }\n"
        "}\n"
        "\n"
        "void nw_awdl_bridge_quiesce_p2p_device(unsigned reason) {\n"
        "  struct nw_awdl_runtime *rt = READ_ONCE(g_awdl_rt);\n"
        "  if (!rt) return;\n"
        "\n"
        "  nw_awdl_bridge_preempt_roc(reason);\n"
        "  if (reason == NW_ROC_END_PREEMPT_SLEEP) {\n"
        "    lx_shared_spin_lock(&g_awdl_lock);\n"
        "    rt->tx_head = rt->tx_tail = rt->tx_count = 0u;\n"
        "    rt->af_tx_head = rt->af_tx_tail = rt->af_tx_count = 0u;\n"
        "    rt->tx_kick = false;\n"
        "    lx_shared_spin_unlock(&g_awdl_lock);\n"
        "  }\n"
        "  awdl_hw_teardown_p2p_device(rt);\n",
        "    if (rt->mon_vdev_up || rt->mon_vdev_created) {\n"
        "      nw_awdl_hw_rx_filter_fn fn = READ_ONCE(g_awdl_rx_filter_fn);\n"
        "      void *ctx = READ_ONCE(g_awdl_rx_filter_ctx);\n"
        "      if (fn) (void)fn(ctx, 16);\n"
        "      rt->mon_vdev_up = false;\n"
        "      rt->mon_vdev_created = false;\n"
        "    }\n"
        "  }\n"
        "  if (sta_preempt || reason == NW_ROC_END_PREEMPT_SLEEP) {\n"
        "    awdl_hw_teardown_hwdp(rt);\n"
        "  }\n"
        "}\n"
        "\n"
        "void nw_awdl_bridge_quiesce_p2p_device(unsigned reason) {\n"
        "  struct nw_awdl_runtime *rt = READ_ONCE(g_awdl_rt);\n"
        "  if (!rt) return;\n"
        "\n"
        "  nw_awdl_bridge_preempt_roc(reason);\n"
        "  if (reason == NW_ROC_END_PREEMPT_SLEEP) {\n"
        "    lx_shared_spin_lock(&g_awdl_lock);\n"
        "    rt->tx_head = rt->tx_tail = rt->tx_count = 0u;\n"
        "    rt->af_tx_head = rt->af_tx_tail = rt->af_tx_count = 0u;\n"
        "    rt->tx_kick = false;\n"
        "    lx_shared_spin_unlock(&g_awdl_lock);\n"
        "  }\n"
        "  awdl_hw_teardown_hwdp(rt);\n"
        "  awdl_hw_teardown_p2p_device(rt);\n",
    )

    rep(
        "  if (rt->hwdp_active || rt->proto.hwdp_5g_lock) {\n"
        "    lx_shared_spin_lock(&g_awdl_lock);\n"
        "    rt->proto.hwdp_5g_lock = false;\n"
        "    lx_shared_spin_unlock(&g_awdl_lock);\n"
        "  }\n"
        "  if (rt->hwdp_active) {\n"
        "    if (dp_ops && dp_ops->teardown) dp_ops->teardown(dp_ctx);\n"
        "    rt->hwdp_active = false;\n"
        "    rt->hwdp_freq_mhz = 0u;\n"
        "    rt->hwdp_bw_mhz = 0u;\n"
        "    memset(rt->hwdp_peers, 0, sizeof(rt->hwdp_peers));\n"
        "    __atomic_store_n(&g_awdl_dp_stats.vdev_active, 0u, __ATOMIC_RELAXED);\n"
        "    __atomic_store_n(&g_awdl_dp_stats.peers, 0u, __ATOMIC_RELAXED);\n"
        "    rt->rx_filter_mode = -1;\n"
        "  }\n"
        "  if (rt->hwdp_vht80) {\n"
        "    lx_shared_spin_lock(&g_awdl_lock);\n"
        "    nw_awdl_proto_set_vht80(&rt->proto, false, false);\n"
        "    rt->hwdp_vht80 = false;\n"
        "    lx_shared_spin_unlock(&g_awdl_lock);\n"
        "  }\n",
        "  awdl_hw_teardown_hwdp(rt);\n",
    )

    return s
