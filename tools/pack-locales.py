"""Run after editing translations. Keep English (also used for fallback) immediately readable."""
from pathlib import Path
import struct
import zlib

base = Path(__file__).resolve().parents[1] / "teams/base"
target = base / "native/catalogs"
target.mkdir(exist_ok=True)
for path in sorted((base / "locales").glob("*.yml")):
    if path.stem == "en":
        continue
    text = path.read_bytes()
    # Fixed gzip header, independent of the source timestamp and host OS.
    stream = zlib.compress(text, level=9, wbits=-15)
    data = bytes.fromhex("1f8b08000000000002ff") + stream + struct.pack("<II", zlib.crc32(text), len(text))
    assert zlib.decompress(data, wbits=31) == text
    (target / (path.name + ".gz")).write_bytes(data)
