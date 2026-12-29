// SPDX-License-Identifier: GPL-2.0-only
// SPDX-FileCopyrightText: 2026 Joe Saiko
/*
 * Dell EMC / VMware SD-WAN Edge 610 (VEP1400, non-X) port glue.
 *
 * The six front RJ45 jacks hang off a Marvell 88E6190 switch, managed over
 * the MDIO pins of the first X553 port. The firmware does not describe the
 * switch, so tell the mainline mv88e6xxx DSA driver about it:
 *
 *   GE1..GE6 = switch ports 1..6, CPU port 10 = 0000:03:00.0 (eno1)
 *
 * Without a devicetree DSA does not bring up the CPU port's link, so do that
 * here too. It only links at 1000BASE-X, not at the strapped 2500BASE-X.
 *
 * The NIC firmware connects those pins only to the holder of its "PHY token".
 * ixgbe registers an MDIO bus too, but takes and returns the token around
 * every access, which costs 40 ms. DSA needs thousands of accesses to set up
 * the switch and then polls it. So take the token once, keep it, and register
 * a second bus that drives the MDIO registers directly (45 us per access).
 *
 * The switch prepends a DSA tag to the EtherType of every frame. For trapped
 * frames (STP, LLDP, IGMP, MLD) it looks like an 802.3 length that does not
 * match, and the X553 flags them as errors. Turn that check off on the uplink.
 *
 * Finally clear TX_DISABLE for the two SFP cages in the board CPLD.
 */
#define pr_fmt(fmt) KBUILD_MODNAME ": " fmt

#include <linux/delay.h>
#include <linux/dmi.h>
#include <linux/i2c.h>
#include <linux/iopoll.h>
#include <linux/mdio.h>
#include <linux/module.h>
#include <linux/netdevice.h>
#include <linux/pci.h>
#include <linux/phy.h>
#include <linux/platform_data/mv88e6xxx.h>
#include <net/dsa.h>

#define IXGBE_BUS_ID	"ixgbe-mdio-0000:03:00.0"

/* X553 registers, in BAR 0 */
#define HLREG0		0x4240
#define  HLREG0_RXLNGTHERREN BIT(27)
#define MSCA		0x425c
#define  MSCA_BUSY	BIT(30)		/* set to start, clears when done */
#define  MSCA_C22	BIT(28)
#define  MSCA_WRITE	BIT(26)
#define  MSCA_READ	BIT(27)
#define  MSCA_PHY(a)	((a) << 21)
#define  MSCA_REG(r)	((r) << 16)
#define MSRWD		0x4260		/* read data 31:16, write data 15:0 */

/* X553 driver/firmware semaphores and firmware command interface */
#define FW_CMD_RAM	0x15800
#define HICR		0x15f00
#define  HICR_ENABLED	BIT(0)
#define  HICR_START	BIT(1)
#define  HICR_VALID	BIT(2)
#define FWSTS		0x15f0c
#define  FWSTS_RESET	BIT(9)
#define SWSM		0x15f70		/* reading it claims SMBI */
#define  SWSM_SMBI	BIT(0)
#define SWFW_SYNC	0x15f78		/* reading it claims REGSMP */
#define  SWFW_REGSMP	BIT(31)
#define  SWFW_SW_MNG	BIT(10)
#define NIC_MAP_LEN	0x16000

/* command 0x0a, 2 bytes of data, checksum always 0xff */
#define TOKEN_CMD	0xff00020a
#define TOKEN_TAKE	0x0000		/* on behalf of port 0 */
#define TOKEN_RETURN	0x0100
#define TOKEN_OK	0x01
#define TOKEN_RETRY	0x80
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
static struct mii_bus *nic_bus;		/* the one ixgbe registered */
static struct mii_bus *fast_bus;	/* ours */
static void __iomem *nic_regs;

static void edge610_sem_put(void)
{
	writel(readl(nic_regs + SWFW_SYNC) & ~SWFW_REGSMP,
	       nic_regs + SWFW_SYNC);
	writel(readl(nic_regs + SWSM) & ~SWSM_SMBI, nic_regs + SWSM);
	readl(nic_regs + HICR);		/* flush */
}

static int edge610_sem_get(void)
{
	u32 v;
	int err;

	err = readl_poll_timeout(nic_regs + SWSM, v, !(v & SWSM_SMBI),
				 50, 200000);
	if (err)
		return err;
	err = readl_poll_timeout(nic_regs + SWFW_SYNC, v, !(v & SWFW_REGSMP),
				 50, 200000);
	if (err)
		writel(readl(nic_regs + SWSM) & ~SWSM_SMBI, nic_regs + SWSM);
	return err;
}

/* The firmware command interface is shared with ixgbe, same as it does */
static int edge610_fw_lock(void)
{
	int i, err;
	u32 v;

	for (i = 0; i < 200; i++) {
		err = edge610_sem_get();
		if (err)
			return err;
		v = readl(nic_regs + SWFW_SYNC);
		if (!(v & SWFW_SW_MNG)) {
			writel(v | SWFW_SW_MNG, nic_regs + SWFW_SYNC);
			edge610_sem_put();
			usleep_range(5000, 6000);
			return 0;
		}
		edge610_sem_put();
		usleep_range(5000, 10000);
	}
	return -EBUSY;
}

static void edge610_fw_unlock(void)
{
	if (edge610_sem_get())
		pr_warn("NIC semaphore stuck\n");
	writel(readl(nic_regs + SWFW_SYNC) & ~SWFW_SW_MNG,
	       nic_regs + SWFW_SYNC);
	edge610_sem_put();
	usleep_range(5000, 6000);
}

static int edge610_token_cmd(u32 op)
{
	int err;
	u32 v;

	err = edge610_fw_lock();
	if (err)
		return err;
	writel(readl(nic_regs + FWSTS) | FWSTS_RESET, nic_regs + FWSTS);
	v = readl(nic_regs + HICR);
	if (!(v & HICR_ENABLED)) {
		err = -EIO;
		goto out;
	}
	writel(TOKEN_CMD, nic_regs + FW_CMD_RAM);
	writel(op, nic_regs + FW_CMD_RAM + 4);
	writel(v | HICR_START, nic_regs + HICR);
	err = readl_poll_timeout(nic_regs + HICR, v, !(v & HICR_START),
				 1000, 1000000);
	if (err)
		goto out;
	if (!(v & HICR_VALID)) {
		err = -EIO;
		goto out;
	}
	v = (readl(nic_regs + FW_CMD_RAM) >> 16) & 0xff;
	if (v == TOKEN_RETRY)
		err = -EAGAIN;
	else if (v != TOKEN_OK)
		err = -EIO;
out:
	edge610_fw_unlock();
	return err;
}

static int edge610_token_take(void)
{
	int i, err;

	for (i = 0; i < 100; i++) {
		err = edge610_token_cmd(TOKEN_TAKE);
		if (err != -EAGAIN)
			break;
		msleep(20);
	}
	return err;
}

static int edge610_mdio_cmd(u32 cmd)
{
	u32 v;

	writel(cmd | MSCA_C22 | MSCA_BUSY, nic_regs + MSCA);
	return readl_poll_timeout(nic_regs + MSCA, v, !(v & MSCA_BUSY),
				  5, 2000);
}

/* Both buses drive the same pins, so also hold the lock of ixgbe's bus */
static int edge610_mdio_read(struct mii_bus *bus, int addr, int reg)
{
	int ret;

	mutex_lock_nested(&nic_bus->mdio_lock, MDIO_MUTEX_NESTED);
	ret = edge610_mdio_cmd(MSCA_READ | MSCA_PHY(addr) | MSCA_REG(reg));
	if (!ret)
		ret = readl(nic_regs + MSRWD) >> 16;
	mutex_unlock(&nic_bus->mdio_lock);
	return ret;
}

static int edge610_mdio_write(struct mii_bus *bus, int addr, int reg, u16 val)
{
	int ret;

	mutex_lock_nested(&nic_bus->mdio_lock, MDIO_MUTEX_NESTED);
	writel(val, nic_regs + MSRWD);
	ret = edge610_mdio_cmd(MSCA_WRITE | MSCA_PHY(addr) | MSCA_REG(reg));
	mutex_unlock(&nic_bus->mdio_lock);
	return ret;
}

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

/* A NIC reset turns the check back on, and always ends in one of these */
static int edge610_netdev_event(struct notifier_block *nb, unsigned long event,
				void *ptr)
{
	u32 v;

	if (netdev_notifier_info_to_dev(ptr) != pdata.netdev ||
	    (event != NETDEV_UP && event != NETDEV_CHANGE))
		return NOTIFY_DONE;
	v = readl(nic_regs + HLREG0);
	if (v & HLREG0_RXLNGTHERREN)
		writel(v & ~HLREG0_RXLNGTHERREN, nic_regs + HLREG0);
	return NOTIFY_OK;
}

static struct notifier_block edge610_nb = {
	.notifier_call = edge610_netdev_event,
};

static int __init edge610_init(void)
{
	struct net_device *uplink;
	struct dsa_switch *ds;
	struct pci_dev *pdev;
	int id, err;

	if (!dmi_match(DMI_PRODUCT_NAME, "EDGE610"))
		return -ENODEV;

	edge610_sfp_tx_on();

	nic_bus = mdio_find_bus(IXGBE_BUS_ID);
	if (!nic_bus) {
		pr_err("MDIO bus %s not found\n", IXGBE_BUS_ID);
		return -ENODEV;
	}
	err = -ENODEV;
	if (!nic_bus->parent || !nic_bus->parent->class ||
	    strcmp(nic_bus->parent->class->name, "net"))
		goto put_nic_bus;
	uplink = to_net_dev(nic_bus->parent);
	if (!uplink->dev.parent || !dev_is_pci(uplink->dev.parent))
		goto put_nic_bus;
	pdev = to_pci_dev(uplink->dev.parent);

	/* ixgbe must not go away underneath the switch */
	if (!try_module_get(nic_bus->owner))
		goto put_nic_bus;

	err = -ENOMEM;
	nic_regs = pci_iomap(pdev, 0, NIC_MAP_LEN);
	if (!nic_regs)
		goto put_nic;
	/* ixgbe's own bus would return the token when it is done with it */
	mutex_lock(&nic_bus->mdio_lock);
	err = edge610_token_take();
	mutex_unlock(&nic_bus->mdio_lock);
	if (err) {
		pr_err("NIC firmware refused the PHY token (%d)\n", err);
		goto unmap;
	}
	err = -ENOMEM;
	fast_bus = mdiobus_alloc();
	if (!fast_bus)
		goto return_token;
	fast_bus->name = "Edge 610 switch MDIO";
	strscpy(fast_bus->id, "edge610", sizeof(fast_bus->id));
	fast_bus->parent = &pdev->dev;
	fast_bus->read = edge610_mdio_read;
	fast_bus->write = edge610_mdio_write;
	fast_bus->phy_mask = ~0;	/* no PHYs directly on this bus */
	err = mdiobus_register(fast_bus);
	if (err)
		goto free_bus;

	id = mdiobus_read(fast_bus, CPU_PORT, PORT_SWITCH_ID);
	if (id < 0 || (id & 0xfff0) != 0x1900) {
		pr_err("no 88E6190 found (id %#x)\n", id);
		err = -ENODEV;
		goto unregister_bus;
	}

	sw = mdio_device_create(fast_bus, 0);
	if (IS_ERR(sw)) {
		err = PTR_ERR(sw);
		goto unregister_bus;
	}
	pdata.netdev = uplink;
	sw->bus_match = edge610_match;
	sw->dev.platform_data = &pdata;

	/* mv88e6xxx drops this reference itself if its probe fails */
	dev_hold(uplink);
	err = mdio_device_register(sw);
	if (err) {
		dev_put(uplink);
		mdio_device_free(sw);
		goto unregister_bus;
	}
	ds = mdiodev_get_drvdata(sw);
	if (!sw->dev.driver || !ds || !ds->user_mii_bus) {
		pr_err("mv88e6xxx did not bind to the switch\n");
		err = -ENODEV;
		goto remove_sw;
	}
	err = edge610_cpu_link(fast_bus, ds->user_mii_bus);
	if (!err)
		err = register_netdevice_notifier(&edge610_nb);
	if (err) {
		pr_err("uplink setup failed (%d)\n", err);
		dev_put(uplink);
		goto remove_sw;
	}
	return 0;

remove_sw:
	mdio_device_remove(sw);
	mdio_device_free(sw);
unregister_bus:
	mdiobus_unregister(fast_bus);
free_bus:
	mdiobus_free(fast_bus);
return_token:
	edge610_token_cmd(TOKEN_RETURN);
unmap:
	pci_iounmap(pdev, nic_regs);
put_nic:
	module_put(nic_bus->owner);
put_nic_bus:
	put_device(&nic_bus->dev);
	return err;
}

static void __exit edge610_exit(void)
{
	struct net_device *uplink = pdata.netdev;
	struct pci_dev *pdev = to_pci_dev(uplink->dev.parent);

	unregister_netdevice_notifier(&edge610_nb);
	writel(readl(nic_regs + HLREG0) | HLREG0_RXLNGTHERREN,
	       nic_regs + HLREG0);
	mdio_device_remove(sw);
	mdio_device_free(sw);
	mdiobus_unregister(fast_bus);
	mdiobus_free(fast_bus);
	edge610_token_cmd(TOKEN_RETURN);
	pci_iounmap(pdev, nic_regs);
	dev_put(uplink);
	module_put(nic_bus->owner);
	put_device(&nic_bus->dev);
}

module_init(edge610_init);
module_exit(edge610_exit);

MODULE_LICENSE("GPL");
MODULE_DESCRIPTION("Dell EMC Edge 610 front port support (88E6190 DSA glue)");
MODULE_SOFTDEP("pre: ixgbe mv88e6xxx tag_dsa i2c_ismt");
