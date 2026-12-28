#!/usr/bin/env python3
"""Run after editing translations. Keep English (also used for fallback) immediately readable.

    python tools/pack-locales.py            writes teams/base/native/catalogs/*.yml.gz
    python tools/pack-locales.py --verify   ends with 1 when any packed catalog does not match

Non-English catalogs omit the repeated English keys: they store header "LCK1\\n" followed by one
value per sorted English key (0x01 when a partial locale omits a key), gzip-9 compressed.
"""
from __future__ import annotations

from pathlib import Path
import struct
import sys
import zlib


def parse_yaml(text: str) -> dict[str, str]:
    texts: dict[str, str] = {}
    path: list[tuple[str, int]] = []
    for line in text.splitlines():
        indent = len(line) - len(line.lstrip(" "))
        entry = line[indent:]
        if not entry or entry.startswith("#") or not entry.strip():
            continue
        while path and path[-1][1] >= indent:
            path.pop()
        at = 0
        if entry[0] in ('"', "'"):
            q = entry[0]
            at = 1
            while at < len(entry) and entry[at] != q:
                at += 1
        while at < len(entry) and entry[at] != ":":
            at += 1
        if at >= len(entry):
            continue

        def unquote(raw: str) -> str:
            if len(raw) < 2 or raw[-1] != raw[0]:
                return raw
            if raw[0] == "'":
                return raw[1:-1].replace("''", "'")
            if raw[0] != '"':
                return raw
            inner = raw[1:-1]
            out: list[str] = []
            i = 0
            while i < len(inner):
                if inner[i] == "\\" and i + 1 < len(inner):
                    out.append(inner[i + 1])
                    i += 2
                else:
                    out.append(inner[i])
                    i += 1
            return "".join(out)

        key = unquote(entry[:at].strip())
        value = entry[at + 1 :].strip()
        if indent == 0 and key.startswith("_"):
            continue
        if not value:
            path.append((key, indent))
            continue
        full = ".".join([step[0] for step in path] + [key])
        texts[full] = unquote(value)
    return texts


def gzip_deterministic(data: bytes) -> bytes:
    # Fixed gzip header, independent of the source timestamp and host OS.
    stream = zlib.compress(data, level=9, wbits=-15)
    gz = bytes.fromhex("1f8b08000000000002ff") + stream + struct.pack("<II", zlib.crc32(data) & 0xFFFFFFFF, len(data) & 0xFFFFFFFF)
    assert zlib.decompress(gz, wbits=31) == data
    return gz


def main() -> int:
    base = Path(__file__).resolve().parents[1] / "teams/base"
    target = base / "native/catalogs"
    target.mkdir(exist_ok=True)
    en_keys = sorted(parse_yaml((base / "locales/en.yml").read_text(encoding="utf-8")).keys())
    verify = "--verify" in sys.argv
    for path in sorted((base / "locales").glob("*.yml")):
        if path.stem == "en":
            continue
        parsed = parse_yaml(path.read_text(encoding="utf-8"))
        extra = set(parsed.keys()) - set(en_keys)
        assert not extra, f"{path.name} has keys not in en.yml: {sorted(extra)[:5]}"
        lines: list[str] = ["LCK1"]
        for k in en_keys:
            if k in parsed:
                v = parsed[k]
                assert "\n" not in v and "\r" not in v and "\x01" not in v, f"bad char in {path.name}:{k}"
                lines.append(v)
            else:
                lines.append("\x01")
        data = gzip_deterministic(("\n".join(lines) + "\n").encode("utf-8"))
        out = target / (path.name + ".gz")
        if verify:
            if not out.exists() or out.read_bytes() != data:
                print(f"mismatch: {out}", file=sys.stderr)
                return 1
        else:
            out.write_bytes(data)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
