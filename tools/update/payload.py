# SPDX-License-Identifier: MIT
"""Build, verify and materialize deterministic read-only project payload images."""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import tarfile
import tempfile
from pathlib import Path
from typing import Any

from .manifest import ManifestError, build_manifest, load_manifest, safe_relpath, sha256_file, validate_manifest, verify_tree, write_manifest


def _tar_info(entry: dict[str, Any], mtime: int = 0) -> tarfile.TarInfo:
    info = tarfile.TarInfo(entry["path"])
    info.uid = 0
    info.gid = 0
    info.uname = ""
    info.gname = ""
    info.mtime = mtime
    kind = entry["type"]
    if kind == "dir":
        info.type = tarfile.DIRTYPE
        info.mode = int(entry.get("mode", 0o755))
        info.size = 0
    elif kind == "symlink":
        info.type = tarfile.SYMTYPE
        info.linkname = entry["target"]
        info.mode = 0o777
        info.size = 0
    elif kind == "file":
        info.type = tarfile.REGTYPE
        info.mode = int(entry.get("mode", 0o644))
        info.size = int(entry["size"])
    else:
        raise ManifestError(f"unsupported entry type {kind}")
    return info


def materialize_tree(
    source: Path,
    manifest: dict[str, Any],
    destination: Path,
    *,
    read_only: bool = False,
) -> Path:
    """Copy exactly the manifest entries from source to destination and verify them."""
    validate_manifest(manifest)
    source = Path(source)
    destination = Path(destination)
    if destination.exists():
        raise FileExistsError(destination)
    destination.mkdir(parents=True)
    entries = sorted(manifest["entries"], key=lambda e: e["path"])
    # Create directories first, then files/symlinks in path order.
    for entry in entries:
        rel = entry["path"]
        dst = destination / rel
        if entry["type"] == "dir":
            dst.mkdir(parents=True, exist_ok=True)
            # Keep permissions from manifest only after children are copied.
        elif entry["type"] == "file":
            dst.parent.mkdir(parents=True, exist_ok=True)
            with (source / rel).open("rb") as src, dst.open("wb") as out:
                while chunk := src.read(1024 * 1024):
                    out.write(chunk)
                out.flush()
                os.fsync(out.fileno())
            os.chmod(dst, int(entry.get("mode", 0o644)))
        elif entry["type"] == "symlink":
            dst.parent.mkdir(parents=True, exist_ok=True)
            os.symlink(entry["target"], dst)
    # Apply directory modes bottom-up so a restrictive parent does not block children.
    for entry in sorted((e for e in entries if e["type"] == "dir"), key=lambda e: e["path"].count("/"), reverse=True):
        dst = destination / entry["path"]
        os.chmod(dst, int(entry.get("mode", 0o755)))
    # Make files read-only if requested without preventing verification reads.
    if read_only:
        for entry in entries:
            if entry["type"] == "file":
                dst = destination / entry["path"]
                os.chmod(dst, int(entry.get("mode", 0o644)) & ~0o222)
    errors = verify_tree(destination, manifest, strict=True, check_mode=not read_only)
    if errors:
        raise ManifestError("materialized tree verification failed: " + "; ".join(errors[:8]))
    return destination


def build_tar_image(
    source: Path,
    manifest: dict[str, Any],
    out_path: Path,
    *,
    include_manifest: bool = True,
    mtime: int = 0,
) -> dict[str, Any]:
    """Write a deterministic tar image containing only manifest entries + manifest.json."""
    validate_manifest(manifest)
    source = Path(source)
    out_path = Path(out_path)
    errors = verify_tree(source, manifest, strict=True, check_mode=True)
    if errors:
        raise ManifestError("source tree does not match manifest: " + "; ".join(errors[:8]))
    out_path.parent.mkdir(parents=True, exist_ok=True)
    fd, tmp_name = tempfile.mkstemp(prefix=out_path.name + ".tmp.", dir=out_path.parent)
    os.close(fd)
    tmp = Path(tmp_name)
    try:
        with tarfile.open(tmp, "w") as archive:
            entries = sorted(manifest["entries"], key=lambda e: e["path"])
            for entry in entries:
                info = _tar_info(entry, mtime)
                if entry["type"] == "file":
                    with (source / entry["path"]).open("rb") as stream:
                        archive.addfile(info, stream)
                else:
                    archive.addfile(info)
            if include_manifest:
                blob = (json.dumps(manifest, indent=2, sort_keys=True) + "\n").encode("utf-8")
                info = tarfile.TarInfo("manifest.json")
                info.uid = info.gid = 0
                info.uname = info.gname = ""
                info.mtime = mtime
                info.mode = 0o644
                info.size = len(blob)
                archive.addfile(info, __import__("io").BytesIO(blob))
        with tmp.open("rb") as stream:
            digest = hashlib.file_digest(stream, "sha256").hexdigest()
        os.replace(tmp, out_path)
    except BaseException:
        tmp.unlink(missing_ok=True)
        raise
    return {
        "path": str(out_path),
        "sha256": digest,
        "size": out_path.stat().st_size,
        "entries": len(manifest["entries"]),
    }


def materialize_tar_image(image: Path, destination: Path, *, read_only: bool = False) -> dict[str, Any]:
    """Safely unpack a project image, validate its embedded manifest and tree."""
    image = Path(image)
    destination = Path(destination)
    if destination.exists():
        raise FileExistsError(destination)
    destination.mkdir(parents=True)
    try:
        with tarfile.open(image, "r:") as archive:
            members = archive.getmembers()
            names = set()
            for member in members:
                rel = safe_relpath(member.name)
                if rel in names:
                    raise ManifestError(f"duplicate tar member: {rel}")
                names.add(rel)
                if member.issym():
                    if os.path.isabs(member.linkname):
                        raise ManifestError(f"absolute symlink in image: {rel}")
                elif not (member.isfile() or member.isdir()):
                    raise ManifestError(f"unsupported tar member type: {rel}")
            if "manifest.json" not in names:
                raise ManifestError("project image is missing manifest.json")
            manifest_member = archive.getmember("manifest.json")
            if not manifest_member.isfile():
                raise ManifestError("project image manifest.json is not a regular file")
            manifest = json.loads(archive.extractfile(manifest_member).read().decode("utf-8"))
            validate_manifest(manifest)
            expected = {e["path"] for e in manifest["entries"]}
            extra = names - expected - {"manifest.json"}
            if extra:
                raise ManifestError(f"project image has unmanifested members: {sorted(extra)[:5]}")
            archive.extractall(destination, filter="data")
            (destination / "manifest.json").unlink()
            # tarfile filter=data rejects unsafe links; still verify exact tree and hashes.
            if read_only:
                for entry in manifest["entries"]:
                    if entry["type"] == "file":
                        os.chmod(destination / entry["path"], int(entry.get("mode", 0o644)) & ~0o222)
            materialize_manifest = dict(manifest)
            # The tar metadata may not preserve directory modes in the same way; verify hashes
            # and strict path set, then compare modes only when requested.
            errors = verify_tree(destination, materialize_manifest, strict=True, check_mode=not read_only)
            if errors:
                raise ManifestError("project image verification failed: " + "; ".join(errors[:8]))
            return manifest
    except BaseException:
        shutil.rmtree(destination, ignore_errors=True)
        raise


def build_project_image(
    source: Path,
    out_path: Path,
    *,
    version: str,
    macos_build: str,
    component: str = "yoga-project",
    description: str = "",
    manifest_out: Path | None = None,
) -> tuple[dict[str, Any], dict[str, Any]]:
    manifest = build_manifest(source, version=version, macos_build=macos_build, component=component, description=description)
    if manifest_out is not None:
        write_manifest(manifest, manifest_out)
    info = build_tar_image(source, manifest, out_path)
    return manifest, info
