#!/usr/bin/env python3
"""Compatibility wrapper — use the unified single-tool builder `python3 build.py` at repo root."""
from __future__ import annotations

import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(ROOT))
import build  # noqa: E402


def main() -> None:
    # Translate legacy --exefs <dir> flag to --game <dir> for backwards compatibility
    argv = list(sys.argv[1:])
    translated: list[str] = []
    i = 0
    while i < len(argv):
        if argv[i] == "--exefs" and i + 1 < len(argv):
            translated += ["--game", argv[i + 1]]
            i += 2
        else:
            translated.append(argv[i])
            i += 1
    build.main(translated)


if __name__ == "__main__":
    main()
