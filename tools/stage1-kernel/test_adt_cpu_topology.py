#!/usr/bin/env python3
"""Unit tests for build_x1e_adt.py --cpu-topology {8p4e,12p}.

Verifies:
  1. Default (8p4e) is byte-for-byte identical to explicit --cpu-topology 8p4e
     and matches the upstream baseline SHA-256 identically across all SoC profiles
     (x1e80100-83ed, x1e-78-100-16g, x1p-64-100-16g).
  2. --cpu-topology 12p marks all 3 clusters / 12 cores cluster-type == 'P' (0x50)
     and differs from 8p4e ONLY in the 4 cluster-type bytes of cpu8..cpu11 across
     both 12-core profiles (x1e80100-83ed 32 GiB and x1e-78-100-16g 16 GiB).
  3. --display-gamut sRGB, 8192 B CHRP NVRAM (nvram/common/free + Adler-32),
     per-profile dram-base/dram-size, and /chosen/memory-map/GpuAddon remain 100%
     intact across both topology modes.
  4. Safety guardrails reject unsafe ecore_count < 2 in default 8p4e mode, reject
     12p on 10-core X1P, reject unknown topology names, reject combining
     --cpu-topology 12p with non-zero --ecore-count, and reject windows exceeding
     the 16 GiB profile's 14 GiB high DRAM span.
"""
import hashlib
import importlib.util
import os
import struct
import subprocess
import sys
import tempfile
import unittest.mock as mock
import zlib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/stage1-kernel/build_x1e_adt.py"
VERIFY = ROOT / "tools/stage1-kernel/verify_stage1.py"

TEST_ENV = {
    "X1E_SERIAL": "C02TEST00001",
    "X1E_MLB": "C0200000000TEST01",
    "X1E_ECID": "0x0011223344556677",
    "X1E_MAC_PREFIX": "02:11:22:33",
    "X1E_ROOT_UUID": "11111111-2222-3333-4444-555555555555",
    "X1E_BOOT_UUID": "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE",
}

BASELINE_SHA256 = {
    "x1e80100-83ed": {
        "bare": "d3a159fc69316e6fecaff11f6e8415d2cca51febb6bf85f468359f7f5e028635",
        "kc11": "24fdd3a53643076fdb73bfc0f9faa71b147f022a7568b7d4859b4c972262087e",
    },
    "x1e-78-100-16g": {
        "bare": "7ae67643c3021fa3968f91b3a609fe0f24a34510a70207fa0f3f3128e7ad3c68",
        "kc11": "4d5a04d611787ca17802a0e7d91a5573a1a99cdb9ab1299fd135483f32fdcbe1",
    },
    "x1p-64-100-16g": {
        "bare": "9f7654762d8f5d717364c620fa7b1216a2b979353664800e785b37cf0fa7a167",
        "kc11": "27ea4dfce75427bb44753199ee8845ce985c9e815d57f7f2020ad4dc4dcf1b3b",
    },
}


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


def _check_nvram_and_gamut_and_addon(parsed: dict, expect_addon: bool = True,
                                     expect_dram_base: int = 0x880000000,
                                     expect_dram_size: int = 0x780000000) -> None:
    chosen = parsed["children"]["chosen"]["props"]
    assert struct.unpack("<Q", chosen["dram-base"])[0] == expect_dram_base
    assert struct.unpack("<Q", chosen["dram-size"])[0] == expect_dram_size
    bank_size = struct.unpack("<I", chosen["nvram-bank-size"])[0]
    nvram = chosen["nvram-proxy-data"]
    assert bank_size == 8192 and len(nvram) == 8192, f"Bad NVRAM size: {bank_size}/{len(nvram)}"
    assert struct.unpack_from("<I", nvram, 16)[0] == zlib.adler32(nvram[20:]), "Bad NVRAM Adler-32"
    assert nvram[4:9] == b"nvram", "Missing CHRP nvram header"
    assert nvram[36:42] == b"common", "Missing CHRP common partition"
    assert nvram[2100:2104] == b"free", "Missing CHRP free partition"

    product = parsed["children"]["product"]["props"]
    assert product.get("artwork-display-gamut") == b"sRGB\0", f"Gamut regression: {product.get('artwork-display-gamut')}"

    memmap = parsed["children"]["chosen"]["children"]["memory-map"]["props"]
    assert memmap.get("TrustCache") == b"\0" * 16
    assert "RAMDisk" not in memmap
    if expect_addon:
        assert memmap.get("GpuAddon") == b"\0" * 16


def main() -> None:
    adt_mod = _load_module("build_x1e_adt", SCRIPT)
    verify_mod = _load_module("verify_stage1", VERIFY)
    assert set(BASELINE_SHA256) == set(adt_mod.SOC_PROFILES), "Test matrix must cover every SOC_PROFILES entry"

    with tempfile.TemporaryDirectory() as td:
        env_file = Path(td) / "machine.env"
        env_file.write_text("\n".join(f"{k}={v}" for k, v in TEST_ENV.items()) + "\n")
        clean_env = {k: v for k, v in os.environ.items() if not k.startswith("X1E_")}
        clean_env.update(TEST_ENV)
        clean_env["X1E_MACHINE_ENV"] = str(env_file)

        # 1. Byte-for-byte zero regression across EVERY SoC profile (default == explicit 8p4e == upstream baseline)
        fixed_seed = bytes(range(256))
        with mock.patch.dict(os.environ, clean_env, clear=True), \
             mock.patch.object(adt_mod.os, "urandom", return_value=fixed_seed):
            assert adt_mod.build_adt() == adt_mod.build_adt(cpu_topology="8p4e")
            assert hashlib.sha256(adt_mod.build_adt()).hexdigest() == BASELINE_SHA256["x1e80100-83ed"]["bare"]

            for soc_name, prof in sorted(adt_mod.SOC_PROFILES.items()):
                raw_bare_def = adt_mod.build_adt(
                    ecore_count=prof["ecore_count"], dram_base=prof["dram_base"],
                    dram_size=prof["dram_size"], mpidrs=prof["mpidrs"],
                )
                raw_bare_8p4e = adt_mod.build_adt(
                    ecore_count=prof["ecore_count"], dram_base=prof["dram_base"],
                    dram_size=prof["dram_size"], mpidrs=prof["mpidrs"], cpu_topology="8p4e",
                )
                assert raw_bare_def == raw_bare_8p4e, f"{soc_name}: bare default != 8p4e"
                assert hashlib.sha256(raw_bare_def).hexdigest() == BASELINE_SHA256[soc_name]["bare"], (
                    f"{soc_name}: bare SHA-256 drifted from upstream baseline"
                )

                raw_kc_def = adt_mod.build_adt(
                    window_gib=8, for_kc=True, lp_sip0=0x802, include_ramdisk=False,
                    include_addon=True, display_gamut="sRGB", identity="Mac17,11",
                    ecore_count=prof["ecore_count"], dram_base=prof["dram_base"],
                    dram_size=prof["dram_size"], mpidrs=prof["mpidrs"],
                )
                raw_kc_8p4e = adt_mod.build_adt(
                    window_gib=8, for_kc=True, lp_sip0=0x802, include_ramdisk=False,
                    include_addon=True, display_gamut="sRGB", identity="Mac17,11",
                    ecore_count=prof["ecore_count"], dram_base=prof["dram_base"],
                    dram_size=prof["dram_size"], mpidrs=prof["mpidrs"], cpu_topology="8p4e",
                )
                assert raw_kc_def == raw_kc_8p4e, f"{soc_name}: KC default != 8p4e"
                assert hashlib.sha256(raw_kc_def).hexdigest() == BASELINE_SHA256[soc_name]["kc11"], (
                    f"{soc_name}: KC Mac17,11 SHA-256 drifted from upstream baseline"
                )

                if len(prof["mpidrs"]) == 12:
                    raw_kc_12p = adt_mod.build_adt(
                        window_gib=8, for_kc=True, lp_sip0=0x802, include_ramdisk=False,
                        include_addon=True, display_gamut="sRGB", identity="Mac17,11",
                        ecore_count=prof["ecore_count"], dram_base=prof["dram_base"],
                        dram_size=prof["dram_size"], mpidrs=prof["mpidrs"], cpu_topology="12p",
                    )
                    assert len(raw_kc_12p) == len(raw_kc_8p4e), f"{soc_name}: 12p length mismatch"
                    diffs = [(i, a, b) for i, (a, b) in enumerate(zip(raw_kc_8p4e, raw_kc_12p)) if a != b]
                    assert len(diffs) == 4, f"{soc_name}: expected 4 differing bytes, got {len(diffs)}"
                    for _, a, b in diffs:
                        assert a == ord("E") and b == ord("P"), f"{soc_name}: unexpected diff {a:#x}->{b:#x}"

                    # 2. Structural verification of parsed 8p4e & 12p ADTs
                    parsed_8p4e = verify_mod.parse_adt(raw_kc_8p4e)
                    parsed_12p = verify_mod.parse_adt(raw_kc_12p)
                    _check_nvram_and_gamut_and_addon(
                        parsed_8p4e, expect_addon=True,
                        expect_dram_base=prof["dram_base"], expect_dram_size=prof["dram_size"],
                    )
                    _check_nvram_and_gamut_and_addon(
                        parsed_12p, expect_addon=True,
                        expect_dram_base=prof["dram_base"], expect_dram_size=prof["dram_size"],
                    )

                    cpus_8p4e = parsed_8p4e["children"]["cpus"]["children"]
                    cpus_12p = parsed_12p["children"]["cpus"]["children"]
                    assert len(cpus_8p4e) == 12 and len(cpus_12p) == 12
                    for idx, mpidr in enumerate(prof["mpidrs"]):
                        c8 = cpus_8p4e[f"cpu{idx}"]["props"]
                        c12 = cpus_12p[f"cpu{idx}"]["props"]
                        want_8 = ord("P") if idx < 8 else ord("E")
                        assert struct.unpack("<I", c8["cluster-type"])[0] == want_8
                        assert struct.unpack("<I", c12["cluster-type"])[0] == ord("P")
                        assert struct.unpack("<I", c12["reg"])[0] == mpidr
                        assert c12["compatible"] == b"qcom,oryon\0"
                        assert struct.unpack("<I", c12["timebase-frequency"])[0] == 19200000
                        assert c12["state"] == (b"running\0" if idx == 0 else b"waiting\0")

        # 3. CLI end-to-end checks for both 12-core profiles (x1e80100-83ed and x1e-78-100-16g)
        common_args = [
            sys.executable, str(SCRIPT),
            "--for-kc", "--no-ramdisk", "--addon", "--window-gib", "8",
            "--lp-sip0", "0x802", "--identity", "Mac17,11", "--display-gamut", "sRGB",
        ]
        for soc_name in ("x1e80100-83ed", "x1e-78-100-16g"):
            prof = adt_mod.SOC_PROFILES[soc_name]
            soc_flag = [] if soc_name == adt_mod.DEFAULT_SOC else ["--soc", soc_name]
            out_8p4e = Path(td) / f"adt-{soc_name}-8p4e.adt"
            out_12p = Path(td) / f"adt-{soc_name}-12p.adt"

            r8 = subprocess.run([*common_args, *soc_flag, "--output", str(out_8p4e)],
                                env=clean_env, capture_output=True, text=True)
            assert r8.returncode == 0, f"{soc_name} default CLI failed: {r8.stderr}"
            assert f"soc={soc_name}" in r8.stdout and "topo=8p4e" in r8.stdout and "ecores=4" in r8.stdout
            verify_mod.check_adt(out_8p4e)
            _check_nvram_and_gamut_and_addon(
                verify_mod.parse_adt(out_8p4e.read_bytes()), expect_addon=True,
                expect_dram_base=prof["dram_base"], expect_dram_size=prof["dram_size"],
            )

            r12 = subprocess.run([*common_args, *soc_flag, "--cpu-topology", "12p", "--output", str(out_12p)],
                                 env=clean_env, capture_output=True, text=True)
            assert r12.returncode == 0, f"{soc_name} 12p CLI failed: {r12.stderr}"
            assert f"soc={soc_name}" in r12.stdout and "topo=12p" in r12.stdout and "ecores=0" in r12.stdout
            verify_mod.check_adt(out_12p)
            p12 = verify_mod.parse_adt(out_12p.read_bytes())
            _check_nvram_and_gamut_and_addon(
                p12, expect_addon=True,
                expect_dram_base=prof["dram_base"], expect_dram_size=prof["dram_size"],
            )
            for idx in range(12):
                assert struct.unpack("<I", p12["children"]["cpus"]["children"][f"cpu{idx}"]["props"]["cluster-type"])[0] == ord("P")

            # Conflicting CLI flags (--cpu-topology 12p --ecore-count 4) must fail cleanly
            r_bad = subprocess.run([*common_args, *soc_flag, "--cpu-topology", "12p", "--ecore-count", "4",
                                    "--output", str(Path(td) / f"bad-{soc_name}.adt")],
                                   env=clean_env, capture_output=True, text=True)
            assert r_bad.returncode != 0

        # 16 GiB profile window overflow guardrail still triggers under --cpu-topology 12p
        r_win_over = subprocess.run(
            [sys.executable, str(SCRIPT), "--soc", "x1e-78-100-16g", "--cpu-topology", "12p",
             "--window-gib", "16", "--output", str(Path(td) / "bad-16g-win.adt")],
            env=clean_env, capture_output=True, text=True,
        )
        assert r_win_over.returncode != 0

        # 10-core X1P profile rejects --cpu-topology 12p via CLI
        r_x1p_12p = subprocess.run(
            [*common_args, "--soc", "x1p-64-100-16g", "--cpu-topology", "12p",
             "--output", str(Path(td) / "bad-x1p-12p.adt")],
            env=clean_env, capture_output=True, text=True,
        )
        assert r_x1p_12p.returncode != 0

        # 4. Guardrails preserved in Python API
        with mock.patch.dict(os.environ, clean_env, clear=True):
            for bad_ecore in (0, 1):
                try:
                    adt_mod.build_adt(ecore_count=bad_ecore, cpu_topology="8p4e")
                    raise AssertionError(f"Expected ValueError for 8p4e ecore_count={bad_ecore}")
                except ValueError:
                    pass
                try:
                    prof16 = adt_mod.SOC_PROFILES["x1e-78-100-16g"]
                    adt_mod.build_adt(
                        ecore_count=bad_ecore, dram_base=prof16["dram_base"],
                        dram_size=prof16["dram_size"], mpidrs=prof16["mpidrs"], cpu_topology="8p4e",
                    )
                    raise AssertionError(f"Expected ValueError for x1e-78-100-16g 8p4e ecore_count={bad_ecore}")
                except ValueError:
                    pass

            try:
                adt_mod.build_adt(mpidrs=adt_mod.SOC_PROFILES["x1p-64-100-16g"]["mpidrs"], cpu_topology="12p")
                raise AssertionError("Expected ValueError for 12p on 10-core X1P")
            except ValueError:
                pass

            try:
                adt_mod.build_adt(cpu_topology="invalid")
                raise AssertionError("Expected ValueError for unsupported cpu_topology")
            except ValueError:
                pass

    print("test_adt_cpu_topology: ALL PASSED")


if __name__ == "__main__":
    main()
