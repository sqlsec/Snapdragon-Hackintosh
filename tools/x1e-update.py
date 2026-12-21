#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host-side update/install/recovery frontend. See tools/update/ and docs/*/install.md."""
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from update.cli import main  # noqa: E402

if __name__ == "__main__":
    raise SystemExit(main())
