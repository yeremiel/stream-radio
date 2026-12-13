#!/usr/bin/env python3
"""Download the UI font (Noto Sans CJK JP Bold, SIL Open Font License 1.1) into ui/fonts/.

The font is large, so it stays out of git (see .gitignore). Only the glyphs the UI uses are
embedded into the firmware at build time.
"""
import sys
import urllib.request
from pathlib import Path

FONT_URL = ("https://github.com/notofonts/noto-cjk/raw/main/Sans/OTF/Japanese/"
            "NotoSansCJKjp-Bold.otf")
FONT = Path(__file__).resolve().parent.parent / "ui" / "fonts" / "NotoSansCJKjp-Bold.otf"


def main() -> int:
    if FONT.is_file():
        print(f"font already present: {FONT.name}")
        return 0
    FONT.parent.mkdir(parents=True, exist_ok=True)
    with urllib.request.urlopen(FONT_URL, timeout=60) as response:
        FONT.write_bytes(response.read())
    print(f"font: {FONT.stat().st_size} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
