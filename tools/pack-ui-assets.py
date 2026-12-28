#!/usr/bin/env python3
"""Packs compressible UI assets (fonts, emoji/emoticon/sticker TSVs, and SVG symbols) with deterministic gzip-9.

    python tools/pack-ui-assets.py            writes teams/ui_kit/native/packed/*
    python tools/pack-ui-assets.py --verify   ends with 1 when any packed file does not match its source

Run after editing teams/ui_kit/assets/{fonts/GoogleSansFlex-*,emoji/*.tsv,emoticons.tsv,stickers.tsv,symbols/*.svg}.
PNGs (fluent-emoji, app icon) stay as-is; the app icon is served from teams/base to avoid embedding it twice.
"""
from __future__ import annotations

from pathlib import Path
import struct
import sys
import zlib

ASSETS = Path(__file__).resolve().parent.parent / "teams" / "ui_kit" / "assets"
PACKED = Path(__file__).resolve().parent.parent / "teams" / "ui_kit" / "native" / "packed"

SINGLE_FILES = [
    ("emoji/emoji-en.tsv", "emoji-en.tsv.gz"),
    ("emoji/emoji.tsv", "emoji.tsv.gz"),
    ("emoticons.tsv", "emoticons.tsv.gz"),
    ("stickers.tsv", "stickers.tsv.gz"),
    ("fonts/GoogleSansFlex-Bold.ttf", "GoogleSansFlex-Bold.ttf.gz"),
    ("fonts/GoogleSansFlex-Italic.ttf", "GoogleSansFlex-Italic.ttf.gz"),
    ("fonts/GoogleSansFlex-Regular.ttf", "GoogleSansFlex-Regular.ttf.gz"),
    ("fonts/GoogleSansFlex-SemiBold.ttf", "GoogleSansFlex-SemiBold.ttf.gz"),
]


def gzip_deterministic(data: bytes) -> bytes:
    stream = zlib.compress(data, level=9, wbits=-15)
    gz = bytes.fromhex("1f8b08000000000002ff") + stream + struct.pack("<II", zlib.crc32(data) & 0xFFFFFFFF, len(data) & 0xFFFFFFFF)
    assert zlib.decompress(gz, wbits=31) == data
    return gz


def build_symbols_pack() -> bytes:
    # Format "SYM1" + u32 count + count * (u16 name_len, u16 body_len, name bytes, body bytes), sorted by name.
    svgs = sorted((ASSETS / "symbols").glob("*.svg"))
    out = bytearray(b"SYM1" + struct.pack("<I", len(svgs)))
    for p in svgs:
        name = f"symbols/{p.name}".encode("utf-8")
        body = p.read_bytes()
        assert len(name) < 65536 and len(body) < 65536
        out.extend(struct.pack("<HH", len(name), len(body)))
        out.extend(name)
        out.extend(body)
    return gzip_deterministic(bytes(out))


def build_all() -> dict[str, bytes]:
    built: dict[str, bytes] = {}
    for src, dst in SINGLE_FILES:
        built[dst] = gzip_deterministic((ASSETS / src).read_bytes())
    built["symbols.bin.gz"] = build_symbols_pack()
    return built


def main() -> int:
    built = build_all()
    if "--verify" in sys.argv:
        for name, data in built.items():
            path = PACKED / name
            if not path.exists() or path.read_bytes() != data:
                print(f"mismatch: {path}", file=sys.stderr)
                return 1
        return 0
    PACKED.mkdir(parents=True, exist_ok=True)
    for name, data in built.items():
        (PACKED / name).write_bytes(data)
        print(f"{name:32s}: {len(data):8,d} bytes")
    print(f"total packed: {sum(len(d) for d in built.values()):,} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
