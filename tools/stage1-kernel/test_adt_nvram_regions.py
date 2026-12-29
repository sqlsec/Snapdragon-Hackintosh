#!/usr/bin/env python3
"""Host regression tests for build_x1e_adt.py dual-region CHRP NVRAM bank and display-gamut preservation."""
import os
import struct
import sys
import zlib
from pathlib import Path

SCRIPT_DIR = Path(__file__).resolve().parent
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


def main() -> int:
    test_dual_region_chrp_nvram_bank()
    test_build_adt_with_srgb_gamut_and_dual_region_nvram()
    print("test_adt_nvram_regions: ALL 2 SUITES PASS")
    return 0


if __name__ == "__main__":
    sys.exit(main())
