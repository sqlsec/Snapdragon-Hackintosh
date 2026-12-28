# SPDX-License-Identifier: MIT
"""Mach-O inventory, signature gate and custom trust-cache module builder.

The parser is pure Python: it reads LC_CODE_SIGNATURE and computes the same
20-byte truncated SHA-256 CDHash from the embedded CodeDirectory that the
existing YOGA stage1 trust-cache tools use. The optional codesign check is run
when /usr/bin/codesign is available (macOS host).
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import stat
import struct
import subprocess
import tempfile
import uuid
from pathlib import Path
from typing import Any, Iterable

SCAN_FORMAT = "x1e-macho-scan-v1"
MODULE_FORMAT = "x1e-trust-module-v1"
LC_CODE_SIGNATURE = 0x1D
CSSLOT_CODEDIRECTORY = 0
CSMAGIC_EMBEDDED_SIGNATURE = 0xFADE0CC0
CSMAGIC_CODEDIRECTORY = 0xFADE0C02


class TrustError(ValueError):
    pass


def _u32be(data: bytes, off: int) -> int:
    if off + 4 > len(data):
        raise TrustError("truncated Mach-O header")
    return struct.unpack_from(">I", data, off)[0]


def _macho_slices(data: bytes) -> list[dict[str, Any]]:
    if len(data) < 4:
        raise TrustError("too short to be Mach-O")
    magic = data[:4]
    if magic == b"\xca\xfe\xba\xbe":
        count = _u32be(data, 4)
        if count == 0 or count > 32 or 8 + count * 20 > len(data):
            raise TrustError("invalid fat Mach-O header")
        slices = []
        for index in range(count):
            pos = 8 + index * 20
            cpu, sub, offset, size, align = struct.unpack_from(">IIIII", data, pos)
            if offset + size > len(data):
                raise TrustError("fat slice outside file")
            slices.append(_thin_slice(data, offset, size, cpu, sub))
        return slices
    if magic == b"\xcf\xfa\xed\xfe" or magic == b"\xce\xfa\xed\xfe":
        return [_thin_slice(data, 0, len(data), None, None)]
    raise TrustError("not a thin/fat Mach-O")


def _thin_slice(data: bytes, base: int, size: int, fat_cpu: int | None, fat_sub: int | None) -> dict[str, Any]:
    if size < 32:
        raise TrustError("thin slice too small")
    magic = struct.unpack_from("<I", data, base)[0]
    is64 = magic == 0xFEEDFACF
    if magic not in (0xFEEDFACF, 0xFEEDFACE):
        if fat_cpu is not None:
            raise TrustError("fat slice is not Mach-O")
        raise TrustError("unsupported Mach-O magic")
    if is64:
        cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags, _reserved = struct.unpack_from("<IIIIIII", data, base + 4)
        cursor = base + 32
    else:
        cputype, cpusubtype, filetype, ncmds, sizeofcmds, flags = struct.unpack_from("<IIIIII", data, base + 4)
        cursor = base + 28
    if ncmds > 4096 or cursor + sizeofcmds > base + size:
        raise TrustError("invalid load command table")
    code_off = code_size = None
    end = cursor + sizeofcmds
    for _ in range(ncmds):
        if cursor + 8 > end:
            raise TrustError("truncated load command")
        cmd, cmd_size = struct.unpack_from("<II", data, cursor)
        if cmd_size < 8 or cursor + cmd_size > end:
            raise TrustError("invalid load command size")
        if cmd == LC_CODE_SIGNATURE:
            if cmd_size < 16:
                raise TrustError("short LC_CODE_SIGNATURE")
            dataoff, datasize = struct.unpack_from("<II", data, cursor + 8)
            code_off, code_size = base + dataoff, datasize
        cursor += cmd_size
    if code_off is None or code_size is None:
        return {
            "cputype": fat_cpu if fat_cpu is not None else cputype,
            "cpusubtype": fat_sub if fat_sub is not None else cpusubtype,
            "filetype": filetype,
            "signed": False,
            "cdhash_type": 0,
            "cdhash": None,
        }
    if code_off < base or code_off + code_size > base + size:
        raise TrustError("code signature outside slice")
    blob = data[code_off : code_off + code_size]
    cd_chunks = _code_directories(blob)
    # Match an architecture record to its primary CodeDirectory (slot 0).
    if not cd_chunks:
        return {
            "cputype": fat_cpu if fat_cpu is not None else cputype,
            "cpusubtype": fat_sub if fat_sub is not None else cpusubtype,
            "filetype": filetype,
            "signed": False,
            "cdhash_type": 0,
            "cdhash": None,
        }
    digest_type, cdhash = cd_chunks[0]
    return {
        "cputype": fat_cpu if fat_cpu is not None else cputype,
        "cpusubtype": fat_sub if fat_sub is not None else cpusubtype,
        "filetype": filetype,
        "signed": True,
        "cdhash_type": digest_type,
        "cdhash": cdhash.hex(),
    }


def _code_directories(superblob: bytes) -> list[tuple[int, bytes]]:
    if len(superblob) < 12:
        raise TrustError("short signature SuperBlob")
    magic, length, count = struct.unpack_from(">III", superblob, 0)
    if magic != CSMAGIC_EMBEDDED_SIGNATURE or length > len(superblob) or count > 4096:
        raise TrustError("invalid signature SuperBlob")
    if 12 + count * 8 > length:
        raise TrustError("invalid signature index")
    found = []
    for i in range(count):
        slot, at = struct.unpack_from(">II", superblob, 12 + i * 8)
        if at + 8 > length:
            raise TrustError("signature slot outside SuperBlob")
        tag, n = struct.unpack_from(">II", superblob, at)
        if at + n > length:
            raise TrustError("blob length outside SuperBlob")
        if tag != CSMAGIC_CODEDIRECTORY:
            continue
        if n < 44:
            raise TrustError("short CodeDirectory")
        algorithm = superblob[at + 37]
        name = {1: "sha1", 2: "sha256", 3: "sha256", 4: "sha384"}.get(algorithm)
        if not name:
            raise TrustError(f"unsupported CodeDirectory hash type {algorithm}")
        digest = hashlib.new(name, superblob[at : at + n]).digest()[:20]
        # Codesign can contain alternate CodeDirectories; the primary slot 0 wins.
        if slot == 0:
            return [(algorithm, digest)]
        found.append((algorithm, digest))
    return found


def _codesign_check(path: Path) -> tuple[bool, str]:
    if not Path("/usr/bin/codesign").is_file():
        return True, "codesign-not-present"
    result = subprocess.run(
        ["/usr/bin/codesign", "--verify", "--strict", "--all-architectures", str(path)],
        capture_output=True,
        text=True,
    )
    if result.returncode == 0:
        return True, "ok"
    return False, (result.stderr or result.stdout).strip().splitlines()[0] if (result.stderr or result.stdout) else "verify failed"


def scan_tree(root: Path, *, strict: bool = False, verify_codesign: bool = True) -> dict[str, Any]:
    root = Path(root).resolve()
    if not root.is_dir():
        raise TrustError(f"scan root is not a directory: {root}")
    records = []
    unsigned = []
    errors = []
    for current, dirs, names in os.walk(root, topdown=True, followlinks=False):
        dirs.sort()
        names.sort()
        for name in names:
            path = Path(current) / name
            rel = path.relative_to(root).as_posix()
            if path.is_symlink() or not path.is_file():
                continue
            try:
                with path.open("rb") as stream:
                    head = stream.read(4)
                if head not in (b"\xca\xfe\xba\xbe", b"\xcf\xfa\xed\xfe", b"\xce\xfa\xed\xfe"):
                    continue
                data = path.read_bytes()
                slices = _macho_slices(data)
                ok, detail = (_codesign_check(path) if verify_codesign else (True, "skipped"))
                record = {
                    "path": rel,
                    "executable": bool(path.stat().st_mode & 0o111),
                    "slices": slices,
                    "codesign_ok": ok,
                    "codesign": detail,
                }
                records.append(record)
                if not any(s.get("signed") for s in slices):
                    unsigned.append(rel)
                    if strict:
                        errors.append(f"{rel}: unsigned Mach-O")
                elif not ok:
                    errors.append(f"{rel}: codesign verification failed: {detail}")
            except (OSError, TrustError) as error:
                errors.append(f"{rel}: {error}")
    if strict and errors:
        raise TrustError("; ".join(errors[:8]))
    return {
        "format": SCAN_FORMAT,
        "root": str(root),
        "macho_files": len(records),
        "unsigned": sorted(unsigned),
        "errors": errors,
        "files": records,
    }


def build_trust_module(cdhashes: Iterable[bytes | str], out_path: Path, *, module_uuid: bytes | None = None) -> dict[str, Any]:
    parsed: set[bytes] = set()
    for value in cdhashes:
        digest = bytes.fromhex(value) if isinstance(value, str) else bytes(value)
        if len(digest) != 20:
            raise TrustError(f"CDHash must be 20 bytes, got {len(digest)}")
        parsed.add(digest)
    if not parsed:
        raise TrustError("refusing to build an empty trust cache module")
    ordered = sorted(parsed)
    if module_uuid is None:
        module_uuid = uuid.uuid5(uuid.NAMESPACE_URL, "x1e-project:" + "".join(h.hex() for h in ordered)).bytes
    if len(module_uuid) != 16:
        raise TrustError("module UUID must be 16 bytes")
    module = struct.pack("<I16sI", 2, module_uuid, len(ordered)) + b"".join(
        struct.pack("<20sB3x", digest, 2) for digest in ordered
    )
    out_path = Path(out_path)
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=out_path.name + ".tmp.", dir=out_path.parent)
    try:
        with os.fdopen(fd, "wb") as stream:
            stream.write(module)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(tmp_name, out_path)
    except BaseException:
        try:
            os.unlink(tmp_name)
        except FileNotFoundError:
            pass
        raise
    return {
        "path": str(out_path),
        "sha256": hashlib.sha256(module).hexdigest(),
        "entries": len(ordered),
        "bytes": len(module),
    }


def verify_trust_module(path: Path) -> list[str]:
    data = Path(path).read_bytes()
    if len(data) < 24 or struct.unpack_from("<I", data, 0)[0] != 2:
        raise TrustError("not a v2 trust cache module")
    count = struct.unpack_from("<I", data, 20)[0]
    if len(data) != 24 + count * 24:
        raise TrustError("trust cache module size mismatch")
    return [data[24 + i * 24 : 24 + i * 24 + 20].hex() for i in range(count)]


def write_scan(scan: dict[str, Any], path: Path) -> Path:
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps(scan, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    return path
