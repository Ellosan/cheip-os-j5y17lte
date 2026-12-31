#!/bin/sh
# As root on the phone: put the two drivers next to this script in place.
# The ones they replace stay in /var/lib/cheip/drivers-before, and
# "install.sh back" puts those back.
set -e
here=$(dirname "$0")
to=/lib/modules/7.3.8-j5y17lte/kernel/drivers
old=/var/lib/cheip/drivers-before
[ "$(uname -r)" = 7.3.8-j5y17lte ]
if [ "$1" = back ]; then
	here=$old
else
	(cd "$here" && sha256sum -c drivers.sha256)
	mkdir -p "$old"
	for f in gpu/drm/panel/panel-samsung-s6e8aa5x01-j5y17.ko.zst misc/j5y17-modem.ko.zst; do
		[ -e "$old/${f##*/}" ] || cp -p "$to/$f" "$old/"
	done
fi
for f in gpu/drm/panel/panel-samsung-s6e8aa5x01-j5y17.ko.zst misc/j5y17-modem.ko.zst; do
	cp "$here/${f##*/}" "$to/$f.new"
	mv "$to/$f.new" "$to/$f"
done
depmod 7.3.8-j5y17lte
sync
sha256sum "$to"/gpu/drm/panel/panel-samsung-s6e8aa5x01-j5y17.ko.zst "$to"/misc/j5y17-modem.ko.zst
