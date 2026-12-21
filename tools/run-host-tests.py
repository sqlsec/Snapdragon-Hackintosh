#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Run host tests from tests/host-tests.toml; --changed selects tests by changed paths."""
from __future__ import annotations

import argparse
import fnmatch
import json
import os
import subprocess
import sys
import tempfile
import time
import tomllib
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]


def load_manifest(path: Path) -> list[dict[str, Any]]:
    data = tomllib.loads(path.read_text(encoding="utf-8"))
    if data.get("schema") != 1:
        raise ValueError("host-tests.toml: schema must be 1")
    tests = data.get("test", [])
    seen = set()
    for test in tests:
        ident = test.get("id")
        if not ident or ident in seen:
            raise ValueError(f"duplicate/missing test id: {ident!r}")
        seen.add(ident)
        for field in ("command", "paths"):
            if field not in test:
                raise ValueError(f"{ident}: missing {field}")
    return tests


def path_matches(path: str, pattern: str) -> bool:
    if pattern.endswith("/**"):
        prefix = pattern[:-3]
        return path == prefix or path.startswith(prefix + "/")
    return fnmatch.fnmatchcase(path, pattern) or path == pattern


def changed_paths(root: Path) -> list[str]:
    result = subprocess.run(["git", "-C", str(root), "status", "--porcelain=v1", "-uall"], capture_output=True, text=True)
    paths = []
    if result.returncode != 0:
        return paths
    for line in result.stdout.splitlines():
        if len(line) < 4:
            continue
        value = line[3:].strip()
        if " -> " in value:
            value = value.split(" -> ", 1)[1]
        paths.append(value.strip('"'))
    return sorted(set(paths))


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--manifest", type=Path, default=ROOT / "tests/host-tests.toml")
    ap.add_argument("--list", action="store_true")
    ap.add_argument("--changed", action="store_true", help="select only tests whose paths changed in git status")
    ap.add_argument("--all", action="store_true", help="run every test (default)")
    ap.add_argument("--json", action="store_true")
    ap.add_argument("ids", nargs="*", help="optional explicit test ids")
    args = ap.parse_args(argv)
    tests = load_manifest(args.manifest)
    selected = tests
    changed = []
    if args.changed and not args.ids:
        changed = changed_paths(ROOT)
        selected = [
            test
            for test in tests
            if any(path_matches(path, pattern) for path in changed for pattern in test["paths"])
        ]
    elif args.ids:
        wanted = set(args.ids)
        selected = [test for test in tests if test["id"] in wanted]
        missing = wanted - {test["id"] for test in selected}
        if missing:
            print(f"ERROR: unknown test ids: {sorted(missing)}", file=sys.stderr)
            return 2
    if args.list:
        for test in selected:
            print(f"{test['id']}: {test.get('description', '')}")
        return 0
    if not selected:
        print("No matching host tests.")
        return 0
    results = []
    failed = False
    for test in selected:
        platforms = test.get("platforms")
        if platforms and sys.platform not in platforms:
            results.append({"id": test["id"], "status": "skipped", "reason": f"platform {sys.platform}"})
            continue
        with tempfile.TemporaryDirectory(prefix=f"x1e-{test['id']}-") as tmp:
            command = test["command"].replace("{tmp}", tmp)
            env = dict(os.environ)
            env["PYTHONPATH"] = str(ROOT / "tools") + (os.pathsep + env["PYTHONPATH"] if env.get("PYTHONPATH") else "")
            started = time.time()
            try:
                result = subprocess.run(
                    command,
                    shell=True,
                    executable="/bin/bash",
                    cwd=ROOT,
                    env=env,
                    capture_output=True,
                    text=True,
                    timeout=int(test.get("timeout", 120)),
                )
                status = "passed" if result.returncode == 0 else "failed"
                output = (result.stdout + result.stderr).strip()
                code = result.returncode
            except subprocess.TimeoutExpired as error:
                status = "failed"
                output = f"timeout after {error.timeout}s"
                code = 124
            elapsed = round(time.time() - started, 3)
        item = {"id": test["id"], "status": status, "returncode": code, "elapsed_s": elapsed}
        if status != "passed":
            failed = True
            item["output"] = output[-4000:]
        results.append(item)
        if not args.json:
            print(f"{status.upper():7} {test['id']} ({elapsed:.2f}s)")
            if status != "passed":
                print(output[-4000:])
    if args.json:
        print(json.dumps({"ok": not failed, "results": results}, indent=2, sort_keys=True))
    else:
        passed = sum(1 for r in results if r["status"] == "passed")
        skipped = sum(1 for r in results if r["status"] == "skipped")
        print(f"passed={passed} skipped={skipped} failed={sum(1 for r in results if r['status'] == 'failed')}")
    return 1 if failed else 0


if __name__ == "__main__":
    raise SystemExit(main())
