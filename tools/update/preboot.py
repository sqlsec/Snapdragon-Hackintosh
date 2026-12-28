# SPDX-License-Identifier: MIT
"""Diagnose/repair the Preboot state directory required by cryptexd (issue #42).

Root cause measured on the custom 26C62 image: cryptexd's
_daemon_init_state_directory() calls mkdirat() for "com.apple.security.cryptexd"
under /var/db, /var/run and /System/Volumes/Preboot. The Preboot volume is
mounted with the read-only flag and lacks that directory, so mkdirat returns
EROFS (30) and cryptexd aborts with SIGABRT. Creating the directory (or
remounting Preboot read-write first) makes mkdirat return EEXIST, which
cryptexd accepts.
"""
from __future__ import annotations

import json
import os
import stat
from pathlib import Path
from typing import Any

NAME = "com.apple.security.cryptexd"
MODE = 0o705
UID = 0
GID = 0


class PrebootError(RuntimeError):
    pass


def inspect(root: Path) -> dict[str, Any]:
    root = Path(root)
    target = root / NAME
    if not root.is_dir():
        raise PrebootError(f"Preboot root is not a directory: {root}")
    info: dict[str, Any] = {"root": str(root), "target": str(target), "exists": target.exists(), "ok": False}
    if target.is_symlink():
        info["error"] = "target is a symlink"
        return info
    if target.exists():
        st = target.lstat()
        if not stat.S_ISDIR(st.st_mode):
            info["error"] = "target exists but is not a directory"
            return info
        info.update({"mode": f"{stat.S_IMODE(st.st_mode):04o}", "uid": st.st_uid, "gid": st.st_gid})
        info["ok"] = stat.S_IMODE(st.st_mode) == MODE or (stat.S_IMODE(st.st_mode) & 0o005) == 0o005
    else:
        info["reason"] = "cryptexd mkdirat would fail with EROFS if Preboot is read-only"
    return info


def repair(root: Path, *, apply: bool = False, remount_rw: bool = False) -> dict[str, Any]:
    root = Path(root)
    before = inspect(root)
    if before.get("ok"):
        return {"root": str(root), "changed": False, "dry_run": not apply, "before": before}
    if before.get("error"):
        raise PrebootError(before["error"])
    target = root / NAME
    if not apply:
        return {
            "root": str(root),
            "changed": False,
            "would_create": str(target),
            "dry_run": True,
            "before": before,
            "note": "run with --apply on a writable/offline Preboot root; on a live read-only Preboot mount remount rw first (mount -u -w /System/Volumes/Preboot)",
        }
    try:
        os.mkdir(target, MODE)
    except FileExistsError:
        pass
    except OSError as error:
        if error.errno == 30:
            raise PrebootError(
                "Preboot is mounted read-only (EROFS). Remount it read-write first, for example: "
                "sudo mount -u -w /System/Volumes/Preboot"
            ) from error
        raise
    os.chmod(target, MODE)
    try:
        if os.geteuid() == 0:
            os.chown(target, UID, GID)
    except PermissionError:
        pass
    after = inspect(root)
    if not after.get("ok"):
        raise PrebootError(f"repair did not produce a usable state directory: {after}")
    return {"root": str(root), "changed": True, "dry_run": False, "before": before, "after": after}


def main(argv: list[str] | None = None) -> int:
    import argparse

    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--root", type=Path, default=Path("/System/Volumes/Preboot"))
    ap.add_argument("--apply", action="store_true", help="create the directory (default is dry-run)")
    args = ap.parse_args(argv)
    try:
        result = repair(args.root, apply=args.apply)
    except (OSError, PrebootError) as error:
        print(f"ERROR: {error}")
        return 1
    print(json.dumps(result, indent=2, sort_keys=True))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
