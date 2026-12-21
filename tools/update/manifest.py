# SPDX-License-Identifier: MIT
"""Deterministic manifest schema for ESP payloads and project images.

Paths are POSIX relative paths without leading slash or '..'. Entries record
type, mode, size and SHA-256 so a later atomic update can prove what it wrote.
"""
from __future__ import annotations

import hashlib
import json
import os
import stat
from pathlib import Path, PurePosixPath
from typing import Any

FORMAT = "x1e-project-manifest-v1"


class ManifestError(ValueError):
    pass


def sha256_file(path: Path) -> str:
    with path.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256")
        return digest.hexdigest()


def safe_relpath(value: str) -> str:
    if not isinstance(value, str) or not value or "\x00" in value:
        raise ManifestError(f"invalid relative path: {value!r}")
    posix = PurePosixPath(value)
    if posix.is_absolute() or any(part in ("", ".", "..") for part in posix.parts):
        raise ManifestError(f"unsafe relative path: {value!r}")
    normalized = posix.as_posix()
    if normalized != value or normalized.startswith("/"):
        raise ManifestError(f"non-normalized relative path: {value!r}")
    return normalized


def _mode(path: Path) -> int:
    return stat.S_IMODE(path.lstat().st_mode)


def collect_tree(root: Path) -> list[dict[str, Any]]:
    root = Path(root)
    if not root.is_dir() or root.is_symlink():
        raise ManifestError(f"root must be a real directory: {root}")
    entries: list[dict[str, Any]] = []
    for current, dirs, files in os.walk(root, topdown=True, followlinks=False):
        dirs.sort()
        files.sort()
        current_path = Path(current)
        rel_dir = current_path.relative_to(root)
        # os.walk lists symlinked directories in dirs; emit them as symlinks and do not descend.
        descend: list[str] = []
        for name in dirs:
            path = current_path / name
            rel = (rel_dir / name).as_posix()
            safe_relpath(rel)
            if path.is_symlink():
                entries.append(_symlink_entry(root, path, rel))
            else:
                entries.append({"path": rel, "type": "dir", "mode": _mode(path)})
                descend.append(name)
        dirs[:] = descend
        for name in files:
            path = current_path / name
            rel = (rel_dir / name).as_posix()
            safe_relpath(rel)
            if path.is_symlink():
                entries.append(_symlink_entry(root, path, rel))
            else:
                st = path.stat()
                if not stat.S_ISREG(st.st_mode):
                    raise ManifestError(f"unsupported file type at {rel}")
                entries.append(
                    {
                        "path": rel,
                        "type": "file",
                        "mode": stat.S_IMODE(st.st_mode),
                        "size": st.st_size,
                        "sha256": sha256_file(path),
                    }
                )
    entries.sort(key=lambda item: item["path"])
    return entries


def _symlink_entry(root: Path, path: Path, rel: str) -> dict[str, Any]:
    target = os.readlink(path)
    if os.path.isabs(target):
        raise ManifestError(f"absolute symlink not allowed: {rel} -> {target}")
    resolved = (path.parent / target).resolve(strict=False)
    root_resolved = root.resolve()
    if root_resolved != resolved and root_resolved not in resolved.parents:
        raise ManifestError(f"symlink escapes root: {rel} -> {target}")
    return {"path": rel, "type": "symlink", "target": PurePosixPath(target).as_posix()}


def build_manifest(
    root: Path,
    *,
    version: str,
    macos_build: str,
    component: str,
    kind: str = "project",
    description: str = "",
) -> dict[str, Any]:
    entries = collect_tree(root)
    if not entries:
        raise ManifestError(f"refusing to build an empty manifest from {root}")
    return {
        "format": FORMAT,
        "component": component,
        "kind": kind,
        "version": version,
        "macos_build": macos_build,
        "description": description,
        "entries": entries,
    }


def validate_manifest(manifest: dict[str, Any]) -> None:
    if manifest.get("format") != FORMAT:
        raise ManifestError(f"unsupported manifest format: {manifest.get('format')!r}")
    for field in ("component", "kind", "version", "macos_build"):
        if not isinstance(manifest.get(field), str) or not manifest[field]:
            raise ManifestError(f"manifest field {field!r} must be a non-empty string")
    entries = manifest.get("entries")
    if not isinstance(entries, list) or not entries:
        raise ManifestError("manifest entries must be a non-empty list")
    seen: set[str] = set()
    for entry in entries:
        if not isinstance(entry, dict):
            raise ManifestError("manifest entry is not an object")
        rel = safe_relpath(entry.get("path", ""))
        if rel in seen:
            raise ManifestError(f"duplicate manifest path: {rel}")
        seen.add(rel)
        kind = entry.get("type")
        if kind == "file":
            if not isinstance(entry.get("size"), int) or entry["size"] < 0:
                raise ManifestError(f"{rel}: invalid size")
            digest = entry.get("sha256")
            if not isinstance(digest, str) or len(digest) != 64 or any(c not in "0123456789abcdef" for c in digest):
                raise ManifestError(f"{rel}: invalid sha256")
        elif kind == "symlink":
            target = entry.get("target")
            if not isinstance(target, str) or not target or os.path.isabs(target):
                raise ManifestError(f"{rel}: invalid symlink target")
            depth = 0
            for part in PurePosixPath(rel).parent.parts + PurePosixPath(target).parts:
                if part == "..":
                    depth -= 1
                    if depth < 0:
                        raise ManifestError(f"{rel}: symlink escapes root")
                elif part not in ("", "."):
                    depth += 1
        elif kind == "dir":
            if "mode" not in entry:
                raise ManifestError(f"{rel}: dir missing mode")
        else:
            raise ManifestError(f"{rel}: unsupported type {kind!r}")


def verify_tree(
    root: Path,
    manifest: dict[str, Any],
    *,
    strict: bool = True,
    check_mode: bool = True,
) -> list[str]:
    validate_manifest(manifest)
    root = Path(root)
    errors: list[str] = []
    expected = {entry["path"]: entry for entry in manifest["entries"]}
    for rel, entry in sorted(expected.items()):
        path = root / rel
        kind = entry["type"]
        if kind == "dir":
            if not path.is_dir() or path.is_symlink():
                errors.append(f"{rel}: missing directory")
            elif check_mode and _mode(path) != entry.get("mode"):
                errors.append(f"{rel}: mode mismatch")
        elif kind == "symlink":
            if not path.is_symlink():
                errors.append(f"{rel}: missing symlink")
            elif os.readlink(path) != entry["target"]:
                errors.append(f"{rel}: symlink target mismatch")
        elif kind == "file":
            if path.is_symlink() or not path.is_file():
                errors.append(f"{rel}: missing file")
                continue
            st = path.stat()
            if st.st_size != entry["size"]:
                errors.append(f"{rel}: size mismatch")
            elif check_mode and stat.S_IMODE(st.st_mode) != entry.get("mode"):
                errors.append(f"{rel}: mode mismatch")
            if sha256_file(path) != entry["sha256"]:
                errors.append(f"{rel}: sha256 mismatch")
    if strict:
        actual = {item["path"] for item in collect_tree(root)}
        for extra in sorted(actual - set(expected)):
            errors.append(f"{extra}: unexpected path")
    return errors


def load_manifest(path: Path) -> dict[str, Any]:
    manifest = json.loads(Path(path).read_text(encoding="utf-8"))
    validate_manifest(manifest)
    return manifest


def write_manifest(manifest: dict[str, Any], path: Path) -> Path:
    validate_manifest(manifest)
    path = Path(path)
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_name(path.name + f".tmp.{os.getpid()}")
    tmp.write_text(json.dumps(manifest, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    os.replace(tmp, path)
    return path
