<!--
SPDX-License-Identifier: GPL-2.0-only
SPDX-FileCopyrightText: 2026 Joe Saiko
-->

# Edge 610 hardware notes

"Measured" means observed on a 610 while writing this driver. "Reported"
means taken from the sources credited in the README.

## Network layout

```
GE1..GE6 -- 88E6190 ports 1..6
            88E6190 port 10 ---- X553 03:00.0 (eno1)   used
            88E6190 port 9  ---- X553 03:00.1 (eno2)   idle
SFP1 ----------------------------X553 05:00.1 (eno4)
SFP2 ----------------------------X553 05:00.0 (eno3)
```

- Measured: port 10 pairs with `eno1` and port 9 with `eno2`.
- Reported: the front label and SFP mapping.

## Switch

- Marvell 88E6190 rev 1, port register 3 reads `0x1901` (measured).
- Single-chip addressing at address 0 of the MDIO bus that `ixgbe` registers
  for the first port, `ixgbe-mdio-0000:03:00.0` (measured).
- After power-on every port is disabled and the PHYs are powered down
  (measured).

## Uplinks

The board straps ports 9 and 10 to 2500BASE-X (C_Mode `0xb`), and the X553
reports 2.5G as its only speed. We never got a link that way, with in-band
negotiation on or off, or with the MAC forced up. This works, and links in
about a second (measured):

| Step | Register | Value |
|---|---|---|
| Force the MAC link down | port 10, reg `0x01` | `0x2013` |
| C_Mode to 1000BASE-X | port 10, reg `0x00` bits 3:0 | `0x9` |
| Force 1G, full duplex, link up | port 10, reg `0x01` | `0x203e` |
| Advertise 1000BASE-X | SERDES lane `0x0a`, 4.`0x2004` | `0x00e0` |
| Power up, restart negotiation | SERDES lane `0x0a`, 4.`0x2000` | clear bits 15, 14, 11; set 12, 9 |

`ethtool eno1` keeps listing 2500baseT as supported even then.

## SMBus

All on the iSMT adapter (bus 0 on the test unit; DiagOS calls it bus 1).

| Address | Register | Meaning |
|---|---|---|
| `0x22` | `0x00` | PIC watchdog enable, `0` = off |
| `0x24` | `0x00`, `0x01` | PIC watchdog default count, low and high byte |
| `0x31` | `0x00` | CPLD: board ID, reads `0x50` on the test unit |
| `0x31` | `0x10`, `0x11` | CPLD: one register per SFP cage |

SFP cage register bits (reported): 7 = transmitter off, 1 = loss of signal,
0 = no module. Bit 7 was set in both at boot (measured). Which register
belongs to which cage is not confirmed.
