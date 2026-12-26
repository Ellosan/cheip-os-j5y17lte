#!/bin/sh
# Copy this port's own drivers and device trees into a kernel tree. Used by the
# APKBUILD and by the quick driver check in GitHub Actions; the kernel changes
# they need are in the *.patch files.
#
# Usage: add-drivers.sh <folder with the files> <kernel tree>
set -eu
src="$1"; tree="$2"

cp "$src/panel-samsung-s6e8aa5x01-j5y17.c" "$tree/drivers/gpu/drm/panel/"
cp "$src/s2mu005-safe-charger.c" "$tree/drivers/power/supply/"
cp "$src/j5y17-modem.c" "$tree/drivers/misc/"
cp "$src/tmd3725-j5y17.c" "$tree/drivers/iio/light/"
cp "$src/cod3026x.c" "$tree/sound/soc/codecs/"
cp "$src/j5y17_cod3026x.c" "$tree/sound/soc/samsung/"

for dts in "$src"/exynos7870-j5y17lte-*.dts; do
	name="$(basename "$dts" .dts)"
	cp "$dts" "$tree/arch/arm64/boot/dts/exynos/"
	echo "dtb-\$(CONFIG_ARCH_EXYNOS) += $name.dtb" \
		>> "$tree/arch/arm64/boot/dts/exynos/Makefile"
done
