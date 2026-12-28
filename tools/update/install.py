# SPDX-License-Identifier: MIT
"""Host-side preflight, backup and restore wrappers for YOGA installation (YGAP-03).

No function here writes a block device. Backup and restore operate on mounted
directories and verify hashes before replacing anything. Real ESP/partitions
are used only after the user approves and after a dry-run and verified backup.
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import stat
import tarfile
import tempfile
import time
from pathlib import Path, PurePosixPath
from typing import Any

from . import atomic
from .manifest import safe_relpath, sha256_file

BACKUP_FORMAT = "x1e-tree-backup-v1"


class InstallError(RuntimeError):
    pass


def preflight(target_root: Path, *, required_paths: list[str] | None = None) -> dict[str, Any]:
    root = Path(target_root).resolve()
    checks: list[dict[str, Any]] = []
    if root.exists() and root.is_dir():
        usage = shutil.disk_usage(root)
        checks.append({"check": "directory", "ok": True, "path": str(root), "free": usage.free, "total": usage.total})
    else:
        checks.append({"check": "directory", "ok": False, "path": str(root)})
    writable = bool(root.is_dir() and os.access(root, os.W_OK))
    checks.append({"check": "writable", "ok": writable, "path": str(root)})
    for rel in required_paths or []:
        rel = safe_relpath(rel)
        path = root / rel
        checks.append({"check": "present", "ok": path.exists(), "path": str(path)})
    return {"format": "x1e-preflight-v1", "target_root": str(root), "ok": all(c["ok"] for c in checks), "checks": checks}


def backup_tree(root: Path, archive_path: Path, *, label: str = "esp", dry_run: bool = False) -> dict[str, Any]:
    root = Path(root).resolve()
    if not root.is_dir():
        raise InstallError(f"backup root is not a directory: {root}")
    archive_path = Path(archive_path).resolve()
    if root == archive_path or root in archive_path.parents:
        raise InstallError("backup archive must not be written inside the source tree")
    files = []
    for current, dirs, names in os.walk(root, topdown=True, followlinks=False):
        dirs.sort()
        names.sort()
        cur = Path(current)
        rel_dir = cur.relative_to(root).as_posix()
        for name in names:
            path = cur / name
            rel = name if rel_dir == "." else f"{rel_dir}/{name}"
            safe_relpath(rel)
            st = path.lstat()
            if path.is_symlink():
                files.append({"path": rel, "type": "symlink", "target": os.readlink(path)})
            elif stat.S_ISREG(st.st_mode):
                files.append(
                    {
                        "path": rel,
                        "type": "file",
                        "size": st.st_size,
                        "mode": stat.S_IMODE(st.st_mode),
                        "sha256": sha256_file(path),
                    }
                )
            else:
                raise InstallError(f"unsupported file type in backup: {rel}")
    total = sum(item.get("size", 0) for item in files)
    if dry_run:
        return {"format": BACKUP_FORMAT, "label": label, "root": str(root), "file_count": len(files), "bytes": total, "dry_run": True}
    archive_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=archive_path.name + ".tmp.", dir=archive_path.parent)
    os.close(fd)
    tmp = Path(tmp_name)
    try:
        with tarfile.open(tmp, "w") as archive:
            for item in files:
                info = tarfile.TarInfo(item["path"])
                info.uid = info.gid = 0
                info.uname = info.gname = ""
                info.mtime = 0
                if item["type"] == "symlink":
                    info.type = tarfile.SYMTYPE
                    info.linkname = item["target"]
                    info.mode = 0o777
                    archive.addfile(info)
                else:
                    info.type = tarfile.REGTYPE
                    info.mode = item["mode"]
                    info.size = item["size"]
                    with (root / item["path"]).open("rb") as stream:
                        archive.addfile(info, stream)
        digest = sha256_file(tmp)
        os.replace(tmp, archive_path)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise
    manifest = {
        "format": BACKUP_FORMAT,
        "label": label,
        "root": str(root),
        "archive": archive_path.name,
        "sha256": digest,
        "size": archive_path.stat().st_size,
        "created": time.time(),
        "file_count": len(files),
        "files": files,
    }
    manifest_path = archive_path.with_name(archive_path.name + ".json")
    atomic._atomic_write_json(manifest_path, manifest)
    return manifest


def _read_safe_tar(archive_path: Path) -> list[tarfile.TarInfo]:
    archive_path = Path(archive_path)
    members = []
    seen = set()
    with tarfile.open(archive_path, "r:") as archive:
        for member in archive.getmembers():
            rel = safe_relpath(member.name)
            if rel in seen:
                raise InstallError(f"duplicate member in backup archive: {rel}")
            seen.add(rel)
            if member.issym():
                if os.path.isabs(member.linkname):
                    raise InstallError(f"absolute symlink in backup: {rel}")
            elif not (member.isfile() or member.isdir()):
                raise InstallError(f"unsupported member type in backup: {rel}")
            members.append(member)
    return members


def restore_tree(
    archive_path: Path,
    target_root: Path,
    *,
    expected_sha256: str | None = None,
    backup_dir: Path | None = None,
    dry_run: bool = False,
) -> dict[str, Any]:
    archive_path = Path(archive_path).resolve()
    target_root = Path(target_root).resolve()
    if not archive_path.is_file():
        raise InstallError(f"backup archive missing: {archive_path}")
    actual_sha = sha256_file(archive_path)
    sidecar = archive_path.with_name(archive_path.name + ".json")
    manifest: dict[str, Any] = {}
    if sidecar.is_file():
        manifest = json.loads(sidecar.read_text(encoding="utf-8"))
        expected_sha256 = expected_sha256 or manifest.get("sha256")
    if not expected_sha256:
        raise InstallError(f"backup archive has no .json manifest and no --sha256: {archive_path}")
    if actual_sha != expected_sha256:
        raise InstallError(f"backup archive sha256 mismatch: expected {expected_sha256}, got {actual_sha}")
    members = _read_safe_tar(archive_path)
    if not target_root.is_dir():
        raise InstallError(f"restore target must be an existing directory: {target_root}")
    if dry_run:
        return {
            "format": "x1e-restore-v1",
            "archive": str(archive_path),
            "sha256": actual_sha,
            "target_root": str(target_root),
            "files": sum(1 for m in members if m.isfile()),
            "dry_run": True,
        }
    with tempfile.TemporaryDirectory(prefix="x1e-restore.") as tmp_name:
        tmp = Path(tmp_name)
        with tarfile.open(archive_path, "r:") as archive:
            archive.extractall(tmp, filter="data")
        plan = atomic.build_plan(tmp, target_root, label="restore-" + archive_path.name)
        if backup_dir is None:
            raise InstallError("--backup-dir is required for restore (target files are backed up before replacement)")
        return {
            "format": "x1e-restore-v1",
            "archive": str(archive_path),
            "sha256": actual_sha,
            "target_root": str(target_root),
            "apply": atomic.apply_plan(plan, backup_dir=Path(backup_dir)),
        }


def restore_from_backup(archive_path: Path, target_root: Path, *, backup_dir: Path, dry_run: bool = False) -> dict[str, Any]:
    return restore_tree(archive_path, target_root, backup_dir=backup_dir, dry_run=dry_run)
