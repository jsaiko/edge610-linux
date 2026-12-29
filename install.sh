#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# SPDX-FileCopyrightText: 2026 Joe Saiko
#
# Usage: install.sh [watchdog] [driver] [network]     (default: watchdog driver)
set -eu
cd "$(dirname "$0")"
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 1; }
[ "$(cat /sys/class/dmi/id/product_name)" = EDGE610 ] ||
	{ echo "this is not an Edge 610" >&2; exit 1; }
[ $# -gt 0 ] || set -- watchdog driver
ver=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' driver/dkms.conf)

need() { command -v "$1" >/dev/null || { echo "missing: $1 (apt install $2)" >&2; exit 1; }; }

for part; do case $part in
watchdog)
	need i2cset i2c-tools
	install -m 755 watchdog/edge610-watchdog-off /usr/local/sbin/
	install -m 644 watchdog/disable-watchdog.service /etc/systemd/system/
	systemctl daemon-reload
	systemctl enable disable-watchdog.service
	systemctl restart disable-watchdog.service
	;;
driver)
	need dkms dkms; need gcc gcc; need make make
	src=/usr/src/edge610-dsa-$ver
	if dkms status "edge610-dsa/$ver" | grep -q .; then
		dkms remove "edge610-dsa/$ver" --all
	fi
	mkdir -p "$src"
	install -m 644 driver/edge610-dsa.c driver/Makefile driver/dkms.conf "$src/"
	dkms add "edge610-dsa/$ver"
	# every installed kernel that has headers, not just the running one
	for k in /lib/modules/*/build; do
		[ -e "$k/Makefile" ] || continue
		k=${k%/build}
		dkms install "edge610-dsa/$ver" -k "${k##*/}"
	done
	install -m 644 driver/edge610-dsa.modules-load.conf \
		/etc/modules-load.d/edge610-dsa.conf
	echo "driver installed; 'modprobe edge610-dsa' or reboot to start it"
	;;
network)
	if [ -e /etc/netplan/60-edge610.yaml ]; then
		echo "keeping existing /etc/netplan/60-edge610.yaml"
	else
		install -m 600 network/60-edge610.yaml /etc/netplan/
	fi
	netplan generate
	echo "review /etc/netplan/60-edge610.yaml, then run 'netplan apply'"
	;;
*)	echo "unknown part: $part" >&2; exit 1 ;;
esac; done
