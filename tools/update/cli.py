# SPDX-License-Identifier: MIT
"""Command line frontend for tools/update (host/Ubuntu Live/Tart, dry-run first)."""
from __future__ import annotations

import argparse
import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path

from . import atomic, incremental, install, manifest, payload, preboot, trust, upgrade


def _print(value: object) -> None:
    if isinstance(value, str):
        print(value)
    else:
        print(json.dumps(value, indent=2, sort_keys=True))


def _cmd_manifest_build(args: argparse.Namespace) -> int:
    m = manifest.build_manifest(
        Path(args.tree),
        version=args.version,
        macos_build=args.build,
        component=args.component,
        kind=args.kind,
        description=args.description,
    )
    if args.out:
        manifest.write_manifest(m, Path(args.out))
    _print({"entries": len(m["entries"]), "manifest": args.out or "-"})
    return 0


def _cmd_manifest_verify(args: argparse.Namespace) -> int:
    m = manifest.load_manifest(Path(args.manifest))
    errors = manifest.verify_tree(Path(args.tree), m, strict=not args.no_strict, check_mode=not args.no_mode)
    if errors:
        print("\n".join(errors), file=sys.stderr)
        return 1
    _print({"ok": True, "entries": len(m["entries"]), "strict": not args.no_strict})
    return 0


def _cmd_image_build(args: argparse.Namespace) -> int:
    m, info = payload.build_project_image(
        Path(args.tree),
        Path(args.out),
        version=args.version,
        macos_build=args.build,
        component=args.component,
        description=args.description,
        manifest_out=Path(args.manifest_out) if args.manifest_out else None,
    )
    _print(info)
    return 0


def _cmd_image_verify(args: argparse.Namespace) -> int:
    if args.dest:
        m = payload.materialize_tar_image(Path(args.image), Path(args.dest), read_only=args.read_only)
        _print({"ok": True, "entries": len(m["entries"]), "dest": args.dest})
    else:
        with tempfile.TemporaryDirectory(prefix="x1e-image-verify.") as tmp:
            m = payload.materialize_tar_image(Path(args.image), Path(tmp) / "tree", read_only=False)
            _print({"ok": True, "entries": len(m["entries"])})
    return 0


def _cmd_plan_update(args: argparse.Namespace) -> int:
    plan = atomic.build_plan(
        Path(args.source),
        Path(args.target),
        label=args.label,
        forbid_prefixes=[Path(p) for p in args.forbid_prefix],
        delete_extra=args.delete_extra,
    )
    if args.out:
        atomic.write_plan(plan, Path(args.out))
    _print({"label": plan["label"], "files": len(plan["files"]), "deletions": len(plan.get("deletions", [])), "out": args.out or "-"})
    return 0


def _cmd_apply_update(args: argparse.Namespace) -> int:
    plan = json.loads(Path(args.plan).read_text(encoding="utf-8"))
    result = atomic.apply_plan(
        plan,
        dry_run=args.dry_run,
        backup_dir=Path(args.backup_dir) if args.backup_dir else None,
        progress=(lambda line: print(line, file=sys.stderr)) if args.verbose else None,
    )
    _print(result)
    return 0


def _cmd_rollback_update(args: argparse.Namespace) -> int:
    result = atomic.rollback(
        Path(args.backup_dir),
        Path(args.target) if args.target else None,
        dry_run=args.dry_run,
    )
    _print(result)
    return 0


def _cmd_probe_layout(args: argparse.Namespace) -> int:
    if args.layout:
        layout = upgrade.parse_layout_file(Path(args.layout))
    else:
        if args.diskutil_plist:
            layout = upgrade.normalize_diskutil_layout(Path(args.diskutil_plist).read_bytes())
        else:
            result = subprocess.run(["/usr/sbin/diskutil", "apfs", "list", "-plist"], capture_output=True, check=True)
            layout = upgrade.normalize_diskutil_layout(result.stdout)
    container = upgrade.required_container(layout)
    if args.out:
        Path(args.out).write_text(json.dumps(layout, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    _print({"container_uuid": container.get("uuid"), "volumes": [v["role"] for v in container["volumes"]], "layout": args.out or "stdout"})
    return 0


def _cmd_plan_upgrade(args: argparse.Namespace) -> int:
    layout = upgrade.parse_layout_file(Path(args.layout))
    plan = upgrade.plan_upgrade(
        layout,
        source_version=args.source_version,
        target_version=args.target_version,
        source_system=Path(args.source_system),
        source_preboot=Path(args.source_preboot),
        target_system=Path(args.target_system),
        target_preboot=Path(args.target_preboot),
        data_root=Path(args.data_root),
        backup_dir=Path(args.backup_dir),
        hash_data=not args.no_hash_data,
    )
    if args.out:
        atomic._atomic_write_json(Path(args.out), plan)
    _print(plan)
    return 0


def _cmd_apply_upgrade(args: argparse.Namespace) -> int:
    plan = json.loads(Path(args.plan).read_text(encoding="utf-8"))
    _print(upgrade.apply_upgrade(plan, dry_run=args.dry_run))
    return 0


def _cmd_rollback_upgrade(args: argparse.Namespace) -> int:
    _print(upgrade.rollback_upgrade(Path(args.backup_dir), dry_run=args.dry_run))
    return 0


def _cmd_backup(args: argparse.Namespace) -> int:
    _print(install.backup_tree(Path(args.root), Path(args.archive), label=args.label, dry_run=args.dry_run))
    return 0


def _cmd_restore(args: argparse.Namespace) -> int:
    _print(
        install.restore_tree(
            Path(args.archive),
            Path(args.target),
            expected_sha256=args.sha256,
            backup_dir=Path(args.backup_dir) if args.backup_dir else None,
            dry_run=args.dry_run,
        )
    )
    return 0


def _cmd_preflight(args: argparse.Namespace) -> int:
    result = install.preflight(Path(args.root), required_paths=args.require)
    _print(result)
    return 0 if result["ok"] else 1


def _cmd_trust_scan(args: argparse.Namespace) -> int:
    result = trust.scan_tree(Path(args.root), strict=args.strict, verify_codesign=not args.no_codesign)
    if args.out:
        trust.write_scan(result, Path(args.out))
    _print(
        {
            "macho_files": result["macho_files"],
            "unsigned": result["unsigned"],
            "errors": result["errors"],
            "out": args.out or None,
        }
    )
    return 0


def _cmd_trust_module(args: argparse.Namespace) -> int:
    scan = json.loads(Path(args.from_scan).read_text(encoding="utf-8"))
    hashes: list[str] = []
    missing = []
    for record in scan.get("files", []):
        found = [s.get("cdhash") for s in record.get("slices", []) if s.get("signed") and s.get("cdhash")]
        if not found:
            missing.append(record.get("path"))
        hashes.extend(found)
    if missing:
        raise trust.TrustError("unsigned Mach-O files in scan: " + ", ".join(missing[:8]))
    _print(trust.build_trust_module(hashes, Path(args.out)))
    return 0


def _cmd_repair_preboot(args: argparse.Namespace) -> int:
    _print(preboot.repair(Path(args.root), apply=args.apply))
    return 0


def _cmd_trust_verify_module(args: argparse.Namespace) -> int:
    hashes = trust.verify_trust_module(Path(args.module))
    _print({"ok": True, "entries": len(hashes)})
    return 0


def _cmd_esp(args: argparse.Namespace) -> int:
    esp = args.esp or incremental.detect_esp_mount()
    if esp is None:
        raise incremental.UpdateError("ESP mountpoint not found; pass --esp <mountpoint>")
    kc_dir = args.kc_dir or incremental.resolve_kc_dir(args.efi_dir, args.kc_profile)
    plan = incremental.build_esp_plan(
        esp,
        efi_dir=args.efi_dir,
        kc_dir=kc_dir,
        config_path=args.config,
        machine_env_path=args.machine_env,
        profile=args.kc_profile,
        reset_config=args.reset_config,
    )
    incremental.print_esp_plan(plan)
    if not args.execute:
        print(
            "\nRead-only update plan. Add --execute to apply updates; "
            "APFS Data and other OS partitions are untouched."
        )
        return 0
    incremental.execute_esp_plan(
        plan,
        backup_root=args.backup_dir,
        arm_bootnext=not args.no_bootnext,
    )
    return 0


def _cmd_macos(args: argparse.Namespace) -> int:
    selected = [s.strip() for s in args.components.split(",") if s.strip()] if args.components else None
    if args.target:
        key = args.ssh_key
        if key is None and "X1E_LAB_KEY" in os.environ:
            key = Path(os.environ["X1E_LAB_KEY"])
        return incremental.run_macos_via_ssh(
            args.target,
            ssh_key=key,
            ssh_opts=args.ssh_opt,
            selected=selected,
            execute=args.execute,
            is_rollback=False,
            from_backup=None,
        )
    incremental.update_macos_local(
        args.root,
        repo_root=incremental.ROOT,
        selected=selected,
        execute=args.execute,
        run_codesign=not args.no_codesign,
    )
    return 0


def _cmd_rollback_domain(args: argparse.Namespace) -> int:
    if args.domain == "esp":
        esp = args.esp or incremental.detect_esp_mount()
        if esp is None:
            raise incremental.UpdateError("ESP mountpoint not found; pass --esp <mountpoint>")
        incremental.rollback_esp(
            esp,
            config_template=args.config,
            from_backup=args.from_backup,
            execute=args.execute,
            arm_bootnext=not args.no_bootnext,
        )
        return 0
    if args.target:
        key = args.ssh_key
        if key is None and "X1E_LAB_KEY" in os.environ:
            key = Path(os.environ["X1E_LAB_KEY"])
        return incremental.run_macos_via_ssh(
            args.target,
            ssh_key=key,
            ssh_opts=args.ssh_opt,
            selected=None,
            execute=args.execute,
            is_rollback=True,
            from_backup=str(args.from_backup) if args.from_backup else None,
        )
    incremental.rollback_macos_local(
        args.root,
        from_backup=args.from_backup,
        execute=args.execute,
        run_codesign=not args.no_codesign,
    )
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(prog="x1e-update", description=__doc__)
    sub = p.add_subparsers(dest="command", required=True)

    m = sub.add_parser("manifest")
    ms = m.add_subparsers(dest="subcommand", required=True)
    b = ms.add_parser("build")
    b.add_argument("--tree", required=True)
    b.add_argument("--version", required=True)
    b.add_argument("--build", required=True)
    b.add_argument("--component", required=True)
    b.add_argument("--kind", default="project")
    b.add_argument("--description", default="")
    b.add_argument("--out")
    b.set_defaults(func=_cmd_manifest_build)
    v = ms.add_parser("verify")
    v.add_argument("--tree", required=True)
    v.add_argument("--manifest", required=True)
    v.add_argument("--no-strict", action="store_true")
    v.add_argument("--no-mode", action="store_true")
    v.set_defaults(func=_cmd_manifest_verify)

    img = sub.add_parser("image")
    isub = img.add_subparsers(dest="subcommand", required=True)
    ib = isub.add_parser("build")
    ib.add_argument("--tree", required=True)
    ib.add_argument("--out", required=True)
    ib.add_argument("--version", required=True)
    ib.add_argument("--build", required=True)
    ib.add_argument("--component", default="yoga-project")
    ib.add_argument("--description", default="")
    ib.add_argument("--manifest-out")
    ib.set_defaults(func=_cmd_image_build)
    iv = isub.add_parser("verify")
    iv.add_argument("--image", required=True)
    iv.add_argument("--dest")
    iv.add_argument("--read-only", action="store_true")
    iv.set_defaults(func=_cmd_image_verify)

    pu = sub.add_parser("plan-update", help="plan a same-version ESP/project tree update")
    pu.add_argument("--source", required=True)
    pu.add_argument("--target", required=True)
    pu.add_argument("--label", default="esp-payload")
    pu.add_argument("--forbid-prefix", action="append", default=[])
    pu.add_argument("--delete-extra", action="store_true")
    pu.add_argument("--out")
    pu.set_defaults(func=_cmd_plan_update)
    au = sub.add_parser("apply-update")
    au.add_argument("--plan", required=True)
    au.add_argument("--backup-dir")
    au.add_argument("--dry-run", action="store_true")
    au.add_argument("--verbose", action="store_true")
    au.set_defaults(func=_cmd_apply_update)
    ru = sub.add_parser("rollback-update")
    ru.add_argument("--backup-dir", required=True)
    ru.add_argument("--target")
    ru.add_argument("--dry-run", action="store_true")
    ru.set_defaults(func=_cmd_rollback_update)

    pl = sub.add_parser("probe-layout")
    pl.add_argument("--layout")
    pl.add_argument("--diskutil-plist")
    pl.add_argument("--out")
    pl.set_defaults(func=_cmd_probe_layout)
    pg = sub.add_parser("plan-upgrade")
    pg.add_argument("--layout", required=True)
    pg.add_argument("--source-version", required=True)
    pg.add_argument("--target-version", required=True)
    pg.add_argument("--source-system", required=True)
    pg.add_argument("--source-preboot", required=True)
    pg.add_argument("--target-system", required=True)
    pg.add_argument("--target-preboot", required=True)
    pg.add_argument("--data-root", required=True)
    pg.add_argument("--backup-dir", required=True)
    pg.add_argument("--no-hash-data", action="store_true")
    pg.add_argument("--out")
    pg.set_defaults(func=_cmd_plan_upgrade)
    ag = sub.add_parser("apply-upgrade")
    ag.add_argument("--plan", required=True)
    ag.add_argument("--dry-run", action="store_true")
    ag.set_defaults(func=_cmd_apply_upgrade)
    rg = sub.add_parser("rollback-upgrade")
    rg.add_argument("--backup-dir", required=True)
    rg.add_argument("--dry-run", action="store_true")
    rg.set_defaults(func=_cmd_rollback_upgrade)

    esp = sub.add_parser("esp", help="incrementally update <ESP>/EFI/UniXNU/ (read-only plan by default)")
    esp.add_argument("--esp", type=Path, help="mounted FAT32 ESP / XBOOTLDR path (auto-detected on Linux)")
    esp.add_argument("--kc-profile", default="legacy", choices=("legacy", "26C60", "26C60-control"))
    esp.add_argument("--efi-dir", type=Path, default=incremental.ROOT / "build" / "efi")
    esp.add_argument("--kc-dir", type=Path, default=None)
    esp.add_argument("--config", type=Path, default=incremental.ROOT / "config" / "unixnu.toml")
    esp.add_argument("--machine-env", type=Path, default=incremental.ROOT / "config" / "machine.env")
    esp.add_argument("--backup-dir", type=Path, default=incremental.ROOT / "build" / "update-backup")
    esp.add_argument("--reset-config", action="store_true", help="do not preserve installed [boot] timeout/default settings")
    esp.add_argument("--no-bootnext", action="store_true", help="do not arm one-shot UEFI BootNext via efibootmgr on Linux")
    esp.add_argument("--execute", action="store_true", help="apply the update plan (default: read-only preview)")
    esp.set_defaults(func=_cmd_esp)

    mac = sub.add_parser("macos", help="incrementally update macOS userland components (local or SSH)")
    mac.add_argument("--root", type=Path, default=Path("/"), help="local macOS root path (default: /)")
    mac.add_argument("--target", help="remote running Yoga macOS SSH target (e.g. user@host)")
    mac.add_argument("--ssh-key", type=Path, default=None, help="optional SSH identity file for --target")
    mac.add_argument("--ssh-opt", action="append", default=[], help="extra ssh/scp -o option (repeatable)")
    mac.add_argument("--components", help="comma-separated component subset")
    mac.add_argument("--no-codesign", action="store_true", help="skip ad-hoc codesign (offline/non-Darwin tests)")
    mac.add_argument("--execute", action="store_true", help="apply the update plan (default: read-only preview)")
    mac.set_defaults(func=_cmd_macos)

    rb = sub.add_parser("rollback", help="roll back ESP (.prev / --from-backup) or macOS userland components")
    rb.add_argument("domain", nargs="?", default="esp", choices=("esp", "macos"))
    rb.add_argument("--esp", type=Path, help="mounted FAT32 ESP / XBOOTLDR path (for `rollback esp`)")
    rb.add_argument("--config", type=Path, default=incremental.ROOT / "config" / "unixnu.toml")
    rb.add_argument("--from-backup", type=Path, default=None, help="specific backup snapshot directory")
    rb.add_argument("--root", type=Path, default=Path("/"), help="local macOS root path (for `rollback macos`)")
    rb.add_argument("--target", help="remote running Yoga macOS SSH target (for `rollback macos`)")
    rb.add_argument("--ssh-key", type=Path, default=None)
    rb.add_argument("--ssh-opt", action="append", default=[])
    rb.add_argument("--no-codesign", action="store_true")
    rb.add_argument("--no-bootnext", action="store_true")
    rb.add_argument("--execute", action="store_true", help="apply the rollback (default: read-only preview)")
    rb.set_defaults(func=_cmd_rollback_domain)

    bk = sub.add_parser("backup")
    bk.add_argument("--root", required=True)
    bk.add_argument("--archive", required=True)
    bk.add_argument("--label", default="esp")
    bk.add_argument("--dry-run", action="store_true")
    bk.set_defaults(func=_cmd_backup)
    rs = sub.add_parser("restore")
    rs.add_argument("--archive", required=True)
    rs.add_argument("--target", required=True)
    rs.add_argument("--backup-dir")
    rs.add_argument("--sha256")
    rs.add_argument("--dry-run", action="store_true")
    rs.set_defaults(func=_cmd_restore)
    pf = sub.add_parser("preflight")
    pf.add_argument("--root", required=True)
    pf.add_argument("--require", action="append", default=[])
    pf.set_defaults(func=_cmd_preflight)

    rp = sub.add_parser("repair-preboot", help="diagnose/create Preboot com.apple.security.cryptexd state directory (issue #42)")
    rp.add_argument("--root", default="/System/Volumes/Preboot")
    rp.add_argument("--apply", action="store_true")
    rp.set_defaults(func=_cmd_repair_preboot)

    tr = sub.add_parser("trust")
    tsub = tr.add_subparsers(dest="subcommand", required=True)
    ts = tsub.add_parser("scan")
    ts.add_argument("--root", required=True)
    ts.add_argument("--strict", action="store_true")
    ts.add_argument("--no-codesign", action="store_true")
    ts.add_argument("--out")
    ts.set_defaults(func=_cmd_trust_scan)
    tm = tsub.add_parser("module")
    tm.add_argument("--from-scan", required=True)
    tm.add_argument("--out", required=True)
    tm.set_defaults(func=_cmd_trust_module)
    tv = tsub.add_parser("verify-module")
    tv.add_argument("module")
    tv.set_defaults(func=_cmd_trust_verify_module)
    return p


def main(argv: list[str] | None = None) -> int:
    parser = build_parser()
    args = parser.parse_args(argv)
    try:
        return int(args.func(args) or 0)
    except (manifest.ManifestError, atomic.UpdateError, incremental.UpdateError, upgrade.UpgradeError, install.InstallError, trust.TrustError, preboot.PrebootError, OSError, ValueError) as error:
        print(f"ERROR: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    raise SystemExit(main())
