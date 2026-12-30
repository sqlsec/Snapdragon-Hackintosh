#!/usr/bin/env python3
"""Unit tests for build_x1e_adt.py unified MAC, 20-byte product-id, and opt-in security profiles.

Verifies:
  1. Default build unifies /chosen/mac-address-en0 == /chosen/mac-address-wifi0
     (deterministic LAA prefix:00:01) while keeping mac-address-bluetooth0 independent (:00:03)
     and leaving serial/MLB/ECID/boot-uuid/root-uuid/NVRAM completely unchanged.
  2. Optional X1E_WIFI_HW_MAC (env / machine.env) and CLI --wifi-hw-mac override both
     mac-address-en0 and mac-address-wifi0 with a validated 6-byte unicast MAC.
  3. Invalid MAC inputs (malformed, wrong length, all-zero, multicast, broadcast) are
     strictly rejected in both Python API and CLI.
  4. Default --adt-security-profile dev preserves all 6 boot-verified safe defaults
     (debug-enabled=1, production/security-mode/mix-n-match=0).
  5. Opt-in --adt-security-profile prod-fuses (and --adt-prod-fuses) flips ONLY the 4
     AP fuse properties (0 -> 1); --adt-security-profile prod-all flips all 6 properties
     (debug-enabled: 1 -> 0, others: 0 -> 1); conflicting flags fail cleanly.
  6. All --identity presets emit a valid 20-byte /product/product-id (with exact 26C62
     bytes for Mac17,11 and Mac16,1), never emit /defaults/ean-storage-present or
     /chosen/unique-device-id, and keep Mac17,11 ADT output byte-for-byte locked.
  7. Missing X1E_WIFI_HW_MAC emits an explicit one-time LAA fallback warning on stderr
     without leaking secrets/MACs, and --require-wifi-hw-mac / X1E_REQUIRE_WIFI_HW_MAC=1
     accepts valid non-LAA unicast hardware MACs while rejecting missing/LAA/multicast/
     all-zero/malformed MACs.
"""
import contextlib
import hashlib
import importlib.util
import io
import os
import struct
import subprocess
import sys
import tempfile
import unittest.mock as mock
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
SCRIPT = ROOT / "tools/stage1-kernel/build_x1e_adt.py"
VERIFY = ROOT / "tools/stage1-kernel/verify_stage1.py"

BASE_ENV = {
    "X1E_SERIAL": "C02TEST00001",
    "X1E_MLB": "C0200000000TEST01",
    "X1E_ECID": "0x0011223344556677",
    "X1E_MAC_PREFIX": "02:11:22:33",
    "X1E_ROOT_UUID": "11111111-2222-3333-4444-555555555555",
    "X1E_BOOT_UUID": "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE",
}

SEC_KEYS = (
    "debug-enabled",
    "certificate-production-status",
    "effective-production-status-ap",
    "certificate-security-mode",
    "effective-security-mode-ap",
    "mix-n-match-prevention-status",
)

# Official 26C62 IPSW 20-byte /product/product-id constants
EXPECTED_PRODUCT_IDS = {
    "Mac17,11": bytes.fromhex("d7d8c529da92e037b5c4ef4d7b51765b657f1de5"),
    "Mac16,1": bytes.fromhex("dce55e3a09f3162652f76f44f152f91ead498cf1"),
}

# Golden SHA-256 hashes for Mac17,11 ADT with BASE_ENV + fixed_seed.
# Guarantees all-preset 20B /product/product-id and MAC guardrails preserve Mac17,11 ADT bytes.
GOLDEN_MAC17_11_SHA256 = {
    ("dev", ""): "b7aaa4d8c56331c063ee2393ee491f65189f9a6aaae70c7ccd280041cf16b278",
    ("prod-fuses", ""): "287d8e3f6a10f2ba6d8c9b9f50ca37e57e763f4f9799517503d014f3aa41f28e",
    ("prod-all", ""): "7e1871bc819f2d51f1f40a84dd924636a1c16954c0a55ed41afee0e22645c542",
    ("dev", "c8:12:34:56:78:9a"): "ef45ee1efa9130badacd864cbfade4e5be350955ac7439487f9b7fd3269647bb",
    ("prod-fuses", "c8:12:34:56:78:9a"): "738e03f443c2fb24cd20e4647a29efa210c1164b900bb0db89acb6cb2486543f",
}


def _load_module(name: str, path: Path):
    spec = importlib.util.spec_from_file_location(name, path)
    mod = importlib.util.module_from_spec(spec)
    assert spec and spec.loader
    spec.loader.exec_module(mod)
    return mod


def _u32(props: dict, key: str) -> int:
    return struct.unpack("<I", props[key])[0]


def main() -> None:
    adt_mod = _load_module("build_x1e_adt", SCRIPT)
    verify_mod = _load_module("verify_stage1", VERIFY)
    fixed_seed = bytes(range(256))

    # 1. parse_unicast_mac and is_laa_mac validation
    hw_parsed = adt_mod.parse_unicast_mac("c8:dd:12:34:56:78")
    laa_parsed = adt_mod.parse_unicast_mac("  02:AA:BB:CC:DD:EE  ")
    assert hw_parsed == bytes.fromhex("c8dd12345678") and not adt_mod.is_laa_mac(hw_parsed)
    assert laa_parsed == bytes.fromhex("02aabbccddee") and adt_mod.is_laa_mac(laa_parsed)
    assert adt_mod.parse_unicast_mac("c8:dd:12:34:56:78", allow_laa=False) == hw_parsed
    try:
        adt_mod.parse_unicast_mac("02:AA:BB:CC:DD:EE", allow_laa=False)
        raise AssertionError("Expected ValueError for LAA MAC when allow_laa=False")
    except ValueError:
        pass

    for bad in (
        "",
        "00:00:00:00:00:00",     # all-zero
        "ff:ff:ff:ff:ff:ff",     # broadcast
        "01:00:5e:00:00:01",     # IPv4 multicast
        "33:33:00:00:00:01",     # IPv6 multicast
        "02:11:22:33:44",        # too short
        "02:11:22:33:44:55:66",  # too long
        "02-11-22-33-44-55",     # wrong separator
        "02:11:22:33:44:zz",     # non-hex
    ):
        try:
            adt_mod.parse_unicast_mac(bad)
            raise AssertionError(f"Expected ValueError for bad MAC {bad!r}")
        except ValueError:
            pass

    # 2. Default unified MAC (no X1E_WIFI_HW_MAC) + safe default security profile ("dev")
    clean_env = {k: v for k, v in os.environ.items() if not k.startswith("X1E_")}
    clean_env.update(BASE_ENV)
    with tempfile.TemporaryDirectory() as td:
        empty_env_file = Path(td) / "machine.env"
        empty_env_file.write_text("\n".join(f"{k}={v}" for k, v in BASE_ENV.items()) + "\n")
        clean_env["X1E_MACHINE_ENV"] = str(empty_env_file)

        with mock.patch.dict(os.environ, clean_env, clear=True), \
             mock.patch.object(adt_mod.os, "urandom", return_value=fixed_seed):
            with contextlib.redirect_stderr(io.StringIO()):
                raw_default = adt_mod.build_adt(
                    window_gib=8, for_kc=True, lp_sip0=0x802, include_ramdisk=False,
                    include_addon=True, display_gamut="sRGB", identity="Mac17,11",
                )
                raw_prod_fuses = adt_mod.build_adt(
                    window_gib=8, for_kc=True, lp_sip0=0x802, include_ramdisk=False,
                    include_addon=True, display_gamut="sRGB", identity="Mac17,11",
                    security_profile="prod-fuses",
                )
                raw_prod_all = adt_mod.build_adt(
                    window_gib=8, for_kc=True, lp_sip0=0x802, include_ramdisk=False,
                    include_addon=True, display_gamut="sRGB", identity="Mac17,11",
                    security_profile="prod-all",
                )
            raw_hw_override = adt_mod.build_adt(
                window_gib=8, for_kc=True, lp_sip0=0x802, include_ramdisk=False,
                include_addon=True, display_gamut="sRGB", identity="Mac17,11",
                wifi_hw_mac="c8:12:34:56:78:9a",
            )

        p_def = verify_mod.parse_adt(raw_default)
        ch_def = p_def["children"]["chosen"]["props"]
        assert ch_def["mac-address-en0"] == bytes.fromhex("021122330001")
        assert ch_def["mac-address-wifi0"] == bytes.fromhex("021122330001")
        assert ch_def["mac-address-en0"] == ch_def["mac-address-wifi0"]
        assert ch_def["mac-address-bluetooth0"] == bytes.fromhex("021122330003")
        assert p_def["children"]["arm-io"]["children"]["bluetooth"]["props"]["local-mac-address"] == bytes.fromhex("021122330003")

        # Identity fields untouched
        assert p_def["props"]["serial-number"] == b"C02TEST00001\0"
        assert ch_def["mlb-serial-number"] == b"C0200000000TEST01\0"
        assert struct.unpack("<Q", ch_def["unique-chip-id"])[0] == 0x0011223344556677
        assert ch_def["boot-uuid"] == b"AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE\0"
        assert b"11111111-2222-3333-4444-555555555555" in ch_def["root-matching"]

        # Safe default ("dev") security properties
        assert _u32(ch_def, "debug-enabled") == 1
        assert _u32(ch_def, "certificate-production-status") == 0
        assert _u32(ch_def, "effective-production-status-ap") == 0
        assert _u32(ch_def, "certificate-security-mode") == 0
        assert _u32(ch_def, "effective-security-mode-ap") == 0
        assert _u32(ch_def, "mix-n-match-prevention-status") == 0

        # prod-fuses flips ONLY the 4 AP fuse u32 properties (4 byte diffs total)
        assert len(raw_prod_fuses) == len(raw_default)
        diffs_pf = [(i, a, b) for i, (a, b) in enumerate(zip(raw_default, raw_prod_fuses)) if a != b]
        assert len(diffs_pf) == 4, f"Expected 4 byte diffs for prod-fuses, got {len(diffs_pf)}"
        ch_pf = verify_mod.parse_adt(raw_prod_fuses)["children"]["chosen"]["props"]
        assert _u32(ch_pf, "debug-enabled") == 1
        assert _u32(ch_pf, "certificate-production-status") == 1
        assert _u32(ch_pf, "effective-production-status-ap") == 1
        assert _u32(ch_pf, "certificate-security-mode") == 1
        assert _u32(ch_pf, "effective-security-mode-ap") == 1
        assert _u32(ch_pf, "mix-n-match-prevention-status") == 0

        # prod-all flips all 6 properties (6 byte diffs total)
        assert len(raw_prod_all) == len(raw_default)
        diffs_pa = [(i, a, b) for i, (a, b) in enumerate(zip(raw_default, raw_prod_all)) if a != b]
        assert len(diffs_pa) == 6, f"Expected 6 byte diffs for prod-all, got {len(diffs_pa)}"
        ch_pa = verify_mod.parse_adt(raw_prod_all)["children"]["chosen"]["props"]
        assert _u32(ch_pa, "debug-enabled") == 0
        assert _u32(ch_pa, "certificate-production-status") == 1
        assert _u32(ch_pa, "effective-production-status-ap") == 1
        assert _u32(ch_pa, "certificate-security-mode") == 1
        assert _u32(ch_pa, "effective-security-mode-ap") == 1
        assert _u32(ch_pa, "mix-n-match-prevention-status") == 1

        # wifi_hw_mac override sets BOTH mac-address-en0 and mac-address-wifi0, keeps bt_mac & identity intact
        ch_hw = verify_mod.parse_adt(raw_hw_override)["children"]["chosen"]["props"]
        assert ch_hw["mac-address-en0"] == bytes.fromhex("c8123456789a")
        assert ch_hw["mac-address-wifi0"] == bytes.fromhex("c8123456789a")
        assert ch_hw["mac-address-bluetooth0"] == bytes.fromhex("021122330003")
        assert ch_hw["nvram-proxy-data"] == ch_def["nvram-proxy-data"]

        # 3. X1E_WIFI_HW_MAC from machine.env + CLI --wifi-hw-mac override + CLI security flags
        env_with_mac = Path(td) / "machine_hwmac.env"
        env_with_mac.write_text(
            "\n".join(f"{k}={v}" for k, v in BASE_ENV.items())
            + "\nX1E_WIFI_HW_MAC=d4:55:66:77:88:99\n"
        )
        sub_env = dict(clean_env)
        sub_env["X1E_MACHINE_ENV"] = str(env_with_mac)

        out_env = Path(td) / "from_env.adt"
        r1 = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", "Mac17,11",
             "--display-gamut", "sRGB", "--output", str(out_env)],
            env=sub_env, capture_output=True, text=True,
        )
        assert r1.returncode == 0, r1.stderr
        assert "sec=dev" in r1.stdout
        ch1 = verify_mod.parse_adt(out_env.read_bytes())["children"]["chosen"]["props"]
        assert ch1["mac-address-en0"] == bytes.fromhex("d45566778899")
        assert ch1["mac-address-wifi0"] == bytes.fromhex("d45566778899")

        # CLI --wifi-hw-mac overrides X1E_WIFI_HW_MAC, and --adt-prod-fuses activates prod-fuses
        out_cli = Path(td) / "from_cli.adt"
        r2 = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", "Mac17,11",
             "--display-gamut", "sRGB", "--wifi-hw-mac", "e0:aa:bb:cc:dd:ee",
             "--adt-prod-fuses", "--output", str(out_cli)],
            env=sub_env, capture_output=True, text=True,
        )
        assert r2.returncode == 0, r2.stderr
        assert "sec=prod-fuses" in r2.stdout
        ch2 = verify_mod.parse_adt(out_cli.read_bytes())["children"]["chosen"]["props"]
        assert ch2["mac-address-en0"] == bytes.fromhex("e0aabbccddee")
        assert ch2["mac-address-wifi0"] == bytes.fromhex("e0aabbccddee")
        assert _u32(ch2, "debug-enabled") == 1
        assert _u32(ch2, "certificate-production-status") == 1
        assert _u32(ch2, "mix-n-match-prevention-status") == 0

        # Invalid CLI --wifi-hw-mac and conflicting security flags must fail cleanly
        r_bad_mac = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--wifi-hw-mac", "01:22:33:44:55:66",
             "--output", str(Path(td) / "bad1.adt")],
            env=sub_env, capture_output=True, text=True,
        )
        assert r_bad_mac.returncode != 0

        r_bad_sec = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--adt-prod-fuses",
             "--adt-security-profile", "dev", "--output", str(Path(td) / "bad2.adt")],
            env=sub_env, capture_output=True, text=True,
        )
        assert r_bad_sec.returncode != 0

        # Invalid X1E_WIFI_HW_MAC in env must fail cleanly
        bad_env = dict(sub_env)
        bad_env["X1E_WIFI_HW_MAC"] = "00:00:00:00:00:00"
        r_bad_env = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--output", str(Path(td) / "bad3.adt")],
            env=bad_env, capture_output=True, text=True,
        )
        assert r_bad_env.returncode != 0

        # 4. Every --identity preset emits an exact 20-byte /product/product-id,
        # matches 26C62 official bytes for Mac17,11 & Mac16,1, and omits hazardous DT keys.
        assert set(EXPECTED_PRODUCT_IDS).issubset(adt_mod.IDENTITIES)
        for ident_name in sorted(adt_mod.IDENTITIES):
            out_ident = Path(td) / f"ident_{ident_name.replace(',', '_')}.adt"
            r_id = subprocess.run(
                [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", ident_name,
                 "--display-gamut", "sRGB", "--output", str(out_ident)],
                env=sub_env, capture_output=True, text=True,
            )
            assert r_id.returncode == 0, f"--identity {ident_name} failed: {r_id.stderr}"
            assert r_id.stderr == "", f"Unexpected stderr warning with valid hardware MAC ({ident_name}): {r_id.stderr}"
            p_id = verify_mod.parse_adt(out_ident.read_bytes())
            prod_id = p_id["children"]["product"]["props"].get("product-id")
            assert prod_id is not None and len(prod_id) == 20 and any(prod_id), (
                f"Identity {ident_name} missing valid 20-byte /product/product-id: {prod_id!r}"
            )
            if ident_name in EXPECTED_PRODUCT_IDS:
                assert prod_id == EXPECTED_PRODUCT_IDS[ident_name], (
                    f"Identity {ident_name} product-id mismatch: {prod_id.hex()} != {EXPECTED_PRODUCT_IDS[ident_name].hex()}"
                )
            # Regression guard: never add ean-storage-present or /chosen/unique-device-id
            assert "ean-storage-present" not in p_id["children"]["defaults"]["props"]
            assert "unique-device-id" not in p_id["children"]["chosen"]["props"]

        # 5. Byte-for-byte zero-regression lock for Mac17,11 across security profiles and HW MAC
        with mock.patch.dict(os.environ, clean_env, clear=True), \
             mock.patch.object(adt_mod.os, "urandom", return_value=fixed_seed):
            for (sec, hw_mac), expected_sha in GOLDEN_MAC17_11_SHA256.items():
                stderr_buf = io.StringIO()
                with contextlib.redirect_stderr(stderr_buf):
                    raw = adt_mod.build_adt(
                        window_gib=8, for_kc=True, lp_sip0=0x802, include_ramdisk=False,
                        include_addon=True, display_gamut="sRGB", identity="Mac17,11",
                        security_profile=sec, wifi_hw_mac=hw_mac,
                    )
                got_sha = hashlib.sha256(raw).hexdigest()
                assert got_sha == expected_sha, (
                    f"Mac17,11 byte regression for ({sec}, hw_mac={bool(hw_mac)}): "
                    f"{got_sha} != {expected_sha}"
                )
                if hw_mac:
                    assert stderr_buf.getvalue() == ""
                else:
                    warn_lines = [l for l in stderr_buf.getvalue().splitlines() if l.strip()]
                    assert len(warn_lines) == 1 and "LAA" in warn_lines[0]

        # 6. Missing X1E_WIFI_HW_MAC emits one-time LAA warning on stderr without leaking
        # private env values or MAC bytes; --require-wifi-hw-mac / X1E_REQUIRE_WIFI_HW_MAC=1
        # accepts valid non-LAA unicast hardware MACs and rejects missing/LAA/multicast/all-zero/malformed.
        out_laa_warn = Path(td) / "laa_warn.adt"
        r_warn = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", "Mac17,11",
             "--display-gamut", "sRGB", "--output", str(out_laa_warn)],
            env=clean_env, capture_output=True, text=True,
        )
        assert r_warn.returncode == 0, r_warn.stderr
        warn_lines = [l for l in r_warn.stderr.splitlines() if l.strip()]
        assert len(warn_lines) == 1, f"Expected single LAA fallback warning, got: {warn_lines!r}"
        assert "WARNING:" in warn_lines[0] and "LAA" in warn_lines[0]
        for secret in (BASE_ENV["X1E_SERIAL"], BASE_ENV["X1E_MLB"], BASE_ENV["X1E_ECID"],
                       BASE_ENV["X1E_MAC_PREFIX"], "02:11:22:33:00:01", "021122330001"):
            assert secret not in r_warn.stderr, f"Warning leaked sensitive value: {secret}"

        # Explicit LAA MAC with default (non-strict) mode also warns without leaking MAC value
        laa_mac = "02:aa:bb:cc:dd:ee"
        r_laa_explicit = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", "Mac17,11",
             "--wifi-hw-mac", laa_mac, "--output", str(Path(td) / "laa_explicit.adt")],
            env=clean_env, capture_output=True, text=True,
        )
        assert r_laa_explicit.returncode == 0, r_laa_explicit.stderr
        assert "WARNING:" in r_laa_explicit.stderr and "LAA" in r_laa_explicit.stderr
        assert laa_mac not in r_laa_explicit.stderr

        # --require-wifi-hw-mac accepts valid non-LAA hardware MAC via X1E_WIFI_HW_MAC or --wifi-hw-mac
        r_req_ok_env = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", "Mac17,11",
             "--require-wifi-hw-mac", "--output", str(Path(td) / "req_ok_env.adt")],
            env=sub_env, capture_output=True, text=True,
        )
        assert r_req_ok_env.returncode == 0 and r_req_ok_env.stderr == "", r_req_ok_env.stderr

        r_req_ok_cli = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", "Mac17,11",
             "--wifi-hw-mac", "c8:12:34:56:78:9a", "--require-wifi-hw-mac",
             "--output", str(Path(td) / "req_ok_cli.adt")],
            env=clean_env, capture_output=True, text=True,
        )
        assert r_req_ok_cli.returncode == 0 and r_req_ok_cli.stderr == "", r_req_ok_cli.stderr

        # X1E_REQUIRE_WIFI_HW_MAC=1 env var enforces the same strict gate
        req_env_missing = dict(clean_env, X1E_REQUIRE_WIFI_HW_MAC="1")
        r_req_env_missing = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", "Mac17,11",
             "--output", str(Path(td) / "req_env_missing.adt")],
            env=req_env_missing, capture_output=True, text=True,
        )
        assert r_req_env_missing.returncode != 0
        assert "X1E_WIFI_HW_MAC" in r_req_env_missing.stderr

        # CLI --require-wifi-hw-mac rejects missing MAC
        r_req_cli_missing = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", "Mac17,11",
             "--require-wifi-hw-mac", "--output", str(Path(td) / "req_cli_missing.adt")],
            env=clean_env, capture_output=True, text=True,
        )
        assert r_req_cli_missing.returncode != 0
        assert "X1E_WIFI_HW_MAC" in r_req_cli_missing.stderr

        # Strict mode rejects LAA, multicast, broadcast, all-zero, and malformed MACs (CLI and env)
        for bad_strict in (
            "02:aa:bb:cc:dd:ee",  # LAA
            "06:11:22:33:44:55",  # LAA (bit 1 set, bit 0 clear)
            "01:00:5e:00:00:01",  # multicast
            "ff:ff:ff:ff:ff:ff",  # broadcast
            "00:00:00:00:00:00",  # all-zero
            "c8:12:34:56:78",     # malformed / short
            "not-a-mac",          # malformed
        ):
            r_b1 = subprocess.run(
                [sys.executable, str(SCRIPT), "--for-kc", "--identity", "Mac17,11",
                 "--wifi-hw-mac", bad_strict, "--require-wifi-hw-mac",
                 "--output", str(Path(td) / "req_bad_cli.adt")],
                env=clean_env, capture_output=True, text=True,
            )
            assert r_b1.returncode != 0, f"--require-wifi-hw-mac should reject CLI MAC {bad_strict!r}"
            if bad_strict.startswith(("02:", "06:")):
                assert bad_strict not in r_b1.stderr, f"LAA rejection leaked MAC {bad_strict!r}"

            bad_strict_env = dict(clean_env, X1E_WIFI_HW_MAC=bad_strict, X1E_REQUIRE_WIFI_HW_MAC="1")
            r_b2 = subprocess.run(
                [sys.executable, str(SCRIPT), "--for-kc", "--identity", "Mac17,11",
                 "--output", str(Path(td) / "req_bad_env.adt")],
                env=bad_strict_env, capture_output=True, text=True,
            )
            assert r_b2.returncode != 0, f"X1E_REQUIRE_WIFI_HW_MAC=1 should reject env MAC {bad_strict!r}"
            if bad_strict.startswith(("02:", "06:")):
                assert bad_strict not in r_b2.stderr, f"Env LAA rejection leaked MAC {bad_strict!r}"

        # CLI valid non-LAA --wifi-hw-mac overrides an LAA X1E_WIFI_HW_MAC even under strict mode
        laa_env = dict(clean_env, X1E_WIFI_HW_MAC="02:aa:bb:cc:dd:ee", X1E_REQUIRE_WIFI_HW_MAC="1")
        r_override_ok = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk", "--identity", "Mac17,11",
             "--wifi-hw-mac", "c8:12:34:56:78:9a", "--output", str(Path(td) / "req_override_ok.adt")],
            env=laa_env, capture_output=True, text=True,
        )
        assert r_override_ok.returncode == 0 and r_override_ok.stderr == "", r_override_ok.stderr

        # Invalid boolean value in X1E_REQUIRE_WIFI_HW_MAC fails cleanly
        bad_bool_env = dict(sub_env, X1E_REQUIRE_WIFI_HW_MAC="maybe")
        r_bad_bool = subprocess.run(
            [sys.executable, str(SCRIPT), "--for-kc", "--output", str(Path(td) / "req_bad_bool.adt")],
            env=bad_bool_env, capture_output=True, text=True,
        )
        assert r_bad_bool.returncode != 0

        # 7. Every --soc preset (including x1p-64-100-32g & x1e-78-100-16g) combined with
        # every --identity preset preserves SoC CPU/DRAM geometry while unifying MAC and
        # emitting a valid 20-byte /product/product-id.
        expected_socs = {"x1e80100-83ed", "x1e-78-100-16g", "x1p-64-100-16g", "x1p-64-100-32g"}
        assert expected_socs.issubset(adt_mod.SOC_PROFILES), (
            f"Missing expected SoC profiles: {expected_socs - set(adt_mod.SOC_PROFILES)}"
        )
        for soc_name in sorted(adt_mod.SOC_PROFILES):
            prof = adt_mod.SOC_PROFILES[soc_name]
            for ident_name in sorted(adt_mod.IDENTITIES):
                out_soc = Path(td) / f"soc_{soc_name}_{ident_name.replace(',', '_')}.adt"
                r_soc = subprocess.run(
                    [sys.executable, str(SCRIPT), "--for-kc", "--no-ramdisk",
                     "--soc", soc_name, "--identity", ident_name,
                     "--display-gamut", "sRGB", "--require-wifi-hw-mac",
                     "--output", str(out_soc)],
                    env=sub_env, capture_output=True, text=True,
                )
                assert r_soc.returncode == 0, f"--soc {soc_name} --identity {ident_name} failed: {r_soc.stderr}"
                assert r_soc.stderr == "", f"Unexpected stderr for {soc_name}/{ident_name}: {r_soc.stderr}"
                p_soc = verify_mod.parse_adt(out_soc.read_bytes())
                ch_soc = p_soc["children"]["chosen"]["props"]
                assert ch_soc["mac-address-en0"] == bytes.fromhex("d45566778899")
                assert ch_soc["mac-address-wifi0"] == bytes.fromhex("d45566778899")
                assert ch_soc["mac-address-bluetooth0"] == bytes.fromhex("021122330003")
                assert struct.unpack("<Q", ch_soc["dram-size"])[0] == prof["dram_size"]
                assert len(p_soc["children"]["cpus"]["children"]) == len(prof["mpidrs"])
                prod_id = p_soc["children"]["product"]["props"].get("product-id")
                assert prod_id is not None and len(prod_id) == 20 and any(prod_id)
                if ident_name in EXPECTED_PRODUCT_IDS:
                    assert prod_id == EXPECTED_PRODUCT_IDS[ident_name]

    print("test_adt_mac_and_security: ALL PASSED")


if __name__ == "__main__":
    main()
