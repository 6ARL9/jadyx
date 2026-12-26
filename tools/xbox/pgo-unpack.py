#!/usr/bin/env python3
# SPDX-FileCopyrightText: Copyright 2026 Jadyx Project
# SPDX-License-Identifier: GPL-3.0-or-later
"""Takes the linker's .pgc files out of a jadyx_medicion.bin (src/jadyx/app/profile_sweep.h).

pgo-unpack.py jadyx_medicion.bin FOLDER
"""
import pathlib
import struct
import sys

import zstandard

MAGIC = 0x3243474A


def main() -> int:
    data = pathlib.Path(sys.argv[1]).read_bytes()
    folder = pathlib.Path(sys.argv[2])
    folder.mkdir(parents=True, exist_ok=True)
    at = 0
    while at + 12 <= len(data):
        magic, name_size, size = struct.unpack_from("<III", data, at)
        if magic != MAGIC:
            print(f"not a file at {at}, {len(data) - at} bytes left out")
            return 1
        name = pathlib.PurePath(data[at + 12 : at + 12 + name_size].decode()).name
        at += 12 + name_size
        out = bytearray()
        while len(out) < size:
            if at + 4 > len(data):
                break
            (packed,) = struct.unpack_from("<I", data, at)
            piece = data[at + 4 : at + 4 + packed]
            at += 4 + packed
            if len(piece) != packed:
                break
            out += zstandard.ZstdDecompressor().decompress(piece, max_output_size=8 << 20)
        if len(out) != size:
            print(f"{name}: cut short, left out")
            return 1
        (folder / name).write_bytes(out)
        print(f"{name}: {size} bytes")
    return 0


if __name__ == "__main__":
    sys.exit(main())
