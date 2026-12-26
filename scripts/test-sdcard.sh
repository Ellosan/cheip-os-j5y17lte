#!/bin/sh
# Which partition system/cheip-sdcard picks, with pretend cards. No root.
set -eu
cd "$(dirname "$0")/.."
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
export CHEIP_SYS="$T/sys" CHEIP_DEV="$T/dev"
# disk <name> <MMC or SD>, part <disk> <number> <mkfs command>
disk() { mkdir -p "$T/sys/$1/device" "$T/dev"; echo "$2" > "$T/sys/$1/device/type"; : > "$T/dev/$1"; }
part() { d=$1 n=$2; shift 2; mkdir -p "$T/sys/$d/${d}p$n"; truncate -s 40M "$T/dev/${d}p$n"; "$@" "$T/dev/${d}p$n" >/dev/null 2>&1; }
is() { got=$(sh system/cheip-sdcard find); [ "$got" = "${2:+$T/dev/$2}" ] || { echo "FAILED: $1: '$got'"; exit 1; }; echo "ok: $1"; }

disk mmcblk0 MMC; part mmcblk0 1 mkfs.vfat
is "the phone's own storage is no card"
disk mmcblk2 SD; part mmcblk2 1 mkfs.ext4 -q; part mmcblk2 2 mkfs.vfat -n PHOTOS
is "the first FAT partition of the card" mmcblk2p2
rm -r "$T/sys/mmcblk2"; disk mmcblk2 SD; truncate -s 40M "$T/dev/mmcblk2"; mkfs.vfat "$T/dev/mmcblk2" >/dev/null
is "a card without partitions" mmcblk2
rm -r "$T/sys/mmcblk2"; disk mmcblk2 SD; part mmcblk2 1 mkfs.vfat -n DATA; part mmcblk2 2 mkfs.ext4 -q -L pmOS_root
is "a card with Cheip OS on it stays alone"
