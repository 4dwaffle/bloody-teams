#!/usr/bin/env python3
"""Takes the pictures of flags and keycaps out of NotoColorEmoji.ttf: the app shows no other glyph of it, and the font is 12 times as large.

    python tools/pack-noto-flags.py            writes teams/ui_kit/assets/fonts/noto-flags.bin
    python tools/pack-noto-flags.py --verify   ends with 1 when that file is not what the font gives

The PNGs stay as they are in the font. teams/ui_kit/native/noto.c describes and reads the pack.
"""

from __future__ import annotations

import struct
import sys
from pathlib import Path

FONTS = Path(__file__).resolve().parent.parent / "teams" / "ui_kit" / "assets" / "fonts"


def parse_font(font: bytes) -> dict[str, tuple[int, int]]:
    num_tables = struct.unpack(">H", font[4:6])[0]
    tables: dict[str, tuple[int, int]] = {}
    for i in range(num_tables):
        row = 12 + 16 * i
        tag = font[row : row + 4].decode("latin1")
        off, length = struct.unpack(">II", font[row + 8 : row + 16])
        tables[tag] = (off, length)
    return tables


def extract_noto_png(font: bytes, tables: dict[str, tuple[int, int]], codes: tuple[int, ...]) -> bytes | None:
    def u16(at: int) -> int:
        return struct.unpack(">H", font[at : at + 2])[0] if at + 2 <= len(font) else 0

    def u32(at: int) -> int:
        return struct.unpack(">I", font[at : at + 4])[0] if at + 4 <= len(font) else 0

    def glyph_of(code: int) -> int:
        cmap = tables["cmap"][0]
        for i in range(u16(cmap + 2)):
            sub = cmap + u32(cmap + 4 + 8 * i + 4)
            if u16(sub) != 12:
                continue
            for g in range(u32(sub + 12)):
                row = sub + 16 + 12 * g
                if row + 12 > len(font):
                    break
                start, end, gid = u32(row), u32(row + 4), u32(row + 8)
                if start <= code <= end:
                    return gid + code - start
        return 0

    def covered(cov: int, glyph: int) -> int:
        fmt, n = u16(cov), u16(cov + 2)
        if fmt == 1:
            for i in range(n):
                if u16(cov + 4 + 2 * i) == glyph:
                    return i
        else:
            for i in range(n):
                row = cov + 4 + 6 * i
                if u16(row) <= glyph <= u16(row + 2):
                    return u16(row + 4) + glyph - u16(row)
        return -1

    def ligature(glyphs: list[int]) -> int:
        lst = tables["GSUB"][0]
        lst += u16(lst + 8)
        for l_idx in range(u16(lst)):
            look = lst + u16(lst + 2 + 2 * l_idx)
            if u16(look) != 4:
                continue
            for s_idx in range(u16(look + 4)):
                sub = look + u16(look + 6 + 2 * s_idx)
                at = covered(sub + u16(sub + 2), glyphs[0])
                if at < 0:
                    continue
                lset = sub + u16(sub + 6 + 2 * at)
                for k in range(u16(lset)):
                    lig = lset + u16(lset + 2 + 2 * k)
                    if u16(lig + 2) != len(glyphs):
                        continue
                    if all(u16(lig + 4 + 2 * (j - 1)) == glyphs[j] for j in range(1, len(glyphs))):
                        return u16(lig)
        return 0

    glyphs = [glyph_of(c) for c in codes]
    if any(g == 0 for g in glyphs):
        return None
    glyph = glyphs[0] if len(glyphs) == 1 else ligature(glyphs)
    if glyph == 0:
        return None

    cblc, cbdt = tables["CBLC"][0], tables["CBDT"][0]
    idx_tables = cblc + u32(cblc + 8)
    for i in range(u32(cblc + 16)):
        row = idx_tables + 8 * i
        first, last = u16(row), u16(row + 2)
        if not (first <= glyph <= last):
            continue
        head = idx_tables + u32(row + 4)
        if u16(head) != 1 or u16(head + 2) != 17:
            continue
        at = cbdt + u32(head + 4) + u32(head + 8 + 4 * (glyph - first))
        length = u32(at + 5)
        if length == 0 or at + 9 + length > len(font):
            return None
        return font[at + 9 : at + 9 + length]
    return None


def wanted_sequences() -> list[tuple[int, ...]]:
    seqs: list[tuple[int, ...]] = []
    for a in range(0x1F1E6, 0x1F200):
        for b in range(0x1F1E6, 0x1F200):
            seqs.append((a, b))
    for land in ("gbeng", "gbsct", "gbwls"):
        seqs.append((0x1F3F4, *(0xE0000 + ord(c) for c in land), 0xE007F))
    for ch in "0123456789#*":
        seqs.append((ord(ch), 0x20E3))
    return seqs


def build_pack(entries: list[tuple[tuple[int, ...], bytes]]) -> bytes:
    # noto.c searches by halves in this order.
    entries = sorted(entries, key=lambda item: (len(item[0]), item[0]))
    count = len(entries)
    header_size = 8
    index_size = count * 16
    codes_blob = bytearray()
    codes_offsets: list[int] = []
    codes_base = header_size + index_size
    for codes, _ in entries:
        codes_offsets.append(codes_base + len(codes_blob))
        for c in codes:
            codes_blob.extend(struct.pack("<I", c))

    png_base = codes_base + len(codes_blob)
    png_blob = bytearray()
    index_blob = bytearray()
    for (codes, png), c_off in zip(entries, codes_offsets):
        p_off = png_base + len(png_blob)
        index_blob.extend(struct.pack("<IIII", c_off, len(codes), p_off, len(png)))
        png_blob.extend(png)

    return b"NTF1" + struct.pack("<I", count) + bytes(index_blob) + bytes(codes_blob) + bytes(png_blob)


def main() -> int:
    font = (FONTS / "NotoColorEmoji.ttf").read_bytes()
    tables = parse_font(font)
    found = [(codes, extract_noto_png(font, tables, codes)) for codes in wanted_sequences()]
    pack = build_pack([(codes, png) for codes, png in found if png is not None])
    out = FONTS / "noto-flags.bin"
    if "--verify" in sys.argv:
        return 0 if out.read_bytes() == pack else 1
    out.write_bytes(pack)
    print(f"{out.name}: {struct.unpack('<I', pack[4:8])[0]} pictures, {len(pack):,} bytes")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
