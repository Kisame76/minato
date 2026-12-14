#!/usr/bin/env python3
"""Makes the one loadable segment of the vDSO stand-in (runtime/bionic/src/vdso.lds) reach the end of its file, so
that the loaded image is the whole file, section headers included, as Linux maps its vDSO. bionic's start reads the
vDSO's section headers at the ELF header's address plus e_shoff (__libc_init_vdso).
Usage: tools/vdso-image.py <libminato-vdso.so>   (rewritten in place)"""
import os
import struct
import sys

PT_LOAD = 1


def main():
    if len(sys.argv) != 2:
        raise SystemExit(__doc__)
    path = sys.argv[1]
    with open(path, "rb") as handle:
        data = bytearray(handle.read())
    if data[:4] != b"\x7fELF" or data[4] != 2 or data[5] != 1:
        raise SystemExit(f"vdso-image: {path} is no 64-bit little-endian ELF file")
    phoff, = struct.unpack_from("<Q", data, 0x20)
    phentsize, phnum = struct.unpack_from("<HH", data, 0x36)
    loads = []
    for index in range(phnum):
        at = phoff + index * phentsize
        kind, _, offset, vaddr, _, filesz, memsz, _ = struct.unpack_from("<IIQQQQQQ", data, at)
        if kind == PT_LOAD:
            loads.append((at, offset, vaddr, filesz, memsz))
    if len(loads) != 1:
        raise SystemExit(f"vdso-image: {path} has {len(loads)} loadable segments, not one")
    at, offset, vaddr, filesz, memsz = loads[0]
    if offset != 0 or vaddr != 0 or filesz != memsz or filesz > len(data):
        raise SystemExit(f"vdso-image: {path}'s segment does not start at offset and address 0 with all its bytes")
    struct.pack_into("<QQ", data, at + 0x20, len(data), len(data))
    with open(path + ".tmp", "wb") as handle:
        handle.write(data)
    os.chmod(path + ".tmp", 0o755)
    os.replace(path + ".tmp", path)


if __name__ == "__main__":
    main()
