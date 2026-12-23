#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host-side update/install/recovery frontend. See tools/update/ and docs/*/install.md.

Incremental ESP/userland update and rollback subcommands are owned by
`tools/update.py`; extended toolkit commands live in `tools/update/`.
"""
import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def main(argv: list[str] | None = None) -> int:
    args = list(sys.argv[1:] if argv is None else argv)
    if args and args[0] in ("esp", "macos", "rollback"):
        os.execv(sys.executable, [sys.executable, str(ROOT / "tools" / "update.py"), *args])
    sys.path.insert(0, str(ROOT / "tools"))
    from update.cli import main as toolkit_main  # noqa: E402

    return toolkit_main(args)


if __name__ == "__main__":
    raise SystemExit(main())
