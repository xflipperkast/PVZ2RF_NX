#!/usr/bin/env python3
"""Verify pinned Android fonts, optionally including their embedded NRO namespace."""
import argparse
import hashlib
import json
from pathlib import Path
import struct

ROOT = Path(__file__).resolve().parents[2]
FONTS = ROOT / "romfs/system/fonts"


def nro_files(path):
    data = path.read_bytes()
    assert data[0x10:0x14] == b"NRO0", "Invalid NRO header"
    asset_start = struct.unpack_from("<I", data, 0x18)[0]
    assert data[asset_start:asset_start + 4] == b"ASET", "NRO has no asset section"
    offset, size = struct.unpack_from("<QQ", data, asset_start + 0x28)
    start = asset_start + offset
    assert size >= 80 and start + size <= len(data), "Invalid NRO RomFS bounds"
    romfs = data[start:start + size]
    header = struct.unpack_from("<10Q", romfs)
    assert header[0] == 80, "Invalid RomFS header"
    directories = romfs[header[3]:header[3] + header[4]]
    table = romfs[header[7]:header[7] + header[8]]
    assert len(directories) == header[4] and len(table) == header[8]

    def directory(offset):
        parts, seen = [], set()
        while offset:
            assert offset not in seen and offset + 24 <= len(directories), "Invalid directory chain"
            seen.add(offset)
            parent, _, _, _, _, length = struct.unpack_from("<6I", directories, offset)
            assert offset + 24 + length <= len(directories)
            parts.append(directories[offset + 24:offset + 24 + length].decode())
            offset = parent
        return "/".join(reversed(parts))

    files, offset = {}, 0
    while offset < len(table):
        assert offset + 32 <= len(table)
        parent, _, data_offset, length, _, name_length = struct.unpack_from("<IIQQII", table, offset)
        assert offset + 32 + name_length <= len(table)
        name = table[offset + 32:offset + 32 + name_length].decode()
        begin = header[9] + data_offset
        assert begin + length <= len(romfs)
        files[directory(parent) + "/" + name] = romfs[begin:begin + length]
        offset += (32 + name_length + 3) & ~3
    return files


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--nro", type=Path)
    args = parser.parse_args()
    manifest_bytes = (FONTS / "manifest.json").read_bytes()
    manifest = json.loads(manifest_bytes)
    assert manifest["license"] == "Apache-2.0"
    embedded = nro_files(args.nro) if args.nro else None
    for name, info in manifest["files"].items():
        data = (FONTS / name).read_bytes()
        assert len(data) == info["bytes"] and hashlib.sha256(data).hexdigest() == info["sha256"], name
        if embedded is not None:
            assert embedded.get("system/fonts/" + name) == data, "NRO font mismatch: " + name
    if embedded is not None:
        assert embedded.get("system/fonts/manifest.json") == manifest_bytes
    print("Android font assets: pinned hashes/notices" + (" and NRO RomFS paths" if embedded is not None else "") + " PASS")


if __name__ == "__main__":
    main()
