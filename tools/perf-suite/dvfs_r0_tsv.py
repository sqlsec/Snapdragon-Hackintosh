#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""YOGA 83ED DVFS R0: strict offline Phase-0 TSV parser and run-metadata helper.

Only anonymous numeric statistics leave this module. Process lists (`ps`), paths,
command lines and device identifiers are never included in a summary or run
metadata file. The parser flags empty values, duplicate keys, non-integers,
counter rollback, time reversal and gaps per row instead of filling zeros.
"""

from __future__ import annotations

import json
import os
import re
import time
from pathlib import Path
from typing import Any

COLUMNS = (
    "ts",
    "clusters",
    "tsens",
    "gpu_slumber",
    "memlat",
    "ec_fan",
    "dp0",
    "typec",
    "gpu",
    "display",
    "ps",
)

MAX_GAP_S = 2

# Monotonic counters that may only increase inside one boot/display generation.
COUNTERS: dict[str, tuple[str, ...]] = {
    "gpu_slumber": ("entries", "wakes", "warm", "cold", "fail"),
    "gpu": (
        "X1EGpuSlumberEntries",
        "X1EGpuDcvsWakeBoosts",
        "X1EGpuSlumberWakes",
        "X1EGpuDcvsChanges",
    ),
    "display": ("int_flips", "ext_swaps", "ext_flips", "ext_cursor"),
}

_PROBE_NUMERIC = {
    "port", "intf", "hz", "bpp", "pclk", "frames", "elapsedUs", "under", "flush",
    "pixels", "rdy", "st", "p0te", "m", "n", "ok", "wide",
}
_TYPEC_NUMERIC = {
    "en", "pmic", "sent", "rx", "op", "ack",
}
_INT_RE = re.compile(r"^-?\d+$")
_HEX_RE = re.compile(r"^0x[0-9a-fA-F]+$")
_RUN_ID_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
_FIELD_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")


class ParseError(ValueError):
    pass


def _is_int(text: Any) -> bool:
    if isinstance(text, int):
        return True
    return isinstance(text, str) and bool(_INT_RE.match(text))


def _split_kv(column: str, text: str, errors: set[str],
              numeric_keys: set[str] | None = None,
              tokens: list[str] | None = None,
              bad_keys: set[str] | None = None) -> dict[str, str]:
    """Parse key=value tokens; flag duplicates/empty/non-integers and drop dups."""
    out: dict[str, str] = {}
    seen: set[str] = set()
    if tokens is None:
        tokens = re.split(r"[\s;]+", text)
    for token in tokens:
        if not token:
            continue
        if "=" not in token:
            continue
        key, value = token.split("=", 1)
        # Attached punctuation from nested groups (e.g. "dp(rdy=0x4001").
        key = key.strip("(),;")
        value = value.rstrip(";,")
        if not key:
            continue
        # "key==" / "key=": the collector wrote an empty field, never a zero.
        if value == "" or set(value) <= {"="}:
            value = ""
        if key in seen:
            errors.add(f"duplicate_key:{column}:{key}")
            if bad_keys is not None:
                bad_keys.add(key)
            out.pop(key, None)
            continue
        seen.add(key)
        out[key] = value
        if value == "":
            errors.add(f"empty_value:{column}:{key}")
            if bad_keys is not None:
                bad_keys.add(key)
        elif numeric_keys is not None and key in numeric_keys and not (
                _is_int(value) or _HEX_RE.match(value)):
            errors.add(f"non_integer:{column}:{key}")
            if bad_keys is not None:
                bad_keys.add(key)
    return out


def _parse_nested_kv(text: str) -> list[tuple[str, str]]:
    """Extract every key=value pair including ones nested in parentheses."""
    pairs = []
    for match in re.finditer(r"([A-Za-z_][A-Za-z0-9_()]*)=([^\s]+)", text):
        pairs.append((match.group(1), match.group(2).rstrip(";,")))
    return pairs


def _parse_row(line: str, max_gap_s: int = MAX_GAP_S) -> dict[str, Any]:
    raw = line.rstrip("\n").rstrip("\r")
    parts = raw.split("\t")
    errors: set[str] = set()
    if len(parts) != len(COLUMNS):
        errors.add("bad_column_count")
        return {"ok": False, "errors": errors, "raw_columns": len(parts), "fields": {}}

    fields: dict[str, Any] = {}
    bad_by_column: dict[str, set[str]] = {}
    for name, value in zip(COLUMNS, parts):
        if value == "":
            errors.add(f"empty:{name}")
            fields[name] = {}
            continue
        if name == "ts":
            if not _is_int(value):
                errors.add("non_integer:ts")
                fields[name] = None
            else:
                fields[name] = int(value)
        elif name == "clusters":
            kv = _split_kv(name, value, errors, bad_keys=set())
            parsed: dict[str, Any] = {}
            for key, val in kv.items():
                if key in ("c0", "c1", "c2"):
                    m = re.match(r"^(\d+)kHz\((\d+)%\)$", val)
                    if not m:
                        errors.add(f"non_integer:clusters:{key}")
                    else:
                        parsed[key] = (int(m.group(1)), int(m.group(2)))
                elif key in ("thr", "lp", "gpuMaxOpp"):
                    if not _is_int(val):
                        errors.add(f"non_integer:clusters:{key}")
                    else:
                        parsed[key] = int(val)
                else:
                    parsed[key] = val
            fields[name] = parsed
        elif name == "tsens":
            kv = _split_kv(name, value, errors, {"thr", "valid"}, bad_keys=set())
            fields[name] = kv
        elif name in ("gpu_slumber", "memlat", "gpu", "display"):
            numeric_keys = {
                "gpu_slumber": {
                    "mode", "slumber", "gx", "entries", "wakes", "warm", "cold",
                    "fail", "last_sleep_ms", "total_sleep_ms", "last_wake_us",
                    "max_wake_us", "cur_mhz",
                },
                "gpu": {
                    "X1EGpuSlumberEntries", "X1EGpuDcvsBusyPct", "X1EGpuOppIdx",
                    "X1EGpuDcvsWakeBoosts", "X1EGpuBwIdx", "X1EGpuFreqMHz",
                    "X1EGpuSlumberWakes", "X1EGpuDcvsChanges",
                },
                "display": {
                    "int_panel_mhz", "int_flips", "ext_hz", "ext_panel_mhz",
                    "ext_swaps", "ext_flips", "ext_cursor",
                },
                "memlat": {"tx", "ddrMin", "qrc"},
            }[name]
            bad = set()
            bad_by_column[name] = bad
            kv = _split_kv(name, value, errors, numeric_keys, bad_keys=bad)
            if name in COUNTERS or name == "gpu_slumber":
                for key, val in kv.items():
                    if _is_int(val):
                        kv[key] = int(val)
            if name == "display":
                # "int_panel_mhz==" is an empty value: flag it and never fill zero.
                if bad or any(v == "" for v in kv.values()):
                    errors.add("display_invalid")
                for key, val in kv.items():
                    if key in COUNTERS["display"] and val != "" and _is_int(val):
                        kv[key] = int(val)
            fields[name] = kv
        elif name == "ec_fan":
            if not _is_int(value):
                errors.add("non_integer:ec_fan")
                fields[name] = None
            else:
                fields[name] = int(value)
        elif name in ("dp0", "typec"):
            numeric = _PROBE_NUMERIC if name == "dp0" else _TYPEC_NUMERIC
            # Duplicate detection only for top-level tokens (nested p0/p1 reuse keys).
            top_tokens = []
            depth = 0
            current = ""
            for ch in value:
                if depth > 0:
                    if ch == "(":
                        depth += 1
                    elif ch == ")":
                        depth -= 1
                    continue
                if ch == "(":
                    if current:
                        top_tokens.append(current)
                        current = ""
                    depth = 1
                elif ch.isspace():
                    if current:
                        top_tokens.append(current)
                        current = ""
                else:
                    current += ch
            if current:
                top_tokens.append(current)
            kv = _split_kv(name, value, errors, numeric, top_tokens,
                           bad_keys=set())
            fields[name] = kv
        elif name == "ps":
            # The process column is never used to infer lock-screen state and
            # its contents are not retained in the parsed row or any output.
            fields[name] = {}
        else:
            fields[name] = value

    counters: dict[str, int] = {}
    for column, names in COUNTERS.items():
        kv = fields.get(column)
        if not isinstance(kv, dict):
            continue
        # A duplicate, empty or non-integer counter field invalidates that
        # counter column for this row so no delta can cross it.
        if bad_by_column.get(column):
            continue
        for name in names:
            val = kv.get(name)
            if isinstance(val, int):
                counters[f"{column}.{name}"] = val

    # Duplicate ts is handled by the streaming parser (needs previous row).
    ok = len(parts) == len(COLUMNS) and isinstance(fields.get("ts"), int)
    return {"ok": ok, "errors": errors, "raw_columns": len(parts),
            "fields": fields, "counters": counters}


def _new_accum() -> dict[str, Any]:
    return {"n": {}, "sum": {}, "max": {}, "min": {}, "changes": 0, "wake": 0}


def _accum_pair(acc: dict[str, Any], prev_c: dict[str, int],
                cur_c: dict[str, int]) -> None:
    for key, value in cur_c.items():
        if key not in prev_c:
            continue
        delta = value - prev_c[key]
        if delta < 0:
            continue
        acc["n"][key] = acc["n"].get(key, 0) + 1
        acc["sum"][key] = acc["sum"].get(key, 0) + delta
        acc["max"][key] = max(acc["max"].get(key, 0), delta)
        acc["min"][key] = delta if key not in acc["min"] else min(acc["min"][key], delta)
    ckey = "gpu.X1EGpuDcvsChanges"
    wkey = "gpu.X1EGpuDcvsWakeBoosts"
    if ckey in cur_c and ckey in prev_c:
        d = cur_c[ckey] - prev_c[ckey]
        if d > 0:
            acc["changes"] += d
    if wkey in cur_c and wkey in prev_c:
        d = cur_c[wkey] - prev_c[wkey]
        if d > 0:
            acc["wake"] += d


def _finish_accum(acc: dict[str, Any]) -> tuple[dict[str, Any], int, int]:
    counter_stats: dict[str, Any] = {}
    for key in sorted(acc["n"]):
        n = acc["n"][key]
        s = acc["sum"][key]
        counter_stats[key] = {
            "n": n,
            "sum_delta": s,
            "max_delta": acc["max"][key],
            "min_delta": acc["min"][key],
            "mean_delta": (s / n) if n else 0.0,
        }
    return counter_stats, acc["changes"], acc["wake"]


def parse_tsv_text(text: str, max_gap_s: int = MAX_GAP_S,
                   lock_screen_ts: int | None = None) -> dict[str, Any]:
    """Parse one 11-column TSV and return only anonymous summary statistics.

    lock_screen_ts is an explicit epoch-second lock-screen start; when omitted
    lock state is reported as unknown (the process column is never consulted).
    """
    if lock_screen_ts is not None and (
            isinstance(lock_screen_ts, bool) or not isinstance(lock_screen_ts, int)):
        raise ParseError("lock_screen_ts must be integer epoch seconds or None")
    lines = [ln for ln in text.splitlines() if ln.strip() != ""]
    if not lines:
        raise ParseError("empty TSV")
    header = lines[0].split("\t")
    header_ok = tuple(header) == COLUMNS and len(header) == len(COLUMNS)
    if not header_ok:
        raise ParseError("TSV header must be the strict 11-column R0 schema")

    lock_known = lock_screen_ts is not None
    error_counts: dict[str, int] = {}
    rows_total = 0
    rows_valid = 0
    timestamps: list[int] = []
    segments: list[dict[str, Any]] = []
    cur_seg: dict[str, Any] | None = None
    seen_ts_in_segment: set[int] = set()
    prev_ts: int | None = None
    prev_c: dict[str, int] = {}
    prev_locked: bool | None = None

    full_acc = _new_accum()
    locked_acc = _new_accum()
    unlocked_acc = _new_accum()
    sub_rows = {"locked": 0, "unlocked": 0}
    sub_first: dict[str, int | None] = {"locked": None, "unlocked": None}
    sub_last: dict[str, int | None] = {"locked": None, "unlocked": None}

    display_invalid_rows = 0
    duplicate_ts_rows = 0

    def bump(name: str) -> None:
        error_counts[name] = error_counts.get(name, 0) + 1

    for line in lines[1:]:
        rows_total += 1
        row = _parse_row(line, max_gap_s)
        for err in sorted(row["errors"]):
            bump(err)
        if "display_invalid" in row["errors"]:
            display_invalid_rows += 1
        if not row["ok"]:
            # An invalid row breaks the adjacency chain for all counters and is
            # never crossed by a delta.
            prev_c = {}
            prev_locked = None
            continue
        ts = row["fields"]["ts"]
        if ts in seen_ts_in_segment:
            bump("duplicate_key:ts")
            duplicate_ts_rows += 1
            prev_c = {}
            prev_locked = None
            continue
        cur_c = row["counters"]
        locked = (ts >= lock_screen_ts) if lock_known else None

        new_gen = False
        dt: int | None = None
        if prev_ts is not None:
            dt = ts - prev_ts
            if dt < 0:
                bump("time_reversal")
                new_gen = True
            elif dt == 0:
                bump("duplicate_key:ts")
                duplicate_ts_rows += 1
                prev_c = {}
                prev_locked = None
                continue
            else:
                if dt > max_gap_s:
                    bump("gap")
                for key, value in cur_c.items():
                    if key in prev_c and value < prev_c[key]:
                        bump(f"counter_rollback:{key}")
                        new_gen = True

        if new_gen:
            cur_seg = None
            seen_ts_in_segment = set()
            prev_c = {}
            prev_locked = None
        if cur_seg is None:
            cur_seg = {"index": len(segments), "rows": 0,
                       "first_ts": None, "last_ts": None}
            segments.append(cur_seg)
            seen_ts_in_segment = set()

        rows_valid += 1
        timestamps.append(ts)
        cur_seg["rows"] += 1
        cur_seg["first_ts"] = ts if cur_seg["first_ts"] is None else min(cur_seg["first_ts"], ts)
        cur_seg["last_ts"] = ts if cur_seg["last_ts"] is None else max(cur_seg["last_ts"], ts)
        seen_ts_in_segment.add(ts)
        if lock_known:
            side = "locked" if locked else "unlocked"
            sub_rows[side] += 1
            sub_first[side] = ts if sub_first[side] is None else min(sub_first[side], ts)
            sub_last[side] = ts if sub_last[side] is None else max(sub_last[side], ts)

        if (prev_ts is not None and not new_gen and dt is not None
                and 0 < dt <= max_gap_s):
            _accum_pair(full_acc, prev_c, cur_c)
            if lock_known and prev_locked is not None and prev_locked == locked:
                _accum_pair(locked_acc if locked else unlocked_acc, prev_c, cur_c)

        prev_c = cur_c
        prev_ts = ts
        prev_locked = locked

    counter_stats, changes_sum, wake_sum = _finish_accum(full_acc)

    seg_out = []
    for seg in segments:
        seg_out.append({
            "index": seg["index"],
            "rows": seg["rows"],
            "first_ts": seg["first_ts"],
            "last_ts": seg["last_ts"],
            "duration_s": (seg["last_ts"] - seg["first_ts"]) if (
                seg["first_ts"] is not None and seg["last_ts"] is not None) else 0,
        })

    def sub_stats(side: str, acc: dict[str, Any]) -> dict[str, Any]:
        cs, ch, wk = _finish_accum(acc)
        first = sub_first[side]
        last = sub_last[side]
        return {
            "rows": sub_rows[side],
            "first_ts": first,
            "last_ts": last,
            "duration_s": (last - first) if (first is not None and last is not None) else 0,
            "counter_stats": cs,
            "gpu_dcvs_changes_delta_sum": ch,
            "gpu_dcvs_wake_boosts_delta_sum": wk,
        }

    if lock_known:
        lock_screen: dict[str, Any] = {
            "state": "known",
            "start_ts": lock_screen_ts,
            "locked_rows": sub_rows["locked"],
            "unlocked_rows": sub_rows["unlocked"],
            "locked": sub_stats("locked", locked_acc),
            "unlocked": sub_stats("unlocked", unlocked_acc),
        }
    else:
        lock_screen = {
            "state": "unknown",
            "start_ts": None,
            "locked_rows": None,
            "unlocked_rows": None,
            "locked": None,
            "unlocked": None,
        }

    return {
        "schema": 1,
        "columns": len(COLUMNS),
        "header_ok": header_ok,
        "rows_total": rows_total,
        "rows_valid": rows_valid,
        "segments": len(seg_out),
        "segment_stats": seg_out,
        "span_s": (max(timestamps) - min(timestamps)) if timestamps else 0,
        "first_ts": min(timestamps) if timestamps else None,
        "last_ts": max(timestamps) if timestamps else None,
        "error_counts": dict(sorted(error_counts.items())),
        "display_invalid_rows": display_invalid_rows,
        "duplicate_ts_rows": duplicate_ts_rows,
        "counter_stats": counter_stats,
        "gpu_dcvs_changes_delta_sum": changes_sum,
        "gpu_dcvs_wake_boosts_delta_sum": wake_sum,
        "lock_screen": lock_screen,
    }


def parse_tsv_file(path: Path | str, max_gap_s: int = MAX_GAP_S,
                   lock_screen_ts: int | None = None) -> dict[str, Any]:
    return parse_tsv_text(Path(path).read_text(encoding="utf-8"),
                          max_gap_s=max_gap_s, lock_screen_ts=lock_screen_ts)


# ---------------------------------------------------------------------------
# Run metadata: isolated run-ID directory, monotonic + wall clocks per reading.
# Never records command lines, paths or device identifiers.
# ---------------------------------------------------------------------------
def validate_run_id(run_id: str) -> str:
    if not _RUN_ID_RE.match(run_id) or ".." in run_id:
        raise ParseError("run_id must match [A-Za-z0-9][A-Za-z0-9._-]{0,63}")
    return run_id


def create_run_dir(base: Path | str, run_id: str) -> Path:
    """Create a fresh per-run directory; never reuse or overwrite an existing run."""
    base_path = Path(base)
    run_dir = base_path / validate_run_id(run_id)
    run_dir.mkdir(parents=True, exist_ok=False)
    return run_dir


class RunRecorder:
    """Collects run start/end clocks, boot generation and per-reading error codes."""

    def __init__(self, run_id: str, boot_generation: int, wall_clock_fn=time.time):
        self.run_id = validate_run_id(run_id)
        if not isinstance(boot_generation, int) or boot_generation < 0:
            raise ParseError("boot_generation must be a non-negative integer")
        self.boot_generation = boot_generation
        self._wall_clock_fn = wall_clock_fn
        self.start_monotonic_ns = time.monotonic_ns()
        self.start_wall_utc = float(wall_clock_fn())
        self.end_monotonic_ns: int | None = None
        self.end_wall_utc: float | None = None
        self.readings: list[dict[str, Any]] = []

    def note_reading(self, name: str, error_code: int = 0,
                     monotonic_ns: int | None = None,
                     wall_utc: float | None = None) -> None:
        if not _FIELD_RE.match(name):
            raise ParseError("reading name must be a safe fixed label")
        if not isinstance(error_code, int):
            raise ParseError("error_code must be an integer")
        ts_ns = time.monotonic_ns() if monotonic_ns is None else int(monotonic_ns)
        if ts_ns < self.start_monotonic_ns:
            raise ParseError("reading monotonic clock precedes run start")
        self.readings.append({
            "name": name,
            "monotonic_ns": ts_ns,
            "wall_utc": float(wall_utc if wall_utc is not None else self._wall_clock_fn()),
            "error_code": int(error_code),
        })

    def finish(self) -> dict[str, Any]:
        self.end_monotonic_ns = time.monotonic_ns()
        self.end_wall_utc = float(self._wall_clock_fn())
        return self.to_dict()

    def to_dict(self) -> dict[str, Any]:
        end_m = self.end_monotonic_ns if self.end_monotonic_ns is not None else time.monotonic_ns()
        return {
            "schema": 1,
            "run_id": self.run_id,
            "boot_generation": self.boot_generation,
            "start_monotonic_ns": self.start_monotonic_ns,
            "end_monotonic_ns": end_m,
            "start_wall_utc": self.start_wall_utc,
            "end_wall_utc": self.end_wall_utc,
            "readings": list(self.readings),
            "errors": [
                {"name": r["name"], "monotonic_ns": r["monotonic_ns"],
                 "error_code": r["error_code"]}
                for r in self.readings if r["error_code"] != 0
            ],
        }


def write_json_exclusive(path: Path | str, payload: dict[str, Any]) -> None:
    """Write JSON without ever overwriting an existing file."""
    with open(Path(path), "x", encoding="utf-8") as handle:
        json.dump(payload, handle, indent=2, sort_keys=True)
        handle.write("\n")
