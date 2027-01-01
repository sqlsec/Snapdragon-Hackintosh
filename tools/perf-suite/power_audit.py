#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Golden Standard power, residency & observability harness for X1E80100 macOS.

Samples AppleSmartBattery (V*I and dCap/dt), CPU per-cluster OPP residency & boost
reasons (debug.x1e_power_stats), GPU OPP residency & GX Slumber blockers
(debug.x1e_gpu_power_stats), DDR/LLCC frequencies, silicon temperatures, EC fan RPM,
and kernel/app wakeups over a timed window. Works locally or remotely over SSH,
and supports --compare baseline.json candidate.json to emit PR-ready markdown.
"""

import argparse
import json
import plistlib
import re
import statistics
import subprocess
import sys
import time
from pathlib import Path

CPU_OPP_KHZ = [
    710400, 806400, 998400, 1190400, 1420800, 1670400, 1920000,
    2188800, 2515200, 2745600, 2976000, 3206400, 3417600,
]
GPU_OPP_MHZ = [0, 300, 390, 550, 687, 744, 800, 925, 1000, 1100, 1175, 1250, 1375, 1500]


def parse_kv_map(text: str) -> dict:
    out = {}
    for part in text.split(","):
        if ":" in part:
            k, v = part.split(":", 1)
            try:
                out[k.strip()] = int(v.strip())
            except ValueError:
                pass
    return out


def parse_int_list(text: str) -> list:
    vals = []
    for tok in text.split(","):
        tok = tok.strip()
        if tok:
            try:
                vals.append(int(tok))
            except ValueError:
                vals.append(0)
    return vals


def parse_cpu_power_stats(line: str) -> dict:
    if not line:
        return {}
    res = {"raw": line}
    for key in ("profile", "mode"):
        m = re.search(rf"\b{key}=([^\s]+)", line)
        if m:
            res[key] = m.group(1)
    for key in ("onBatt", "ticks", "chg"):
        m = re.search(rf"\b{key}=(\d+)", line)
        if m:
            res[key] = int(m.group(1))
    m = re.search(r"\bmodeMs=([0-9,]+)", line)
    if m:
        res["modeMs"] = parse_int_list(m.group(1))
    m = re.search(r"\breasons=([^\s]+)", line)
    if m:
        res["reasons"] = parse_kv_map(m.group(1))
    m = re.search(r"\bbatt=([^\s]+)", line)
    if m:
        res["batt"] = parse_kv_map(m.group(1))
    m = re.search(r"\bavgKhz=([0-9,]+)", line)
    if m:
        res["avgKhz"] = parse_int_list(m.group(1))
    for c in range(3):
        m = re.search(rf"\bc{c}_ms=([0-9,]+)", line)
        if m:
            res[f"c{c}_ms"] = parse_int_list(m.group(1))
    return res


def parse_gpu_wait_ring(spec: str) -> dict:
    """Parse 'n:12,us:3400,avg:283,max:1200,tmo:0,h:5/4/2/1/0'."""
    out = {}
    if not spec:
        return out
    for part in spec.split(","):
        if ":" not in part:
            continue
        k, v = part.split(":", 1)
        k = k.strip()
        if k == "h":
            out["hist"] = [int(x) for x in v.split("/") if x.isdigit()]
        else:
            try:
                out[k] = int(v.strip())
            except ValueError:
                pass
    return out


def parse_gpu_preempt(line: str) -> dict:
    out = {}
    for k in ("mode", "active", "dead", "r0", "r1", "trig", "comp", "nudge", "tmo", "lastUs"):
        m = re.search(rf"\b{k}=(\d+)", line or "")
        if m:
            out[k] = int(m.group(1))
    return out


def parse_scanout_sync(line: str) -> dict:
    out = {}
    if not line:
        return out
    for k in ("flips", "known", "latches"):
        m = re.search(rf"\b{k}=(\d+)", line)
        if m:
            out[k] = int(m.group(1))
    m = re.search(r"newW=(\d+)\(<2ms\s+(\d+)\s+<8ms\s+(\d+)\s+<17ms\s+(\d+)\s+>=17ms\s+(\d+)\s+max\s+(\d+)us\)", line)
    if m:
        out["newW"] = int(m.group(1))
        out["new_ge17ms"] = int(m.group(5))
        out["new_max_us"] = int(m.group(6))
    return out


def parse_gpu_power_stats(line: str) -> dict:
    if not line:
        return {}
    res = {"raw": line}
    m = re.search(r"\bmode=([^\s]+)", line)
    if m:
        res["mode"] = m.group(1)
    for key in ("ticks", "effSwap", "effAnim", "avgActiveMHz"):
        m = re.search(rf"\b{key}=(\d+)", line)
        if m:
            res[key] = int(m.group(1))
    m = re.search(r"\beffSlum=(-?\d+)\((\d+)ms\)", line)
    if m:
        res["effSlum"] = int(m.group(1))
        res["effSlumMs"] = int(m.group(2))
    m = re.search(r"\bblockers=([^\s]+)", line)
    if m:
        res["blockers"] = parse_kv_map(m.group(1))
    m = re.search(r"\boppMs=([0-9,]+)", line)
    if m:
        res["oppMs"] = parse_int_list(m.group(1))
    for rk in ("waitR0", "waitR1"):
        m = re.search(rf"\b{rk}=([^\s]+)", line)
        if m:
            res[rk] = parse_gpu_wait_ring(m.group(1))
    return res


def parse_x1e_batt(line: str) -> dict:
    res = {}
    m = re.search(r"\bcap=(\d+)/(\d+)\(des=(\d+),u=(\d+)\)", line)
    if m:
        res["cap"] = int(m.group(1))
        res["fullCap"] = int(m.group(2))
        res["designCap"] = int(m.group(3))
        res["unit"] = int(m.group(4))
    m = re.search(r"\bpub=(\d+)/(\d+)", line)
    if m:
        res["pub"] = int(m.group(1))
        res["sup"] = int(m.group(2))
    m = re.search(r"\bacGlitch=(\d+)", line)
    if m:
        res["acGlitch"] = int(m.group(1))
    return res




def parse_psci_idle(line: str) -> dict:
    if not line:
        return {}
    res = {"raw": line}
    for k in ("mode", "ready", "osi", "tripped", "last_rc"):
        m = re.search(rf"\b{k}=(-?\d+)", line)
        if m:
            res[k] = int(m.group(1))
    m = re.search(
        r"tot\(psci=(\d+)/(\d+)ms\s+clst=(\d+)/(\d+)ms/den=(\d+)"
        r"(?:\s+dom=(\d+)/(\d+)ms/den=(\d+))?\s+wfi=(\d+)/(\d+)ms"
        r"\s+skip=(\d+)\s+err=(\d+)",
        line,
    )
    if m:
        res["psci_n"] = int(m.group(1))
        res["psci_ms"] = int(m.group(2))
        res["clst_n"] = int(m.group(3))
        res["clst_ms"] = int(m.group(4))
        res["clst_den"] = int(m.group(5))
        res["dom_n"] = int(m.group(6) or 0)
        res["dom_ms"] = int(m.group(7) or 0)
        res["dom_den"] = int(m.group(8) or 0)
        res["wfi_n"] = int(m.group(9))
        res["wfi_ms"] = int(m.group(10))
        res["skip"] = int(m.group(11))
        res["err"] = int(m.group(12))
    return res


def parse_soc_sleep_stats(line: str) -> dict:
    if not line:
        return {}
    out = {}
    for k in ("aosd", "cxsd", "ddr", "apss", "adsp", "cdsp", "wpss", "modem"):
        m = re.search(rf"\b{k}=(\d+)/(\d+)ms", line)
        if m:
            out[k] = {"n": int(m.group(1)), "ms": int(m.group(2))}
    return out

def parse_tsens_max_c(line: str) -> float:
    m = re.search(r"\bmax=(-?\d+(?:\.\d+)?)C", line)
    return float(m.group(1)) if m else 0.0


def weighted_avg(delta_ms: list, weights: list) -> float:
    tot = sum(delta_ms)
    if tot <= 0:
        return 0.0
    return sum(ms * w for ms, w in zip(delta_ms, weights)) / tot


def compute_delta_report(samples: list, label: str = "") -> dict:
    if len(samples) < 2:
        raise ValueError("Need at least 2 samples to compute delta report")
    first, last = samples[0], samples[-1]
    dt_s = max(last["t"] - first["t"], 1e-6)

    watts = [s["power_w"] for s in samples]
    temps = [s["tsens_max_c"] for s in samples if s.get("tsens_max_c", 0) > 0]
    fans = [s["fan_rpm"] for s in samples if s.get("fan_rpm", 0) > 0]

    cap0 = first.get("x1e_batt", {}).get("cap", 0)
    cap1 = last.get("x1e_batt", {}).get("cap", 0)
    dcap_mwh = cap0 - cap1
    dcap_w = (dcap_mwh * 3.6) / dt_s if cap0 > 0 and cap1 > 0 else 0.0
    energy_j = dcap_mwh * 3.6 if dcap_mwh > 0 else abs(statistics.mean(watts)) * dt_s

    mean_w = statistics.mean(watts)
    median_w = statistics.median(watts)
    ratio = (dcap_w / abs(mean_w)) if abs(mean_w) >= 0.5 and dcap_w > 0 else 0.0

    # CPU delta residency & boost reasons
    cpu_delta = {}
    c0_stats, c1_stats = first.get("cpu_stats", {}), last.get("cpu_stats", {})
    if c0_stats and c1_stats:
        ticks = max(0, c1_stats.get("ticks", 0) - c0_stats.get("ticks", 0))
        chg = max(0, c1_stats.get("chg", 0) - c0_stats.get("chg", 0))
        reasons = {}
        r0, r1 = c0_stats.get("reasons", {}), c1_stats.get("reasons", {})
        for k in set(r0) | set(r1):
            reasons[k] = max(0, r1.get(k, 0) - r0.get(k, 0))
        b0, b1 = c0_stats.get("batt", {}), c1_stats.get("batt", {})
        batt_d = {k: max(0, b1.get(k, 0) - b0.get(k, 0)) for k in set(b0) | set(b1)}
        clusters = {}
        for c in range(3):
            a0 = c0_stats.get(f"c{c}_ms", [])
            a1 = c1_stats.get(f"c{c}_ms", [])
            if len(a0) == len(CPU_OPP_KHZ) and len(a1) == len(CPU_OPP_KHZ):
                dms = [max(0, y - x) for x, y in zip(a0, a1)]
                tot = sum(dms) or 1
                clusters[f"c{c}"] = {
                    "avg_mhz": round(weighted_avg(dms, CPU_OPP_KHZ) / 1000.0, 1),
                    "low_pct": round(100.0 * sum(dms[:4]) / tot, 1),   # <= 1.19 GHz
                    "mid_pct": round(100.0 * sum(dms[4:9]) / tot, 1),  # 1.42..2.52 GHz
                    "high_pct": round(100.0 * sum(dms[9:]) / tot, 1),  # >= 2.75 GHz
                    "turbo_pct": round(100.0 * dms[12] / tot, 1),      # 3.42 GHz
                }
        cpu_delta = {
            "profile": c1_stats.get("profile", ""),
            "mode": c1_stats.get("mode", ""),
            "gov_hz": round(ticks / dt_s, 1),
            "freq_changes": chg,
            "reasons": reasons,
            "batt_events": batt_d,
            "clusters": clusters,
        }

    # GPU delta residency & Slumber blockers
    gpu_delta = {}
    g0, g1 = first.get("gpu_stats", {}), last.get("gpu_stats", {})
    if g0 and g1:
        a0, a1 = g0.get("oppMs", []), g1.get("oppMs", [])
        slumber_pct = 0.0
        avg_active_mhz = 0.0
        low_pct = 0.0
        if len(a0) == len(GPU_OPP_MHZ) and len(a1) == len(GPU_OPP_MHZ):
            dms = [max(0, y - x) for x, y in zip(a0, a1)]
            tot = sum(dms) or 1
            slumber_pct = round(100.0 * dms[0] / tot, 1)
            low_pct = round(100.0 * sum(dms[1:3]) / tot, 1)  # 300..390 MHz
            avg_active_mhz = round(weighted_avg(dms[1:], GPU_OPP_MHZ[1:]), 1)
        b0, b1 = g0.get("blockers", {}), g1.get("blockers", {})
        blockers = {k: max(0, b1.get(k, 0) - b0.get(k, 0)) for k in set(b0) | set(b1)}
        top_blocker = max(blockers.items(), key=lambda kv: kv[1])[0] if blockers else "none"
        gpu_delta = {
            "mode": g1.get("mode", ""),
            "eff_swap_opp": g1.get("effSwap", 0),
            "eff_anim_opp": g1.get("effAnim", 0),
            "eff_slum": g1.get("effSlum", 0),
            "eff_slum_ms": g1.get("effSlumMs", 0),
            "slumber_pct": slumber_pct,
            "low_opp_pct": low_pct,
            "avg_active_mhz": avg_active_mhz,
            "top_blocker": top_blocker,
            "blockers": blockers,
        }
        # Cumulative Ring 0 / Ring 1 Wait-Fence histograms (if present)
        for rk in ("waitR0", "waitR1"):
            w0, w1 = g0.get(rk, {}), g1.get(rk, {})
            if w1:
                dn = max(0, w1.get("n", 0) - w0.get("n", 0))
                dus = max(0, w1.get("us", 0) - w0.get("us", 0))
                dtmo = max(0, w1.get("tmo", 0) - w0.get("tmo", 0))
                h0, h1 = w0.get("hist", [0] * 5), w1.get("hist", [0] * 5)
                dh = [max(0, y - x) for x, y in zip(h0, h1)] if len(h0) == 5 and len(h1) == 5 else []
                gpu_delta[rk] = {
                    "count": dn,
                    "avg_us": round(dus / dn, 1) if dn > 0 else 0.0,
                    "max_us": w1.get("max", 0),
                    "timeouts": dtmo,
                    "ge11ms": dh[4] if len(dh) == 5 else 0,
                    "hist": dh,
                }

    # NativeAdrenoGpuPublished Ring 0/1 preemption, R1 pacing, RAW waits & 90Hz ScanoutSync
    ring_delta = {}
    i0, i1 = first.get("gpu_ioreg", {}), last.get("gpu_ioreg", {})
    if i0 and i1:
        p0, p1 = i0.get("preempt", {}), i1.get("preempt", {})
        sc0, sc1 = i0.get("scanout", {}), i1.get("scanout", {})
        r1_waits = max(0, i1.get("r1_pace_waits", 0) - i0.get("r1_pace_waits", 0))
        r1_us = max(0, i1.get("r1_pace_us", 0) - i0.get("r1_pace_us", 0))
        raw_from_r0 = max(0, i1.get("raw_from_r0", 0) - i0.get("raw_from_r0", 0))
        raw_from_r1 = max(0, i1.get("raw_from_r1", 0) - i0.get("raw_from_r1", 0))
        raw_us = max(0, i1.get("raw_wait_us", 0) - i0.get("raw_wait_us", 0))
        raw_cnt = raw_from_r0 + raw_from_r1
        flips = max(0, sc1.get("flips", 0) - sc0.get("flips", 0))
        ring_delta = {
            "r0_submits": max(0, p1.get("r0", 0) - p0.get("r0", 0)),
            "r1_submits": max(0, p1.get("r1", 0) - p0.get("r1", 0)),
            "preempts": max(0, p1.get("comp", 0) - p0.get("comp", 0)),
            "preempt_tmo": max(0, p1.get("tmo", 0) - p0.get("tmo", 0)),
            "preempt_last_us": p1.get("lastUs", 0),
            "r1_pace_waits": r1_waits,
            "r1_pace_avg_us": round(r1_us / r1_waits, 1) if r1_waits > 0 else 0.0,
            "raw_waits": raw_cnt,
            "raw_avg_us": round(raw_us / raw_cnt, 1) if raw_cnt > 0 else 0.0,
            "raw_tmo": max(0, i1.get("raw_wait_tmo", 0) - i0.get("raw_wait_tmo", 0)),
            "irq_tmo": max(0, i1.get("irq_tmo", 0) - i0.get("irq_tmo", 0)),
            "flips": flips,
            "fps": round(flips / dt_s, 1),
            "scanout_ge17ms": max(0, sc1.get("new_ge17ms", 0) - sc0.get("new_ge17ms", 0)),
            "slumber_entries": max(0, i1.get("slumber_entries", 0) - i0.get("slumber_entries", 0)),
        }


    # Runtime PSCI CPU_SUSPEND vs WFI window delta
    psci_delta = {}
    p0, p1 = first.get("psci_idle", {}), last.get("psci_idle", {})
    if p0 and p1 and "psci_ms" in p1:
        dp_n = max(0, p1.get("psci_n", 0) - p0.get("psci_n", 0))
        dp_ms = max(0, p1.get("psci_ms", 0) - p0.get("psci_ms", 0))
        dc_n = max(0, p1.get("clst_n", 0) - p0.get("clst_n", 0))
        dc_ms = max(0, p1.get("clst_ms", 0) - p0.get("clst_ms", 0))
        dc_den = max(0, p1.get("clst_den", 0) - p0.get("clst_den", 0))
        dd_n = max(0, p1.get("dom_n", 0) - p0.get("dom_n", 0))
        dd_ms = max(0, p1.get("dom_ms", 0) - p0.get("dom_ms", 0))
        dd_den = max(0, p1.get("dom_den", 0) - p0.get("dom_den", 0))
        dw_ms = max(0, p1.get("wfi_ms", 0) - p0.get("wfi_ms", 0))
        derr = max(0, p1.get("err", 0) - p0.get("err", 0))
        tot_idle = dp_ms + dw_ms
        psci_delta = {
            "mode": p1.get("mode", 0),
            "osi": p1.get("osi", 0),
            "tripped": p1.get("tripped", 0),
            "psci_n": dp_n,
            "psci_ms": dp_ms,
            "psci_pct": round(100.0 * dp_ms / tot_idle, 2) if tot_idle > 0 else 0.0,
            "clst_n": dc_n,
            "clst_ms": dc_ms,
            "clst_pct": round(100.0 * dc_ms / tot_idle, 2) if tot_idle > 0 else 0.0,
            "clst_den": dc_den,
            "dom_n": dd_n,
            "dom_ms": dd_ms,
            "dom_pct": round(100.0 * dd_ms / tot_idle, 2) if tot_idle > 0 else 0.0,
            "dom_den": dd_den,
            "wfi_ms": dw_ms,
            "err": derr,
        }

    # Qualcomm RPMh & SMEM hardware sleep-stats window delta
    soc_delta = {}
    ss0, ss1 = first.get("soc_sleep", {}), last.get("soc_sleep", {})
    if ss0 and ss1:
        for k in ("aosd", "cxsd", "ddr", "apss", "adsp", "cdsp", "wpss", "modem"):
            if k in ss1:
                a = ss0.get(k, {"n": 0, "ms": 0})
                b = ss1[k]
                soc_delta[k] = {
                    "n": max(0, b["n"] - a["n"]),
                    "ms": max(0, b["ms"] - a["ms"]),
                }

    return {
        "label": label,
        "duration_s": round(dt_s, 1),
        "samples": len(samples),
        "on_battery": not bool(last.get("external", False)),
        "soc_start_pct": first.get("pct", 0),
        "soc_end_pct": last.get("pct", 0),
        "mean_w": round(mean_w, 2),
        "median_w": round(median_w, 2),
        "dcap_mwh": dcap_mwh,
        "dcap_w": round(dcap_w, 2),
        "gauge_vs_vi_ratio": round(ratio, 2),
        "energy_j": round(energy_j, 1),
        "temp_max_c_mean": round(statistics.mean(temps), 1) if temps else 0.0,
        "fan_rpm_mean": round(statistics.mean(fans), 0) if fans else 0.0,
        "batt_temp_c": round(last.get("batt_temp_c", 0.0), 2),
        "cpu": cpu_delta,
        "gpu": gpu_delta,
        "gpu_ring": ring_delta,
        "psci_idle": psci_delta,
        "soc_sleep": soc_delta,
    }


def collect_gpu_ioreg() -> dict:
    try:
        raw = subprocess.check_output(["ioreg", "-a", "-r", "-c", "NativeAdrenoGpuPublished"],
                                      stderr=subprocess.DEVNULL)
        arr = plistlib.loads(raw)
        if not arr:
            return {}
        g = arr[0]
        return {
            "preempt": parse_gpu_preempt(str(g.get("X1EGpuPreempt", ""))),
            "scanout": parse_scanout_sync(str(g.get("X1EScanoutSync", ""))),
            "r1_pace_waits": int(g.get("X1EGpuR1PaceWaits", 0)),
            "r1_pace_us": int(g.get("X1EGpuR1PaceUs", 0)),
            "raw_from_r0": int(g.get("X1EGpuRawWaitFromR0", 0)),
            "raw_from_r1": int(g.get("X1EGpuRawWaitFromR1", 0)),
            "raw_wait_us": int(g.get("X1EGpuRawWaitUs", 0)),
            "raw_wait_tmo": int(g.get("X1EGpuRawWaitTimeout", 0)),
            "irq_tmo": int(g.get("X1EGpuIrqTimeouts", 0)),
            "slumber_entries": int(g.get("X1EGpuSlumberEntries", 0)),
        }
    except Exception:
        return {}


def collect_local_sample() -> dict:
    raw = subprocess.check_output(["ioreg", "-a", "-r", "-c", "AppleSmartBattery"])
    d = plistlib.loads(raw)[0]
    io_all = subprocess.check_output(["ioreg", "-l", "-w", "0"], text=True, errors="ignore")
    m = re.search(r'"X1EBattery"\s*=\s*"([^"]+)"', io_all)
    x1e_batt_str = m.group(1) if m else ""

    def sget(key):
        p = subprocess.run(["sysctl", "-n", key], text=True, capture_output=True)
        return p.stdout.strip() if p.returncode == 0 else ""

    v = int(d.get("Voltage", 0))
    a = int(d.get("Amperage", 0))
    vtemp = d.get("VirtualTemperature")
    raw_t = d.get("Temperature", 0)
    batt_temp_c = (vtemp / 100.0) if isinstance(vtemp, (int, float)) else (
        (raw_t / 100.0) if -4000 < raw_t < 12000 else (raw_t / 1000.0)
    )

    fan_s = sget("debug.x1e_ec_fan")
    try:
        fan_rpm = int(fan_s)
    except ValueError:
        fan_rpm = 0

    return {
        "t": time.time(),
        "external": bool(d.get("ExternalConnected", False)),
        "charging": bool(d.get("IsCharging", False)),
        "pct": int(d.get("CurrentCapacity", 0)),
        "voltage_mv": v,
        "amperage_ma": a,
        "power_w": (v * a) / 1_000_000.0,
        "batt_temp_c": batt_temp_c,
        "x1e_batt": parse_x1e_batt(x1e_batt_str),
        "cpu_stats": parse_cpu_power_stats(sget("debug.x1e_power_stats")),
        "gpu_stats": parse_gpu_power_stats(sget("debug.x1e_gpu_power_stats")),
        "gpu_ioreg": collect_gpu_ioreg(),
        "tsens_max_c": parse_tsens_max_c(sget("debug.x1e_tsens")),
        "fan_rpm": fan_rpm,
        "psci_idle": parse_psci_idle(sget("machdep.x1e_cpu_idle")),
        "soc_sleep": parse_soc_sleep_stats(sget("machdep.x1e_soc_sleep_stats")),
    }


def format_markdown(rep: dict) -> str:
    lines = [
        f"### Power Audit: {rep['label'] or 'run'} ({rep['duration_s']} s, {'Battery' if rep['on_battery'] else 'AC'})",
        "",
        "| Metric | Measured |",
        "| --- | ---: |",
        f"| Mean / Median `V × I` | **{rep['mean_w']:+.2f} W** / {rep['median_w']:+.2f} W |",
        f"| Energy counter (`Δcap / Δt`) | {rep['dcap_w']:.2f} W ({rep['dcap_mwh']} mWh, ratio {rep['gauge_vs_vi_ratio']:.2f}×) |",
        f"| SoC / Battery temp | {rep['soc_start_pct']}% → {rep['soc_end_pct']}% / {rep['batt_temp_c']:.1f} °C |",
        f"| Silicon max temp / Fan | {rep['temp_max_c_mean']:.1f} °C / {int(rep['fan_rpm_mean'])} RPM |",
    ]
    cpu = rep.get("cpu") or {}
    if cpu:
        lines.append(f"| CPU profile / gov tick | `{cpu.get('profile')}` → `{cpu.get('mode')}` / {cpu.get('gov_hz')} Hz ({cpu.get('freq_changes')} OPP changes) |")
        for c in ("c0", "c1", "c2"):
            cl = cpu.get("clusters", {}).get(c)
            if cl:
                lines.append(
                    f"| CPU `{c}` avg / ≤1.19 / 1.42–2.52 / 3.42 GHz | "
                    f"**{cl['avg_mhz']:.0f} MHz** ({cl['low_pct']}% / {cl['mid_pct']}% / {cl['turbo_pct']}%) |"
                )
        b = cpu.get("batt_events", {})
        if b:
            lines.append(f"| Battery updates published / suppressed / AC glitches | {b.get('pub', 0)} / {b.get('sup', 0)} / {b.get('glitch', 0)} |")
    gpu = rep.get("gpu") or {}
    if gpu:
        lines.append(
            f"| GPU mode / Slumber % / Active avg MHz | "
            f"`{gpu.get('mode')}` / **{gpu.get('slumber_pct')}%** / {gpu.get('avg_active_mhz'):.0f} MHz (top blocker: `{gpu.get('top_blocker')}`) |"
        )
        for rk, lbl in (("waitR0", "GPU Ring 0 (WS) fence waits"), ("waitR1", "GPU Ring 1 (App) fence waits")):
            w = gpu.get(rk)
            if w:
                lines.append(
                    f"| {lbl} | {w['count']} waits, avg **{w['avg_us']:.0f} µs**, ≥11ms: {w['ge11ms']}, tmo: {w['timeouts']} |"
                )
    gr = rep.get("gpu_ring") or {}
    if gr:
        lines.append(
            f"| GPU Rings & 90 Hz Scanout | R0={gr['r0_submits']} / R1={gr['r1_submits']} submits, "
            f"preempt={gr['preempts']} (tmo={gr['preempt_tmo']}), {gr['fps']} FPS (≥17ms misses: {gr['scanout_ge17ms']}), "
            f"RAW waits={gr['raw_waits']} ({gr['raw_avg_us']:.0f} µs, tmo={gr['raw_tmo']}), slumber entries={gr['slumber_entries']} |"
        )

    pi = rep.get("psci_idle") or {}
    if pi:
        lines.append(
            f"| CPU PSCI idle (`mode={pi['mode']}`, `osi={pi['osi']}`) | "
            f"**{pi['psci_pct']}%** ({pi['psci_n']} entries), clst={pi['clst_n']} ({pi['clst_pct']}%, den={pi['clst_den']}), "
            f"dom={pi['dom_n']} ({pi['dom_pct']}%, den={pi['dom_den']}), err={pi['err']} |"
        )
    ss = rep.get("soc_sleep") or {}
    if ss:
        parts = [f"{k}=+{v['n']}/+{v['ms']}ms" for k, v in ss.items()]
        lines.append(f"| SoC HW sleep stats (`RPMh/SMEM Δ`) | " + ", ".join(parts) + " |")
    return "\n".join(lines)


def format_compare(base: dict, cand: dict) -> str:
    def diff_str(a, b, unit="", lower_good=True):
        d = b - a
        pct = (100.0 * d / abs(a)) if abs(a) > 1e-6 else 0.0
        return f"{a:.2f}{unit} → **{b:.2f}{unit}** ({d:+.2f}{unit}, {pct:+.1f}%)"

    lines = [
        f"### Before / After Power Comparison: `{base.get('label', 'before')}` vs `{cand.get('label', 'after')}`",
        "",
        "| Metric | Before → After (Delta) |",
        "| --- | --- |",
        f"| Mean `|V × I|` | {diff_str(abs(base['mean_w']), abs(cand['mean_w']), ' W')} |",
        f"| Median `|V × I|` | {diff_str(abs(base['median_w']), abs(cand['median_w']), ' W')} |",
        f"| Energy counter `Δcap / Δt` | {diff_str(base['dcap_w'], cand['dcap_w'], ' W')} |",
        f"| Silicon max temp | {diff_str(base['temp_max_c_mean'], cand['temp_max_c_mean'], ' °C')} |",
    ]
    bc, cc = base.get("cpu", {}), cand.get("cpu", {})
    for c in ("c0", "c1", "c2"):
        if c in bc.get("clusters", {}) and c in cc.get("clusters", {}):
            lines.append(
                f"| CPU `{c}` avg MHz | {diff_str(bc['clusters'][c]['avg_mhz'], cc['clusters'][c]['avg_mhz'], ' MHz')} |"
            )
    bg, cg = base.get("gpu", {}), cand.get("gpu", {})
    if bg and cg:
        lines.append(f"| GPU GX Slumber % | {diff_str(bg['slumber_pct'], cg['slumber_pct'], '%', lower_good=False)} |")
        lines.append(f"| GPU active avg MHz | {diff_str(bg['avg_active_mhz'], cg['avg_active_mhz'], ' MHz')} |")
        if bg.get("waitR0") and cg.get("waitR0"):
            lines.append(f"| GPU Ring 0 avg wait | {diff_str(bg['waitR0']['avg_us'], cg['waitR0']['avg_us'], ' µs')} |")
        if bg.get("waitR1") and cg.get("waitR1"):
            lines.append(f"| GPU Ring 1 avg wait | {diff_str(bg['waitR1']['avg_us'], cg['waitR1']['avg_us'], ' µs')} |")
    br, cr = base.get("gpu_ring", {}), cand.get("gpu_ring", {})
    if br and cr:
        lines.append(f"| 90 Hz `≥17 ms` flip misses | {br['scanout_ge17ms']} → **{cr['scanout_ge17ms']}** |")
    return "\n".join(lines)


def run_self_test() -> int:
    s0 = {
        "t": 100.0, "external": False, "pct": 80, "power_w": -16.5, "tsens_max_c": 53.0,
        "fan_rpm": 2800, "batt_temp_c": 21.0,
        "x1e_batt": parse_x1e_batt("cap=40000/51030(des=70000,u=0) pub=10/5 acGlitch=1"),
        "cpu_stats": parse_cpu_power_stats(
            "profile=auto(0) mode=eff onBatt=1 ticks=1000 chg=50 modeMs=0,10000,0 "
            "reasons=load:30,input:10,anim:5,io:2,ui:1,therm:0,ecap:2 batt=pub:10,sup:5,glitch:1 "
            "avgKhz=1190400,710400,710400 "
            "c0_ms=1000,0,0,9000,0,0,0,0,0,0,0,0,0 "
            "c1_ms=10000,0,0,0,0,0,0,0,0,0,0,0,0 "
            "c2_ms=10000,0,0,0,0,0,0,0,0,0,0,0,0"
        ),
        "gpu_stats": parse_gpu_power_stats(
            "mode=eff ticks=1000 effSwap=2 effAnim=4 effSlum=1(200ms) avgActiveMHz=390 slumberPct=40.0% "
            "blockers=dis:0,lock:0,fail:0,ring:10,sub:20,inp:5,swp:30,cmp:0,ddr:0,idle:50 "
            "oppMs=4000,2000,4000,0,0,0,0,0,0,0,0,0,0,0 "
            "waitR0=n:100,us:30000,avg:300,max:2000,tmo:0,h:60/30/10/0/0 "
            "waitR1=n:50,us:40000,avg:800,max:5000,tmo:0,h:10/20/15/5/0"
        ),
        "gpu_ioreg": {
            "preempt": parse_gpu_preempt("mode=3 active=1 dead=0 r0=1000 r1=500 trig=200 comp=200 tmo=0 lastUs=80"),
            "scanout": parse_scanout_sync("flips=1000 known=1000 latches=1000 newW=1(<2ms 0 <8ms 0 <17ms 0 >=17ms 1 max 20000us)"),
            "r1_pace_waits": 10, "r1_pace_us": 5000,
            "raw_from_r0": 20, "raw_from_r1": 10, "raw_wait_us": 9000, "raw_wait_tmo": 0,
            "irq_tmo": 0, "slumber_entries": 2,
        },
        "psci_idle": parse_psci_idle(
            "mode=3 ready=1 osi=1 tripped=0 core=0x4 clst=0x1000044 dom=0x200c354 min_us=600 clst_us=2500 dom_us=9000 last_rc=0 "
            "probe(n=1 cpu=3 rc=0 us=850 param=0x4) "
            "tot(psci=1000/10000ms clst=100/2000ms/den=5 dom=10/500ms/den=1 wfi=500/2000ms skip=10 err=0 psci_pct=83.3%)"
        ),
        "soc_sleep": parse_soc_sleep_stats(
            "rpmh(aosd=1/100ms cxsd=2/200ms ddr=3/300ms hdr=0,0,0,0) subsys(apss=0/0ms adsp=100/5000ms cdsp=5/1000ms wpss=- modem=-)"
        ),
    }
    s1 = {
        "t": 160.0, "external": False, "pct": 79, "power_w": -11.5, "tsens_max_c": 43.0,
        "fan_rpm": 2400, "batt_temp_c": 21.2,
        "x1e_batt": parse_x1e_batt("cap=39800/51030(des=70000,u=0) pub=12/15 acGlitch=1"),
        "cpu_stats": parse_cpu_power_stats(
            "profile=auto(0) mode=eff onBatt=1 ticks=2500 chg=80 modeMs=0,70000,0 "
            "reasons=load:40,input:15,anim:5,io:4,ui:2,therm:0,ecap:14 batt=pub:12,sup:15,glitch:1 "
            "avgKhz=1190400,710400,710400 "
            "c0_ms=31000,0,0,39000,0,0,0,0,0,0,0,0,0 "
            "c1_ms=70000,0,0,0,0,0,0,0,0,0,0,0,0 "
            "c2_ms=65000,0,0,0,0,5000,0,0,0,0,0,0,0"
        ),
        "gpu_stats": parse_gpu_power_stats(
            "mode=eff ticks=7000 effSwap=2 effAnim=4 effSlum=1(200ms) avgActiveMHz=390 slumberPct=50.0% "
            "blockers=dis:0,lock:0,fail:0,ring:15,sub:25,inp:5,swp:40,cmp:0,ddr:0,idle:200 "
            "oppMs=34000,12000,24000,0,0,0,0,0,0,0,0,0,0,0 "
            "waitR0=n:300,us:110000,avg:366,max:3000,tmo:0,h:160/100/38/2/0 "
            "waitR1=n:150,us:140000,avg:933,max:12000,tmo:1,h:30/60/40/18/2"
        ),
        "gpu_ioreg": {
            "preempt": parse_gpu_preempt("mode=3 active=1 dead=0 r0=2800 r1=1100 trig=500 comp=500 tmo=0 lastUs=95"),
            "scanout": parse_scanout_sync("flips=2800 known=2800 latches=2800 newW=1(<2ms 0 <8ms 0 <17ms 0 >=17ms 1 max 20000us)"),
            "r1_pace_waits": 15, "r1_pace_us": 8000,
            "raw_from_r0": 50, "raw_from_r1": 20, "raw_wait_us": 29000, "raw_wait_tmo": 0,
            "irq_tmo": 0, "slumber_entries": 14,
        },
        "psci_idle": parse_psci_idle(
            "mode=3 ready=1 osi=1 tripped=0 core=0x4 clst=0x1000044 dom=0x200c354 min_us=600 clst_us=2500 dom_us=9000 last_rc=0 "
            "probe(n=1 cpu=3 rc=0 us=850 param=0x4) "
            "tot(psci=2000/69000ms clst=600/32000ms/den=15 dom=30/5500ms/den=3 wfi=600/3000ms skip=15 err=0 psci_pct=95.8%)"
        ),
        "soc_sleep": parse_soc_sleep_stats(
            "rpmh(aosd=5/900ms cxsd=12/4200ms ddr=8/1300ms hdr=0,0,0,0) subsys(apss=10/4000ms adsp=250/55000ms cdsp=6/51000ms wpss=- modem=-)"
        ),
    }
    rep = compute_delta_report([s0, s1], label="self-test")
    assert rep["duration_s"] == 60.0
    assert rep["dcap_mwh"] == 200
    assert abs(rep["dcap_w"] - 12.0) < 0.05
    assert rep["cpu"]["gov_hz"] == 25.0
    assert rep["cpu"]["reasons"]["ecap"] == 12
    assert rep["cpu"]["batt_events"]["sup"] == 10
    assert rep["gpu"]["slumber_pct"] == 50.0
    assert rep["gpu"]["top_blocker"] == "idle"
    assert rep["gpu"]["waitR0"]["count"] == 200
    assert rep["gpu"]["waitR0"]["avg_us"] == 400.0
    assert rep["gpu"]["waitR1"]["ge11ms"] == 2
    assert rep["gpu"]["waitR1"]["timeouts"] == 1
    assert rep["gpu_ring"]["r0_submits"] == 1800
    assert rep["gpu_ring"]["fps"] == 30.0
    assert rep["gpu_ring"]["scanout_ge17ms"] == 0
    assert rep["gpu_ring"]["raw_waits"] == 40
    assert rep["gpu_ring"]["slumber_entries"] == 12
    md = format_markdown(rep)
    assert "GPU mode / Slumber %" in md
    assert "GPU Ring 0 (WS) fence waits" in md
    assert "GPU Rings & 90 Hz Scanout" in md
    assert rep["psci_idle"]["psci_pct"] == 98.33
    assert rep["psci_idle"]["clst_n"] == 500
    assert rep["psci_idle"]["dom_n"] == 20
    assert rep["soc_sleep"]["cxsd"]["ms"] == 4000
    assert rep["soc_sleep"]["adsp"]["n"] == 150
    assert "CPU PSCI idle" in md
    assert "SoC HW sleep stats" in md
    cmp_md = format_compare(rep, rep)
    assert "Before / After Power Comparison" in cmp_md
    assert "GPU Ring 0 avg wait" in cmp_md
    print("power_audit.py --self-test: ALL PASSED")
    return 0


def main() -> int:
    ap = argparse.ArgumentParser(description="Golden Standard X1E80100 macOS power & residency auditor")
    ap.add_argument("--duration", type=int, default=60, help="Measurement window in seconds (default: 60)")
    ap.add_argument("--interval", type=int, default=5, help="Sample interval in seconds (default: 5)")
    ap.add_argument("--settle", type=int, default=15, help="Initial PMIC settle time in seconds (default: 15)")
    ap.add_argument("--label", default="", help="Label for this measurement run")
    ap.add_argument("--json", dest="json_out", help="Write full JSON report to path")
    ap.add_argument("--compare", nargs=2, metavar=("BEFORE_JSON", "AFTER_JSON"),
                    help="Compare two saved JSON audit reports and print markdown")
    ap.add_argument("--self-test", action="store_true", help="Run offline parser & delta unit tests")
    args = ap.parse_args()

    if args.self_test:
        return run_self_test()

    if args.compare:
        b = json.loads(Path(args.compare[0]).read_text())
        c = json.loads(Path(args.compare[1]).read_text())
        print(format_compare(b, c))
        return 0

    if args.settle > 0:
        print(f"Settling {args.settle}s for PMIC rate convergence...", file=sys.stderr)
        time.sleep(args.settle)

    samples = []
    start = time.time()
    n_steps = max(2, (args.duration // max(1, args.interval)) + 1)
    for i in range(n_steps):
        samples.append(collect_local_sample())
        if i + 1 < n_steps:
            elapsed = time.time() - start
            target = (i + 1) * args.interval
            if target > elapsed:
                time.sleep(target - elapsed)

    rep = compute_delta_report(samples, label=args.label)
    if args.json_out:
        Path(args.json_out).write_text(json.dumps(rep, indent=2) + "\n")
    print(format_markdown(rep))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
