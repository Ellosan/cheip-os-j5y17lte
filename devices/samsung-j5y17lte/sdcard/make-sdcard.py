#!/usr/bin/env python3
"""Cheip OS on a microSD card, with Android left installed on the phone.

make-sdcard.py IMAGES OUT      (as root: the files keep their owners)

IMAGES: j5-cheip-recovery.zip and j5-cheip-*-boot.img of one build.
OUT:    cheip-os-microsd.img.xz       written to the card with a PC
        odin/cheip-start-N-name.tar   for Odin's AP box, holds only
                                      recovery.img: SYSTEM and BOOT stay
"""
import io
import pathlib
import re
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile

MIB = 1 << 20
BOOT_MIB, ROOT_MIB = 255, 5120      # a card of 8 GB is enough; grows if it can
RECOVERY = 38 * MIB                 # the phone's RECOVERY partition
FOOTER = b"SEANDROIDENFORCE"
GROW = b" pmos.force-partition-resize"
FIRST = 2                           # step 1 does not know the microSD card


def run(*a):
    subprocess.run([str(x) for x in a], check=True)


def system(archive, root):
    """What the recovery installer does after unpacking."""
    with zipfile.ZipFile(archive) as z, z.open("rootfs.tar.gz") as f:
        with subprocess.Popen(["tar", "-xz", "--numeric-owner", "-C", root], stdin=subprocess.PIPE) as p:
            shutil.copyfileobj(f, p.stdin, MIB)
        if p.returncode:
            raise SystemExit("the system could not be unpacked")
    # a tar that saves links as plain files would make a card that never starts
    with zipfile.ZipFile(archive) as z, z.open("rootfs.tar.gz") as f, tarfile.open(fileobj=f, mode="r|gz") as t:
        links = {m.name: m.linkname for m in t if m.issym()}
    wrong = [n for n, to in links.items() if not (root / n).is_symlink() or str((root / n).readlink()) != to]
    if wrong or not links:
        raise SystemExit(f"{len(wrong)} of {len(links)} links were not unpacked as links, first: {wrong[:3]}")
    user = next(l.split(":")[0] for l in (root / "etc/passwd").read_text().splitlines() if l.split(":")[2] == "10000")
    home = root / "home" / user
    home.parent.mkdir(exist_ok=True)
    if (root / "etc/skel").is_dir():
        run("cp", "-a", root / "etc/skel", home)
    else:
        home.mkdir()
    run("chown", "-R", "10000", home)
    repos = root / "etc/apk/repositories"
    repos.write_text("".join(l for l in repos.read_text().splitlines(True) if "/mnt/pmbootstrap-packages" not in l))


def card(root, out, work):
    boot = work / "boot"
    (root / "boot").rename(boot)
    (root / "boot").mkdir()
    run("chown", "0:0", root / "boot")
    parts = (("pmOS_boot", boot, BOOT_MIB, "ext2", []),
             ("pmOS_root", root, ROOT_MIB, "ext4", ["-O", "^metadata_csum,^huge_file"]))
    table, at = b"", 1
    with open(out, "wb") as f:
        for label, files, size, kind, more in parts:
            part = work / label
            with open(part, "wb") as p:
                p.truncate(size * MIB)
            run("mke2fs", "-q", "-F", "-t", kind, "-L", label, "-m", "1", *more, "-d", files, part)
            run("e2fsck", "-fn", part)
            run("dd", f"if={part}", f"of={out}", "bs=1M", f"seek={at}", "conv=notrunc,sparse", "status=none")
            part.unlink()
            table += struct.pack("<B3sB3sII", 0, b"\xfe\xff\xff", 0x83, b"\xfe\xff\xff", at * 2048, size * 2048)
            at += size
        f.truncate(at * MIB)
        f.seek(0)
        f.write(b"\0" * 440 + b"J5SD\0\0" + table.ljust(64, b"\0") + b"\x55\xaa")


def start(image, out):
    d = bytearray(image.read_bytes())
    if d[:8] != b"ANDROID!":
        raise SystemExit(f"{image}: not a boot image")
    line = bytes(d[64:576]).rstrip(b"\0") + GROW
    d[64:576] = line.ljust(512, b"\0")
    if line.count(b"\0") or len(line) > 511:
        raise SystemExit(f"{image}: no room for the start options")
    if not d.endswith(FOOTER):
        d += FOOTER
    if len(d) > RECOVERY:
        raise SystemExit(f"{image}: larger than RECOVERY")
    with tarfile.open(out, "w", format=tarfile.USTAR_FORMAT) as t:
        i = tarfile.TarInfo("recovery.img")
        i.size, i.mode = len(d), 0o644
        t.addfile(i, io.BytesIO(d))


def main(images, out):
    images, out = pathlib.Path(images), pathlib.Path(out)
    (out / "odin").mkdir(parents=True)
    for image in images.glob("j5-cheip-*-boot.img"):
        n, name = re.fullmatch(r"j5-cheip-(\d+)-(.*)-boot\.img", image.name).groups()
        if int(n) >= FIRST:
            start(image, out / "odin" / f"cheip-start-{int(n):02}-{name}.tar")
    with tempfile.TemporaryDirectory(dir=out) as t:
        work = pathlib.Path(t)
        root = work / "root"
        root.mkdir()
        root.chmod(0o755)
        system(images / "j5-cheip-recovery.zip", root)
        card(root, out / "cheip-os-microsd.img", work)
    run("xz", "-T0", "-3", out / "cheip-os-microsd.img")


if __name__ == "__main__":
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    main(*sys.argv[1:])
