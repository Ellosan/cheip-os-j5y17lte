#!/bin/bash
# The kernel of the Galaxy J5 (2017) recovery: Samsung's published 3.18.91 source
# for J530FXXS9CUE5 with recovery.fragment. Runs in an Ubuntu 18.04 container on
# x86-64 (the source needs host tools of its time). Never touches a phone.
# Usage: build-kernel.sh <work folder> <output folder>
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
work="$1"; out="$2"
mkdir -p "$work" "$out"; work="$(cd "$work" && pwd)"; out="$(cd "$out" && pwd)"

# Both by commit, so git checks what arrives
get() { # get <folder> <repository> <commit>
	git init -q "$work/$1"
	git -C "$work/$1" fetch -q --depth 1 "$2" "$3"
	git -C "$work/$1" checkout -q FETCH_HEAD
	test "$(git -C "$work/$1" rev-parse HEAD)" = "$3"
}
get linux https://github.com/FlominatorGD/android_kernel_samsung_exynos7870-dev2 \
	f4674bda281ffe6aad27503f080a8bd0c5329a16 &
source_job=$!
get gcc https://android.googlesource.com/platform/prebuilts/gcc/linux-x86/aarch64/aarch64-linux-android-4.9 \
	961622e926a1b21382dba4dd9fe0e5fb3ee5ab7c
wait "$source_job"

cd "$work/linux"
export ARCH=arm64 PLATFORM_VERSION=9 ANDROID_MAJOR_VERSION=p
export CROSS_COMPILE="$work/gcc/bin/aarch64-linux-android-"
export KBUILD_BUILD_USER=cheip KBUILD_BUILD_HOST=github
make -s exynos7870-j5y17lte_defconfig
cp .config "$out/samsung.config"
scripts/kconfig/merge_config.sh -m .config "$here/recovery.fragment" > /dev/null
make -s olddefconfig
grep -E '^(CONFIG_|# CONFIG_)' "$here/recovery.fragment" | while read -r line; do
	case "$line" in
	"# "*) name="${line#\# }"; name="${name%% *}"
		! grep -q "^$name=" .config || { echo "still set: $name" >&2; exit 1; } ;;
	*) grep -qxF "$line" .config || { echo "not applied: $line" >&2; exit 1; } ;;
	esac
done
cp .config "$out/recovery.config"
diff "$out/samsung.config" "$out/recovery.config" || true
make -j"$(nproc)" Image 2>&1 | tee "$out/build.log" | grep -E 'error|Error|\*\*\*|Kernel:|Image$' || true
test -s arch/arm64/boot/Image
cp arch/arm64/boot/Image System.map "$out/"
ls -l "$out"
