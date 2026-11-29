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

/* Himax chips keep answering reads with queued events while INT stays
 * asserted, so register reads return event data instead of the ID.
 * Flush a few packets first, then read the ID. */
static void drain_events(struct i2c_adapter *adap, int n)
{
	struct i2c_msg msg;
	u8 buf[4];
	int i, ret;

	for (i = 0; i < n; i++) {
		msg.addr = 0x38;
		msg.flags = I2C_M_RD;
		msg.len = 4;
		msg.buf = buf;
		ret = i2c_transfer(adap, &msg, 1);
		if (ret != 1)
			break;
		pr_info("touch-probe: drain[%d] = %02x %02x %02x %02x",
			i, buf[0], buf[1], buf[2], buf[3]);
		usleep_range(2000, 3000);
	}
}


/* Exact sequence from the OPPO vendor driver (hx83112b_register_read):
 *   1) write 4-byte address to register 0x00
 *   2) write 0x00 to the command register 0x0C
 *   3) read N bytes from register 0x08
 */

/* vendor write: one transfer  [0x00][addr.b0..b3][data...] */
static void vendor_write(struct i2c_adapter *adap, u32 addr, u32 val)
{
	u8 buf[8];
	int ret;

	buf[0] = 0x00;
	buf[1] = addr & 0xff;
	buf[2] = (addr >> 8) & 0xff;
	buf[3] = (addr >> 16) & 0xff;
	buf[4] = (addr >> 24) & 0xff;
	buf[5] = val & 0xff;
	buf[6] = (val >> 8) & 0xff;
	buf[7] = (val >> 16) & 0xff;

	ret = i2c_transfer(adap, &(struct i2c_msg){
		.addr = 0x38, .flags = 0, .len = 8, .buf = buf }, 1);
	pr_info("touch-probe: vendor write %08x <- %08x : %d", addr, val, ret);
}

static void vendor_read(struct i2c_adapter *adap, u32 addr, u8 *out, int len)
{
	u8 abuf[5];
	int ret;

	abuf[0] = 0x00;
	abuf[1] = addr & 0xff;
	abuf[2] = (addr >> 8) & 0xff;
	abuf[3] = (addr >> 16) & 0xff;
	abuf[4] = (addr >> 24) & 0xff;

	ret = i2c_transfer(adap, &(struct i2c_msg){
		.addr = 0x38, .flags = 0, .len = 5, .buf = abuf }, 1);
	pr_info("touch-probe: vendor step1 (addr) -> %d", ret);

	{
		u8 cbuf[2] = { 0x0c, 0x00 };

		ret = i2c_transfer(adap, &(struct i2c_msg){
			.addr = 0x38, .flags = 0, .len = 2, .buf = cbuf }, 1);
		pr_info("touch-probe: vendor step2 (cmd 0x0c) -> %d", ret);
	}

	{
		u8 rb = 0x08;
		struct i2c_msg msgs[2] = {
			{ .addr = 0x38, .flags = 0, .len = 1, .buf = &rb },
			{ .addr = 0x38, .flags = I2C_M_RD, .len = len, .buf = out },
		};

		ret = i2c_transfer(adap, msgs, 2);
	}
	pr_info("touch-probe: vendor step3 (read 0x08,%d) -> %d", len, ret);
}


/* 12-point brute force: two reset polarities x six settle times. */
static void scan_matrix(struct i2c_adapter *adap)
{
	static const int delays[] = { 1, 5, 20, 50, 100, 200 };
	int pol, d, i;

	for (pol = 0; pol < 2; pol++) {
		for (d = 0; d < 6; d++) {
			u8 id[4] = { 0 };
			int assert_lvl = pol ? 1 : 0;
			int release_lvl = pol ? 0 : 1;

			if (gpio_request(CTP_RST_GPIO, "ctp_rst_scan"))
				return;
			gpio_direction_output(CTP_RST_GPIO, assert_lvl);
			mdelay(20);
			gpio_direction_output(CTP_RST_GPIO, release_lvl);
			mdelay(delays[d]);
			gpio_free(CTP_RST_GPIO);

			vendor_read(adap, 0x900000d0, id, 4);
			pr_info("touch-probe: MATRIX pol%d wait%3dms -> %02x %02x %02x %02x",
				pol, delays[d], id[0], id[1], id[2], id[3]);
		}
	}
}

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

	/*
	 * proper_reset: exactly the upstream sequence -- assert 20 ms,
	 * release, then let the ROM finish its flash check before the
	 * first register access.
	 */
	if (!gpio_request(CTP_RST_GPIO, "ctp_rst_seq")) {
		gpio_direction_output(CTP_RST_GPIO, 0);	/* assert */
		mdelay(20);
		gpio_direction_output(CTP_RST_GPIO, 1);	/* release */
		mdelay(100);
		gpio_free(CTP_RST_GPIO);
		pr_info("touch-probe: proper_reset done");
	}

	{
		u8 id[4] = { 0 };
		int i;

		/* vendor hx83112b_power_on_init(): RawOut select + DSRAM init */
		vendor_write(adap, 0x800204b4, 0x00000000);
		vendor_write(adap, 0x100007fc, 0x00000000);
		mdelay(20);
		vendor_read(adap, 0x900000d0, id, 4);
		pr_info("touch-probe: VENDOR ID = %02x %02x %02x %02x",
			id[0], id[1], id[2], id[3]);
		for (i = 0; i < 3; i++) {
			u8 st[4] = { 0 };

			vendor_read(adap, 0x900000a8 + i, st, 4);
			pr_info("touch-probe: VENDOR reg%02x = %02x %02x %02x %02x",
				i, st[0], st[1], st[2], st[3]);
		}
	}
	drain_events(adap, 8);
	scan_matrix(adap);
	raw_read_id(adap);
	try_writes(adap);
	i2c_put_adapter(adap);
	return 0;
}
late_initcall(mt6755_touch_probe_init);
