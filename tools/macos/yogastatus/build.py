#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build, bundle and ad-hoc sign YogaStatus.app (arm64) into WORK/install/Applications.

Ported from OPP userland/menubar/build.py (BSD-2-Clause-Patent, yzddmr6) for the
YOGA 83ED local macOS toolchain. The app's name, identifier, author and repository
are defined here only; the app reads them from Info.plist.
"""
import argparse
import os
from pathlib import Path
import plistlib
import re
import shutil
import subprocess

SOURCE = Path(__file__).resolve().parent
NAME = 'YogaStatus'
IDENTIFIER = 'org.x1e.status'
AUTHOR = 'yzddmr6 (ErhaiStatus) and Snapdragon-Hackintosh contributors'
REPOSITORY = 'sqlsec/Snapdragon-Hackintosh'
MIN_MACOS = '14.0'
VERSION_DEFAULT = '0.1.0'
SOURCES = ('Registry', 'Prefs', 'Profile', 'SystemMetrics', 'Controls', 'UpdateChecker',
           'MenuBarRenderer', 'StatusPopoverView', 'main')
FRAMEWORKS = ('AppKit', 'Foundation', 'CoreFoundation', 'CoreGraphics', 'QuartzCore', 'CoreServices',
              'ApplicationServices', 'IOKit', 'ServiceManagement', 'SystemConfiguration')


def revision():
    def git(*args):
        result = subprocess.run(['git', '-C', str(SOURCE), *args], capture_output=True, text=True)
        return result.stdout.strip() if result.returncode == 0 else ''
    commit = git('log', '-1', '--format=%h', '--abbrev=7', '--', '.')
    return commit


def info_plist(version, commit):
    info = {
        'CFBundleIdentifier': IDENTIFIER,
        'CFBundleExecutable': NAME,
        'CFBundleName': NAME,
        'CFBundlePackageType': 'APPL',
        'CFBundleIconFile': 'AppIcon',
        'CFBundleDevelopmentRegion': 'en',
        'CFBundleLocalizations': ['en', 'zh-Hans'],
        'LSMinimumSystemVersion': MIN_MACOS,
        'LSUIElement': True,
        'NSHighResolutionCapable': True,
        'NSHumanReadableCopyright': 'Copyright (c) 2026 yzddmr6 and Snapdragon-Hackintosh contributors; BSD-2-Clause-Patent',
        'YogaStatusAuthor': 'yzddmr6',
        'YogaStatusRepository': REPOSITORY,
        'YogaStatusOrigin': 'OPP onepluspad-2pro-macos userland/menubar (yzddmr6), adapted for YOGA 83ED',
    }
    if version:
        info['CFBundleShortVersionString'] = info['CFBundleVersion'] = version
    if commit:
        info['YogaStatusCommit'] = commit
    return info


def build(work, version='', commit=''):
    work = Path(work).resolve()
    work.mkdir(parents=True, exist_ok=True)
    sdk = subprocess.check_output(['xcrun', '--show-sdk-path'], text=True).strip()
    cc = os.environ.get('CC', 'clang')
    signer = os.environ.get('SIGNER', 'codesign')
    if not version:
        version = os.environ.get('YOGA_STATUS_VERSION', VERSION_DEFAULT)
    if not commit:
        commit = os.environ.get('YOGA_STATUS_COMMIT', revision())
    flags = ['-arch', 'arm64', '-target', f'arm64-apple-macos{MIN_MACOS}', '-isysroot', sdk,
             '-Wall', '-Wextra', '-Werror', '-O2', '-fobjc-arc', '-fblocks',
             '-I', str(SOURCE)]
    objects = []
    for name in SOURCES:
        obj = work / f'yogastatus-{name}.o'
        subprocess.run([cc, *flags, '-c', str(SOURCE / f'{name}.m'), '-o', str(obj)], check=True)
        objects.append(str(obj))

    contents = work / f'install/Applications/{NAME}.app/Contents'
    macos = contents / 'MacOS'
    resources = contents / 'Resources'
    macos.mkdir(parents=True, exist_ok=True)
    resources.mkdir(parents=True, exist_ok=True)
    binary = macos / NAME
    info = info_plist(version, commit)
    (contents / 'Info.plist').write_bytes(plistlib.dumps(info))

    shutil.copyfile(SOURCE / 'AppIcon.icns', resources / 'AppIcon.icns')
    (resources / 'AppIcon.icns').chmod(0o644)
    for lang in ('en', 'zh-Hans'):
        lproj = resources / f'{lang}.lproj'
        lproj.mkdir(parents=True, exist_ok=True)
        dst = lproj / 'Localizable.strings'
        shutil.copyfile(SOURCE / f'{lang}.lproj/Localizable.strings', dst)
        dst.chmod(0o644)

    subprocess.run([
        cc, '-arch', 'arm64', '-target', f'arm64-apple-macos{MIN_MACOS}', '-isysroot', sdk,
        '-o', str(binary), *objects,
        *(v for f in FRAMEWORKS for v in ('-framework', f)), '-lobjc', '-lSystem',
    ], check=True)
    binary.chmod(0o755)
    # Ad-hoc sign the binary first and the complete bundle last so Info.plist and resources are bound.
    subprocess.run([signer, '--force', '--sign', '-', '--identifier', IDENTIFIER, str(binary)], check=True)
    subprocess.run([signer, '--force', '--deep', '--sign', '-', str(contents.parent)], check=True)
    subprocess.run([signer, '--verify', '--deep', '--strict', str(contents.parent)], check=True)
    return contents.parent


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument('work', type=Path)
    args = parser.parse_args()
    app = build(args.work)
    print(app)
