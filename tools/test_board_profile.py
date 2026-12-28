#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for boards/yoga-83ed/board.toml and build_x1e_adt.py memory profiles (YGAP-10)."""
import importlib.util
import struct
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SPEC = importlib.util.spec_from_file_location("build_x1e_adt", ROOT / "tools/stage1-kernel/build_x1e_adt.py")
ADT = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(ADT)


def fake_identity():
    return {
        "serial": "TEST-SERIAL",
        "mlb": "TEST-MLB",
        "ecid": 0x1234,
        "mac_prefix": bytes([0x02, 0xAB, 0xCD, 0xEF]),
        "root_uuid": "11111111-2222-3333-4444-555555555555",
        "boot_uuid": "AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE",
    }


def property_value(blob: bytes, name: str) -> bytes:
    key = name.encode("ascii") + b"\0"
    at = blob.find(key)
    assert at >= 0, f"property not found: {name}"
    length = struct.unpack_from("<I", blob, at + 32)[0]
    return blob[at + 36 : at + 36 + length]


def main():
    profiles = ADT.load_board_profiles()
    assert set(profiles) == {"83ed-32", "83ed-16"}
    assert profiles["83ed-32"]["dram_size"] == 0x780000000
    assert profiles["83ed-16"]["dram_size"] == 0x380000000
    for profile in profiles.values():
        assert profile["dram_base"] + profile["dram_size"] == profile["dram_end"]
        assert profile["memory_gib"] in (16, 32)

    original = ADT.machine_identity
    ADT.machine_identity = fake_identity
    try:
        for name, expected in (("83ed-32", 0x780000000), ("83ed-16", 0x380000000)):
            blob = ADT.build_adt(window_gib=8, board_profile=name)
            assert struct.unpack("<Q", property_value(blob, "dram-base"))[0] == 0x880000000
            assert struct.unpack("<Q", property_value(blob, "dram-size"))[0] == expected

        try:
            ADT.build_adt(window_gib=15, board_profile="83ed-16")
            raise AssertionError("16 GiB profile must reject a 15 GiB DarwinBoot window")
        except ValueError:
            pass
        try:
            ADT.load_board_profile("no-such-profile")
            raise AssertionError("unknown profile must be rejected")
        except ValueError:
            pass
    finally:
        ADT.machine_identity = original

    print("test_board_profile: PASS (83ED 32/16 GiB profiles + ADT dram-size + rejection)")


if __name__ == "__main__":
    main()
