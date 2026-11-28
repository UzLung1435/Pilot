#!/usr/bin/env python3
"""Read-only verification of the A7C II native-menu points used by menu_ui.

Every expectation below was checked in IDA against appFw.so.i64 for the
ILCE-7CM2 2.01 image; this script reproduces the byte-level part offline.
"""
from __future__ import annotations

import argparse
import hashlib
import struct
from pathlib import Path

EXPECTED_SHA = {
    "2ea02f7ecbc5bb917316fe8ef4ce5ffd87eb66efaae78ba2ce11420552df539b",
    "1aaeb8fbe0297950cab454d498d1a5ba874f91542aa2737aae27a73971e324d7",
}

# Branch instructions that are replaced with veneer branches.
WORDS = {
    0x2001EB4: 0x9421E3D5,
    0x1E0F990: 0x94155C0C,
    0x1B6DCD8: 0x97FFE42D,
    0x1B6DE94: 0x97FFE451,
    0x1BF20E0: 0x52800020,  # mov w0, #1
    0x1BF20E4: 0xD65F03C0,  # ret
    0x5A21D80: 0x021C6542,  # own descriptor template
    0x5A21D94: 0x00000B81,
    0x5A21DA0: 0x00000220,  # info screen
    0x5A21DA4: 0x000004B7,
    # callee-side inline hooks (main backend)
    0x287AE08: 0xD002AEA0,
    0x23669C0: 0xA9BC7BFD,
    0x1B66D8C: 0xA9BC7BFD,
    0x1B66FD8: 0xB0020140,
    # callee-side inline hooks (list backend)
    0x1934974: 0xA9BC7BFD,
    0x1B5EA88: 0xA9B97BFD,
    0x1B598B0: 0xA9BC7BFD,
    0x2182670: 0xA9B77BFD,
}

HOOK_PROLOGUES = {
    0x287AE08: (0xD002AEA0, 0x91136000, 0x9140C800, 0x91266000),
    0x23669C0: (0xA9BC7BFD, 0x910003FD, 0xA90363F7, 0xF9401818),
    0x1B66D8C: (0xA9BC7BFD, 0x910003FD, 0xA90153F3, 0x90020094),
    0x1B66FD8: (0xB0020140, 0xF947CC03, 0x91002063, 0xF9400462),
    0x1934974: (0xA9BC7BFD, 0x910003FD, 0xA90153F3, 0xAA0003F3),
    0x1B5EA88: (0xA9B97BFD, 0x910003FD, 0xA90363F7, 0xAA0203F8),
    0x1B598B0: (0xA9BC7BFD, 0x5290E3E3, 0x72A04003, 0x7106D03F),
    0x2182670: (0xA9B77BFD, 0xD2846403, 0x910003FD, 0xA90153F3),
}

# Slots that must hold the original function/record before patching.
QWORDS = {
    0x5204410: 0x01E0F6E4,
    0x5921EF0: 0x018E56B8,
    0x5B20648: 0x023668F8,
    0x597DCA8: 0x01B66D8C,
    0x597D590: 0x01B6EA38,
    0x597DCB0: 0x01B66FD8,
    0x597DD28: 0x01B5AC70,
    0x5B13598: 0x0217CBD8,
    0x5B0C498: 0x01E77DD8,
    0x5B08C10: 0x01E0F8D4,
    0x5B08C28: 0x01C772A0,
    0x5921EF8: 0x00000000,
    0x5204420: 0x00000000,
    0x5A21DF0: 0x01BF20E0,
    0x5B135E0: 0x021824B4,
    0x5AFaea0: 0x01C335D0,
}


def loads(data: bytes):
    phoff = struct.unpack_from("<Q", data, 0x20)[0]
    phentsize, phnum = struct.unpack_from("<HH", data, 0x36)
    result = []
    for i in range(phnum):
        off = phoff + i * phentsize
        p_type = struct.unpack_from("<I", data, off)[0]
        if p_type != 1:
            continue
        p_offset, p_vaddr = struct.unpack_from("<QQ", data, off + 8)[:2]
        p_filesz = struct.unpack_from("<Q", data, off + 32)[0]
        result.append((p_offset, p_vaddr, p_filesz))
    return result


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("image", type=Path)
    args = ap.parse_args()
    data = args.image.read_bytes()
    digest = hashlib.sha256(data).hexdigest()
    errors = []
    if digest not in EXPECTED_SHA:
        errors.append(f"unexpected sha256 {digest}")

    segments = loads(data)

    def read(va: int, size: int) -> bytes:
        for off, start, filesz in segments:
            if start <= va and va + size <= start + filesz:
                return data[off + va - start:off + va - start + size]
        return b"\0" * size

    for va, expected in WORDS.items():
        got = struct.unpack("<I", read(va, 4))[0]
        if got != expected:
            errors.append(f"0x{va:x}: word {got:#x} != {expected:#x}")
    for va, expected in QWORDS.items():
        got = struct.unpack("<Q", read(va, 8))[0]
        if got != expected:
            errors.append(f"0x{va:x}: qword {got:#x} != {expected:#x}")
    for va, expected in HOOK_PROLOGUES.items():
        got = struct.unpack("<4I", read(va, 16))
        if got != expected:
            errors.append(f"0x{va:x}: prologue {[hex(x) for x in got]} != {[hex(x) for x in expected]}")

    if errors:
        print("FAIL A7C II native-menu points")
        for error in errors:
            print("-", error)
        return 1
    print(f"PASS A7C II native-menu points ({len(WORDS)} words, {len(QWORDS)} qwords)")
    print(f"image={args.image} sha256={digest}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
