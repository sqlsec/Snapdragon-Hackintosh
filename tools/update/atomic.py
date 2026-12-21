# SPDX-License-Identifier: MIT
"""Atomic, resumable, hash-verified tree update and rollback (YGAP-01).

The engine works on any mounted target directory (ESP, Ubuntu Live mount, or a
Tart/offline root). It never calls diskutil or writes block devices by itself.
Every destination path is validated to be under the target root; callers may
pass forbidden prefixes (for example /System/Volumes/Data) to enforce that a
same-version update touches only ESP/project payloads.
"""
from __future__ import annotations

import dataclasses
import hashlib
import json
import os
import shutil
import stat
import tempfile
import time
from pathlib import Path, PurePosixPath
from typing import Any, Callable

from .manifest import ManifestError, safe_relpath, sha256_file

FORMAT = "x1e-update-plan-v1"
BACKUP_FORMAT = "x1e-update-backup-v1"


class UpdateError(RuntimeError):
    pass


@dataclasses.dataclass
class PlannedFile:
    rel: str
    size: int
    sha256: str
    mode: int


def _validate_root(path: Path) -> Path:
    path = Path(path)
    if not path.is_dir():
        raise UpdateError(f"target root is not a mounted directory: {path}")
    return path.resolve()


def _is_under(path: Path, prefix: Path) -> bool:
    try:
        path.resolve().relative_to(prefix.resolve())
        return True
    except ValueError:
        return False


def build_plan(
    source_root: Path,
    target_root: Path,
    *,
    label: str = "esp-payload",
    forbid_prefixes: list[Path] | None = None,
    files: list[str] | None = None,
    delete_extra: bool = False,
) -> dict[str, Any]:
    source_root = Path(source_root).resolve()
    target_root = _validate_root(target_root)
    if not source_root.is_dir():
        raise UpdateError(f"source root is not a directory: {source_root}")
    forbidden = [Path(p) for p in (forbid_prefixes or [])]
    for prefix in forbidden:
        if _is_under(target_root, prefix):
            raise UpdateError(f"refusing update target inside forbidden prefix {prefix}: {target_root}")
    if files is None:
        selected: list[str] = []
        for current, dirs, names in os.walk(source_root, topdown=True, followlinks=False):
            dirs.sort()
            names.sort()
            cur = Path(current)
            rel_dir = cur.relative_to(source_root)
            if any((cur / d).is_symlink() for d in dirs):
                raise UpdateError(f"symlinked directory not supported in update source: {cur}")
            for name in names:
                path = cur / name
                rel = (rel_dir / name).as_posix()
                safe_relpath(rel)
                if path.is_symlink() or not path.is_file():
                    raise UpdateError(f"only regular files are supported in update source: {rel}")
                selected.append(rel)
    else:
        selected = []
        for value in files:
            rel = safe_relpath(value)
            path = source_root / rel
            if path.is_symlink() or not path.is_file():
                raise UpdateError(f"missing or non-regular source file: {rel}")
            selected.append(rel)
    if not selected:
        raise UpdateError(f"no files selected under {source_root}")
    entries = []
    for rel in sorted(set(selected)):
        src = source_root / rel
        st = src.stat()
        mode = stat.S_IMODE(st.st_mode)
        if not os.access(src, os.R_OK):
            raise UpdateError(f"source not readable: {src}")
        dst = target_root / rel
        for prefix in forbidden:
            if _is_under(dst, prefix):
                raise UpdateError(f"destination {dst} is inside forbidden prefix {prefix}")
        entries.append(
            {
                "path": rel,
                "size": st.st_size,
                "sha256": sha256_file(src),
                "mode": mode,
            }
        )
    deletions: list[dict[str, Any]] = []
    if delete_extra:
        selected_set = set(selected)
        for current, dirs, names in os.walk(target_root, topdown=True, followlinks=False):
            dirs.sort()
            names.sort()
            cur = Path(current)
            rel_dir = cur.relative_to(target_root)
            for name in names:
                path = cur / name
                rel = (rel_dir / name).as_posix()
                safe_relpath(rel)
                if rel in selected_set:
                    continue
                if path.is_symlink() or not path.is_file():
                    raise UpdateError(f"refusing to delete non-regular target path: {rel}")
                st = path.stat()
                deletions.append(
                    {
                        "path": rel,
                        "size": st.st_size,
                        "sha256": sha256_file(path),
                        "mode": stat.S_IMODE(st.st_mode),
                    }
                )
        deletions.sort(key=lambda item: item["path"])
    return {
        "format": FORMAT,
        "label": label,
        "source_root": str(source_root),
        "target_root": str(target_root),
        "files": entries,
        "deletions": deletions,
    }


def validate_plan(plan: dict[str, Any]) -> None:
    if plan.get("format") != FORMAT:
        raise UpdateError("unsupported update plan format")
    files = plan.get("files")
    if not isinstance(files, list) or not files:
        raise UpdateError("update plan has no files")
    deletions = plan.get("deletions", [])
    if not isinstance(deletions, list):
        raise UpdateError("update plan deletions must be a list")
    seen = set()
    for entry in files:
        rel = safe_relpath(entry.get("path", ""))
        if rel in seen:
            raise UpdateError(f"duplicate path in plan: {rel}")
        seen.add(rel)
        if not isinstance(entry.get("size"), int) or entry["size"] < 0:
            raise UpdateError(f"{rel}: bad size")
        digest = entry.get("sha256")
        if not isinstance(digest, str) or len(digest) != 64:
            raise UpdateError(f"{rel}: bad sha256")
        if not isinstance(entry.get("mode"), int):
            raise UpdateError(f"{rel}: bad mode")
    for entry in deletions:
        rel = safe_relpath(entry.get("path", ""))
        if rel in seen:
            raise UpdateError(f"path appears in both files and deletions: {rel}")
        seen.add(rel)
        if not isinstance(entry.get("size"), int) or entry["size"] < 0:
            raise UpdateError(f"{rel}: bad deletion size")
        digest = entry.get("sha256")
        if not isinstance(digest, str) or len(digest) != 64:
            raise UpdateError(f"{rel}: bad deletion sha256")
        if not isinstance(entry.get("mode"), int):
            raise UpdateError(f"{rel}: bad deletion mode")


def write_plan(plan: dict[str, Any], path: Path) -> Path:
    validate_plan(plan)
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + f".tmp.{os.getpid()}")
    tmp.write_text(json.dumps(plan, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(tmp, path)
    return path


def _fsync_dir(path: Path) -> None:
    try:
        fd = os.open(path, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    except OSError:
        return
    try:
        os.fsync(fd)
    finally:
        os.close(fd)


def _atomic_write_json(path: Path, payload: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    fd, name = tempfile.mkstemp(prefix=path.name + ".tmp.", dir=path.parent)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as stream:
            stream.write(json.dumps(payload, indent=2, sort_keys=True) + "\n")
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(name, path)
    except BaseException:
        try:
            os.unlink(name)
        except FileNotFoundError:
            pass
        raise


def _copy_fsync(source: Path, destination: Path, mode: int | None = None) -> str:
    """Copy source bytes to destination, fsync, and return its SHA-256."""
    digest = hashlib.sha256()
    destination.parent.mkdir(parents=True, exist_ok=True)
    with source.open("rb") as src, destination.open("wb") as dst:
        while chunk := src.read(1024 * 1024):
            digest.update(chunk)
            dst.write(chunk)
        dst.flush()
        os.fsync(dst.fileno())
    if mode is not None:
        os.chmod(destination, mode)
    return digest.hexdigest()


def _atomic_install_file(source: Path, destination: Path, expected_sha: str, mode: int) -> None:
    """Stage .x1e-new, fsync, swap old to .prev, rename, fsync and verify readback."""
    destination.parent.mkdir(parents=True, exist_ok=True)
    staged = destination.with_name(destination.name + ".x1e-new")
    previous = destination.with_name(destination.name + ".x1e-prev")
    if staged.exists() or staged.is_symlink():
        staged.unlink()
    digest = _copy_fsync(source, staged, mode)
    if digest != expected_sha:
        staged.unlink(missing_ok=True)
        raise UpdateError(f"{destination}: staged hash mismatch")
    if previous.exists() or previous.is_symlink():
        if previous.is_dir() and not previous.is_symlink():
            shutil.rmtree(previous)
        else:
            previous.unlink()
    if destination.exists() or destination.is_symlink():
        if destination.is_dir() and not destination.is_symlink():
            raise UpdateError(f"{destination}: refusing to replace a directory with a file")
        os.replace(destination, previous)
    try:
        os.replace(staged, destination)
    except BaseException:
        if previous.exists() and not destination.exists():
            os.replace(previous, destination)
        staged.unlink(missing_ok=True)
        raise
    _fsync_dir(destination.parent)
    if sha256_file(destination) != expected_sha:
        raise UpdateError(f"{destination}: readback hash mismatch")


def _backup_file(target: Path, backup_files: Path, rel: str) -> dict[str, Any]:
    if target.is_symlink() or (target.exists() and not target.is_file()):
        raise UpdateError(f"{target}: refusing to update a non-regular file")
    if not target.exists():
        return {"path": rel, "existed": False}
    digest = sha256_file(target)
    saved = backup_files / rel
    saved.parent.mkdir(parents=True, exist_ok=True)
    with target.open("rb") as src, saved.open("wb") as dst:
        while chunk := src.read(1024 * 1024):
            dst.write(chunk)
        dst.flush()
        os.fsync(dst.fileno())
    if sha256_file(saved) != digest:
        raise UpdateError(f"{rel}: backup verification failed")
    return {
        "path": rel,
        "existed": True,
        "sha256": digest,
        "size": target.stat().st_size,
        "mode": stat.S_IMODE(target.stat().st_mode),
    }


def _load_json(path: Path, default: dict[str, Any]) -> dict[str, Any]:
    if not path.exists():
        return default
    return json.loads(path.read_text(encoding="utf-8"))


def apply_plan(
    plan: dict[str, Any],
    *,
    dry_run: bool = False,
    backup_dir: Path | None = None,
    state_path: Path | None = None,
    progress: Callable[[str], None] | None = None,
) -> dict[str, Any]:
    validate_plan(plan)
    source_root = Path(plan["source_root"])
    target_root = _validate_root(Path(plan["target_root"]))
    operations: list[tuple[str, Path, Path]] = []
    for entry in plan["files"]:
        rel = safe_relpath(entry["path"])
        src = source_root / rel
        dst = target_root / rel
        if not src.is_file() or src.is_symlink():
            raise UpdateError(f"source missing: {src}")
        if sha256_file(src) != entry["sha256"]:
            raise UpdateError(f"source changed since plan: {rel}")
        if not _is_under(dst, target_root):
            raise UpdateError(f"destination escapes target root: {rel}")
        operations.append((rel, src, dst))
    deletions = []
    for entry in plan.get("deletions", []):
        rel = safe_relpath(entry["path"])
        dst = target_root / rel
        if not _is_under(dst, target_root):
            raise UpdateError(f"deletion escapes target root: {rel}")
        deletions.append((rel, dst, entry))
    summary = {
        "format": FORMAT,
        "label": plan.get("label", "esp-payload"),
        "target_root": str(target_root),
        "files": len(operations),
        "bytes": sum(int(e["size"]) for e in plan["files"]),
        "deletions": len(deletions),
        "dry_run": dry_run,
    }
    if dry_run:
        summary["would_write"] = [rel for rel, _, _ in operations]
        summary["would_delete"] = [rel for rel, _, _ in deletions]
        return summary
    if backup_dir is None:
        raise UpdateError("--backup-dir is required for apply")
    backup_dir = Path(backup_dir).resolve()
    if _is_under(backup_dir, target_root):
        raise UpdateError("backup directory must not be inside the update target")
    backup_files = backup_dir / "files"
    backup_files.mkdir(parents=True, exist_ok=True)
    state_path = Path(state_path) if state_path else backup_dir / "state.json"
    backup_manifest_path = backup_dir / "backup-manifest.json"
    backup_manifest = _load_json(backup_manifest_path, {"format": BACKUP_FORMAT, "entries": []})
    known_backups = {item["path"]: item for item in backup_manifest["entries"]}
    state = _load_json(state_path, {"format": FORMAT, "completed": [], "plan_label": plan.get("label")})
    completed = set(state.get("completed", []))
    completed_deletions = set(state.get("completed_deletions", []))
    state["plan_label"] = plan.get("label")
    state["target_root"] = str(target_root)
    started = time.time()
    for rel, src, dst in operations:
        if rel in completed and dst.is_file() and sha256_file(dst) == next(e["sha256"] for e in plan["files"] if e["path"] == rel):
            continue
        # Preserve a backup of the pre-update target before any modification.
        if rel not in known_backups:
            info = _backup_file(dst, backup_files, rel)
            known_backups[rel] = info
            backup_manifest["entries"].append(info)
            backup_manifest["entries"].sort(key=lambda e: e["path"])
            backup_manifest.update(
                {
                    "format": BACKUP_FORMAT,
                    "target_root": str(target_root),
                    "created": time.time(),
                }
            )
            _atomic_write_json(backup_manifest_path, backup_manifest)
        else:
            info = known_backups[rel]
        state["current"] = rel
        _atomic_write_json(state_path, state)
        # Resume an interrupted rename if the staged file is still intact.
        expected = next(e["sha256"] for e in plan["files"] if e["path"] == rel)
        entry = next(e for e in plan["files"] if e["path"] == rel)
        staged = dst.with_name(dst.name + ".x1e-new")
        previous = dst.with_name(dst.name + ".x1e-prev")
        if staged.exists() and staged.is_file() and sha256_file(staged) == expected:
            if dst.exists() and dst.is_file() and not previous.exists():
                os.replace(dst, previous)
            os.replace(staged, dst)
            _fsync_dir(dst.parent)
        elif not (dst.exists() and dst.is_file() and sha256_file(dst) == expected):
            # If an earlier attempt stopped after moving the old file to .prev,
            # put it back so the normal atomic install can run again.
            if not dst.exists() and previous.exists():
                os.replace(previous, dst)
            _atomic_install_file(src, dst, expected, int(entry["mode"]))
        if sha256_file(dst) != expected:
            raise UpdateError(f"{rel}: final verification failed")
        completed.add(rel)
        state["completed"] = sorted(completed)
        state.pop("current", None)
        _atomic_write_json(state_path, state)
        if progress:
            progress(f"updated {rel} ({entry['size']} bytes)")
    for rel, dst, entry in deletions:
        if rel in completed_deletions and not dst.exists() and not dst.is_symlink():
            continue
        if rel not in known_backups:
            info = _backup_file(dst, backup_files, rel)
            known_backups[rel] = info
            backup_manifest["entries"].append(info)
            backup_manifest["entries"].sort(key=lambda e: e["path"])
            backup_manifest.update(
                {
                    "format": BACKUP_FORMAT,
                    "target_root": str(target_root),
                    "created": time.time(),
                }
            )
            _atomic_write_json(backup_manifest_path, backup_manifest)
        state["current"] = rel
        _atomic_write_json(state_path, state)
        if dst.exists() or dst.is_symlink():
            if dst.is_dir() and not dst.is_symlink():
                raise UpdateError(f"refusing to delete directory during update: {rel}")
            dst.unlink()
            _fsync_dir(dst.parent)
        completed_deletions.add(rel)
        state["completed_deletions"] = sorted(completed_deletions)
        state.pop("current", None)
        _atomic_write_json(state_path, state)
        if progress:
            progress(f"removed stale {rel}")
    summary.update(
        {
            "backup_dir": str(backup_dir),
            "completed": len(completed),
            "deleted": len(completed_deletions),
            "elapsed_s": round(time.time() - started, 3),
        }
    )
    return summary


def backup_rollback(
    backup_dir: Path,
    target_root: Path | None = None,
    *,
    dry_run: bool = False,
) -> dict[str, Any]:
    backup_dir = Path(backup_dir).resolve()
    manifest_path = backup_dir / "backup-manifest.json"
    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    if manifest.get("format") != BACKUP_FORMAT:
        raise UpdateError("unsupported backup manifest format")
    target_root = _validate_root(target_root or Path(manifest["target_root"]))
    restored = []
    for entry in manifest.get("entries", []):
        rel = safe_relpath(entry["path"])
        dst = target_root / rel
        if not _is_under(dst, target_root):
            raise UpdateError(f"rollback destination escapes target root: {rel}")
        if entry.get("existed"):
            src = backup_dir / "files" / rel
            if not src.is_file() or sha256_file(src) != entry["sha256"]:
                raise UpdateError(f"backup file missing or corrupt: {rel}")
            if not dry_run:
                _atomic_install_file(src, dst, entry["sha256"], int(entry.get("mode", 0o644)))
                if sha256_file(dst) != entry["sha256"]:
                    raise UpdateError(f"rollback verification failed: {rel}")
        else:
            if not dry_run and (dst.exists() or dst.is_symlink()):
                if dst.is_dir() and not dst.is_symlink():
                    raise UpdateError(f"refusing to remove directory during rollback: {rel}")
                dst.unlink()
        restored.append(rel)
    result = {"format": BACKUP_FORMAT, "target_root": str(target_root), "restored": len(restored), "dry_run": dry_run}
    if not dry_run:
        result["manifest"] = str(manifest_path)
    return result


def rollback(backup_dir: Path, target_root: Path | None = None, *, dry_run: bool = False) -> dict[str, Any]:
    return backup_rollback(backup_dir, target_root, dry_run=dry_run)
