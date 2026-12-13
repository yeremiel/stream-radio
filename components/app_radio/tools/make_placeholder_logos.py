#!/usr/bin/env python3
"""Write a plain placeholder PNG (ui/logos/<id>.png) for every id in stations.json that has no
logo yet, so the project builds without real artwork. Replace them with your own images."""
import json
import struct
import sys
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parent.parent
WIDTH, HEIGHT = 336, 150


def png(width: int, height: int, rgb: tuple[int, int, int]) -> bytes:
    def chunk(tag: bytes, data: bytes) -> bytes:
        body = tag + data
        return struct.pack(">I", len(data)) + body + struct.pack(">I", zlib.crc32(body))

    row = b"\x00" + bytes(rgb) * width
    raw = row * height
    return (b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw))
            + chunk(b"IEND", b""))


def main() -> int:
    stations = json.loads((HERE / "stations.json").read_text())["stations"]
    out = HERE / "ui" / "logos"
    out.mkdir(parents=True, exist_ok=True)
    for index, station in enumerate(stations):
        target = out / f"{station['id']}.png"
        if not target.is_file():
            shade = 200 + (index * 17) % 40
            target.write_bytes(png(WIDTH, HEIGHT, (shade, shade, shade)))
            print(f"created {target.name}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
