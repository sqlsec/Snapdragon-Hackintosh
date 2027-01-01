#!/usr/bin/env python3
# Stage 5 W4: compile UniXNU Ath12kWifi (Linux ath12k + mac80211 + cfg80211 + MHI + QRTR; GPL-2.0, used as an
# independent component under its own license) into XNU arm64e kernel objects on the Linux host.
#
# Input : build/ath12k/src = copy of refs/UniXNU_Ath12kWifi after tools/fetch-sources.py + tools/prepare.sh
#         (kernel.org timed out here: the copy's source-lock.json points Linux at the GitHub stable mirror;
#          the locked commit is still verified).
# Output: build/ath12k/obj/*.o, objects.json, undefined.txt (symbols the board / XNU must still provide).
#
# Source prefixes follow upstream tools/test-mainline-runtime.py: mac80211/cfg80211/crypto -> out/<tree>/,
# generated -> out/, ath12k -> out/ath12k-src/, mhi -> out/mhi-src/, qmi -> out/os-src/.
import argparse
import fcntl
import hashlib
import importlib.util
import json
import os
import shutil
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SRC = ROOT / "build/ath12k/src"
OBJ = ROOT / "build/ath12k/obj"
CLANG = os.environ.get("CLANG") or shutil.which("clang-22") or shutil.which("clang-23") or shutil.which("clang") or "clang-23"
AWDL_UNIT = "src/nw_awdl_bridge.c"
AWDL_MAC_UNIT = "ath12k:mac.c"
WMI_UNIT = "ath12k:wmi.c"
AWDL_RESTART = Path(__file__).with_name("ath12k_awdl_restart.py")
WMI_SCAN_PRIORITY = Path(__file__).with_name("ath12k_wmi_scan_priority.py")
AWDL_FIX = ROOT / "patches/drivers/Ath12kWifi-awdl-ba-deadline.patch"
AWDL_SESSION = ROOT / "patches/drivers/Ath12kWifi-awdl-ba-session.patch"

resource = subprocess.check_output([CLANG, "-print-resource-dir"], text=True).strip()
FLAGS = [
    "--target=arm64e-apple-ios26.0", "-mkernel", "-march=armv8.5a+crypto", "-O2",
    "-fno-builtin", "-fno-common", "-fno-strict-aliasing", "-fwrapv", "-ffunction-sections",
    "-fptrauth-function-pointer-type-discrimination",
    "-nostdinc", "-isystem", str(SRC / "shim/libc"), "-isystem", f"{resource}/include",
    "-std=gnu11", "-w", "-g0", "-Wno-incompatible-pointer-types", "-Wno-pointer-sign", "-Wno-macro-redefined",
    "-DCONFIG_CFG80211=1", "-DCONFIG_MAC80211=1", "-DCONFIG_MAC80211_STA_HASH_MAX_SIZE=0",
    '-DCONFIG_MAC80211_RC_DEFAULT=""', "-DCONFIG_ATH12K_DEBUG",
    "-include", "lx_pci.h",
]
for d in ("shim/include", "include", "src", "out/pinned", "out"):
    FLAGS += ["-I", str(SRC / d)]


def job(line):
    tree, _, name = line.partition(":") if ":" in line else ("", "", line)
    extra = []
    if tree in ("mac80211", "cfg80211", "crypto"):
        source = SRC / "out" / tree / name
    elif tree == "generated":
        source = SRC / "out" / name
    elif tree == "ath12k":
        source = SRC / "out/ath12k-src" / name
        extra += ["-I", str(SRC / "out/ath12k-src"), "-I", str(SRC / "out/ath12k-src/wifi7")]
    elif tree == "mhi":
        source = SRC / "out/mhi-src" / name
        extra += ["-I", str(SRC / "out/mhi-src")]
    elif tree == "qmi":
        source = SRC / "out/os-src" / name
    else:
        source = SRC / name
    if tree in ("mac80211", "cfg80211"):
        extra += ["-I", str(SRC / "out" / tree)]
    if tree == "crypto" or name == "src/nw_crypto_mac80211.c":
        extra += ["-I", str(SRC / "shim/crypto"), "-I", str(SRC / "out/crypto")]
    if name in ("src/nw_fils.c", "src/nw_crypto_mac80211.c"):
        extra += ["-I", str(SRC / "out/mac80211")]
    if name.startswith("src/nw_cfg80211_") or name == "src/nw_awdl_bridge.c":
        extra += ["-I", str(SRC / "out/cfg80211")]
    if name.startswith("src/nw_mhi") or name == "shim/src/mhi_hook.c" or name.startswith("src/nw_qrtr"):
        extra += ["-I", str(SRC / "out/mhi-src")]
    if name == "src/nw_wifi.c":
        # nw_wifi_start() zeroes ath12k_debug_mask; send that store to a board-owned sink so X1EWifi can
        # enable BOOT/QMI/PCI/HTC/MAC debug lines during bring-up (x1e-wifi-debug).
        extra += ["-Dath12k_debug_mask=nw_board_debug_mask_sink"]
    if name.startswith("src/") and not name.startswith("src/nw_cfg80211_") and name not in ("src/nw_awdl_bridge.c", "src/nw_fils.c", "src/nw_crypto_mac80211.c"):
        extra += ["-I", str(SRC / "out/ath12k-src"), "-I", str(SRC / "out/ath12k-src/wifi7")]
    if tree == "crypto" and name == "aes-siv.c":
        extra += ["-Daes_siv_encrypt=nw_aes_siv_encrypt", "-Daes_siv_decrypt=nw_aes_siv_decrypt"]
    stem = name.replace("/", "_").removesuffix(".c")
    dest = OBJ / ((tree + "_" if tree else "") + stem + ".o")
    return source, dest, extra


def patched_bridge(source):
    return source.read_text()


def compile_one(j):
    source, dest, extra = j
    unit = [str(source)]
    contents = None
    if source in (SRC / AWDL_UNIT, SRC / "out/ath12k-src/mac.c", SRC / "out/ath12k-src/wmi.c"):
        try:
            if source == SRC / AWDL_UNIT:
                contents = patched_bridge(source)
            elif source == SRC / "out/ath12k-src/mac.c":
                contents = patched_mac(source)
            else:
                contents = patched_wmi(source)
        except ValueError as error:
            return str(error)
        unit = ["-x", "c", "-"]
    cmd = [CLANG, "-c", *extra, *FLAGS, *unit, "-o", str(dest)]
    r = subprocess.run(cmd, input=contents, capture_output=True, text=True, cwd=SRC)
    if r.returncode:
        return f"{source.relative_to(SRC)}:\n" + "\n".join(l for l in r.stderr.splitlines() if "error" in l)[:1500]
    return None


def patch_bhie_hooks():
    # W4e: board hooks around the BHIe doorbell in the generated copy of MHI boot.c (GPL component copy under
    # build/, regenerated by prepare.sh): log the vector table, then let the board hold off all BAR access.
    p = SRC / "out/mhi-src/boot.c"
    s = p.read_text()
    if "nw_board_bhie" in s:
        return
    old = "\tret = mhi_write_reg_field(mhi_cntrl, base, BHIE_TXVECDB_OFFS,"
    assert s.count(old) == 1, "bhie doorbell mark"
    s = s.replace(old, "\t{ extern void nw_board_bhie(const void *, unsigned long long, unsigned long); "
                       "nw_board_bhie(mhi_buf->buf, mhi_buf->dma_addr, mhi_buf->len); }\n" + old, 1)
    old = "\tread_unlock_bh(pm_lock);\n\n\tif (ret)\n\t\treturn ret;\n\n\t/* Wait for the image download to complete */"
    assert s.count(old) == 1, "bhie quiet mark"
    s = s.replace(old, old.replace("/* Wait for", "{ extern void nw_board_bhie_quiet(void); nw_board_bhie_quiet(); }\n\t/* Wait for"), 1)
    p.write_text(s)


def patch_cfg80211_5g_world_active():
    # Clear IEEE80211_CHAN_NO_IR on non-DFS 5 GHz channels (36-48, 149-165) under world regdomain 00
    # so hidden 5 GHz SSIDs can be actively probed while preserving CN 2.4 GHz ch 12/13 and AWDL ch 149.
    p = SRC / "out/cfg80211/reg.c"
    s = p.read_text()
    if "X1E_5G_WORLD_ACTIVE" in s:
        return
    old = ("	if (wiphy->regulatory_flags & REGULATORY_WIPHY_SELF_MANAGED)\n"
           "		chan->flags = chan->orig_flags | bw_flags |\n"
           "			      map_regdom_flags(reg_rule->flags);\n"
           "	else\n"
           "		chan->flags |= map_regdom_flags(reg_rule->flags) | bw_flags;")
    assert s.count(old) == 1, "cfg80211 handle_channel_custom flags mark"
    new = (old + "\n\n"
           "	/* X1E_5G_WORLD_ACTIVE: allow active probe on non-DFS 5 GHz ch 36-48 & 149-165 under 00 */\n"
           "	if (regd->alpha2[0] == '0' && regd->alpha2[1] == '0' &&\n"
           "	    chan->band == NL80211_BAND_5GHZ &&\n"
           "	    !(chan->flags & (IEEE80211_CHAN_DISABLED | IEEE80211_CHAN_RADAR)) &&\n"
           "	    ((chan->center_freq >= 5180 && chan->center_freq <= 5240) ||\n"
           "	     (chan->center_freq >= 5745 && chan->center_freq <= 5825)))\n"
           "		chan->flags &= ~IEEE80211_CHAN_NO_IR;")
    if p.is_symlink():
        p.unlink()
    p.write_text(s.replace(old, new, 1))


def patch_nw_mainline_directed_scan():
    # Queue directed hidden-SSID scans while connected (NW_STA_UP), guard in-flight ui mutation,
    # deduplicate active scans by BOTH SSID + frequency coverage, extend 12 s deadline once for
    # ~16 s all-band scans, and suppress premature scan_done().
    p = SRC / "src/nw_mainline.c"
    s = p.read_text()
    if "active_scan_covers_locked" in s:
        return
    if "scan_deadline_extended" in s:
        raise RuntimeError("nw_mainline.c has stale v1 patch; re-run prepare-ath12k.sh or update src/nw_mainline.c")
    replacements = [
        (
            "static bool scan_waiting, active_scan_unscoped;",
            "static bool scan_waiting, active_scan_unscoped, scan_deadline_extended, ui_in_flight;\n"
            "static u8 active_scan_ssid[32];\n"
            "static u8 active_scan_ssid_len;\n"
            "static u32 active_scan_freqs[NW_WIFI_SCAN_FREQUENCIES_MAX];\n"
            "static u8 active_scan_freq_count;\n"
            "static void set_active_scan_locked(const u8 *ssid, size_t len, const u32 *mhz, size_t count) {\n"
            "  active_scan_ssid_len = (u8)(len <= 32 ? len : 0);\n"
            "  if (active_scan_ssid_len) memcpy(active_scan_ssid, ssid, active_scan_ssid_len);\n"
            "  active_scan_freq_count = (u8)(count <= NW_WIFI_SCAN_FREQUENCIES_MAX ? count : 0);\n"
            "  for (size_t i = 0; i < active_scan_freq_count; i++) active_scan_freqs[i] = mhz[i];\n"
            "}\n"
            "static void clear_active_scan_locked(void) {\n"
            "  active_scan_ssid_len = 0;\n"
            "  active_scan_freq_count = 0;\n"
            "  scan_deadline_extended = false;\n"
            "}\n"
            "static bool active_scan_covers_locked(const u8 *ssid, size_t len, const u32 *mhz, size_t count) {\n"
            "  if (active_scan_ssid_len != len || (len && memcmp(active_scan_ssid, ssid, len))) return false;\n"
            "  if (active_scan_unscoped) return true;\n"
            "  if (!count) return false;\n"
            "  for (size_t i = 0; i < count; i++) {\n"
            "    bool found = false;\n"
            "    for (size_t j = 0; j < active_scan_freq_count; j++)\n"
            "      if (active_scan_freqs[j] == mhz[i]) { found = true; break; }\n"
            "    if (!found) return false;\n"
            "  }\n"
            "  return true;\n"
            "}",
        ),
        (
            "static void promote_queued_scan_locked(void) {\n"
            "  if (queued_scan.operation != NW_CONTROL_SCAN_REQUEST || ui.operation ||\n"
            "      !radio.enabled || radio.pending || status.state >= NW_STA_AUTH) return;\n"
            "  ui = queued_scan; memzero_explicit(&queued_scan, sizeof(queued_scan));\n"
            "  active_scan_unscoped = false; scan_waiting = true; scan_deadline = lx_now_ms() + 12000;\n"
            "}",
            "static bool promote_queued_scan_locked(void) {\n"
            "  if (queued_scan.operation != NW_CONTROL_SCAN_REQUEST || ui.operation || ui_in_flight ||\n"
            "      !radio.enabled || radio.pending || join_waiting ||\n"
            "      (status.state >= NW_STA_AUTH && status.state < NW_STA_UP) ||\n"
            "      (status.state >= NW_STA_AUTH && queued_scan.ssid_length == 0)) return false;\n"
            "  ui = queued_scan; memzero_explicit(&queued_scan, sizeof(queued_scan));\n"
            "  active_scan_unscoped = !ui.scan_frequency_count;\n"
            "  set_active_scan_locked(ui.ssid, ui.ssid_length, ui.scan_frequencies, ui.scan_frequency_count);\n"
            "  scan_waiting = true; scan_deadline_extended = false; scan_deadline = lx_now_ms() + 12000;\n"
            "  return true;\n"
            "}",
        ),
        (
            "    scan_waiting = false; active_scan_unscoped = false;\n"
            "    if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE;\n"
            "    promote_queued_scan_locked();\n"
            "    sync_p2p_coex_locked();\n"
            "    lx_shared_spin_unlock(&boundary_lock);\n"
            "    nw_wifi_stats.scans++; if (nw_events.scan_done) nw_events.scan_done(); return;",
            "    scan_waiting = false; active_scan_unscoped = false; clear_active_scan_locked();\n"
            "    if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE;\n"
            "    bool promoted_directed = (queued_scan.operation == NW_CONTROL_SCAN_REQUEST && queued_scan.ssid_length > 0);\n"
            "    if (!promote_queued_scan_locked()) promoted_directed = false;\n"
            "    sync_p2p_coex_locked();\n"
            "    lx_shared_spin_unlock(&boundary_lock);\n"
            "    nw_wifi_stats.scans++;\n"
            "    if (!promoted_directed && nw_events.scan_done) nw_events.scan_done();\n"
            "    return;",
        ),
        (
            "  case NW_CONTROL_AUTHENTICATE: {\n"
            "    status.state = NW_STA_AUTH;",
            "  case NW_CONTROL_AUTHENTICATE: {\n"
            "    status.state = NW_STA_AUTH;\n"
            "    memzero_explicit(&queued_scan, sizeof(queued_scan));",
        ),
        (
            "  case NW_CONTROL_REPORT_RESULT:\n"
            "    if (!nw_control_get_u32(view, NW_CONTROL_ATTR_REASON, &value) && value == NW_CONTROL_SCAN_REQUEST) {\n"
            "      scan_waiting = false; active_scan_unscoped = false;\n"
            "      if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE;\n"
            "      promote_queued_scan_locked();\n"
            "      sync_p2p_coex_locked();\n"
            "      lx_shared_spin_unlock(&boundary_lock); if (nw_events.scan_done) nw_events.scan_done(); return;\n"
            "    }",
            "  case NW_CONTROL_REPORT_RESULT:\n"
            "    if (!nw_control_get_u32(view, NW_CONTROL_ATTR_REASON, &value) && value == NW_CONTROL_SCAN_REQUEST) {\n"
            "      bool hw_scanning = dev && dev->ieee80211_ptr &&\n"
            "                         READ_ONCE(wiphy_to_rdev(dev->ieee80211_ptr->wiphy)->scan_req) != NULL;\n"
            "      scan_waiting = false; active_scan_unscoped = false; clear_active_scan_locked();\n"
            "      if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE;\n"
            "      bool promoted_directed = false;\n"
            "      if (!hw_scanning) {\n"
            "        promoted_directed = (queued_scan.operation == NW_CONTROL_SCAN_REQUEST && queued_scan.ssid_length > 0);\n"
            "        if (!promote_queued_scan_locked()) promoted_directed = false;\n"
            "      }\n"
            "      sync_p2p_coex_locked();\n"
            "      lx_shared_spin_unlock(&boundary_lock);\n"
            "      if (!promoted_directed && nw_events.scan_done) nw_events.scan_done();\n"
            "      return;\n"
            "    }",
        ),
        (
            "  scan_waiting = false; active_scan_unscoped = false; scan_deadline = 0;",
            "  scan_waiting = false; active_scan_unscoped = false; ui_in_flight = false; clear_active_scan_locked(); scan_deadline = 0;",
        ),
        (
            "  if (scan_waiting) {\n"
            "    /* Never drop a targeted UI scan behind an unassociated all-band scan. */\n"
            "    if (count && status.state < NW_STA_AUTH) {\n"
            "      if (ui.operation == NW_CONTROL_SCAN_REQUEST && !ui.scan_frequency_count) {\n"
            "        ui.ssid_length = length; memset(ui.ssid, 0, sizeof(ui.ssid)); if (length) memcpy(ui.ssid, ssid, length);\n"
            "        ui.scan_frequency_count = count; for (size_t i = 0; i < count; i++) ui.scan_frequencies[i] = mhz[i];\n"
            "        active_scan_unscoped = false; scan_deadline = lx_now_ms() + 12000;\n"
            "      } else if (active_scan_unscoped) {\n"
            "        memzero_explicit(&queued_scan, sizeof(queued_scan)); queued_scan.operation = NW_CONTROL_SCAN_REQUEST;\n"
            "        queued_scan.ssid_length = length; if (length) memcpy(queued_scan.ssid, ssid, length);\n"
            "        queued_scan.scan_frequency_count = count; for (size_t i = 0; i < count; i++) queued_scan.scan_frequencies[i] = mhz[i];\n"
            "      }\n"
            "    }\n"
            "    lx_shared_spin_unlock(&boundary_lock); return 0;\n"
            "  }",
            "  if (scan_waiting) {\n"
            "    /* Never drop a targeted UI scan or directed hidden-SSID scan behind an active scan. */\n"
            "    if (length > 0) {\n"
            "      if (!ui_in_flight && ui.operation == NW_CONTROL_SCAN_REQUEST && ui.ssid_length == 0) {\n"
            "        ui.ssid_length = length; memcpy(ui.ssid, ssid, length);\n"
            "        ui.scan_frequency_count = count; for (size_t i = 0; i < count; i++) ui.scan_frequencies[i] = mhz[i];\n"
            "        set_active_scan_locked(ssid, length, mhz, count);\n"
            "        active_scan_unscoped = !count; scan_deadline_extended = false; scan_deadline = lx_now_ms() + 12000;\n"
            "      } else if (!active_scan_covers_locked(ssid, length, mhz, count)) {\n"
            "        memzero_explicit(&queued_scan, sizeof(queued_scan)); queued_scan.operation = NW_CONTROL_SCAN_REQUEST;\n"
            "        queued_scan.ssid_length = length; memcpy(queued_scan.ssid, ssid, length);\n"
            "        queued_scan.scan_frequency_count = count; for (size_t i = 0; i < count; i++) queued_scan.scan_frequencies[i] = mhz[i];\n"
            "      }\n"
            "    } else if (count && status.state < NW_STA_AUTH) {\n"
            "      if (!ui_in_flight && ui.operation == NW_CONTROL_SCAN_REQUEST && ui.ssid_length == 0 && !ui.scan_frequency_count) {\n"
            "        ui.ssid_length = length; memset(ui.ssid, 0, sizeof(ui.ssid)); if (length) memcpy(ui.ssid, ssid, length);\n"
            "        ui.scan_frequency_count = count; for (size_t i = 0; i < count; i++) ui.scan_frequencies[i] = mhz[i];\n"
            "        set_active_scan_locked(ssid, length, mhz, count);\n"
            "        active_scan_unscoped = false; scan_deadline = lx_now_ms() + 12000;\n"
            "      } else if (active_scan_unscoped && queued_scan.ssid_length == 0) {\n"
            "        memzero_explicit(&queued_scan, sizeof(queued_scan)); queued_scan.operation = NW_CONTROL_SCAN_REQUEST;\n"
            "        queued_scan.ssid_length = length; if (length) memcpy(queued_scan.ssid, ssid, length);\n"
            "        queued_scan.scan_frequency_count = count; for (size_t i = 0; i < count; i++) queued_scan.scan_frequencies[i] = mhz[i];\n"
            "      }\n"
            "    }\n"
            "    lx_shared_spin_unlock(&boundary_lock); return 0;\n"
            "  }",
        ),
        (
            "    scan_waiting = true; active_scan_unscoped = !count; scan_deadline = lx_now_ms() + 12000;",
            "    set_active_scan_locked(ssid, length, mhz, count);\n"
            "    scan_waiting = true; active_scan_unscoped = !count; scan_deadline_extended = false; scan_deadline = lx_now_ms() + 12000;",
        ),
        (
            "  if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }\n"
            "  active_scan_unscoped = false; memzero_explicit(&queued_scan, sizeof(queued_scan));",
            "  if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }\n"
            "  active_scan_unscoped = false; clear_active_scan_locked(); memzero_explicit(&queued_scan, sizeof(queued_scan));",
        ),
        (
            "  join_waiting = false; active_scan_unscoped = false; memzero_explicit(&queued_scan, sizeof(queued_scan));\n"
            "  if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }",
            "  join_waiting = false; active_scan_unscoped = false; clear_active_scan_locked(); memzero_explicit(&queued_scan, sizeof(queued_scan));\n"
            "  if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }",
        ),
        (
            "  memzero_explicit(&queued_scan, sizeof(queued_scan)); active_scan_unscoped = false;\n"
            "  radio.pending = true; radio.enabled = !!enabled; radio.revision++;",
            "  memzero_explicit(&queued_scan, sizeof(queued_scan)); active_scan_unscoped = false; clear_active_scan_locked();\n"
            "  radio.pending = true; radio.enabled = !!enabled; radio.revision++;",
        ),
        (
            "  if (scan_waiting && lx_now_ms() >= scan_deadline) {\n"
            "    scan_waiting = false; scan_ack_pending = true;\n"
            "    if (ui.operation == NW_CONTROL_SCAN_REQUEST) memzero_explicit(&ui, sizeof(ui));\n"
            "    if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE;\n"
            "    if (!hw_scanning) { active_scan_unscoped = false; promote_queued_scan_locked(); }\n"
            "  }\n"
            "  bool scan_ack = scan_ack_pending; scan_ack_pending = false;\n"
            "  pending = ui; bool power_changing = radio.pending; lx_shared_spin_unlock(&boundary_lock);",
            "  if (scan_waiting && lx_now_ms() >= scan_deadline) {\n"
            "    if (hw_scanning && !scan_deadline_extended &&\n"
            "        ((active_scan_ssid_len > 0 && active_scan_unscoped) ||\n"
            "         (queued_scan.operation == NW_CONTROL_SCAN_REQUEST && queued_scan.ssid_length > 0))) {\n"
            "      /* WCN7850 all-band scans take ~16s; extend once so SCAN_DONE promotes our directed scan cleanly. */\n"
            "      scan_deadline_extended = true;\n"
            "      scan_deadline = lx_now_ms() + 8000;\n"
            "    } else {\n"
            "      scan_waiting = false; clear_active_scan_locked();\n"
            "      if (ui.operation == NW_CONTROL_SCAN_REQUEST) memzero_explicit(&ui, sizeof(ui));\n"
            "      if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE;\n"
            "      bool promoted_directed = false;\n"
            "      if (!hw_scanning) {\n"
            "        active_scan_unscoped = false;\n"
            "        promoted_directed = (queued_scan.operation == NW_CONTROL_SCAN_REQUEST && queued_scan.ssid_length > 0);\n"
            "        if (!promote_queued_scan_locked()) promoted_directed = false;\n"
            "      }\n"
            "      if (!promoted_directed) scan_ack_pending = true;\n"
            "    }\n"
            "  }\n"
            "  bool scan_ack = scan_ack_pending; scan_ack_pending = false;\n"
            "  pending = ui; bool power_changing = radio.pending;\n"
            "  if (!power_changing && pending.operation) ui_in_flight = true;\n"
            "  lx_shared_spin_unlock(&boundary_lock);",
        ),
        (
            "    if (clear_ui || pending.operation == NW_CONTROL_DISCONNECT_REQUEST) {\n"
            "      lx_shared_spin_lock(&boundary_lock);\n"
            "      if (pending.operation == NW_CONTROL_DISCONNECT_REQUEST) teardown_active = false;\n"
            "      if (clear_ui && !memcmp(&ui, &pending, sizeof(ui))) {\n"
            "        memzero_explicit(&ui, sizeof(ui));\n"
            "        if (!result && pending.operation == NW_CONTROL_SCAN_REQUEST && status.state == NW_STA_IDLE) status.state = NW_STA_SCANNING;\n"
            "        if (!result && pending.operation == NW_CONTROL_JOIN_REQUEST) { status.state = NW_STA_AUTH; status.result = NW_RES_OK; epoch++; }\n"
            "      }\n"
            "      sync_p2p_coex_locked();\n"
            "      lx_shared_spin_unlock(&boundary_lock);\n"
            "    }",
            "    lx_shared_spin_lock(&boundary_lock);\n"
            "    ui_in_flight = false;\n"
            "    if (clear_ui || pending.operation == NW_CONTROL_DISCONNECT_REQUEST) {\n"
            "      if (pending.operation == NW_CONTROL_DISCONNECT_REQUEST) teardown_active = false;\n"
            "      if (clear_ui && !memcmp(&ui, &pending, sizeof(ui))) {\n"
            "        memzero_explicit(&ui, sizeof(ui));\n"
            "        if (!result && pending.operation == NW_CONTROL_SCAN_REQUEST && status.state == NW_STA_IDLE) status.state = NW_STA_SCANNING;\n"
            "        if (!result && pending.operation == NW_CONTROL_JOIN_REQUEST) { status.state = NW_STA_AUTH; status.result = NW_RES_OK; epoch++; }\n"
            "      }\n"
            "      sync_p2p_coex_locked();\n"
            "    }\n"
            "    lx_shared_spin_unlock(&boundary_lock);",
        ),
        (
            "  lx_shared_spin_lock(&boundary_lock); stopping = true; teardown_active = false; join_waiting = false; active_scan_unscoped = false;",
            "  lx_shared_spin_lock(&boundary_lock); stopping = true; teardown_active = false; join_waiting = false; active_scan_unscoped = false; ui_in_flight = false; clear_active_scan_locked();",
        ),
    ]
    for old, new in replacements:
        assert s.count(old) == 1, f"nw_mainline directed-scan patch mark mismatch: {old[:60]!r}"
        s = s.replace(old, new, 1)
    p.write_text(s)


def patch_nw_cfg80211_dual_ssid_scan():
    # When probing a single directed SSID, append a trailing wildcard entry (ssid_len=0) so WCN7850's
    # 50 ms active dwell discovers both the hidden network and broadcasting APs in the same scan pass.
    p = SRC / "src/nw_cfg80211_control.c"
    s = p.read_text()
    if "X1E_DUAL_SSID_SCAN" in s:
        return
    old = (
        "  size_t ssid_offset = sizeof(struct cfg80211_scan_request_int) + channels * sizeof(void *);\n"
        "  size_t ie_offset = ssid_offset + (ssid_bytes / 33) * sizeof(struct cfg80211_ssid);\n"
        "  struct cfg80211_scan_request_int *request = kzalloc(ie_offset + ie_bytes, GFP_KERNEL);\n"
        "  if (!request) return -ENOMEM;\n"
        "  request->req.n_ssids = ssid_bytes / 33;\n"
        "  request->req.ssids = request->req.n_ssids ? (void *)((u8 *)request + ssid_offset) : NULL;\n"
        "  for (unsigned i = 0; i < request->req.n_ssids; i++) {\n"
        "    if (ssids[i * 33] > IEEE80211_MAX_SSID_LEN) { kfree(request); return -EINVAL; }\n"
        "    request->req.ssids[i].ssid_len = ssids[i * 33];\n"
        "    memcpy(request->req.ssids[i].ssid, ssids + i * 33 + 1, ssids[i * 33]);\n"
        "  }"
    )
    new = (
        "  unsigned req_ssids = ssid_bytes / 33;\n"
        "  /* X1E_DUAL_SSID_SCAN: when probing a single directed SSID, append a zero-length wildcard entry\n"
        "   * so the 50 ms active dwell simultaneously discovers broadcasting APs and the hidden network. */\n"
        "  bool append_wildcard = (req_ssids == 1u && ssids && ssids[0] > 0 && wiphy->max_scan_ssids >= 2);\n"
        "  unsigned total_ssids = req_ssids + (append_wildcard ? 1u : 0u);\n"
        "  size_t ssid_offset = sizeof(struct cfg80211_scan_request_int) + channels * sizeof(void *);\n"
        "  size_t ie_offset = ssid_offset + total_ssids * sizeof(struct cfg80211_ssid);\n"
        "  struct cfg80211_scan_request_int *request = kzalloc(ie_offset + ie_bytes, GFP_KERNEL);\n"
        "  if (!request) return -ENOMEM;\n"
        "  request->req.n_ssids = total_ssids;\n"
        "  request->req.ssids = total_ssids ? (void *)((u8 *)request + ssid_offset) : NULL;\n"
        "  for (unsigned i = 0; i < req_ssids; i++) {\n"
        "    if (ssids[i * 33] > IEEE80211_MAX_SSID_LEN) { kfree(request); return -EINVAL; }\n"
        "    request->req.ssids[i].ssid_len = ssids[i * 33];\n"
        "    memcpy(request->req.ssids[i].ssid, ssids + i * 33 + 1, ssids[i * 33]);\n"
        "  }\n"
        "  /* Trailing wildcard entry (if append_wildcard) is already zero-initialized by kzalloc. */"
    )
    assert s.count(old) == 1, "nw_cfg80211_control dual-ssid scan mark mismatch"
    p.write_text(s.replace(old, new, 1))
    t = SRC / "tests/cfg80211_control_test.c"
    if t.is_file():
        ts = t.read_text()
        if "X1E_DUAL_SSID_SCAN" not in ts:
            t1_old = "    assert(!last_scan_ssids_null && last_scan_ssids == 1 && rdev->scan_req->req.ssids[0].ssid_len == 3);"
            t1_new = "    /* X1E_DUAL_SSID_SCAN appends trailing wildcard entry */\n    assert(!last_scan_ssids_null && last_scan_ssids == 2 && rdev->scan_req->req.ssids[0].ssid_len == 3 && rdev->scan_req->req.ssids[1].ssid_len == 0);"
            t2_old = "  assert(exchange() == NW_CONTROL_OK && scans_seen == 1 && last_scan_ssids == 1 && !last_scan_ssids_null); assert(rdev->scan_req);"
            t2_new = "  assert(exchange() == NW_CONTROL_OK && scans_seen == 1 && last_scan_ssids == 2 && !last_scan_ssids_null); assert(rdev->scan_req);"
            if ts.count(t1_old) == 1 and ts.count(t2_old) == 1:
                t.write_text(ts.replace(t1_old, t1_new, 1).replace(t2_old, t2_new, 1))

def patch_reg_freq_range():
    # W4m: after a regulatory update ath12k recomputes ar->freq_range and filters the WMI scan channel list with it
    # (ath12k_reg_update_chan_list). A pdev with supports_6ghz skips the 5 GHz branch and takes 5 GHz from the
    # 6 GHz rules only; for a country without 6 GHz rules (11d -> CN, 4.31l) the range shrinks to 2402-2482 MHz and
    # the firmware never scans 5 GHz again. WCN7850 is single_pdev_only (2/5/6 GHz on one pdev): add the 5 GHz range
    # for it too (update_freq_range takes the union). Edits only the generated copy under build/ (the out/ symlink is
    # replaced by a patched file; prepare.sh recreates the link).
    p = SRC / "out/ath12k-src/reg.c"
    s = p.read_text()
    if "W4m" in s:
        return
    old = "\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP && !ar->supports_6ghz) {"
    assert s.count(old) == 1, "reg 5 GHz branch mark"
    s = s.replace(old, "\t/* W4m (X1E board build): single-pdev chips also need the 5 GHz range */\n"
                       "\tif (supported_bands & WMI_HOST_WLAN_5GHZ_CAP &&\n"
                       "\t    (!ar->supports_6ghz || ab->hw_params->single_pdev_only)) {", 1)
    if p.is_symlink():
        p.unlink()
    p.write_text(s)


def patch_dp_peer_id_zero():
    # W11: WCN7850 firmware validly assigns peer_id 0 on radio power/reconnect rotation;
    # ath12k_dp_peer_find_by_peerid() mistakenly rejected !peer_id as invalid, dropping all RX/TX data-plane frames.
    p = SRC / "out/ath12k-src/dp_peer.c"
    s = p.read_text()
    if "W11 (X1E board build)" in s:
        return
    old = "\tif (!peer_id || peer_id >= ATH12K_DP_PEER_ID_INVALID)\n\t\treturn NULL;"
    if old not in s and "\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)\n\t\treturn NULL;" in s:
        return
    assert s.count(old) == 1, "dp_peer_find_by_peerid !peer_id mark"
    s = s.replace(
        old,
        "\t/* W11 (X1E board build): peer_id 0 is valid on WCN7850 firmware */\n"
        "\tif (peer_id >= ATH12K_DP_PEER_ID_INVALID)\n"
        "\t\treturn NULL;",
        1,
    )
    if p.is_symlink():
        p.unlink()
    p.write_text(s)


def patched_mac(source):
    # Patch in memory so a generated symlink can never modify upstream sources.
    spec = importlib.util.spec_from_file_location("ath12k_awdl_restart", AWDL_RESTART)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.patch(source.read_text())


def patched_wmi(source):
    # Patch in memory so a generated symlink can never modify upstream sources.
    spec = importlib.util.spec_from_file_location("ath12k_wmi_scan_priority", WMI_SCAN_PRIORITY)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod.patch(source.read_text())


def awdl_signature(source, extra):
    digest = hashlib.sha256()
    digest.update(json.dumps([CLANG, *extra, *FLAGS]).encode())
    digest.update(subprocess.check_output([CLANG, "--version"]))
    if source == SRC / AWDL_UNIT:
        patches = (AWDL_FIX, AWDL_SESSION)
    elif source == SRC / "out/ath12k-src/mac.c":
        patches = (AWDL_RESTART,)
    else:
        patches = (WMI_SCAN_PRIORITY,)
    for path in (source, *patches, Path(__file__)):
        digest.update(hashlib.sha256(path.read_bytes()).digest())
    return digest.hexdigest()


def refresh_awdl_unit(unit):
    source, dest, extra = job(unit)
    signature = awdl_signature(source, extra)
    stamp = dest.with_suffix(".sha256")
    if dest.is_file() and stamp.is_file():
        if stamp.read_text().split() == [signature, hashlib.sha256(dest.read_bytes()).hexdigest()]:
            return 0
    with tempfile.TemporaryDirectory(dir=OBJ) as directory:
        candidate = Path(directory) / dest.name
        error = compile_one((source, candidate, extra))
        if error:
            print(error, file=sys.stderr)
            return 1
        if signature != awdl_signature(source, extra):
            raise RuntimeError("编译期间 AWDL 输入改变，保留旧对象")
        updated = Path(directory) / stamp.name
        updated.write_text(f"{signature} {hashlib.sha256(candidate.read_bytes()).hexdigest()}\n")
        candidate.replace(dest)
        updated.replace(stamp)
    print(f"AWDL rebuilt {dest.name}")
    return 0


def build(incremental):
    lines = [line.strip() for line in (SRC / "tools/sources.txt").read_text().splitlines()]
    jobs = [job(line) for line in lines if line and not line.startswith("#")]
    manifest = OBJ / "objects.json"
    objects = [str(dest) for _, dest, _ in jobs]
    if incremental and manifest.is_file() and json.loads(manifest.read_text()) == objects:
        if all(dest.is_file() or source == SRC / AWDL_UNIT for source, dest, _ in jobs):
            return (
                refresh_awdl_unit(AWDL_UNIT)
                or refresh_awdl_unit(AWDL_MAC_UNIT)
                or refresh_awdl_unit(WMI_UNIT)
            )
    patch_bhie_hooks()
    patch_reg_freq_range()
    patch_cfg80211_5g_world_active()
    patch_nw_mainline_directed_scan()
    patch_nw_cfg80211_dual_ssid_scan()
    patch_dp_peer_id_zero()
    with tempfile.TemporaryDirectory(dir=OBJ) as directory:
        staging = Path(directory)
        staged = [(source, staging / dest.name, extra) for source, dest, extra in jobs]
        with ThreadPoolExecutor(os.cpu_count() or 8) as pool:
            errors = [error for error in pool.map(compile_one, staged) if error]
        for error in errors:
            print(error, file=sys.stderr)
        print(f"compiled {len(jobs) - len(errors)}/{len(jobs)} units, {len(errors)} failed")
        if errors:
            return 1
        missing = missing_symbols([dest for _, dest, _ in staged])
        (staging / "undefined.txt").write_text("\n".join(missing) + "\n")
        (staging / "objects.json").write_text(json.dumps(objects, indent=2) + "\n")
        for _, dest, _ in jobs:
            (staging / dest.name).replace(dest)
        (staging / "undefined.txt").replace(OBJ / "undefined.txt")
        (staging / "objects.json").replace(manifest)
    print(f"{len(missing)} symbols left for board / XNU -> {OBJ / 'undefined.txt'}")
    return 0


def missing_symbols(objs):
    nm = os.environ.get("NM", "llvm-nm")
    defined, undefined = set(), set()
    for o in objs:
        for l in subprocess.check_output([nm, "-g", o], text=True).splitlines():
            p = l.split()
            if len(p) >= 2 and p[-2] == "U":
                undefined.add(p[-1])
            elif len(p) >= 3:
                defined.add(p[-1])
    return sorted(undefined - defined)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--incremental-awdl", action="store_true")
    args = parser.parse_args()
    OBJ.mkdir(parents=True, exist_ok=True)
    with (OBJ / ".build.lock").open("a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        return build(args.incremental_awdl)


if __name__ == "__main__":
    sys.exit(main())
