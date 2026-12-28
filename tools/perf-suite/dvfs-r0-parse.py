#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline parser for YOGA 83ED Phase-0 DVFS TSV files.

Prints only anonymous numeric statistics (row/error counts, anonymous segments,
counter deltas). Raw rows, process names, paths and device identifiers are never
emitted. Output files are created exclusively and are never overwritten.
"""
from __future__ import annotations

import argparse
import json
import sys
from datetime import datetime
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from dvfs_r0_tsv import ParseError, parse_tsv_file, write_json_exclusive  # noqa: E402


def _lock_spec(spec: str, *, as_time: bool) -> tuple[int, int]:
    if "=" in spec:
        idx_text, value = spec.split("=", 1)
        try:
            index = int(idx_text)
        except ValueError:
            raise ParseError("lock specification index must be an integer")
    else:
        index = 0
        value = spec
    if as_time:
        try:
            dt = datetime.fromisoformat(value)
        except ValueError:
            raise ParseError("lock time must be ISO-8601")
        if dt.tzinfo is None:
            raise ParseError("lock time must include an explicit UTC offset")
        epoch = int(dt.timestamp())
    else:
        try:
            epoch = int(value)
        except ValueError:
            raise ParseError("lock timestamp must be an integer epoch")
    return index, epoch


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--tsv", action="append", required=True, help="input TSV (path is not written to output)")
    ap.add_argument("--out", help="write JSON here (must not already exist)")
    ap.add_argument("--max-gap-s", type=int, default=2)
    ap.add_argument("--lock-screen-ts", action="append", default=[],
                    metavar="[INDEX=]EPOCH",
                    help="explicit lock-screen start epoch seconds for input INDEX (default 0)")
    ap.add_argument("--lock-screen-time", action="append", default=[],
                    metavar="[INDEX=]ISO8601",
                    help="explicit lock-screen start wall time with UTC offset (e.g. 1=2026-12-25T08:02:13+08:00)")
    args = ap.parse_args(argv)

    lock_by_input: dict[int, int] = {}
    try:
        for spec in args.lock_screen_ts:
            index, epoch = _lock_spec(spec, as_time=False)
            if index in lock_by_input:
                raise ParseError("duplicate lock-screen specification for input")
            lock_by_input[index] = epoch
        for spec in args.lock_screen_time:
            index, epoch = _lock_spec(spec, as_time=True)
            if index in lock_by_input:
                raise ParseError("duplicate lock-screen specification for input")
            lock_by_input[index] = epoch
    except ParseError as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        return 2
    if any(index < 0 or index >= len(args.tsv) for index in lock_by_input):
        print("ERROR: lock-screen specification index out of range", file=sys.stderr)
        return 2

    summaries = []
    for i, path in enumerate(args.tsv):
        try:
            summary = parse_tsv_file(path, max_gap_s=args.max_gap_s,
                                     lock_screen_ts=lock_by_input.get(i))
        except (OSError, ParseError) as exc:
            print(f"ERROR: input #{i}: {exc}", file=sys.stderr)
            return 2
        summary["run"] = f"input-{i}"
        summaries.append(summary)

    payload = {"schema": 1, "runs": summaries}
    if args.out:
        try:
            write_json_exclusive(args.out, payload)
        except FileExistsError:
            print("ERROR: output path already exists; refusing to overwrite", file=sys.stderr)
            return 3
    else:
        print(json.dumps(payload, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
