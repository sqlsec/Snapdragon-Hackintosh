#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Read-only triage for YOGA logs, DiagnosticReports and issue regression signals (YGAP-13)."""
from __future__ import annotations

import argparse
import collections
import json
import re
import sys
from pathlib import Path
from typing import Any

UUID_RE = re.compile(r"\b[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}\b")
IP_RE = re.compile(r"\b(?:\d{1,3}\.){3}\d{1,3}\b")
MAC_RE = re.compile(r"\b(?:[0-9A-Fa-f]{2}:){5}[0-9A-Fa-f]{2}\b")
HEX_RE = re.compile(r"\b0x[0-9A-Fa-f]+\b")
NUM_RE = re.compile(r"\b\d+\b")

SIGNATURES = {
    "opengl_mipmap": re.compile(r"gldGenerateTexMipmaps|glGenerateMipmap", re.I),
    "metal_asset_upgrader": re.compile(r"MTLAssetUpgraderD|sliceIDForDevice", re.I),
    "video_wallpaper_12903": re.compile(r"VT-DS.*-12903|-12903.*VT-DS", re.I),
    "vpu_decode_stall": re.compile(r"decOk=0|dfrm reject|decOpen failed|dv decode", re.I),
    "skylight_digitizer_noise": re.compile(r"hid_event_callback: Invalid event type: 11", re.I),
    "ble_vsc_701": re.compile(r"status 701|BD_VSC_LE_META", re.I),
    "cryptexd_preboot": re.compile(r"cryptexd.*mkdirat|mkdirat.*Read-only file system", re.I),
    "cursor_surface": re.compile(r"set_cursor_surface|Cursor disabled", re.I),
    "iosurface_sid0": re.compile(r"SID: 0x0|fClientTask = 0x0", re.I),
    "shutdown_stall": re.compile(r"shutdown_stall|shutdownStall", re.I),
}


def redact(text: str) -> str:
    text = UUID_RE.sub("<UUID>", text)
    text = MAC_RE.sub("<MAC>", text)
    text = IP_RE.sub("<IP>", text)
    text = HEX_RE.sub("<HEX>", text)
    text = NUM_RE.sub("<N>", text)
    return text.strip()


def triage_lines(lines: list[str]) -> dict[str, Any]:
    signature_counts = collections.Counter()
    normalized = collections.Counter()
    for line in lines:
        for name, pattern in SIGNATURES.items():
            if pattern.search(line):
                signature_counts[name] += 1
        if re.search(r"\b(?:error|fault|E |F )\b", line, re.I):
            normalized[redact(line)] += 1
    return {
        "lines": len(lines),
        "signatures": dict(sorted(signature_counts.items())),
        "top": [{"count": count, "normalized": text} for text, count in normalized.most_common(20)],
    }


def count_ips(reports_dir: Path, limit: int = 500) -> dict[str, int]:
    counts: collections.Counter[str] = collections.Counter()
    if not reports_dir.is_dir():
        return {}
    for path in sorted(reports_dir.glob("*.ips"))[:limit]:
        try:
            first = path.read_text(encoding="utf-8", errors="replace").splitlines()[0]
            meta = json.loads(first)
            name = meta.get("procName") or meta.get("name") or path.stem.split("-")[0]
        except Exception:
            name = path.stem.split("-")[0]
        counts[str(name)] += 1
    return dict(sorted(counts.items()))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--log", type=Path, help="unified log text file (use '-' for stdin)")
    ap.add_argument("--reports-dir", type=Path, help="DiagnosticReports directory")
    ap.add_argument("--json", action="store_true")
    args = ap.parse_args(argv)
    lines: list[str] = []
    if args.log:
        if str(args.log) == "-":
            lines = sys.stdin.read().splitlines()
        else:
            lines = args.log.read_text(encoding="utf-8", errors="replace").splitlines()
    result: dict[str, Any] = {"format": "x1e-triage-v1"}
    if args.log:
        result["log"] = triage_lines(lines)
    if args.reports_dir:
        result["reports"] = count_ips(args.reports_dir)
    if args.json:
        print(json.dumps(result, indent=2, sort_keys=True))
    else:
        log_info = result.get("log")
        if log_info:
            print(f"lines={log_info['lines']}")
            for name, count in log_info["signatures"].items():
                print(f"signature {name}: {count}")
            for item in log_info["top"][:10]:
                print(f"{item['count']:6} {item['normalized']}")
        if "reports" in result:
            print("reports:")
            for name, count in result["reports"].items():
                print(f"{count:6} {name}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
