#!/usr/bin/env python3
"""Put the Galaxy J5 (2017) recovery together. Writes files only, no phone.

Usage: make-recovery.py <Image> <the phone's boot.img> <SHRP recovery.img> <output folder>

Kernel: build-kernel.sh. Hardware description: the phone's own, from its Samsung
boot.img. Programs: SHRP 3.1 for j5y17lte (TWRP based). The last two are not in
this repository. Output: recovery.img and an Odin file.
"""
import hashlib
import io
import pathlib
import struct
import sys
import tarfile

FOOTER = b"SEANDROIDENFORCE"


def parts(data):
    assert data[:8] == b"ANDROID!", "not a boot image"
    ks, _, rs, _, ss, _, _, page, ds, _ = struct.unpack("<10I", data[8:48])
    out, at = [], page
    for size in (ks, rs, ss, ds):
        out.append(data[at:at + size])
        assert len(out[-1]) == size, "cut short"
        at += (size + page - 1) // page * page
    return out


def main():
    kernel, stock, shrp = (pathlib.Path(p).read_bytes() for p in sys.argv[1:4])
    out = pathlib.Path(sys.argv[4])
    assert kernel[56:60] == b"ARMd", "not an arm64 kernel"
    dt = parts(stock)[3]
    ramdisk = parts(shrp)[1]
    assert dt[:4] == b"DTBH" and b"J5Y17 LTE OPEN" in dt, "not the J5's boot.img"
    assert ramdisk[:3] == b"\x5d\0\0", "the ramdisk is not LZMA"

    page = struct.unpack("<I", shrp[36:40])[0]
    sha = hashlib.sha1()
    for part in (kernel, ramdisk, b"", dt):
        sha.update(part + struct.pack("<I", len(part)))
    header = bytearray(shrp[:page])
    struct.pack_into("<I", header, 8, len(kernel))
    struct.pack_into("<I", header, 40, len(dt))
    header[576:608] = sha.digest().ljust(32, b"\0")
    image = bytes(header)
    for part in (kernel, ramdisk, dt):
        image += part.ljust((len(part) + page - 1) // page * page, b"\0")
    image += FOOTER
    # SHRP is known to fit the RECOVERY partition
    assert len(image) <= len(shrp), f"{len(image)} bytes, SHRP has {len(shrp)}"

    k, r, s, d = parts(image)
    assert (k, r, s, d) == (kernel, ramdisk, b"", dt)
    out.mkdir(parents=True, exist_ok=True)
    (out / "recovery.img").write_bytes(image)
    with tarfile.open(out / "j5-recovery-odin.tar", "w", format=tarfile.USTAR_FORMAT) as tar:
        info = tarfile.TarInfo("recovery.img")
        info.size, info.mode = len(image), 0o644
        tar.addfile(info, io.BytesIO(image))
    for f in sorted(out.glob("*recovery*")):
        print(hashlib.sha256(f.read_bytes()).hexdigest(), f.stat().st_size, f.name)


main()
