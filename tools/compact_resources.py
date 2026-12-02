"""Retain pinned framework resources reachable from this APK and runtime."""
import argparse
from pathlib import Path
import re
import struct
import zipfile
import zlib

TABLE, POOL, PACKAGE, TYPE, SPEC = 2, 1, 0x200, 0x201, 0x202
NO_ENTRY = 0xffffffff


def u16(data, at):
    return struct.unpack_from("<H", data, at)[0]


def u32(data, at):
    return struct.unpack_from("<I", data, at)[0]


def chunks(data, start):
    while start < len(data):
        kind, header, size = struct.unpack_from("<HHI", data, start)
        if not 8 <= header <= size <= len(data) - start:
            raise ValueError(f"Invalid chunk at {start:#x}")
        yield kind, data[start:start+size]
        start += size


def resized(header, payload):
    head = bytearray(header)
    struct.pack_into("<I", head, 4, len(head)+len(payload))
    return bytes(head)+payload


def values(entry):
    header = u16(entry, 0)
    if u16(entry, 2) & 1:
        return [header+12*i+4 for i in range(u32(entry, 12))]
    return [header]


def entries(chunk):
    header, start = u16(chunk, 2), u32(chunk, 16)
    if chunk[9] != 0:
        raise ValueError("Expected the pinned API 30 table's dense entries")
    for i in range(u32(chunk, 12)):
        offset = u32(chunk, header+4*i)
        if offset != NO_ENTRY:
            at = start+offset
            length = u16(chunk, at) + (12*u32(chunk, at+12) if u16(chunk, at+2)&1 else 8)
            yield 0x01000000 | chunk[8]<<16 | i, chunk[at:at+length]


def apk_refs(path, valid):
    found = set()
    with zipfile.ZipFile(path) as apk:
        for name in apk.namelist():
            if not (name.endswith((".xml", ".dex")) or name == "resources.arsc"):
                continue
            data = apk.read(name)
            for match in re.finditer(rb"(?=...\x01)", data, re.DOTALL):
                offset=match.start()
                if name.endswith(".dex"):
                    # Literal const instruction or a four-byte encoded VALUE_INT.
                    if not ((offset>=2 and offset%2==0 and data[offset-2]==0x14) or
                            (offset and data[offset-1]==0x64)):
                        continue
                elif offset%4:
                    continue
                value=u32(data, offset)
                if value in valid:
                    found.add(value)
            if name.endswith(".dex"):
                for match in re.finditer(rb"\x00\x03\x04\x00", data):
                    at=match.start()
                    if at%2 or at+8>len(data):
                        continue
                    count=u32(data, at+4)
                    if count>(len(data)-at-8)//4:
                        continue
                    found.update(u32(data, at+8+4*i) for i in range(count)
                                 if u32(data, at+8+4*i) in valid)
    return found


def compact_pool(pool, keep):
    head = u16(pool, 2)
    count, style_count, flags, strings, styles = struct.unpack_from("<5I", pool, 8)
    offsets = [NO_ENTRY]*style_count
    spans = {}
    pending = list(keep)
    while pending:
        index = pending.pop()
        if index >= style_count or index in spans:
            continue
        offset = u32(pool, head+4*(count+index))
        if offset == NO_ENTRY:
            continue
        start = at = styles+offset
        while (tag := u32(pool, at)) != NO_ENTRY:
            if tag not in keep:
                keep.add(tag)
                pending.append(tag)
            at += 12
        spans[index] = pool[start:at+12]
    utf8 = flags & 0x100
    empty = b"\0\0\0" if utf8 else b"\0\0\0\0"
    text = bytearray(empty)
    pointers = bytearray(count*4)
    # An offset may be shared or strings may appear in a different order.
    boundaries = sorted({u32(pool, head+i*4) for i in range(count)})
    limits = dict(zip(boundaries, boundaries[1:]+[(styles or len(pool))-strings]))
    for index in sorted(keep):
        offset = u32(pool, head+4*index)
        struct.pack_into("<I", pointers, index*4, len(text))
        text.extend(pool[strings+offset:strings+limits[offset]])
    text.extend(bytes(-len(text)%4))
    style_data = bytearray()
    for index, content in sorted(spans.items()):
        offsets[index] = len(style_data)
        style_data.extend(content)
    header = bytearray(pool[:head])
    struct.pack_into("<I", header, 16, flags & ~1)  # sparse replacement is unsorted
    struct.pack_into("<I", header, 24, strings+len(text) if style_data else 0)
    return resized(header, pointers+struct.pack(f"<{style_count}I", *offsets)+text+style_data)


def compact(source, apk, runtime):
    header = u16(source, 2)
    root = list(chunks(source, header))
    if u16(source, 0) != TABLE or [kind for kind, _ in root] != [POOL, PACKAGE]:
        raise ValueError("Expected a single framework package")
    pool, package = (chunk for _, chunk in root)
    package_header = u16(package, 2)
    parts = list(chunks(package, package_header))
    valid = set()
    dependencies = {}
    for kind, item in parts:
        if kind != TYPE:
            continue
        for identity, entry in entries(item):
            valid.add(identity)
            refs = dependencies.setdefault(identity, set())
            if u16(entry, 2)&1:
                refs.add(u32(entry, 8))
                refs.update(u32(entry, at-4) for at in values(entry))
            refs.update(u32(entry, at+4) for at in values(entry) if entry[at+3] in (1, 2, 7, 8))

    keep = apk_refs(apk, valid)
    for name in ("source/android/apk.c", "source/android/framework"):
        path = runtime / name
        for file in path.glob("*.inc") if path.is_dir() else [path]:
            if file.stat().st_size < 1_000_000:
                keep.update(int(match, 16) for match in re.findall(
                    rb"\b0x01[0-9a-f]{6}\b", file.read_bytes(), re.IGNORECASE))
    keep &= valid
    pending = list(keep)
    while pending:
        references = dependencies[pending.pop()] & valid - keep
        pending.extend(references)
        keep.update(references)

    strings = set()
    output = []
    for kind, item in parts:
        if kind != TYPE:
            output.append(item)
            continue
        selected = [(identity & 0xffff, entry) for identity, entry in entries(item) if identity in keep]
        if not selected:
            continue
        count = selected[-1][0]+1
        head = bytearray(item[:u16(item, 2)])
        index = bytearray(b"\xff"*(count*4))
        data = bytearray()
        for i, entry in selected:
            strings.update(u32(entry, at+4) for at in values(entry) if entry[at+3] == 3)
            struct.pack_into("<I", index, i*4, len(data))
            data.extend(entry)
        struct.pack_into("<II", head, 12, count, len(head)+len(index))
        output.append(resized(head, index+data))

    reduced = resized(source[:header], compact_pool(pool, strings)+
                      resized(package[:package_header], b"".join(output)))
    print(f"Framework resource IDs retained: {len(keep)}/{len(valid)}")
    return reduced


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("apk", type=Path)
    parser.add_argument("framework_zlib", type=Path)
    parser.add_argument("runtime", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    reduced = compact(zlib.decompress(args.framework_zlib.read_bytes()), args.apk, args.runtime)
    packed = zlib.compress(reduced, 9)
    args.output.write_bytes(packed)
    print(f"Resource table: {len(reduced)} bytes, {len(packed)} compressed")
