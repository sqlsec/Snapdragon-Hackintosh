#!/usr/bin/env python3
"""Host regression tests for build_x1e_adt.py dual-region CHRP NVRAM bank and display-gamut preservation."""
import os
import re
import struct
import sys
import zlib
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
REPO_ROOT = SCRIPT_DIR.parent.parent
sys.path.insert(0, str(SCRIPT_DIR))

import build_x1e_adt  # noqa: E402


def _chrp_checksum(hdr16: bytes) -> int:
    raw = bytearray(hdr16)
    raw[1] = 0
    s = sum(raw)
    while s > 255:
        s = (s & 255) + (s >> 8)
    return s


def _parse_adt_node(buf: bytes, off: int = 0) -> tuple[dict, int]:
    nprops, nchildren = struct.unpack_from("<II", buf, off)
    off += 8
    props = {}
    for _ in range(nprops):
        kraw, dlen = struct.unpack_from("<32sI", buf, off)
        off += 36
        key = kraw.split(b"\0", 1)[0].decode("ascii")
        props[key] = buf[off : off + dlen]
        off += (dlen + 3) & ~3
    children = {}
    for _ in range(nchildren):
        child, off = _parse_adt_node(buf, off)
        cname = child["props"]["name"].rstrip(b"\0").decode("ascii")
        children[cname] = child
    return {"props": props, "children": children}, off


def test_dual_region_chrp_nvram_bank() -> None:
    props = dict(build_x1e_adt.empty_nvram_proxy())
    assert struct.unpack("<I", props["nvram-bank-size"])[0] == 8192
    assert struct.unpack("<I", props["nvram-bank-count"])[0] == 1
    assert struct.unpack("<I", props["nvram-current-bank"])[0] == 0

    img = props["nvram-proxy-data"]
    assert len(img) == 8192

    # Outer Adler-32 over image[20:]
    stored_adler = struct.unpack_from("<I", img, 16)[0]
    assert stored_adler == (zlib.adler32(img[20:]) & 0xFFFFFFFF)

    # Walk CHRP partitions sequentially across the 8192-byte bank
    parts = []
    off = 0
    while off < len(img):
        hdr = img[off : off + 16]
        sig, cksum, blocks16, name_raw = struct.unpack("<BBH12s", hdr)
        assert sig == 0x70, f"Unexpected CHRP signature {sig:#x} at {off}"
        assert cksum == _chrp_checksum(hdr), f"CHRP header checksum mismatch at {off}"
        size = blocks16 * 16
        assert size >= 16 and off + size <= len(img)
        name = name_raw.split(b"\0", 1)[0].decode("ascii")
        parts.append((name, off, size))
        off += size

    assert off == 8192
    assert parts == [
        ("nvram", 0, 32),
        ("common", 32, 16 + 4096),
        ("system", 32 + 16 + 4096, 16 + 3072),
        ("free", 32 + 16 + 4096 + 16 + 3072, 960),
    ], f"Unexpected CHRP partition layout: {parts}"


def test_build_adt_with_srgb_gamut_and_dual_region_nvram() -> None:
    # Use synthetic test-only placeholder identity via env vars (no real machine identity)
    saved = {k: os.environ.get(k) for k in (
        "X1E_SERIAL", "X1E_MLB", "X1E_ECID", "X1E_MAC_PREFIX", "X1E_ROOT_UUID", "X1E_BOOT_UUID"
    )}
    os.environ.update({
        "X1E_SERIAL": "C02TEST00001",
        "X1E_MLB": "C02TEST0000000001",
        "X1E_ECID": "0x0000000012345678",
        "X1E_MAC_PREFIX": "02:11:22:33",
        "X1E_ROOT_UUID": "11111111-2222-3333-4444-555555555555",
        "X1E_BOOT_UUID": "66666666-7777-8888-9999-AAAAAAAAAAAA",
    })
    try:
        adt = build_x1e_adt.build_adt(
            window_gib=8,
            for_kc=True,
            lp_sip0=0x802,
            include_ramdisk=False,
            display_gamut="sRGB",
            identity="Mac17,11",
        )
    finally:
        for k, v in saved.items():
            if v is None:
                os.environ.pop(k, None)
            else:
                os.environ[k] = v

    root, end_off = _parse_adt_node(adt, 0)
    assert end_off == len(adt)
    chosen = root["children"]["chosen"]["props"]
    product = root["children"]["product"]["props"]
    assert len(chosen["nvram-proxy-data"]) == 8192
    assert b"system" in chosen["nvram-proxy-data"][4144:4160]
    assert product["artwork-display-gamut"] == b"sRGB\0"


def _assert_unified_diff_hunks_exact(patch_path: Path) -> int:
    hunk_re = re.compile(r"^@@ -(\d+)(?:,(\d+))? \+(\d+)(?:,(\d+))? @@")
    lines = patch_path.read_text().splitlines()
    hunks = 0
    i = 0
    while i < len(lines):
        m = hunk_re.match(lines[i])
        if not m:
            i += 1
            continue
        old_expected = int(m.group(2)) if m.group(2) is not None else 1
        new_expected = int(m.group(4)) if m.group(4) is not None else 1
        old_seen = 0
        new_seen = 0
        i += 1
        while i < len(lines) and not lines[i].startswith(("@@ ", "diff --git ")):
            line = lines[i]
            if line.startswith("+"):
                new_seen += 1
            elif line.startswith("-"):
                old_seen += 1
            elif line.startswith(" "):
                old_seen += 1
                new_seen += 1
            elif line == r"\ No newline at end of file":
                pass
            else:
                break
            i += 1
        assert old_seen == old_expected, f"{patch_path.name}: hunk old count {old_seen} != {old_expected}"
        assert new_seen == new_expected, f"{patch_path.name}: hunk new count {new_seen} != {new_expected}"
        hunks += 1
    return hunks


def test_native_0054_reload_and_nvram_guards() -> None:
    series = (REPO_ROOT / "patches/xnu-x1e/series").read_text().splitlines()
    assert "0054-x1e-iodtnvram-controller-reload.patch" in series

    p0054 = REPO_ROOT / "patches/xnu-x1e/0054-x1e-iodtnvram-controller-reload.patch"
    assert p0054.exists(), "missing 0054-x1e-iodtnvram-controller-reload.patch"
    assert _assert_unified_diff_hunks_exact(p0054) >= 2
    p0054_txt = p0054.read_text()
    assert "hydrateFromControllerLocked(" in p0054_txt
    assert "convertPropToObject(" in p0054_txt
    assert "NVRAMWRITELOCK(_variableLock);" in p0054_txt
    assert "x1eIsDeniedHydrateKey(" in p0054_txt
    assert "verifyWriteSizeLimit(" in p0054_txt
    assert "verifyPermission" not in p0054_txt or "verifyPermission() is untouched" in p0054_txt
    assert "panic(" not in p0054_txt

    nvram_cpp = (REPO_ROOT / "tools/stage1-kc/native-aes/X1ENVRAM.cpp").read_text()
    load_m = re.search(r"void X1ENVRAM::loadHydrateAndRegister\(.*?\n\}\n", nvram_cpp, re.S)
    assert load_m
    load_body = load_m.group(0)
    assert load_body.index("IOLockUnlock(gPersistLock);") < load_body.index("IONVRAMController::registerService();")
    assert "IODTNVRAMFormatHandler" not in nvram_cpp and "class IONVRAMCHRPHandler" not in nvram_cpp
    assert "options->setProperty(" not in nvram_cpp

    assert "registerPrioritySleepWakeInterest(nvramPriorityPowerInterest" in nvram_cpp
    assert "kIOMessageSystemWillPowerOff" in nvram_cpp and "kIOMessageSystemWillRestart" in nvram_cpp
    assert "kIOMessageSystemWillSleep" in nvram_cpp
    assert "(void)PESyncNVRAM();" in nvram_cpp
    assert "acknowledgeSleepWakeNotification(&" not in nvram_cpp
    assert "fPowerNotifier->remove();" in nvram_cpp
    assert "X1ENvramHydrateRejKeys" in nvram_cpp
    assert "shutdown_syncs=%llu hydrate_fail=%u" in nvram_cpp
    assert "rej_keys=" in nvram_cpp
    assert "CTLFLAG_ANYBODY" not in nvram_cpp and "CTLFLAG_RW" not in nvram_cpp


def main() -> int:
    test_dual_region_chrp_nvram_bank()
    test_build_adt_with_srgb_gamut_and_dual_region_nvram()
    test_native_0054_reload_and_nvram_guards()
    print("test_adt_nvram_regions: ALL 3 SUITES PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
