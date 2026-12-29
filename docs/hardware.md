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

### MDIO access

The NIC firmware connects the MDIO pins only to the holder of its "PHY token".
Without it every read returns `0xffff` (measured). `ixgbe` takes and returns
the token around each access, which costs 40 ms, so loading `mv88e6xxx` on
its bus took over four minutes. The module takes the token once and drives the
MDIO registers itself: 45 us per access, and it loads in one second. The token
survives resets of both ports and can be taken twice without harm (measured).

While the module is loaded, do not access the switch through `ixgbe`, for
example with `SIOCGMIIREG` on `eno1`. That returns the token and cuts the
module off from the switch.

If you poke at the NIC from userspace: reading `0x15f70` or `0x15f78` claims a
hardware semaphore, which you then have to release.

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

### Length check

The switch puts a 4-byte DSA tag before the EtherType. In trapped frames, such
as STP, the tag looks like an 802.3 length field that does not match the frame.
The X553 counts these as `rx_length_errors` and `ixgbe` drops them. Clearing
`HLREG0` bit 27 (`0x4240`) stops that (measured). A NIC reset sets the bit
again, so the module clears it whenever the uplink comes up. The EDSA tag
format would avoid the problem, but `mv88e6xxx` does not offer it for this chip.

## SMBus

All on the iSMT adapter (bus 0 on the test unit; DiagOS calls it bus 1).

| Address | Register | Meaning |
|---|---|---|
| `0x22` | `0x00` | PIC watchdog enable, `0` = off |
| `0x24` | `0x00`, `0x01` | PIC watchdog default count, low and high byte |
| `0x31` | `0x00` | CPLD: board ID, reads `0x50` on the test unit |
| `0x31` | `0x10`, `0x11` | CPLD: one register per SFP cage |

SFP cage register bits (reported): 7 = transmitter off, 1 = loss of signal,
0 = no module. Bit 7 was set in both at boot, and register `0x10` belongs to
the cage on `eno4` (measured).
