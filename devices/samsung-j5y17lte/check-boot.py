#!/usr/bin/env python3
"""Check a Galaxy J5 (2017) boot.img before it goes near the phone.

Usage: check-boot.py BOOT_IMG [EXPECTED_DTB]

Checks that it fits the BOOT partition, that every part is inside the file, and
that the DT image has an entry with the values S-Boot looks for (those of
the stock J530FXXS9CUE5 boot.img). With EXPECTED_DTB, that it carries that one.
Also that the kernel can unpack the ramdisk: it reads fewer formats than the
usual tools do (its XZ decoder knows no CRC64), and stops at boot otherwise.
"""
import gzip
import lzma
import struct
import sys

BOOT_MAX = 32 * 1024 * 1024
CHIP, PLATFORM, SUBTYPE = 7870, 0x50A6, 0x217584DA


def unpack_ramdisk(data):
    """The ramdisk's cpio archive, unpacked only if the kernel could do it too."""
    if data[:2] == b"\x1f\x8b":
        return gzip.decompress(data)
    if data[:6] == b"\xfd7zXZ\0":
        assert data[7] in (0, 1), \
            "the kernel cannot unpack this XZ ramdisk: its check must be CRC32 or none"
        return lzma.decompress(data)
    raise AssertionError(f"unknown ramdisk format, starts with {data[:6].hex()}")


def main():
    data = open(sys.argv[1], "rb").read()
    assert data[:8] == b"ANDROID!", "not an Android boot image"
    assert len(data) <= BOOT_MAX, f"{len(data)} bytes: more than the BOOT partition"
    kernel, _, ramdisk, _, second, _, _, page, dt_size = struct.unpack_from("<9I", data, 8)

    def pages(size):
        return (size + page - 1) // page * page

    start = page + pages(kernel)
    files = unpack_ramdisk(data[start:start + ramdisk])
    assert files[:6] == b"070701" and b"TRAILER!!!" in files[-1024:], "ramdisk is no cpio archive"
    offset = page + pages(kernel) + pages(ramdisk) + pages(second)
    assert kernel and ramdisk and dt_size, "kernel, ramdisk or DT image missing"
    assert offset + dt_size <= len(data), "cut short"
    dt = data[offset:offset + dt_size]
    magic, version, count = struct.unpack_from("<4s2I", dt)
    assert magic == b"DTBH", f"DT image magic {magic!r}"
    print(f"{sys.argv[1]}: {len(data)} bytes, kernel {kernel}, ramdisk {ramdisk}, "
          f"DTBH v{version}, {count} device tree(s)")
    found = []
    for i in range(count):
        chip, platform, subtype, rev, rev_end, start, size, _ = \
            struct.unpack_from("<8I", dt, 12 + 32 * i)
        print(f"  chip {chip} platform {platform:#x} subtype {subtype:#x} "
              f"hw_rev {rev}..{rev_end} size {size}")
        blob = dt[start:start + size]
        assert blob[:4] == b"\xd0\x0d\xfe\xed", "entry is not a device tree"
        assert (chip, platform, subtype) == (CHIP, PLATFORM, SUBTYPE), \
            "S-Boot would not accept this entry"
        found.append(blob[:struct.unpack_from(">I", blob, 4)[0]])
    if len(sys.argv) > 2:
        assert open(sys.argv[2], "rb").read() in found, f"not the DTB of {sys.argv[2]}"
    print("  ok")


main()
