#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Build build/efi/kc-x1e.macho.trustcache from your own macOS IPSW.

The kernel needs the static trust caches of the macOS build on the system disk: the OS one (StaticTrustCache) and the
two Cryptex1 ones (SystemOS, AppOS). This tool takes them from an IPSW you downloaded yourself (a .ipsw file or its
unpacked directory), strips the IMG4 / IM4P wrapper and writes the multi-module container DarwinBoot hands to XNU:

    u32 count, u32 offset[count], module[0] .. module[count-1]     (little endian, offsets from the file start)

Each module is the raw trust cache payload as Apple ships it (version 2). The output is Apple data: keep it in build/,
never commit or share it.

    tools/build-trustcache.py --ipsw UniversalMac_27.3_26C62_Restore.ipsw
    tools/build-trustcache.py --ipsw UniversalMac_27.3_26C62_Restore.ipsw --extra my-patched-binaries.module

--extra prepends raw trust cache modules of binaries you re-signed yourself (the maintainer's build adds one with the
CDHashes of a patched MenuBarAgent; that module is optional and not needed for a working desktop).
"""
import argparse
import plistlib
import struct
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEYS = ("StaticTrustCache", "Cryptex1,SystemTrustCache", "Cryptex1,AppTrustCache")


def der(data, pos):
    """One DER element at pos: (tag, content start, content end)."""
    tag = data[pos]
    length = data[pos + 1]
    pos += 2
    if length & 0x80:
        count = length & 0x7F
        length = int.from_bytes(data[pos:pos + count], "big")
        pos += count
    return tag, pos, pos + length


def im4p_payload(data):
    """The payload OCTET STRING of an IM4P (bare, or inside an IMG4)."""
    tag, start, end = der(data, 0)
    if tag != 0x30:
        raise ValueError("not a DER sequence")
    tag, s, e = der(data, start)
    if tag != 0x16:
        raise ValueError("no IMG4 / IM4P magic")
    magic = data[s:e]
    if magic == b"IMG4":
        return im4p_payload(data[e:])
    if magic != b"IM4P":
        raise ValueError(f"unexpected magic {magic!r}")
    pos = e
    fields = []
    while pos < end and len(fields) < 3:
        tag, s, e = der(data, pos)
        fields.append((tag, data[s:e]))
        pos = e
    (t1, kind), (t2, _), (t3, payload) = fields
    if t1 != 0x16 or kind not in (b"trst", b"trcs", b"trca") or t3 != 0x04:
        raise ValueError(f"not a trust cache IM4P (type {kind!r})")
    version, = struct.unpack_from("<I", payload, 0)
    if version not in (1, 2):
        raise ValueError(f"unknown trust cache version {version}")
    return payload


class Source:
    def __init__(self, path):
        self.path = Path(path)
        self.zip = zipfile.ZipFile(self.path) if self.path.is_file() else None

    def read(self, name):
        return self.zip.read(name) if self.zip else (self.path / name).read_bytes()


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--ipsw", required=True, help="the .ipsw file or its unpacked directory")
    ap.add_argument("--device-class", default="k114cap", help="BuildIdentity DeviceClass (default: k114cap)")
    ap.add_argument("--extra", action="append", default=[], type=Path, help="raw trust cache module to prepend")
    ap.add_argument("--out", type=Path, default=ROOT / "build/efi/kc-x1e.macho.trustcache")
    a = ap.parse_args()

    src = Source(a.ipsw)
    manifest = plistlib.loads(src.read("BuildManifest.plist"))
    identities = [i for i in manifest["BuildIdentities"]
                  if i["Info"].get("DeviceClass") == a.device_class and i["Info"].get("Variant") == "macOS Customer"]
    if not identities:
        sys.exit(f"no 'macOS Customer' identity for {a.device_class} in BuildManifest.plist")
    identity = identities[0]["Manifest"]
    modules = [p.read_bytes() for p in a.extra]
    for key in KEYS:
        name = identity[key]["Info"]["Path"]
        modules.append(im4p_payload(src.read(name)))
        print(f"{key}: {name}")

    header = 4 + 4 * len(modules)
    offsets, pos = [], header
    for m in modules:
        offsets.append(pos)
        pos += len(m)
    a.out.parent.mkdir(parents=True, exist_ok=True)
    a.out.write_bytes(struct.pack(f"<I{len(modules)}I", len(modules), *offsets) + b"".join(modules))
    entries = sum(struct.unpack_from("<I", m, 20)[0] for m in modules)
    print(f"wrote {a.out} ({len(modules)} modules, {entries} entries, {pos} bytes, macOS {manifest.get('ProductVersion')} "
          f"{manifest.get('ProductBuildVersion')})")


if __name__ == "__main__":
    main()
