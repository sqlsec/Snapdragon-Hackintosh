#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Audit pins/inputs.toml and pins/distribution.toml and check tracked files."""
from __future__ import annotations

import argparse
import json
import subprocess
import sys
import tomllib
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[2]


def load_toml(path: Path) -> dict[str, Any]:
    return tomllib.loads(Path(path).read_text(encoding="utf-8"))


def audit(inputs_path: Path, distribution_path: Path, *, strict: bool = True) -> dict[str, Any]:
    errors: list[str] = []
    inputs = load_toml(inputs_path)
    dist = load_toml(distribution_path)
    if inputs.get("schema") != 1:
        errors.append("pins/inputs.toml: schema must be 1")
    if dist.get("schema") != 1:
        errors.append("pins/distribution.toml: schema must be 1")
    ids = set()
    for item in inputs.get("inputs", []):
        ident = item.get("id")
        if not ident or ident in ids:
            errors.append(f"input id missing/duplicate: {ident!r}")
        ids.add(ident)
        for field in ("kind", "license", "redistributable", "notes"):
            if field not in item:
                errors.append(f"input {ident}: missing {field}")
        if not isinstance(item.get("redistributable"), bool):
            errors.append(f"input {ident}: redistributable must be boolean")
        commit = item.get("commit")
        if item.get("kind") == "source" and (not isinstance(commit, str) or len(commit) != 40 or any(c not in "0123456789abcdef" for c in commit)):
            errors.append(f"input {ident}: source pin must be a 40-hex commit")
        if item.get("kind") == "local-artifact" and item.get("redistributable"):
            errors.append(f"input {ident}: local artifact cannot be marked redistributable")
    ids = set()
    for item in dist.get("artifacts", []):
        ident = item.get("id")
        if not ident or ident in ids:
            errors.append(f"artifact id missing/duplicate: {ident!r}")
        ids.add(ident)
        for field in ("path", "tracked", "redistributable", "license", "reason"):
            if field not in item:
                errors.append(f"artifact {ident}: missing {field}")
        if not isinstance(item.get("tracked"), bool) or not isinstance(item.get("redistributable"), bool):
            errors.append(f"artifact {ident}: tracked/redistributable must be boolean")
        if item.get("tracked") and not item.get("redistributable"):
            errors.append(f"artifact {ident}: non-redistributable artifact must not be tracked")
    # Check the git index when available: no private config, device evidence, firmware blobs or trust caches.
    tracked_bad: list[str] = []
    try:
        result = subprocess.run(["git", "-C", str(ROOT), "ls-files"], capture_output=True, text=True, check=True)
        for line in result.stdout.splitlines():
            rel = line.strip()
            if not rel:
                continue
            low = rel.lower()
            if rel == "config/machine.env" or rel.endswith(".ips") or "/firmware/83ED/" in rel or low.endswith(".dmg"):
                tracked_bad.append(rel)
            if low.endswith(("kc-x1e.macho", ".trustcache", ".gpuaddon", ".adt")):
                tracked_bad.append(rel)
    except (OSError, subprocess.CalledProcessError):
        pass
    for rel in tracked_bad:
        errors.append(f"forbidden tracked artifact/config: {rel}")
    report = {
        "ok": not errors,
        "inputs": len(inputs.get("inputs", [])),
        "artifacts": len(dist.get("artifacts", [])),
        "errors": errors,
        "tracked_forbidden": sorted(set(tracked_bad)),
    }
    if strict and errors:
        raise ValueError("; ".join(errors))
    return report


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--inputs", type=Path, default=ROOT / "pins/inputs.toml")
    ap.add_argument("--distribution", type=Path, default=ROOT / "pins/distribution.toml")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--strict", action="store_true", default=True)
    args = ap.parse_args(argv)
    try:
        report = audit(args.inputs, args.distribution, strict=args.strict)
    except (OSError, ValueError, tomllib.TOMLDecodeError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        print(f"OK: {report['inputs']} inputs, {report['artifacts']} artifact policies audited")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
