<!--
SPDX-License-Identifier: GPL-2.0-only
SPDX-FileCopyrightText: 2026 Joe Saiko
-->

# Linux on the Dell EMC / VMware Edge 610

Makes the hardware watchdog and the front network ports of the **Edge 610**
(Dell VEP1400, VeloCloud SD-WAN) work on a stock Linux distribution.

Out of the box on plain Linux:

- the board resets itself about five minutes after power-on, because a
  hardware watchdog is armed and nothing services it;
- none of the six RJ45 ports link, because they sit behind a Marvell 88E6190
  switch that nothing has configured;
- the SFP transmitters are switched off.

> [!WARNING]
> This is for the **610 only**, not the 610X, 620, 640 or 680 (VEP1400-X).
> Their port wiring is different. Never flash VEP1400-X firmware on a 610:
> [owners report that it bricks the unit][sth].

## Status

Tested on one Edge 610 with Ubuntu 26.04, kernel 7.0.

| Part | State |
|---|---|
| Watchdog | The script works when run by hand. Not yet tested at boot. |
| RJ45 ports | All six appear. GE1 tested: 1 Gb/s link, DHCP, about 940 Mb/s each way. GE2 to GE6 not yet tested with a cable. |
| SFP ports | `eno4` linked at 1 Gb/s and got a DHCPv6 lease; no IPv4 lease in that test, cause unknown. `eno3` not tested. |
| Bridging GE ports | Not yet tested. |
| Start at boot | Not yet tested. |

## Install

Needs a kernel with DSA and `mv88e6xxx` (Ubuntu has both). Check with
`modinfo mv88e6xxx`. If your distribution lacks it, see
[vep1400-linux-non_dsa-driver][nondsa], which uses VLANs instead.

Install over WiFi or the serial console, not through a front port.

```sh
sudo apt install i2c-tools dkms gcc make linux-headers-$(uname -r)
sudo ./install.sh                # watchdog and driver
sudo modprobe edge610-dsa
sudo ./install.sh network        # optional: example netplan, DHCP on every port
```

The parts are independent: `sudo ./install.sh watchdog` installs only that.
DKMS rebuilds the module when the kernel is upgraded.
`sudo ./uninstall.sh` removes the driver.

## Ports

| Front label | Interface | Path to the CPU |
|---|---|---|
| GE1 to GE6 | `GE1` to `GE6` | switch ports 1 to 6, sharing `eno1` |
| SFP1 | `eno4` (PCI `05:00.1`) | direct |
| SFP2 | `eno3` (PCI `05:00.0`) | direct |

- `GE1` to `GE6` are ordinary interfaces: address them, bridge them or put
  VLANs on them. Traffic between bridged GE ports is switched in hardware.
- Do not put an address on `eno1`. It carries the tagged traffic of all six.
- The six GE ports share **1 Gb/s** to the CPU. The board has a second uplink
  (`eno2`), but `mv88e6xxx` uses only one, so it is idle.
- All six GE ports have the same MAC address, as is normal for DSA. If you plug
  two of them into the same network without bridging them, give one a different
  `macaddress` in netplan.
- Each SFP port has its own 1 Gb/s, which makes it the better WAN port.

## How it works

**Watchdog.** `watchdog/edge610-watchdog-off` clears three registers of the
PIC microcontroller over SMBus. It finds the bus by name, since the numbering
can change between boots, and reads the values back. The systemd unit
`disable-watchdog.service` runs it at every boot. It has to run within the
first five minutes.

**Driver.** `driver/edge610-dsa.c` contains no switch driver of its own. It
tells the kernel's `mv88e6xxx` driver that the switch exists, brings up the
link between switch and CPU, and turns on the SFP transmitters. It also works
around two properties of the X553 network controller, slow access to the
switch and a length check that drops some tagged frames. Details are in
[docs/hardware.md](docs/hardware.md).

## Troubleshooting

| Symptom | Check |
|---|---|
| Resets after about five minutes | `systemctl status disable-watchdog` |
| No `GE1` to `GE6` | `dmesg \| grep -E 'edge610\|mv88e6'` |
| GE ports link but pass no traffic | `cat /sys/class/net/eno1/carrier` should print `1` |

## Credits

- [vep1400-linux-non_dsa-driver][nondsa] by FusionPlmH: the 1000BASE-X uplink
  settings, port map and SFP transmit bits.
- The [ServeTheHome VEP1400 thread][sth]: the watchdog registers (from Dell's
  DiagOS) and the first working 610 switch setup, on pfSense.

## License

GPL-2.0-only, see [LICENSE](LICENSE).

[nondsa]: https://github.com/FusionPlmH/vep1400-linux-non_dsa-driver
[sth]: https://forums.servethehome.com/index.php?threads/dell-vep-vmware-edge-velo-cloud-sd-wan-veracloud-vep1400-vep1400-x-firewall-units.39392/
