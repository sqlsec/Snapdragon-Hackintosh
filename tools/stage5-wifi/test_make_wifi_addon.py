#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for make-wifi-addon.py firmware reading and --adsp-fw-dir packing with synthetic files. Needs the zstd command."""
import importlib.util
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).with_name("make-wifi-addon.py")
SPEC = importlib.util.spec_from_file_location("make_wifi_addon", SCRIPT)
addon = importlib.util.module_from_spec(SPEC)
SPEC.loader.exec_module(addon)

DATA = bytes(range(200))


class ReadFirmware(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.raw = self.dir / "fw.bin"
        self.raw.write_bytes(DATA)

    def compress(self):
        subprocess.run(["zstd", "-q", "--rm", str(self.raw)], check=True)
        return self.dir / "fw.bin.zst"

    def test_raw(self):
        self.assertEqual(addon.read_firmware(self.dir, "fw.bin"), DATA)

    def test_zst(self):
        self.compress()
        self.assertEqual(addon.read_firmware(self.dir, "fw.bin"), DATA)

    def test_zst_symlink(self):
        zst = self.compress()
        zst.rename(self.dir / "real.zst")
        zst.symlink_to("real.zst")
        self.assertEqual(addon.read_firmware(self.dir, "fw.bin"), DATA)

    def test_missing(self):
        self.raw.unlink()
        with self.assertRaisesRegex(FileNotFoundError, "missing firmware"):
            addon.read_firmware(self.dir, "fw.bin")


class AdspFwDir(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.fw_dir = self.dir / "wifi"
        self.bt_dir = self.dir / "bt"
        self.adsp_dir = self.dir / "adsp"
        self.fw_dir.mkdir()
        self.bt_dir.mkdir()
        self.adsp_dir.mkdir()
        for name in addon.FILES:
            (self.fw_dir / name).write_bytes(f"synthetic-{name}".encode())
        self.out = self.dir / "out.gpuaddon"

    def run_cli(self, *extra):
        return subprocess.run(
            [
                sys.executable,
                str(SCRIPT),
                "--fw-dir",
                str(self.fw_dir),
                "--bt-fw-dir",
                str(self.bt_dir),
                "--bundle",
                str(self.dir / "no-bundle"),
                "--join",
                str(self.dir / "no-join.txt"),
                *extra,
                str(self.out),
            ],
            capture_output=True,
            text=True,
        )

    def test_packs_adsp_firmware(self):
        mbn = b"SYNTHETIC-ADSP-MBN" * 8
        dtbs = b"SYNTHETIC-ADSP-DTBS" * 4
        (self.adsp_dir / "qcadsp8380.mbn").write_bytes(mbn)
        (self.adsp_dir / "adsp_dtbs.elf").write_bytes(dtbs)

        res = self.run_cli("--adsp-fw-dir", str(self.adsp_dir))
        self.assertEqual(res.returncode, 0, res.stderr)
        raw = self.out.read_bytes()
        self.assertEqual(raw[:12], b"NGPUADD2X1EW")
        count, total = struct.unpack_from("<IQ", raw, 12)
        self.assertEqual(total, len(raw))
        self.assertEqual(count, len(addon.FILES) + 2)

        blobs = {}
        min_off = 24 + 64 * count
        for i in range(count):
            name_raw, off, size = struct.unpack_from("<48sQQ", raw, 24 + i * 64)
            name = name_raw.split(b"\0", 1)[0].decode()
            self.assertGreaterEqual(off, min_off)
            self.assertEqual(off % 4096, 0)
            self.assertLessEqual(off + size, total)
            blobs[name] = raw[off : off + size]

        self.assertEqual(blobs["qcadsp8380.mbn"], mbn)
        self.assertEqual(blobs["adsp_dtbs.elf"], dtbs)

    def test_rejects_missing_adsp_dtbs(self):
        (self.adsp_dir / "qcadsp8380.mbn").write_bytes(b"SYNTHETIC-ADSP-MBN")

        res = self.run_cli("--adsp-fw-dir", str(self.adsp_dir))
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertIn("ADSP firmware unavailable (adsp_dtbs.elf)", res.stderr)
        self.assertFalse(self.out.exists())

    def test_rejects_addon_over_64mib(self):
        with open(self.adsp_dir / "qcadsp8380.mbn", "wb") as f:
            f.truncate(64 << 20)
        (self.adsp_dir / "adsp_dtbs.elf").write_bytes(b"SYNTHETIC-ADSP-DTBS")

        res = self.run_cli("--adsp-fw-dir", str(self.adsp_dir))
        self.assertEqual(res.returncode, 2, res.stderr)
        self.assertIn("exceeds 64 MiB limit", res.stderr)
        self.assertFalse(self.out.exists())


if __name__ == "__main__":
    unittest.main()
