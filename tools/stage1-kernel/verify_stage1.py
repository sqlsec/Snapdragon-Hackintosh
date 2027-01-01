#!/usr/bin/env python3
"""Offline validator for Stage 1 X1E80100 kernel-x1e.macho and kernel-x1e.macho.adt.

Checks:
  1. Mach-O header & segments against DarwinBoot's ParseKernelHeader constraints.
  2. Symbol presence/absence via llvm-nm (ArmDTPlatform, ArmCpu, x1e_halt_restart present;
     linux64_host and pl030 absent).
  3. ADT full recursive parse + DarwinBoot, ArmDTPlatform::configure, and ArmCpu::mapGic checks.
"""
import argparse
import shutil
import struct
import subprocess
import sys
import zlib
from pathlib import Path


def parse_adt(data: bytes):
    def walk(offset: int, depth: int):
        assert depth <= 64, "ADT depth > 64"
        assert len(data) - offset >= 8, "Truncated ADT node header"
        nprops, nchildren = struct.unpack_from("<II", data, offset)
        offset += 8
        props = {}
        for _ in range(nprops):
            assert len(data) - offset >= 36, "Truncated ADT property header"
            raw_name, length = struct.unpack_from("<32sI", data, offset)
            offset += 36
            name = raw_name.split(b"\0", 1)[0].decode("ascii")
            assert length <= len(data) - offset, f"Truncated ADT property {name}"
            props[name] = data[offset : offset + length]
            offset = (offset + length + 3) & ~3
            assert offset <= len(data), "ADT alignment overflow"
        children = {}
        for _ in range(nchildren):
            child, offset = walk(offset, depth + 1)
            cname = child["props"]["name"].rstrip(b"\0").decode("ascii")
            children[cname] = child
        return {"props": props, "children": children}, offset

    root, end_off = walk(0, 0)
    assert end_off == len(data), f"ADT trailing bytes: {len(data) - end_off}"
    return root


def check_macho(macho_path: Path):
    data = macho_path.read_bytes()
    size = len(data)
    assert size < 128 * 1024 * 1024, f"Kernel {size} bytes >= DarwinBoot 128 MiB limit"
    magic, cputype, cpusub, filetype, ncmds, sizeofcmds, _flags, _res = struct.unpack_from("<8I", data, 0)
    assert magic == 0xFEEDFACF, f"Bad Mach-O magic: {hex(magic)}"
    assert cputype == 0x0100000C, f"Bad cputype: {hex(cputype)}"
    assert (cpusub & 0x00FFFFFF) == 2, f"Expected arm64e (2), got {hex(cpusub)}"
    assert filetype == 2, f"Expected MH_EXECUTE (2), got {filetype}"
    assert sizeofcmds <= size - 32

    segs = []
    entry = None
    off = 32
    end = 32 + sizeofcmds
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<2I", data, off)
        assert cmdsize >= 8 and (cmdsize & 7) == 0 and cmdsize <= end - off
        if cmd == 0x19:
            segname, vmaddr, vmsize, fileoff, filesize, _maxprot, initprot, _nsects, _sflags = struct.unpack_from(
                "<16sQQQQiiII", data, off + 8
            )
            sname = segname.split(b"\0", 1)[0].decode("ascii", errors="replace")
            if vmsize != 0:
                assert filesize <= vmsize, f"{sname}: filesize > vmsize"
                assert fileoff <= size and filesize <= size - fileoff, f"{sname}: out of file"
                segs.append((sname, vmaddr, vmsize, fileoff, filesize, initprot))
        elif cmd == 5:
            flavor, count = struct.unpack_from("<2I", data, off + 8)
            assert cmdsize == 288 and flavor == 6 and count == 68
            entry = struct.unpack_from("<Q", data, off + 272)[0]
        off += cmdsize

    assert off == end and entry is not None and len(segs) > 0
    for i in range(len(segs)):
        for j in range(i):
            a0, a1 = segs[i][1], segs[i][1] + segs[i][2]
            b0, b1 = segs[j][1], segs[j][1] + segs[j][2]
            assert not (a0 < b1 and b0 < a1), f"Overlapping segments {segs[i][0]} and {segs[j][0]}"

    vmin = min(s[1] for s in segs)
    vmax = max(s[1] + s[2] for s in segs)
    exec_ok = any(
        s[1] <= entry < s[1] + s[4] and (s[5] & 4) != 0
        for s in segs
    )
    assert exec_ok, f"Entry {hex(entry)} not inside executable segment"
    span_mib = (vmax - vmin) / (1024 * 1024)
    print(f"[OK] Mach-O: {size / (1024*1024):.2f} MiB, arm64e MH_EXECUTE, entry={hex(entry)}, span={span_mib:.2f} MiB ({len(segs)} segs)")


def check_symbols(macho_path: Path):
    nm = shutil.which("llvm-nm") or "/usr/bin/llvm-nm"
    out = subprocess.check_output([nm, str(macho_path)], text=True)
    required = ["ArmDTPlatform", "ArmCpu", "armcpu_smp_step", "x1e_halt_restart", "x1e_reset_after_init"]
    forbidden = ["linux64_host", "pl030"]
    for sym in required:
        assert sym in out, f"Missing expected symbol: {sym}"
    for sym in forbidden:
        assert sym not in out, f"Forbidden symbol found in bare-metal kernel: {sym}"
    print(f"[OK] Symbols: required={required} present, forbidden={forbidden} absent")


def check_adt(adt_path: Path):
    data = adt_path.read_bytes()
    root = parse_adt(data)
    for req in ("chosen", "cpus", "psci", "arm-io", "defaults", "options", "product"):
        assert req in root["children"], f"Missing /{req}"

    chosen = root["children"]["chosen"]["props"]
    assert len(chosen["random-seed"]) == 256
    win = struct.unpack("<Q", chosen["darwinboot-memory-size"])[0]
    assert 0x10000000 <= win <= 0x200000000 and win % 0x200000 == 0
    assert chosen["x1e-boot-epoch"] == bytes(8), "ADT /chosen/x1e-boot-epoch must be an 8-byte zero placeholder"
    bank_size = struct.unpack("<I", chosen["nvram-bank-size"])[0]
    nvram = chosen["nvram-proxy-data"]
    assert bank_size == 8192 and len(nvram) == 8192
    assert struct.unpack_from("<I", nvram, 16)[0] == zlib.adler32(nvram[20:])

    cpus = root["children"]["cpus"]["children"]
    assert len(cpus) == 12
    assert cpus["cpu0"]["props"]["state"] == b"running\0"
    assert cpus["cpu4"]["props"]["reg"] == struct.pack("<I", 0x10000)
    assert cpus["cpu11"]["props"]["reg"] == struct.pack("<I", 0x20300)

    psci = root["children"]["psci"]["props"]
    assert psci["method"] == b"smc\0"

    arm_io = root["children"]["arm-io"]
    bus_addr, bus_phys, bus_size = struct.unpack("<QQQ", arm_io["props"]["ranges"])
    assert (bus_addr, bus_phys, bus_size) == (0, 0x17000000, 0x01000000)
    intc = arm_io["children"]["intc"]["props"]
    assert intc["compatible"] == b"arm,gic-v3\0" and len(intc["compatible"]) == 11
    d_off, d_sz, r_off, r_sz = struct.unpack("<QQQQ", intc["reg"])
    assert (bus_phys + d_off - bus_addr, d_sz) == (0x17000000, 0x10000)
    assert (bus_phys + r_off - bus_addr, r_sz) == (0x17080000, 0x300000)
    assert struct.unpack("<Q", intc["redistributor-stride"])[0] == 0x40000
    print(f"[OK] ADT: {len(data)} bytes, window={win // (1024**3)} GiB, 12 CPUs (Aff2=0..2), GICv3 0x17000000/0x17080000, PSCI=smc")


def main():
    root = Path(__file__).resolve().parents[2]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--macho", type=Path, default=root / "build/efi/kernel-x1e.macho")
    parser.add_argument("--adt", type=Path, default=root / "build/efi/kernel-x1e.macho.adt")
    args = parser.parse_args()
    check_macho(args.macho)
    check_symbols(args.macho)
    check_adt(args.adt)
    print("ALL STAGE 1 OFFLINE CHECKS PASSED.")


if __name__ == "__main__":
    main()
