# SPDX-License-Identifier: MIT
"""Preserved-Data macOS version upgrade planning and offline-root execution (YGAP-02).

Real block-device upgrades are deliberately refused by this module. It plans
against APFS layout metadata and applies only to explicitly mounted offline
roots (for example a Tart VM or an offline disk image), replacing System and
Preboot contents while proving the Data tree was not modified. Real devices
must use the documented backup/asr workflow after user approval.
"""
from __future__ import annotations

import hashlib
import json
import os
import plistlib
import shutil
import stat
import time
from pathlib import Path
from typing import Any

from . import atomic

LAYOUT_FORMAT = "x1e-apfs-layout-v1"
ROLLOUT_FORMAT = "x1e-upgrade-plan-v1"
REQUIRED_ROLES = ("System", "Preboot", "Data")


class UpgradeError(RuntimeError):
    pass


def _role(value: str) -> str:
    mapping = {
        "system": "System",
        "os": "System",
        "preboot": "Preboot",
        "data": "Data",
        "recovery": "Recovery",
        "vm": "VM",
        "xart": "xART",
        "hardware": "Hardware",
    }
    return mapping.get(str(value).strip().lower(), str(value).strip())


def normalize_diskutil_layout(plist_bytes: bytes) -> dict[str, Any]:
    raw = plistlib.loads(plist_bytes)
    containers = []
    for container in raw.get("Containers", []):
        volumes = []
        for volume in container.get("Volumes", []):
            roles = [_role(r) for r in volume.get("Roles", []) if _role(r)]
            volumes.append(
                {
                    "role": roles[0] if roles else "Other",
                    "roles": roles,
                    "name": volume.get("Name", ""),
                    "uuid": volume.get("APFSVolumeUUID", ""),
                    "device": volume.get("DeviceIdentifier", ""),
                    "mount": volume.get("MountPoint", ""),
                    "capacity_in_use": int(volume.get("CapacityInUse", 0) or 0),
                    "sealed": bool(volume.get("Sealed", False)),
                }
            )
        containers.append(
            {
                "uuid": container.get("APFSContainerUUID", ""),
                "capacity": int(container.get("CapacityCeiling", 0) or 0),
                "volumes": volumes,
            }
        )
    layout = {"format": LAYOUT_FORMAT, "containers": containers}
    validate_layout(layout)
    return layout


def validate_layout(layout: dict[str, Any]) -> None:
    if layout.get("format") != LAYOUT_FORMAT:
        raise UpgradeError("unsupported APFS layout format")
    containers = layout.get("containers")
    if not isinstance(containers, list) or not containers:
        raise UpgradeError("layout has no APFS containers")
    for container in containers:
        if not isinstance(container, dict) or not isinstance(container.get("volumes"), list):
            raise UpgradeError("invalid container in layout")
        for volume in container["volumes"]:
            if not isinstance(volume, dict):
                raise UpgradeError("invalid volume in layout")
            if not isinstance(volume.get("role"), str):
                raise UpgradeError("layout volume missing role")


def parse_layout_file(path: Path) -> dict[str, Any]:
    data = Path(path).read_bytes()
    if data.lstrip().startswith(b"{"):
        layout = json.loads(data.decode("utf-8"))
        validate_layout(layout)
        return layout
    return normalize_diskutil_layout(data)


def required_container(layout: dict[str, Any]) -> dict[str, Any]:
    validate_layout(layout)
    matches = []
    for container in layout["containers"]:
        roles = {v["role"] for v in container["volumes"]}
        if set(REQUIRED_ROLES) <= roles:
            matches.append(container)
    if len(matches) != 1:
        raise UpgradeError(f"expected exactly one APFS container with {REQUIRED_ROLES}, found {len(matches)}")
    container = matches[0]
    for role in REQUIRED_ROLES:
        count = sum(1 for v in container["volumes"] if v["role"] == role)
        if count != 1:
            raise UpgradeError(f"container has {count} {role} volumes (expected 1)")
    return container


def fingerprint_tree(root: Path, *, hash_files: bool = True) -> dict[str, Any]:
    root = Path(root).resolve()
    if not root.is_dir():
        raise UpgradeError(f"not a directory: {root}")
    count = 0
    total = 0
    digest = hashlib.sha256()
    for current, dirs, names in os.walk(root, topdown=True, followlinks=False):
        dirs.sort()
        names.sort()
        cur = Path(current)
        rel_dir = cur.relative_to(root).as_posix()
        for name in names:
            path = cur / name
            rel = name if rel_dir == "." else f"{rel_dir}/{name}"
            if path.is_symlink():
                target = os.readlink(path)
                count += 1
                digest.update(f"L {rel} {target}\n".encode())
                continue
            st = path.lstat()
            if not stat.S_ISREG(st.st_mode):
                raise UpgradeError(f"unsupported node in tree: {rel}")
            count += 1
            total += st.st_size
            digest.update(f"F {rel} {st.st_size} {stat.S_IMODE(st.st_mode):o}\n".encode())
            if hash_files:
                with path.open("rb") as stream:
                    digest.update(hashlib.file_digest(stream, "sha256").digest())
    return {"files": count, "bytes": total, "sha256": digest.hexdigest(), "hash_files": hash_files}


def _tree_bytes(root: Path) -> int:
    total = 0
    for current, _, names in os.walk(root):
        for name in names:
            path = Path(current) / name
            if path.is_file() and not path.is_symlink():
                total += path.stat().st_size
    return total


def plan_upgrade(
    layout: dict[str, Any],
    *,
    source_version: str,
    target_version: str,
    source_system: Path,
    source_preboot: Path,
    target_system: Path,
    target_preboot: Path,
    data_root: Path,
    backup_dir: Path,
    hash_data: bool = True,
) -> dict[str, Any]:
    container = required_container(layout)
    volumes = {v["role"]: v for v in container["volumes"]}
    if source_version == target_version:
        raise UpgradeError("source and target versions are equal; use the same-version ESP/project update path")
    paths = {
        "system": Path(target_system).resolve(),
        "preboot": Path(target_preboot).resolve(),
        "data": Path(data_root).resolve(),
    }
    for name, path in paths.items():
        if not path.is_dir():
            raise UpgradeError(f"target {name} root is not a mounted directory: {path}")
    # Refuse any overlap: the upgrade engine is only allowed to replace System/Preboot.
    for a, b in (("system", "data"), ("preboot", "data"), ("system", "preboot")):
        pa, pb = paths[a], paths[b]
        if pa == pb or pb in pa.parents or pa in pb.parents:
            raise UpgradeError(f"target {a} and {b} roots overlap: {pa} / {pb}")
    src_sys = Path(source_system).resolve()
    src_pre = Path(source_preboot).resolve()
    for label, path in (("source system", src_sys), ("source preboot", src_pre)):
        if not path.is_dir() or not any(path.iterdir()):
            raise UpgradeError(f"{label} is missing or empty: {path}")
    backup_dir = Path(backup_dir).resolve()
    for path in (*paths.values(), src_sys, src_pre):
        if backup_dir == path or path in backup_dir.parents:
            raise UpgradeError(f"backup directory must be outside {path}: {backup_dir}")
    needed = _tree_bytes(src_sys) + _tree_bytes(src_pre)
    free_sys = shutil.disk_usage(paths["system"]).free
    free_pre = shutil.disk_usage(paths["preboot"]).free
    if free_sys < _tree_bytes(src_sys) + needed and free_sys < needed * 2:
        raise UpgradeError(f"insufficient free space for staged System update: need {needed * 2}, free {free_sys}")
    if free_pre < _tree_bytes(src_pre) * 2:
        raise UpgradeError(f"insufficient free space for staged Preboot update on {paths['preboot']}")
    data_before = fingerprint_tree(paths["data"], hash_files=hash_data)
    return {
        "format": ROLLOUT_FORMAT,
        "mode": "offline-roots",
        "container_uuid": container.get("uuid", ""),
        "volume_uuids": {role: volumes[role].get("uuid", "") for role in REQUIRED_ROLES},
        "source_version": source_version,
        "target_version": target_version,
        "source_system": str(src_sys),
        "source_preboot": str(src_pre),
        "target_system": str(paths["system"]),
        "target_preboot": str(paths["preboot"]),
        "data_root": str(paths["data"]),
        "backup_dir": str(backup_dir),
        "hash_data": hash_data,
        "data_before": data_before,
        "steps": [
            "backup existing System and Preboot trees",
            "replace System files from source tree (atomic per file, stale files backed up then removed)",
            "replace Preboot files from source tree (atomic per file, stale files backed up then removed)",
            "verify Data fingerprint is unchanged",
            "leave ESP/Data/partition table untouched by the upgrade engine",
        ],
    }


def validate_upgrade_plan(plan: dict[str, Any]) -> None:
    if plan.get("format") != ROLLOUT_FORMAT or plan.get("mode") != "offline-roots":
        raise UpgradeError("unsupported upgrade plan format/mode")
    for key in ("source_system", "source_preboot", "target_system", "target_preboot", "data_root", "backup_dir"):
        if not isinstance(plan.get(key), str) or not plan[key]:
            raise UpgradeError(f"upgrade plan missing {key}")
    if not plan.get("data_before"):
        raise UpgradeError("upgrade plan missing Data fingerprint")


def apply_upgrade(plan: dict[str, Any], *, dry_run: bool = False) -> dict[str, Any]:
    validate_upgrade_plan(plan)
    backup_dir = Path(plan["backup_dir"])
    data_root = Path(plan["data_root"])
    data_before = fingerprint_tree(data_root, hash_files=bool(plan.get("hash_data", True)))
    if data_before != plan["data_before"]:
        raise UpgradeError("Data tree changed since the upgrade plan was created")
    system_plan = atomic.build_plan(
        Path(plan["source_system"]),
        Path(plan["target_system"]),
        label=f"system-upgrade-{plan['target_version']}",
        delete_extra=True,
    )
    preboot_plan = atomic.build_plan(
        Path(plan["source_preboot"]),
        Path(plan["target_preboot"]),
        label=f"preboot-upgrade-{plan['target_version']}",
        delete_extra=True,
    )
    if dry_run:
        return {
            "dry_run": True,
            "system": atomic.apply_plan(system_plan, dry_run=True),
            "preboot": atomic.apply_plan(preboot_plan, dry_run=True),
            "data_unchanged": True,
        }
    backup_dir.mkdir(parents=True, exist_ok=True)
    atomic._atomic_write_json(backup_dir / "upgrade-plan.json", plan)
    system_backup = backup_dir / "system"
    preboot_backup = backup_dir / "preboot"
    result: dict[str, Any] = {"dry_run": False, "backup_dir": str(backup_dir)}
    try:
        result["system"] = atomic.apply_plan(system_plan, backup_dir=system_backup)
        result["preboot"] = atomic.apply_plan(preboot_plan, backup_dir=preboot_backup)
        data_after = fingerprint_tree(data_root, hash_files=bool(plan.get("hash_data", True)))
        if data_after != plan["data_before"]:
            raise UpgradeError("Data tree fingerprint changed during upgrade; rolling back System/Preboot")
        result["data_unchanged"] = True
        result["data_after"] = data_after
        (backup_dir / "result.json").write_text(json.dumps(result, indent=2, sort_keys=True) + "\n", encoding="utf-8")
        return result
    except BaseException:
        # Restore both roots if either apply or the Data check failed.
        for backup in (preboot_backup, system_backup):
            try:
                if backup.exists():
                    atomic.rollback(backup)
            except Exception:
                pass
        raise


def rollback_upgrade(backup_dir: Path, *, dry_run: bool = False) -> dict[str, Any]:
    backup_dir = Path(backup_dir).resolve()
    result: dict[str, Any] = {"dry_run": dry_run, "backup_dir": str(backup_dir)}
    for name in ("preboot", "system"):
        sub = backup_dir / name
        if sub.exists():
            result[name] = atomic.rollback(sub, dry_run=dry_run)
    if not any(name in result for name in ("system", "preboot")):
        raise UpgradeError(f"no System/Preboot backup found under {backup_dir}")
    return result
