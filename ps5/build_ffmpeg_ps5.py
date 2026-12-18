#!/usr/bin/env python3
"""Compatibility wrapper — FFmpeg 7.1.1 is now auto-downloaded and built by `python3 build.py --stage deps`."""
from __future__ import annotations

import os
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
import build  # noqa: E402


def main() -> None:
    kit = build.KitPaths(Path(os.environ.get("PS5_KIT_ROOT", str(Path.home() / "ps5-kit"))))
    work_dir = ROOT / "build" / "ps5"
    jobs = max(2, (os.cpu_count() or 4) - 2)
    force = "--force" in sys.argv[1:]
    build.ensure_deps(kit, work_dir, jobs, force_ffmpeg=force)


if __name__ == "__main__":
    main()
