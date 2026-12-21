# SPDX-License-Identifier: MIT
"""Host tests for YGAP-01/02/03/11 update, backup, upgrade and trust tooling."""
from __future__ import annotations

import hashlib
import json
import os
import plistlib
import stat
import struct
import sys
import tarfile
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))

from update import atomic, install, manifest, payload, preboot, trust, upgrade  # noqa: E402


def write(path: Path, text: str, mode: int = 0o644) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(text, encoding="utf-8")
    os.chmod(path, mode)
    return path


def sha_text(text: str) -> str:
    return hashlib.sha256(text.encode()).hexdigest()


class ManifestTests(unittest.TestCase):
    def test_build_verify_and_tamper(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "tree"
            write(root / "a.txt", "hello", 0o640)
            write(root / "sub/b.bin", "world", 0o755)
            m = manifest.build_manifest(root, version="1.0", macos_build="26C62", component="demo")
            self.assertEqual(len(m["entries"]), 3)  # dir + two files
            self.assertEqual(manifest.verify_tree(root, m), [])
            write(root / "a.txt", "tampered")
            errors = manifest.verify_tree(root, m)
            self.assertTrue(any("a.txt" in e and "sha256" in e for e in errors))
            write(root / "a.txt", "hello")
            os.chmod(root / "a.txt", 0o640)
            write(root / "extra.txt", "x")
            errors = manifest.verify_tree(root, m)
            self.assertTrue(any("extra.txt" in e for e in errors))

    def test_rejects_escaping_symlink(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "tree"
            root.mkdir()
            os.symlink("../outside", root / "escape")
            with self.assertRaises(manifest.ManifestError):
                manifest.build_manifest(root, version="1", macos_build="26C62", component="bad")

    def test_rejects_traversal_manifest(self) -> None:
        bad = {
            "format": manifest.FORMAT,
            "component": "x",
            "kind": "project",
            "version": "1",
            "macos_build": "26C62",
            "entries": [{"path": "../evil", "type": "file", "size": 0, "sha256": "0" * 64, "mode": 0o644}],
        }
        with self.assertRaises(manifest.ManifestError):
            manifest.validate_manifest(bad)


class PayloadTests(unittest.TestCase):
    def test_deterministic_image_and_tamper(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "tree"
            write(root / "bin/tool", "payload-data", 0o755)
            write(root / "etc/conf", "k=v")
            m = manifest.build_manifest(root, version="1", macos_build="26C62", component="demo")
            image1 = Path(td) / "one.img"
            image2 = Path(td) / "two.img"
            info1 = payload.build_tar_image(root, m, image1)
            info2 = payload.build_tar_image(root, m, image2)
            self.assertEqual(info1["sha256"], info2["sha256"])
            out = Path(td) / "out"
            materialized = payload.materialize_tar_image(image1, out)
            self.assertEqual(materialized, m)
            self.assertEqual((out / "bin/tool").read_text(), "payload-data")
            self.assertEqual(stat.S_IMODE((out / "bin/tool").stat().st_mode), 0o755)
            # Tamper a tar member while keeping a valid tar: verification must catch it.
            bad = Path(td) / "bad.img"
            with tarfile.open(image1, "r:") as src, tarfile.open(bad, "w") as dst:
                for member in src.getmembers():
                    blob = src.extractfile(member).read() if member.isfile() else None
                    if member.name == "etc/conf":
                        blob = b"k=evil"
                        member.size = len(blob)
                    dst.addfile(member, __import__("io").BytesIO(blob) if blob is not None else None)
            with self.assertRaises((manifest.ManifestError, trust.TrustError, ValueError, tarfile.TarError)):
                payload.materialize_tar_image(bad, Path(td) / "bad-out")


class AtomicUpdateTests(unittest.TestCase):
    def _fixture(self, td: str):
        source = Path(td) / "source"
        target = Path(td) / "target"
        write(source / "Payloads/kc", "new-kc", 0o644)
        write(source / "unixnu.toml", "new-toml", 0o644)
        write(target / "Payloads/kc", "old-kc", 0o644)
        write(target / "unixnu.toml", "old-toml", 0o644)
        write(target / "stale.txt", "remove-me", 0o644)
        return source, target

    def test_apply_dry_run_rollback_and_forbid(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            source, target = self._fixture(td)
            plan = atomic.build_plan(source, target, label="esp", delete_extra=True)
            dry = atomic.apply_plan(plan, dry_run=True)
            self.assertTrue(dry["dry_run"])
            self.assertEqual((target / "Payloads/kc").read_text(), "old-kc")
            self.assertFalse((Path(td) / "backup").exists())
            backup = Path(td) / "backup"
            result = atomic.apply_plan(plan, backup_dir=backup)
            self.assertEqual(result["completed"], 2)
            self.assertEqual(result["deleted"], 1)
            self.assertEqual((target / "Payloads/kc").read_text(), "new-kc")
            self.assertFalse((target / "stale.txt").exists())
            self.assertTrue((target / "Payloads/kc.x1e-prev").exists())
            self.assertTrue((backup / "backup-manifest.json").exists())
            rollback = atomic.rollback(backup)
            self.assertEqual(rollback["restored"], 3)
            self.assertEqual((target / "Payloads/kc").read_text(), "old-kc")
            self.assertEqual((target / "unixnu.toml").read_text(), "old-toml")
            self.assertEqual((target / "stale.txt").read_text(), "remove-me")
            # A target inside a forbidden Data-like prefix is refused.
            with self.assertRaises(atomic.UpdateError):
                atomic.build_plan(source, target, forbid_prefixes=[Path(td)])

    def test_resume_after_interruption(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            source, target = self._fixture(td)
            plan = atomic.build_plan(source, target, label="esp", delete_extra=False)
            backup = Path(td) / "backup"
            original = atomic._atomic_install_file
            calls = {"n": 0}

            def flaky(src, dst, sha, mode):
                calls["n"] += 1
                if calls["n"] == 2:
                    raise atomic.UpdateError("injected interruption")
                return original(src, dst, sha, mode)

            atomic._atomic_install_file = flaky
            try:
                with self.assertRaises(atomic.UpdateError):
                    atomic.apply_plan(plan, backup_dir=backup)
            finally:
                atomic._atomic_install_file = original
            self.assertEqual(calls["n"], 2)
            # First file completed; second file has a backup but old content remains.
            self.assertEqual((target / "Payloads/kc").read_text(), "new-kc")
            self.assertEqual((target / "unixnu.toml").read_text(), "old-toml")
            resumed = atomic.apply_plan(plan, backup_dir=backup)
            self.assertEqual(resumed["completed"], 2)
            self.assertEqual((target / "unixnu.toml").read_text(), "new-toml")

    def test_source_change_rejected(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            source, target = self._fixture(td)
            plan = atomic.build_plan(source, target)
            write(source / "unixnu.toml", "changed-after-plan")
            with self.assertRaises(atomic.UpdateError):
                atomic.apply_plan(plan, dry_run=True)


class UpgradeTests(unittest.TestCase):
    def _layout(self) -> dict:
        return {
            "format": upgrade.LAYOUT_FORMAT,
            "containers": [
                {
                    "uuid": "11111111-2222-3333-4444-555555555555",
                    "capacity": 1000,
                    "volumes": [
                        {"role": "System", "uuid": "s-uuid", "name": "Macintosh HD", "mount": "/"},
                        {"role": "Preboot", "uuid": "p-uuid", "name": "Preboot", "mount": "/System/Volumes/Preboot"},
                        {"role": "Data", "uuid": "d-uuid", "name": "Data", "mount": "/System/Volumes/Data"},
                    ],
                }
            ],
        }

    def test_diskutil_plist_parsing_and_missing_data(self) -> None:
        sample = {
            "Containers": [
                {
                    "APFSContainerUUID": "AAAA",
                    "CapacityCeiling": 123,
                    "Volumes": [
                        {"APFSVolumeUUID": "s", "Name": "HD", "Roles": ["System"], "MountPoint": "/", "CapacityInUse": 1, "Sealed": True},
                        {"APFSVolumeUUID": "p", "Name": "Preboot", "Roles": ["Preboot"], "MountPoint": "/System/Volumes/Preboot", "CapacityInUse": 2},
                        {"APFSVolumeUUID": "d", "Name": "Data", "Roles": ["Data"], "MountPoint": "/System/Volumes/Data", "CapacityInUse": 3},
                    ],
                }
            ]
        }
        layout = upgrade.normalize_diskutil_layout(plistlib.dumps(sample))
        container = upgrade.required_container(layout)
        self.assertEqual(container["uuid"], "AAAA")
        bad = {"format": upgrade.LAYOUT_FORMAT, "containers": [{"uuid": "x", "volumes": [{"role": "System"}]}]}
        with self.assertRaises(upgrade.UpgradeError):
            upgrade.required_container(bad)

    def test_preserved_data_upgrade_and_rollback(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            src_sys, src_pre = base / "new/system", base / "new/preboot"
            tgt_sys, tgt_pre, data = base / "mnt/system", base / "mnt/preboot", base / "mnt/data"
            write(src_sys / "System/version", "27.3-new")
            write(src_pre / "Cryptexes/OS/file", "new-cryptex")
            write(tgt_sys / "System/version", "27.2-old")
            write(tgt_sys / "System/stale", "old-only")
            write(tgt_pre / "Cryptexes/OS/file", "old-cryptex")
            write(data / "Users/alice/file", "keep-me", 0o600)
            plan = upgrade.plan_upgrade(
                self._layout(),
                source_version="27.2",
                target_version="27.3",
                source_system=src_sys,
                source_preboot=src_pre,
                target_system=tgt_sys,
                target_preboot=tgt_pre,
                data_root=data,
                backup_dir=base / "backup",
            )
            dry = upgrade.apply_upgrade(plan, dry_run=True)
            self.assertTrue(dry["dry_run"])
            self.assertEqual((tgt_sys / "System/version").read_text(), "27.2-old")
            result = upgrade.apply_upgrade(plan)
            self.assertTrue(result["data_unchanged"])
            self.assertEqual((tgt_sys / "System/version").read_text(), "27.3-new")
            self.assertFalse((tgt_sys / "System/stale").exists())
            self.assertEqual((tgt_pre / "Cryptexes/OS/file").read_text(), "new-cryptex")
            self.assertEqual((data / "Users/alice/file").read_text(), "keep-me")
            rollback = upgrade.rollback_upgrade(base / "backup")
            self.assertTrue(rollback["system"]["restored"] >= 1)
            self.assertEqual((tgt_sys / "System/version").read_text(), "27.2-old")
            self.assertEqual((tgt_sys / "System/stale").read_text(), "old-only")
            self.assertEqual((tgt_pre / "Cryptexes/OS/file").read_text(), "old-cryptex")
            self.assertEqual((data / "Users/alice/file").read_text(), "keep-me")

    def test_refuses_overlap_and_same_version(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            write(base / "src/sys/f", "x")
            write(base / "src/pre/f", "y")
            write(base / "mnt/data/f", "keep")
            with self.assertRaises(upgrade.UpgradeError):
                upgrade.plan_upgrade(
                    self._layout(),
                    source_version="27.2",
                    target_version="27.3",
                    source_system=base / "src/sys",
                    source_preboot=base / "src/pre",
                    target_system=base / "mnt/data",
                    target_preboot=base / "mnt/data",
                    data_root=base / "mnt/data",
                    backup_dir=base / "backup",
                )
            with self.assertRaises(upgrade.UpgradeError):
                upgrade.plan_upgrade(
                    self._layout(),
                    source_version="27.3",
                    target_version="27.3",
                    source_system=base / "src/sys",
                    source_preboot=base / "src/pre",
                    target_system=base / "mnt/sys",
                    target_preboot=base / "mnt/pre",
                    data_root=base / "mnt/data",
                    backup_dir=base / "backup",
                )


class InstallTests(unittest.TestCase):
    def test_backup_restore_and_tamper(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            base = Path(td)
            esp = base / "esp"
            write(esp / "EFI/UniXNU/unixnu.toml", "old")
            write(esp / "EFI/UniXNU/Payloads/kc", "old-kc")
            dry = install.backup_tree(esp, base / "backup.tar", dry_run=True)
            self.assertTrue(dry["dry_run"])
            self.assertFalse((base / "backup.tar").exists())
            info = install.backup_tree(esp, base / "backup.tar")
            self.assertEqual(info["file_count"], 2)
            write(esp / "EFI/UniXNU/unixnu.toml", "new")
            (esp / "EFI/UniXNU/Payloads/kc").unlink()
            restore = install.restore_tree(base / "backup.tar", esp, backup_dir=base / "restore-backup")
            self.assertTrue(restore["apply"]["completed"] >= 1)
            self.assertEqual((esp / "EFI/UniXNU/unixnu.toml").read_text(), "old")
            self.assertEqual((esp / "EFI/UniXNU/Payloads/kc").read_text(), "old-kc")
            # Tampered archive must be rejected before modifying target.
            data = bytearray((base / "backup.tar").read_bytes())
            data[-1] ^= 1
            (base / "tampered.tar").write_bytes(data)
            with self.assertRaises(install.InstallError):
                install.restore_tree(base / "tampered.tar", esp, backup_dir=base / "x")

    def test_preflight(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td)
            write(root / "marker", "ok")
            result = install.preflight(root, required_paths=["marker"])
            self.assertTrue(result["ok"])
            result = install.preflight(root, required_paths=["missing"])
            self.assertFalse(result["ok"])


class PrebootTests(unittest.TestCase):
    def test_dry_run_apply_and_idempotent(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "Preboot"
            root.mkdir()
            dry = preboot.repair(root, apply=False)
            self.assertEqual(dry["would_create"], str(root / preboot.NAME))
            self.assertFalse((root / preboot.NAME).exists())
            done = preboot.repair(root, apply=True)
            self.assertTrue(done["changed"])
            target = root / preboot.NAME
            self.assertTrue(target.is_dir())
            self.assertEqual(stat.S_IMODE(target.stat().st_mode), 0o705)
            again = preboot.repair(root, apply=True)
            self.assertFalse(again["changed"])
            self.assertFalse(preboot.inspect(root).get("error", ""))

    def test_refuses_non_directory_node(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "Preboot"
            root.mkdir()
            (root / preboot.NAME).write_text("file")
            with self.assertRaises(preboot.PrebootError):
                preboot.repair(root, apply=True)


class TrustTests(unittest.TestCase):
    def _macho(self, *, signed: bool) -> bytes:
        if not signed:
            header = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 2, 2, 1, 16, 0, 0)
            return header + struct.pack("<II", 0x19, 16) + b"\0" * 16
        cd = bytearray(64)
        struct.pack_into(">II", cd, 0, 0xFADE0C02, len(cd))
        cd[37] = 2  # SHA-256 CodeDirectory
        digest = hashlib.sha256(cd).digest()[:20]
        superblob = struct.pack(">III", 0xFADE0CC0, 20 + len(cd), 1) + struct.pack(">II", 0, 20) + bytes(cd)
        header = struct.pack("<IIIIIIII", 0xFEEDFACF, 0x0100000C, 2, 2, 1, 16, 0, 0)
        cmd = struct.pack("<IIII", 0x1D, 16, 0xA0, len(superblob))
        return header + cmd + b"\0" * (0xA0 - 48) + superblob

    def test_scan_and_module(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            root = Path(td) / "tree"
            root.mkdir()
            (root / "signed.bin").write_bytes(self._macho(signed=True))
            os.chmod(root / "signed.bin", 0o755)
            scan = trust.scan_tree(root, verify_codesign=False)
            self.assertEqual(scan["macho_files"], 1)
            self.assertEqual(scan["unsigned"], [])
            cdhash = scan["files"][0]["slices"][0]["cdhash"]
            self.assertEqual(len(cdhash), 40)
            module = trust.build_trust_module([cdhash], Path(td) / "project.module")
            self.assertEqual(module["entries"], 1)
            self.assertEqual(module["bytes"], 48)
            self.assertEqual(trust.verify_trust_module(Path(td) / "project.module"), [cdhash])
            (root / "unsigned.bin").write_bytes(self._macho(signed=False))
            with self.assertRaises(trust.TrustError):
                trust.scan_tree(root, strict=True, verify_codesign=False)
            scan2 = trust.scan_tree(root, verify_codesign=False)
            self.assertEqual(scan2["unsigned"], ["unsigned.bin"])


if __name__ == "__main__":
    unittest.main(verbosity=2)
