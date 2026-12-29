// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Joe Saiko
/*
 * Dell EMC / VMware SD-WAN Edge 610 (VEP1400, non-X) port glue.
 *
 * The six front RJ45 jacks hang off a Marvell 88E6190 switch, managed over
 * the MDIO bus of the first X553 port. The firmware does not describe the
 * switch, so tell the mainline mv88e6xxx DSA driver about it:
 *
 *   GE1..GE6 = switch ports 1..6, CPU port 10 = 0000:03:00.0 (eno1)
 *
 * Without a devicetree DSA does not bring up the CPU port's link, so do that
 * here too. It only links at 1000BASE-X, not at the strapped 2500BASE-X.
 * Finally clear TX_DISABLE for the two SFP cages in the board CPLD.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/i2c.h>
#include <linux/mdio.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/phy.h>
#include <linux/platform_data/mv88e6xxx.h>
#include <net/dsa.h>

#define BUS_ID		"ixgbe-mdio-0000:03:00.0"
#define CPU_PORT	10	/* also its SERDES lane address */

#define PORT_STS	0x00
#define  STS_LINK	BIT(11)
#define  STS_CMODE	0x000f
#define  CMODE_1000BASEX 0x9
#define PORT_MAC_CTL	0x01
#define  MAC_FORCE_DOWN	0x2013
#define  MAC_FORCE_1G	0x203e	/* link up, full duplex, 1000 */
#define PORT_SWITCH_ID	0x03

#define SGMII_BMCR	0x2000
#define SGMII_ADV	0x2004

#define CPLD_ADDR	0x31
#define CPLD_SFP0	0x10
#define CPLD_SFP1	0x11
#define CPLD_TX_DISABLE	BIT(7)

static struct dsa_mv88e6xxx_pdata pdata = {
	.cd.port_names = {
		[1] = "GE1", [2] = "GE2", [3] = "GE3",
		[4] = "GE4", [5] = "GE5", [6] = "GE6",
		[CPU_PORT] = "cpu",
	},
	.compatible = "marvell,mv88e6190",
	.enabled_ports = GENMASK(6, 1) | BIT(CPU_PORT),
};

static struct mdio_device *sw;
static struct module *bus_owner;

static int edge610_match(struct device *dev, const struct device_driver *drv)
{
	return !strcmp(drv->name, "mv88e6085");
}

static int edge610_cpu_link(struct mii_bus *bus, struct mii_bus *phys)
{
	int sts, bmcr, err, i;

	sts = mdiobus_read(bus, CPU_PORT, PORT_STS);
	if (sts < 0)
		return sts;

	/* The mode may only change while the MAC link is down */
	err = mdiobus_write(bus, CPU_PORT, PORT_MAC_CTL, MAC_FORCE_DOWN);
	if (err)
		return err;
	if ((sts & STS_CMODE) != CMODE_1000BASEX) {
		err = mdiobus_write(bus, CPU_PORT, PORT_STS,
				    (sts & ~STS_CMODE) | CMODE_1000BASEX);
		if (err)
			return err;
		msleep(20);
	}
	err = mdiobus_write(bus, CPU_PORT, PORT_MAC_CTL, MAC_FORCE_1G);
	if (err)
		return err;

	err = mdiobus_c45_write(phys, CPU_PORT, MDIO_MMD_PHYXS, SGMII_ADV,
				ADVERTISE_1000XFULL | ADVERTISE_1000XHALF |
				ADVERTISE_1000XPAUSE);
	if (err)
		return err;
	bmcr = mdiobus_c45_read(phys, CPU_PORT, MDIO_MMD_PHYXS, SGMII_BMCR);
	if (bmcr < 0)
		return bmcr;
	bmcr &= ~(BMCR_RESET | BMCR_LOOPBACK | BMCR_PDOWN);
	bmcr |= BMCR_ANENABLE | BMCR_ANRESTART;
	err = mdiobus_c45_write(phys, CPU_PORT, MDIO_MMD_PHYXS, SGMII_BMCR,
				bmcr);
	if (err)
		return err;

	for (i = 0; i < 30; i++) {
		sts = mdiobus_read(bus, CPU_PORT, PORT_STS);
		if (sts >= 0 && (sts & STS_LINK))
			break;
		msleep(100);
	}
	pr_info("uplink port status %#06x\n", sts);
	return 0;
}

static void edge610_sfp_tx_on(void)
{
	union i2c_smbus_data d;
	struct i2c_adapter *a;
	int i, reg;

	for (i = 0; i < 16; i++) {
		a = i2c_get_adapter(i);
		if (!a)
			continue;
		if (strstr(a->name, "iSMT"))
			break;
		i2c_put_adapter(a);
	}
	if (i == 16) {
		pr_warn("no iSMT I2C bus, SFP transmitters left off\n");
		return;
	}
	for (reg = CPLD_SFP0; reg <= CPLD_SFP1; reg++) {
		if (i2c_smbus_xfer(a, CPLD_ADDR, 0, I2C_SMBUS_READ, reg,
				   I2C_SMBUS_BYTE_DATA, &d))
			goto fail;
		if (!(d.byte & CPLD_TX_DISABLE))
			continue;
		d.byte &= ~CPLD_TX_DISABLE;
		if (i2c_smbus_xfer(a, CPLD_ADDR, 0, I2C_SMBUS_WRITE, reg,
				   I2C_SMBUS_BYTE_DATA, &d))
			goto fail;
	}
	pr_info("SFP transmitters on\n");
	goto out;
fail:
	pr_warn("CPLD access failed, SFP transmitters may be off\n");
out:
	i2c_put_adapter(a);
}

static int __init edge610_init(void)
{
	struct dsa_switch *ds;
	struct mii_bus *bus;
	int id, err;

	if (!dmi_match(DMI_PRODUCT_NAME, "EDGE610"))
		return -ENODEV;

	edge610_sfp_tx_on();

	bus = mdio_find_bus(BUS_ID);
	if (!bus) {
		pr_err("MDIO bus %s not found\n", BUS_ID);
		return -ENODEV;
	}
	err = -ENODEV;
	if (!bus->parent || !bus->parent->class ||
	    strcmp(bus->parent->class->name, "net"))
		goto put_bus;
	id = mdiobus_read(bus, CPU_PORT, PORT_SWITCH_ID);
	if (id < 0 || (id & 0xfff0) != 0x1900) {
		pr_err("no 88E6190 found (id %#x)\n", id);
		goto put_bus;
	}

	/* ixgbe must not go away underneath the switch */
	if (!try_module_get(bus->owner))
		goto put_bus;
	bus_owner = bus->owner;

	sw = mdio_device_create(bus, 0);
	if (IS_ERR(sw)) {
		err = PTR_ERR(sw);
		goto put_mod;
	}
	pdata.netdev = to_net_dev(bus->parent);
	sw->bus_match = edge610_match;
	sw->dev.platform_data = &pdata;

	/* the driver drops this reference itself when its probe fails */
	dev_hold(pdata.netdev);
	err = mdio_device_register(sw);
	if (err) {
		dev_put(pdata.netdev);
		goto free_dev;
	}
	ds = mdiodev_get_drvdata(sw);
	if (!sw->dev.driver || !ds || !ds->user_mii_bus) {
		pr_err("mv88e6xxx did not bind to the switch\n");
		err = -ENODEV;
		goto remove;
	}
	err = edge610_cpu_link(bus, ds->user_mii_bus);
	if (err) {
		pr_err("uplink setup failed (%d)\n", err);
		goto remove_put;
	}
	put_device(&bus->dev);
	return 0;

remove_put:
	mdio_device_remove(sw);
	dev_put(pdata.netdev);
	goto free_dev;
remove:
	mdio_device_remove(sw);
free_dev:
	mdio_device_free(sw);
put_mod:
	module_put(bus_owner);
put_bus:
	put_device(&bus->dev);
	return err;
}

static void __exit edge610_exit(void)
{
	mdio_device_remove(sw);
	mdio_device_free(sw);
	dev_put(pdata.netdev);
	module_put(bus_owner);
}

module_init(edge610_init);
module_exit(edge610_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Dell EMC Edge 610 front port support (88E6190 DSA glue)");
MODULE_SOFTDEP("pre: ixgbe mv88e6xxx tag_dsa i2c_ismt");
