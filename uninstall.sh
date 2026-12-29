#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# SPDX-FileCopyrightText: 2026 Joe Saiko
#
# Removes the driver. The watchdog service stays unless you pass --watchdog:
# without it the board resets itself about five minutes after power-on.
set -eu
cd "$(dirname "$0")"
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 1; }
ver=$(sed -n 's/^PACKAGE_VERSION="\(.*\)"/\1/p' driver/dkms.conf)

rm -f /etc/modules-load.d/edge610-dsa.conf
if [ -d /sys/module/edge610_dsa ]; then modprobe -r edge610-dsa; fi
if dkms status "edge610-dsa/$ver" | grep -q .; then
	dkms remove "edge610-dsa/$ver" --all
fi
rm -rf "/usr/src/edge610-dsa-$ver"
if [ "${1:-}" = --watchdog ]; then
	systemctl disable disable-watchdog.service
	rm -f /etc/systemd/system/disable-watchdog.service \
		/usr/local/sbin/edge610-watchdog-off
	systemctl daemon-reload
fi
echo "done; /etc/netplan/60-edge610.yaml was left in place if you installed it"
