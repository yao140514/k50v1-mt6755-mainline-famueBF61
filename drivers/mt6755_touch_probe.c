// SPDX-License-Identifier: GPL-2.0
/*
 * Touch bring-up probe.
 *
 * The panel is hx83112b_fhdp_dsi_vdo_auo_rt4801: the touch controller is a
 * Himax HX83112B and RT4801 is the display bias.  Nothing answers on the
 * i2c-gpio bus today, so this probe:
 *
 *   1. drives the touch reset line to both levels in turn,
 *   2. scans the whole 7-bit address range after each of them,
 *   3. prints every address that ACKs.
 *
 * That decides the reset polarity and the chip address without a meter.
 * The pin number is the pinctrl base (512) + pin 10.
 */

#include <linux/module.h>
#include <linux/kernel.h>
#include <linux/i2c.h>
#include <linux/gpio.h>
#include <linux/delay.h>

#define CTP_RST_GPIO	(512 + 10)
#define CTP_RST_NAME	"ctp_rst_probe"

static void scan_bus(struct i2c_adapter *adap, const char *tag)
{
	union i2c_smbus_data data;
	int addr, ret, found = 0;

	for (addr = 0x08; addr < 0x78; addr++) {
		ret = i2c_smbus_xfer(adap, addr, 0, I2C_SMBUS_READ, 0,
				     I2C_SMBUS_BYTE, &data);
		if (ret >= 0) {
			pr_info("touch-probe: %s ACK at 0x%02x\n", tag, addr);
			found++;
		}
	}
	pr_info("touch-probe: %s -> %d device(s)\n", tag, found);
}


/*
 * Second half of the probe: read the HX83112B product id with raw i2c
 * transfers, trying the two plausible address orders, and dump the first
 * registers.  The in-tree driver fails this read, so we want to see what
 * the wire actually returns.
 */
static void raw_read_id(struct i2c_adapter *adap)
{
	static const u8 orders[2][4] = {
		{ 0x90, 0x00, 0x00, 0xd0 },	/* big endian 0x900000d0 */
		{ 0xd0, 0x00, 0x00, 0x90 },	/* little endian */
	};
	struct i2c_msg msgs[2];
	u8 buf[8];
	int i, ret;

	for (i = 0; i < 2; i++) {
		memset(buf, 0, sizeof(buf));
		msgs[0].addr = 0x38;
		msgs[0].flags = 0;
		msgs[0].len = 4;
		msgs[0].buf = (u8 *)orders[i];
		msgs[1].addr = 0x38;
		msgs[1].flags = I2C_M_RD;
		msgs[1].len = 4;
		msgs[1].buf = buf;
		ret = i2c_transfer(adap, msgs, 2);
		pr_info("touch-probe: id-order%d ret=%d data=%02x %02x %02x %02x\n",
			i, ret, buf[0], buf[1], buf[2], buf[3]);
	}
}


/* Does the chip ACK writes at 0x38/0x39 at all?  Reads work, the first
 * register write in the driver fails with -ENXIO. */
static void try_writes(struct i2c_adapter *adap)
{
	union i2c_smbus_data d;
	int ret;

	d.byte = 0x00;
	ret = i2c_smbus_xfer(adap, 0x38, 0, I2C_SMBUS_WRITE, 0x00,
			     I2C_SMBUS_BYTE_DATA, &d);
	pr_info("touch-probe: write 0x38 reg0 -> %d", ret);

	ret = i2c_smbus_xfer(adap, 0x39, 0, I2C_SMBUS_WRITE, 0x00,
			     I2C_SMBUS_BYTE_DATA, &d);
	pr_info("touch-probe: write 0x39 reg0 -> %d", ret);

	ret = i2c_smbus_xfer(adap, 0x38, 0, I2C_SMBUS_WRITE, 0x00,
			     I2C_SMBUS_BYTE, &d);
	pr_info("touch-probe: write 0x38 byte -> %d", ret);
}

static int __init mt6755_touch_probe_init(void)
{
	struct i2c_adapter *adap;
	int lvl;

	adap = i2c_get_adapter(0);		/* i2c-gpio, pins 92/93 */
	if (!adap) {
		pr_err("touch-probe: no i2c adapter 0\n");
		return 0;
	}
	pr_info("touch-probe: adapter '%s'\n", adap->name);

	for (lvl = 0; lvl < 2; lvl++) {
		if (gpio_request(CTP_RST_GPIO, CTP_RST_NAME)) {
			pr_err("touch-probe: gpio %d busy\n", CTP_RST_GPIO);
			break;
		}
		gpio_direction_output(CTP_RST_GPIO, lvl);
		mdelay(80);
		pr_info("touch-probe: reset line = %d\n", lvl);
		scan_bus(adap, lvl ? "rst=1" : "rst=0");
		gpio_free(CTP_RST_GPIO);
	}

	raw_read_id(adap);
	try_writes(adap);
	i2c_put_adapter(adap);
	return 0;
}
late_initcall(mt6755_touch_probe_init);
