#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for R0 offline TSV parsing, synthetic regressions and run metadata."""
from __future__ import annotations

import importlib.util
import io
import json
import sys
import tempfile
import unittest
from contextlib import redirect_stdout
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
from dvfs_r0_tsv import (  # noqa: E402
    COLUMNS,
    ParseError,
    RunRecorder,
    create_run_dir,
    parse_tsv_text,
    write_json_exclusive,
)

CLUSTERS = "c0=3417600kHz(25%) c1=1670400kHz(0%) c2=3417600kHz(27%) thr=0 lp=0 gpuMaxOpp=13"
TSENS = "max=64.0C c0=62.1C c1=55.2C c2=64.0C gpu=50.0C nsp=50.8C thr=0 valid=1"
SLUMBER = ("mode=0 slumber=0 gx=1 entries=0 wakes=0 warm=0 cold=0 fail=0 "
           "last_sleep_ms=0 total_sleep_ms=0 last_wake_us=0 max_wake_us=0 cur_mhz=390")
MEMLAT = ("run=1 cfg=1 ver=0x10000(rc=0,st=0) tx=70 fail=0/0(rc=0,st=0) "
          "ddr=[2092000,547000,547000,768000]kHz llcc=[806000,300000,300000]kHz "
          "qos=[0,0,0] ddrMin=200000 qrc=0")
DP0 = ("extend on port=1 intf=4 hz=60 bpp=18 pclk=535680 frames=7 elapsedUs=125972 "
       "under=0 flush=0 pixels=1 dp(rdy=0x4001 st=0x80 p0te=0 ls(0)=77.00.01) "
       "pix(m=7085 n=35631 ok=1 wide=1)")
TYPEC = ("en=3 pmic=1 sent=1 rx=2184 op=0x15 ack=15 "
         "p0(v=1,o=1,m=1,pin=0,hpd=0,svid=0xff00,ext=0x00) "
         "p1(v=1,o=0,m=3,pin=4,hpd=1,svid=0xff00,ext=0x00)")
DISPLAY_OK = ("int_panel_mhz=89998;int_flips=70615;ext_hz=60;ext_panel_mhz=60000;"
              "ext_fetch=Yes;ext_swaps=1107;ext_underrun=No;ext_flips=1106;ext_cursor=856;")
DISPLAY_INVALID = ("int_panel_mhz==;int_flips==;ext_hz==;ext_panel_mhz==;ext_fetch==;"
                   "ext_swaps==;ext_underrun==;ext_flips==;ext_cursor==;")


def row(ts, *, clusters=CLUSTERS, tsens=TSENS, slumber=SLUMBER, memlat=MEMLAT,
        ec=4195, dp0=DP0, typec=TYPEC, gpu="X1EGpuSlumberEntries=0;X1EGpuDcvsBusyPct=0;"
        "X1EGpuOppIdx=2;X1EGpuDcvsWakeBoosts=4150;X1EGpuBwIdx=8;X1EGpuFreqMHz=390;"
        "X1EGpuSlumberWakes=0;X1EGpuDcvsChanges=30601;",
        display=DISPLAY_OK, ps=""):
    return "\t".join(str(x) for x in (
        ts, clusters, tsens, slumber, memlat, ec, dp0, typec, gpu, display, ps))


def gpu_line(changes, wake, busy=0, opp=2):
    return (f"X1EGpuSlumberEntries=0;X1EGpuDcvsBusyPct={busy};X1EGpuOppIdx={opp};"
            f"X1EGpuDcvsWakeBoosts={wake};X1EGpuBwIdx=8;X1EGpuFreqMHz=390;"
            "X1EGpuSlumberWakes=0;"
            f"X1EGpuDcvsChanges={changes};")


def tsv(*rows):
    return "\n".join(["\t".join(COLUMNS), *rows]) + "\n"


class TsvParserTests(unittest.TestCase):
    def test_s1_invalid_display_never_filled(self):
        text = tsv(
            row(100, display=DISPLAY_INVALID),
            row(101, display=DISPLAY_INVALID, ec=4196),
            row(102, display=DISPLAY_INVALID, ec=4197),
        )
        s = parse_tsv_text(text)
        self.assertEqual(s["rows_total"], 3)
        self.assertEqual(s["rows_valid"], 3)
        self.assertEqual(s["display_invalid_rows"], 3)
        self.assertGreaterEqual(s["error_counts"].get("display_invalid", 0), 3)
        self.assertGreaterEqual(s["error_counts"].get("empty_value:display:int_flips", 0), 1)
        # No display counter is ever emitted from invalid display fields.
        for key in s["counter_stats"]:
            self.assertFalse(key.startswith("display."))
        # Nothing in output fills display counters with zeros.
        self.assertNotIn("display.int_flips", s["counter_stats"])
        self.assertNotIn("display.ext_swaps", s["counter_stats"])

    def test_s2_explicit_lock_screen_input_not_ps(self):
        ws = " 162 11.5 /System/Library/WindowServer"
        lock = " 165 3.3 /System/CoreServices/loginwindow.app/Contents/MacOS/loginwindow"
        text = tsv(
            row(200, gpu=gpu_line(100, 10), ps=ws),
            row(201, gpu=gpu_line(101, 10), ps=ws),
            row(202, gpu=gpu_line(101, 11), ps=lock),
            row(203, gpu=gpu_line(103, 13), ps=lock),
            row(204, gpu=gpu_line(105, 14), ps=ws),
        )
        # Without an explicit lock time, ps loginwindow is never used to infer
        # lock-screen state, and process names are not retained in output.
        unknown = parse_tsv_text(text)
        self.assertEqual(unknown["lock_screen"]["state"], "unknown")
        self.assertIsNone(unknown["lock_screen"]["start_ts"])
        self.assertIsNone(unknown["lock_screen"]["locked"])
        self.assertEqual(unknown["segments"], 1)
        blob = json.dumps(unknown)
        self.assertNotIn("WindowServer", blob)
        self.assertNotIn("loginwindow", blob)
        # Explicit lock time splits only sub-segment statistics; the full-window
        # delta crosses it and lock does not start a new generation/segment.
        known = parse_tsv_text(text, lock_screen_ts=202)
        self.assertEqual(known["segments"], 1)
        self.assertEqual(known["lock_screen"]["state"], "known")
        self.assertEqual(known["lock_screen"]["start_ts"], 202)
        self.assertEqual(known["lock_screen"]["locked_rows"], 3)
        self.assertEqual(known["lock_screen"]["unlocked_rows"], 2)
        full = known["counter_stats"]
        self.assertEqual(full["gpu.X1EGpuDcvsChanges"]["sum_delta"], 5)
        self.assertEqual(full["gpu.X1EGpuDcvsWakeBoosts"]["sum_delta"], 4)
        self.assertEqual(full["gpu.X1EGpuDcvsChanges"]["n"], 4)
        locked = known["lock_screen"]["locked"]
        unlocked = known["lock_screen"]["unlocked"]
        self.assertEqual(locked["counter_stats"]["gpu.X1EGpuDcvsChanges"]["sum_delta"], 4)
        self.assertEqual(locked["counter_stats"]["gpu.X1EGpuDcvsWakeBoosts"]["sum_delta"], 3)
        self.assertEqual(unlocked["counter_stats"]["gpu.X1EGpuDcvsChanges"]["sum_delta"], 1)
        self.assertEqual(unlocked["counter_stats"]["gpu.X1EGpuDcvsWakeBoosts"]["sum_delta"], 0)
        self.assertEqual(locked["gpu_dcvs_changes_delta_sum"], 4)
        self.assertEqual(unlocked["gpu_dcvs_changes_delta_sum"], 1)
        # The lock-crossing pair is in full-window only, not in either sub-segment.
        self.assertEqual(locked["counter_stats"]["gpu.X1EGpuDcvsChanges"]["n"], 2)
        self.assertEqual(unlocked["counter_stats"]["gpu.X1EGpuDcvsChanges"]["n"], 1)

    def test_invalid_rows_and_duplicate_keys_break_deltas(self):
        dup_gpu = ("X1EGpuSlumberEntries=0;X1EGpuDcvsBusyPct=0;X1EGpuOppIdx=2;"
                   "X1EGpuDcvsWakeBoosts=5;X1EGpuBwIdx=8;X1EGpuFreqMHz=390;"
                   "X1EGpuSlumberWakes=0;X1EGpuDcvsChanges=20;X1EGpuDcvsChanges=21;")
        text = tsv(
            row(500, gpu=gpu_line(10, 1)),
            "\t".join(["501"] + ["x"] * 9),  # bad column count
            row(502, gpu=gpu_line(15, 2)),
            row(503, gpu=gpu_line(17, 4)),
            row(600, gpu=gpu_line(30, 5)),
            row(601, gpu=dup_gpu),
            row(602, gpu=gpu_line(40, 9)),
            row(603, gpu=gpu_line(42, 11)),
        )
        s = parse_tsv_text(text)
        ec = s["error_counts"]
        self.assertEqual(ec.get("bad_column_count"), 1)
        self.assertGreaterEqual(ec.get("duplicate_key:gpu:X1EGpuDcvsChanges", 0), 1)
        # 500->502 spans an invalid row: excluded. 502->503 (+2/+2) counted.
        # 600->601/601->602 use the duplicate-key row: excluded. 602->603 (+2/+2).
        self.assertEqual(s["gpu_dcvs_changes_delta_sum"], 4)
        self.assertEqual(s["gpu_dcvs_wake_boosts_delta_sum"], 4)
        self.assertEqual(s["counter_stats"]["gpu.X1EGpuDcvsChanges"]["n"], 2)

    def test_missing_counter_not_zero_filled(self):
        gpu_missing_wake = ("X1EGpuSlumberEntries=0;X1EGpuDcvsBusyPct=0;X1EGpuOppIdx=2;"
                            "X1EGpuBwIdx=8;X1EGpuFreqMHz=390;X1EGpuSlumberWakes=0;"
                            "X1EGpuDcvsChanges=12;")
        text = tsv(
            row(700, gpu=gpu_line(10, 2)),
            row(701, gpu=gpu_missing_wake),
            row(702, gpu=gpu_line(15, 5)),
            row(703, gpu=gpu_line(17, 6)),
        )
        s = parse_tsv_text(text)
        changes = s["counter_stats"]["gpu.X1EGpuDcvsChanges"]
        wake = s["counter_stats"]["gpu.X1EGpuDcvsWakeBoosts"]
        # Missing wake on 701 is neither zero-filled nor crossed: only 702->703.
        self.assertEqual(changes["sum_delta"], 7)
        self.assertEqual(changes["n"], 3)
        self.assertEqual(wake["sum_delta"], 1)
        self.assertEqual(wake["n"], 1)

    def test_duplicate_timestamp_breaks_chain(self):
        text = tsv(
            row(800, gpu=gpu_line(10, 1)),
            row(801, gpu=gpu_line(11, 2)),
            row(801, gpu=gpu_line(50, 9)),
            row(802, gpu=gpu_line(12, 3)),
        )
        s = parse_tsv_text(text)
        self.assertEqual(s["duplicate_ts_rows"], 1)
        self.assertEqual(s["error_counts"].get("duplicate_key:ts"), 1)
        # Only 800->801 is counted; duplicate row and 801->802 cross are excluded.
        self.assertEqual(s["gpu_dcvs_changes_delta_sum"], 1)
        self.assertEqual(s["gpu_dcvs_wake_boosts_delta_sum"], 1)
        self.assertEqual(s["counter_stats"]["gpu.X1EGpuDcvsChanges"]["n"], 1)

    def test_s3_wakeboost_regression(self):
        # S3 pattern: busy reads all zero while WakeBoosts +8 and Changes +16.
        text = tsv(
            row(300, gpu=gpu_line(30601, 4150, busy=0), display=DISPLAY_OK),
            row(301, gpu=gpu_line(30609, 4154, busy=0), display=DISPLAY_OK),
            row(302, gpu=gpu_line(30617, 4158, busy=0), display=DISPLAY_OK),
        )
        s = parse_tsv_text(text)
        self.assertEqual(s["gpu_dcvs_changes_delta_sum"], 16)
        self.assertEqual(s["gpu_dcvs_wake_boosts_delta_sum"], 8)
        self.assertEqual(s["counter_stats"]["gpu.X1EGpuDcvsChanges"]["sum_delta"], 16)
        self.assertEqual(s["counter_stats"]["gpu.X1EGpuDcvsChanges"]["n"], 2)
        self.assertEqual(s["counter_stats"]["gpu.X1EGpuDcvsWakeBoosts"]["sum_delta"], 8)
        self.assertEqual(s["segments"], 1)
        # Counter delta per-row samples only on same-generation adjacent rows.
        self.assertEqual(set(s["error_counts"]), {"empty:ps"})
        self.assertEqual(s["lock_screen"]["state"], "unknown")

    def test_field_error_flags_and_no_delta_across_errors(self):
        # empty value, duplicate key, non-integer, bad column count, gap, reversal.
        dup_clusters = ("c0=3417600kHz(25%) c0=3417600kHz(30%) c1=1670400kHz(0%) "
                        "c2=3417600kHz(27%)")
        text = "\n".join([
            "\t".join(COLUMNS),
            row(400, gpu=gpu_line(10, 1)),
            row(401, clusters=dup_clusters, ec="not-an-int", gpu=gpu_line(11, 2)),
            row(402, gpu=gpu_line(12, 3), tsens="max=60.0C c0=60.0C thr=0 valid=1"),
            # gap of 5 s -> no delta; counter changes must not be counted
            row(407, gpu=gpu_line(20, 6)),
            # time reversal -> new segment, no delta
            row(405, gpu=gpu_line(19, 5)),
            # bad column count (10 columns)
            "\t".join(["406"] + ["x"] * 9),
            # duplicate ts in segment
            row(408, gpu=gpu_line(30, 8)),
            row(408, gpu=gpu_line(31, 9)),
        ]) + "\n"
        s = parse_tsv_text(text)
        ec = s["error_counts"]
        self.assertEqual(ec.get("duplicate_key:clusters:c0"), 1)
        self.assertEqual(ec.get("non_integer:ec_fan"), 1)
        self.assertEqual(ec.get("gap"), 2)
        self.assertEqual(ec.get("time_reversal"), 1)
        self.assertEqual(ec.get("bad_column_count"), 1)
        self.assertEqual(ec.get("duplicate_key:ts"), 1)
        # Deltas from 400->401 and 401->402 are valid (+2 changes, +2 wake);
        # gap/reversal/duplicate-ts pairs are excluded.
        self.assertEqual(s["gpu_dcvs_changes_delta_sum"], 2)
        self.assertEqual(s["gpu_dcvs_wake_boosts_delta_sum"], 2)
        self.assertEqual(s["duplicate_ts_rows"], 1)

    def test_counter_rollback_and_empty_ts(self):
        text = tsv(
            row(500, gpu=gpu_line(100, 50)),
            row(501, gpu=gpu_line(99, 49)),  # both counters roll back
            row(502, gpu=gpu_line(101, 51)),
        )
        s = parse_tsv_text(text)
        self.assertGreaterEqual(s["error_counts"].get("counter_rollback:gpu.X1EGpuDcvsChanges", 0), 1)
        self.assertGreaterEqual(s["error_counts"].get("counter_rollback:gpu.X1EGpuDcvsWakeBoosts", 0), 1)
        # Only 501->502 pair is same-generation adjacent (+2 changes, +2 wake).
        self.assertEqual(s["gpu_dcvs_changes_delta_sum"], 2)
        self.assertEqual(s["gpu_dcvs_wake_boosts_delta_sum"], 2)

        with self.assertRaises(ParseError):
            parse_tsv_text("ts\tbad\n")
        with self.assertRaises(ParseError):
            parse_tsv_text("")

        s2 = parse_tsv_text(tsv(row(600, ps=""), row(601, tsens="max= thr=0 valid=1")))
        # Empty ps is flagged as an empty field; empty tsens values are flagged too.
        self.assertGreaterEqual(s2["error_counts"].get("empty:ps", 0), 1)
        self.assertGreaterEqual(s2["error_counts"].get("empty_value:tsens:max", 0), 1)


class RunMetadataTests(unittest.TestCase):
    def test_run_dir_never_overwrites(self):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            d = create_run_dir(base, "r0-20261225-a")
            self.assertTrue(d.is_dir())
            with self.assertRaises(FileExistsError):
                create_run_dir(base, "r0-20261225-a")
            for bad in ("../escape", "a/b", "", ".hidden", "bad id"):
                with self.assertRaises(ParseError):
                    create_run_dir(base, bad)

    def test_recorder_fields_and_errors(self):
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            run_dir = create_run_dir(base, "run67")
            rec = RunRecorder("run67", 3)
            rec.note_reading("cpu_sample", 0, monotonic_ns=rec.start_monotonic_ns + 5,
                             wall_utc=rec.start_wall_utc + 0.1)
            rec.note_reading("tsens_sample", -5, monotonic_ns=rec.start_monotonic_ns + 6,
                             wall_utc=rec.start_wall_utc + 0.2)
            with self.assertRaises(ParseError):
                rec.note_reading("bad/name", 0)
            with self.assertRaises(ParseError):
                rec.note_reading("ok", 0, monotonic_ns=rec.start_monotonic_ns - 1)
            meta = rec.finish()
            self.assertEqual(meta["run_id"], "run67")
            self.assertEqual(meta["boot_generation"], 3)
            self.assertGreaterEqual(meta["end_monotonic_ns"], meta["start_monotonic_ns"])
            self.assertGreaterEqual(meta["end_wall_utc"], meta["start_wall_utc"])
            self.assertEqual(len(meta["readings"]), 2)
            self.assertEqual(len(meta["errors"]), 1)
            self.assertEqual(meta["errors"][0]["name"], "tsens_sample")
            self.assertEqual(meta["errors"][0]["error_code"], -5)
            out = run_dir / "meta.json"
            write_json_exclusive(out, meta)
            with self.assertRaises(FileExistsError):
                write_json_exclusive(out, meta)
            # No paths, command lines or device labels in metadata.
            blob = json.dumps(meta)
            self.assertNotIn(str(base), blob)
            self.assertNotIn("cmd", blob.lower())

    def test_cli_exclusive_output_and_anonymous(self):
        spec = importlib.util.spec_from_file_location("dvfs_r0_parse", HERE / "dvfs-r0-parse.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            tsv_path = base / "in.tsv"
            tsv_path.write_text(tsv(
                row(700, gpu=gpu_line(10, 1), ps=" 1 2.0 /System/WindowServer"),
                row(701, gpu=gpu_line(11, 2), ps=" 1 2.0 /System/WindowServer"),
            ))
            out_path = base / "out.json"
            buf = io.StringIO()
            with redirect_stdout(buf):
                rc = mod.main(["--tsv", str(tsv_path), "--out", str(out_path)])
            self.assertEqual(rc, 0)
            data = json.loads(out_path.read_text())
            self.assertEqual(data["runs"][0]["gpu_dcvs_changes_delta_sum"], 1)
            self.assertNotIn(str(base), out_path.read_text())
            self.assertNotIn("WindowServer", out_path.read_text())
            # Existing output must not be overwritten.
            before = out_path.read_text()
            rc2 = mod.main(["--tsv", str(tsv_path), "--out", str(out_path)])
            self.assertEqual(rc2, 3)
            self.assertEqual(out_path.read_text(), before)


    def test_cli_explicit_lock_screen_time(self):
        spec = importlib.util.spec_from_file_location("dvfs_r0_parse_lock", HERE / "dvfs-r0-parse.py")
        mod = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(mod)
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            tsv_path = base / "in.tsv"
            tsv_path.write_text(tsv(
                row(1798156930, gpu=gpu_line(10, 1)),
                row(1798156931, gpu=gpu_line(11, 2)),
                row(1798156933, gpu=gpu_line(13, 3)),
                row(1798156934, gpu=gpu_line(14, 4)),
            ))
            out_path = base / "out.json"
            rc = mod.main([
                "--tsv", str(tsv_path),
                "--lock-screen-time", "0=2026-12-25T08:02:13+08:00",
                "--out", str(out_path),
            ])
            self.assertEqual(rc, 0)
            data = json.loads(out_path.read_text())
            run = data["runs"][0]
            self.assertEqual(run["lock_screen"]["state"], "known")
            self.assertEqual(run["lock_screen"]["start_ts"], 1798156933)
            self.assertEqual(run["segments"], 1)
            self.assertEqual(run["gpu_dcvs_changes_delta_sum"], 4)
            self.assertEqual(run["gpu_dcvs_wake_boosts_delta_sum"], 3)
            # Without an explicit time the lock state stays unknown.
            out2 = base / "out2.json"
            rc2 = mod.main(["--tsv", str(tsv_path), "--out", str(out2)])
            self.assertEqual(rc2, 0)
            self.assertEqual(json.loads(out2.read_text())["runs"][0]["lock_screen"]["state"],
                             "unknown")
            # Naive wall time without an explicit offset is rejected.
            rc3 = mod.main(["--tsv", str(tsv_path),
                            "--lock-screen-time", "2026-12-25T08:02:13",
                            "--out", str(base / "out3.json")])
            self.assertEqual(rc3, 2)

    def test_invalid_lock_screen_input_type(self):
        text = tsv(row(900))
        with self.assertRaises(ParseError):
            parse_tsv_text(text, lock_screen_ts=True)
        with self.assertRaises(ParseError):
            parse_tsv_text(text, lock_screen_ts="900")  # type: ignore[arg-type]

if __name__ == "__main__":
    unittest.main()
