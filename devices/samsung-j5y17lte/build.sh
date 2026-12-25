#!/bin/bash
# Build the Galaxy J5 (2017) test images with this folder's kernel and device
# packages. Runs in GitHub Actions (.github/workflows/j5y17lte-linux-7.3.yml),
# which sets pmbootstrap up with a pmaports checkout first. Never touches a phone.
#
# Usage: build.sh kernel | console | cheip
#   kernel    the kernel and device packages
#   console   plain Nura/postmarketOS with a text console
#   cheip     Cheip OS from this checkout (commit your changes first)
#
# Inputs: PMB_WORK, PMB_APORTS, PMOS_PASSWORD, OUT (default: <repo>/dist)
# Output in $OUT/<console|cheip>:
#   j5-<ui>-recovery.zip       TWRP installer: system partition and BOOT (step 1)
#   j5-<ui>-<step>-boot.img    a BOOT image for each hardware step
set -euo pipefail

DEVICE=samsung-j5y17lte
DEVICE_DIR="$(cd "$(dirname "$0")" && pwd)"
REPO_ROOT="$(cd "$DEVICE_DIR/../.." && pwd)"
: "${PMB_WORK:?}" "${PMB_APORTS:?}" "${PMOS_PASSWORD:?}"
OUT="${OUT:-$REPO_ROOT/dist}"
UI="${1:?kernel, console or cheip}"
# --no-ccache: this pmbootstrap asks Rust builds for sccache without installing it,
# and the runner starts with an empty cache anyway. --timeout: linking the shell
# may print nothing for longer than the 15 minutes allowed in CI.
pmb() { pmbootstrap -y --no-ccache --timeout 3600 "$@"; }
# need <what> <command>: a check that says what is missing
need() { what="$1"; shift; "$@" || { echo "check failed: $what" >&2; exit 1; }; }

# freedesktop.org limits downloads and mixes up its archive formats. Make the
# same archive from the release tag (libcamera's GitHub mirror) and put it in
# pmbootstrap's download cache; the package's checksum still decides.
fetch_libcamera() {
	version="$(sed -n 's/^_pkgver=//p' "$PMB_APORTS/device/testing/libcamera/APKBUILD")"
	file="libcamera-v$version.tar.gz"
	tmp="$(mktemp -d)"
	git clone -q --bare --depth 1 -b "v$version" \
		https://github.com/libcamera-org/libcamera.git "$tmp/git"
	git -C "$tmp/git" archive --format=tar --prefix="libcamera-v$version/" "v$version" |
		gzip -n -6 > "$tmp/$file"
	(cd "$tmp" && grep "  $file\$" "$PMB_APORTS/device/testing/libcamera/APKBUILD" | sha512sum -c -)
	sudo mkdir -p "$PMB_WORK/cache_distfiles"
	sudo install -m 0644 "$tmp/$file" "$PMB_WORK/cache_distfiles/$file"
	rm -rf "$tmp"
}

# The Cheip OS packages in pmaports. material-colors 0.5.0 wants Rust 1.97 for one
# function, isolate_lowest_one(), and this Alpine release has 1.96.1. Only in this
# copy of the package: write the function out and do not ask for 1.97.
cheip_packages() {
	sh "$REPO_ROOT/scripts/pmaports-cheip.sh" "$PMB_APORTS"
	python3 - "$PMB_APORTS/cheip/cheip-shell/APKBUILD" <<-'EOF'
	import re, sys
	s = open(sys.argv[1]).read()
	s, n = re.subn(r"cargo (?:build|test) --frozen", r"\g<0> --ignore-rust-version", s)
	assert n == 2, "cargo build and test"
	fetch = "\tcargo fetch --locked\n"
	assert s.count(fetch) == 1, "cargo fetch"
	s = s.replace(fetch, fetch + """\
	\tlocal random="$(find "${CARGO_HOME:-$HOME/.cargo}/registry/src" -path '*/material-colors-0.5.0/src/utils/random.rs')"
	\tsed -i 's/range\\.isolate_lowest_one() == range/(range \\& range.wrapping_neg()) == range/' "$random"
	\tgrep -q 'range & range.wrapping_neg()' "$random"
	""")
	open(sys.argv[1], "w").write(s)
	EOF
}

build_kernel() {
	need "a version in RELEASE" grep -qE '^[0-9]+(\.[0-9]+)+$' "$REPO_ROOT/RELEASE"
	rm -rf "$PMB_APORTS"/device/*/linux-postmarketos-exynos7870 "$PMB_APORTS"/device/*/device-$DEVICE
	k="$PMB_APORTS/device/testing/linux-postmarketos-exynos7870"
	mkdir -p "$k"
	cp "$DEVICE_DIR"/kernel/{APKBUILD,config-j5y17lte.fragment,add-drivers.sh,000[2-9]-*.patch,drivers/*.c,exynos7870-j5y17lte-*.dts} "$k/"
	cp "$REPO_ROOT/devices/samsung-gtaxllte/kernel/config-postmarketos-exynos7870.aarch64" "$k/"
	cp -r "$DEVICE_DIR/pmaports/device-$DEVICE" "$PMB_APORTS/device/testing/"
	# libcamera with the Exynos 7870 receiver, over pmaports' own
	rm -rf "$PMB_APORTS"/temp/libcamera "$PMB_APORTS"/device/testing/libcamera
	cp -r "$DEVICE_DIR/pmaports/libcamera" "$PMB_APORTS/device/testing/"
	# the NFC program, which this Alpine release does not have
	rm -rf "$PMB_APORTS"/*/neard "$PMB_APORTS"/device/testing/neard
	cp -r "$DEVICE_DIR/pmaports/neard" "$PMB_APORTS/device/testing/"
	fetch_libcamera
	# the quick ones first: the kernel takes half an hour
	pmb build --arch aarch64 neard
	pmb build --arch aarch64 libcamera
	# the shell too, so that the console image is not made for nothing; the
	# cheip step finds it already built
	cheip_packages
	pmb build --arch aarch64 cheip-shell
	pmb build --arch aarch64 linux-postmarketos-exynos7870
	pmb build --arch aarch64 device-$DEVICE
}

build_image() {
	out="$OUT/$UI"
	rm -rf "$out"; mkdir -p "$out"
	# only the packages stay: nothing of an earlier image ends up in this one
	pmb zap
	if [ "$UI" = cheip ]; then
		need "a version in RELEASE" grep -qE '^[0-9]+(\.[0-9]+)+$' "$REPO_ROOT/RELEASE"
		cheip_packages
		pmb build --arch aarch64 cheip-shell
	else
		pmbootstrap config ui console
	fi
	pmb install --android-recovery-zip --recovery-install-partition system \
		--password "$PMOS_PASSWORD" --add bluez,bluez-openrc,evtest

	root="$PMB_WORK/chroot_rootfs_$DEVICE"
	need "package list" sudo test -s "$root/lib/apk/db/installed"
	installed="$(sudo awk '/^P:/ {p = substr($0, 3)} /^V:/ {print p "=" substr($0, 3)}' \
		"$root/lib/apk/db/installed")"
	need "Linux 7.3.8" grep -q '^linux-postmarketos-exynos7870=7\.3\.8-r' <<< "$installed"
	need "SSH server" grep -q '^openssh-server' <<< "$installed"
	[ "$UI" != cheip ] || need "Cheip OS shell" sudo test -x "$root/usr/bin/cheip-shell"

	mapfile -t zips < <(sudo find "$PMB_WORK/chroot_native/var/lib/postmarketos-android-recovery-installer" \
		-maxdepth 2 -name '*.zip')
	need "one recovery zip (found: ${zips[*]:-none})" test "${#zips[@]}" -eq 1
	zip="$out/j5-$UI-recovery.zip"
	sudo install -m 0644 "${zips[0]}" "$zip"
	unzip -tq "$zip"
	options="$(unzip -p "$zip" chroot/install_options)"
	grep -Fx "DEVICE='$DEVICE'" <<< "$options"
	grep -Fx "INSTALL_PARTITION='system'" <<< "$options"
	grep -Fx "FLASH_KERNEL='true'" <<< "$options"

	# The same kernel and initramfs with each step's device tree
	for dts in "$DEVICE_DIR"/kernel/exynos7870-j5y17lte-[0-9]*-*.dts; do
		name="$(basename "$dts" .dts)"
		step="${name#exynos7870-j5y17lte-}"
		echo "deviceinfo_dtb=\"exynos/$name\"" | sudo tee "$root/etc/deviceinfo" >/dev/null
		sudo rm -f "$root/boot/boot.img"
		pmb chroot -r -- mkinitfs
		image="$out/j5-$UI-$step-boot.img"
		sudo install -m 0644 "$root/boot/boot.img" "$image"
		dtb="$(sudo find "$root/boot" -name "$name.dtb" | head -n 1)"
		sudo install -m 0644 "$dtb" "${RUNNER_TEMP:-/tmp}/$name.dtb"
		python3 "$DEVICE_DIR/check-boot.py" "$image" "${RUNNER_TEMP:-/tmp}/$name.dtb"
	done
	sudo rm "$root/etc/deviceinfo"
	(cd "$out" && sha256sum -- * > SHA256SUMS && ls -l && cat SHA256SUMS)
}

case "$UI" in
kernel) build_kernel ;;
console | cheip) build_image ;;
*) echo "unknown: $UI" >&2; exit 1 ;;
esac
