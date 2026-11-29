// SPDX-License-Identifier: GPL-2.0
/*
 * MT6353 PMIC access through PWRAP (WACS2) -- bring-up driver.
 *
 * Mainline has no pwrap driver for MT6755, but the bootloader leaves the
 * PWRAP block (0x1000D000) fully initialised (cipher, DIO, clocks) and
 * nothing in the kernel touches it, so the WACS2 interface can be used
 * as-is.  The programming model mirrors LK's pmic_wrap_init_v1.c:
 *
 *   WACS2_CMD    base+0xA0   write<<31 | (adr>>1)<<16 | wdata
 *   WACS2_RDATA  base+0xA4   FSM state in bits [18:16], data in [15:0]
 *   WACS2_VLDCLR base+0xA8   write 1 to clear the read-valid flag
 *
 * Features:
 *   - charger bring-up: LK's pchr_turn_on_charging() sequence (leave USBDL,
 *     arm the 32 s charger watchdog, 450 mA input limit, CSDAC + CHR_EN +
 *     auto mode), re-applied automatically when VBUS comes back after an
 *     unplug (the hardware turns the charger off on VBUS removal);
 *   - watchdog kick every 10 s so the charger stays enabled;
 *   - AUXADC battery voltage / current (channels 0/1), with a
 *     clear-request-then-set read so every read starts a fresh conversion;
 *   - standard power_supply device /sys/class/power_supply/battery;
 *   - charging mode (cpu0 only + backlight off) with power-key exit;
 *   - /sys/kernel/mt6353/{chgmode,pwrkey,tz_offset_min}.
 */

#include <linux/cpu.h>
#include <linux/delay.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/kobject.h>
#include <linux/kernel.h>
#include <linux/module.h>
#include <linux/platform_device.h>
#include <linux/power_supply.h>
#include <linux/reboot.h>
#include <linux/workqueue.h>

#define PWRAP_BASE		0x1000D000
#define PWRAP_SIZE		0x100

#define PWRAP_WACS2_CMD		0xA0
#define PWRAP_WACS2_RDATA	0xA4
#define PWRAP_WACS2_VLDCLR	0xA8

#define WACS_FSM_IDLE		0x0
#define WACS_FSM_WFVLDCLR	0x6
#define WACS_FSM_MASK		0x7
#define WACS_FSM_SHIFT		16

/* MT6353 PMIC registers (16-bit, byte addresses) */
#define MT6353_CHR_CON0		0x0F8C
#define MT6353_CHR_CON2		0x0F90
#define MT6353_CHR_CON4		0x0F94	/* CS_VTH [3:0] */
#define MT6353_CHR_CON13	0x0FA6	/* CHRWDT TD/WR/EN */
#define MT6353_CHR_CON15	0x0FAA	/* CHRWDT_INT_EN */
#define MT6353_CHR_CON16	0x0FAC	/* USBDL_RST */
#define MT6353_CHR_CON20	0x0FB4	/* BC11_RST */
#define MT6353_CHR_CON25	0x0FBE	/* CSDAC_MODE */
#define MT6353_EN_STATUS1	0x020E
#define MT6353_EN_STATUS2	0x0210
#define MT6353_TOP_RST_STATUS	0x02AE
#define MT6353_TOPSTATUS	0x021C	/* bit1 = debounced power key */
#define MT6353_AUXADC_RQST0_SET	0x0E9A
#define MT6353_AUXADC_RQST0_CLR	0x0E9C
#define MT6353_AUXADC_ADC23	0x0E2E	/* CH0 BATSNS out + RDY bit15 */
#define MT6353_AUXADC_ADC25	0x0E32	/* CH1 ISENSE out + RDY bit15 */

/* CHR_CON0 bits */
#define RG_VCDT_HV_EN		BIT(0)
#define RG_PCHR_AUTOMODE	BIT(2)
#define RG_CSDAC_EN		BIT(3)
#define RG_CHR_EN		BIT(4)
#define RGS_CHRDET		BIT(5)

/* CHR_CON2 bits */
#define RG_VBAT_CV_EN		BIT(1)
#define RG_CS_EN		BIT(3)

/* charger watchdog bits (CHR_CON13) */
#define CHRWDT_WR		BIT(8)
#define CHRWDT_EN		BIT(4)

/* power key (TOPSTATUS) */
#define PWRKEY_DEB		BIT(1)

/* backlight (DISP_PWM0) */
#define DISPSYS_PWM0_BASE	0x1100E000
#define PWM_SIZE		0x100
#define PWM_EN_OFF		0x00
#define PWM_COMMIT_OFF		0x08
#define PWM_CON1_OFF		0x14
#define PWM_LEVEL_DEFAULT	762	/* LK backlight 190 -> 1024 scale */

#define KICK_INTERVAL		msecs_to_jiffies(10000)

extern void mt6755_disp_chgmode_screen(int on);

int mt6353_tz_offset_min = 480;	/* CST; /sys/kernel/mt6353/tz_offset_min */
EXPORT_SYMBOL_GPL(mt6353_tz_offset_min);

static void __iomem *pwrap_base;
static void __iomem *pwm_base;
static bool chgmode;
static bool chg_screen_on;	/* battery info page visible */
static unsigned long chg_screen_deadline;	/* auto-off for the 6 s page */
/* normal-operation backlight idle timer */
int mt6353_bl_idle_sec = 300;	/* 0 = never turn the panel off */
static bool bl_user_on = true;
static int bl_idle_ticks;
static int pwrkey_baseline = -1;
static int pwrkey_hold_polls;
static int pwrkey_press_ticks;
static bool pwrkey_down;

bool mt6353_chgmode_active(void)
{
	return chgmode;
}
EXPORT_SYMBOL_GPL(mt6353_chgmode_active);
static struct power_supply *bat_psy;

static int pwrap_wait_state(u32 want, int tries)
{
	while (tries-- > 0) {
		u32 v = readl(pwrap_base + PWRAP_WACS2_RDATA);

		if (((v >> WACS_FSM_SHIFT) & WACS_FSM_MASK) == want)
			return 0;
		udelay(4);
	}
	return -ETIMEDOUT;
}

static int pwrap_read(u32 adr, u32 *val)
{
	int ret;

	ret = pwrap_wait_state(WACS_FSM_IDLE, 512);
	if (ret)
		return ret;

	writel((0u << 31) | ((adr >> 1) << 16), pwrap_base + PWRAP_WACS2_CMD);

	ret = pwrap_wait_state(WACS_FSM_WFVLDCLR, 512);
	if (ret)
		return ret;

	*val = readl(pwrap_base + PWRAP_WACS2_RDATA) & 0xFFFF;
	writel(1, pwrap_base + PWRAP_WACS2_VLDCLR);
	return 0;
}

static int pwrap_write(u32 adr, u16 val)
{
	int ret;

	ret = pwrap_wait_state(WACS_FSM_IDLE, 512);
	if (ret)
		return ret;

	writel((1u << 31) | ((adr >> 1) << 16) | val, pwrap_base + PWRAP_WACS2_CMD);
	(void)readl(pwrap_base + PWRAP_WACS2_CMD);	/* make sure it lands */
	return 0;
}

/* read-modify-write a PMIC register */
static int pwrap_update(u32 adr, u16 mask, u16 set)
{
	u32 v;
	int ret;

	ret = pwrap_read(adr, &v);
	if (ret)
		return ret;
	return pwrap_write(adr, (u16)(((v & ~mask) | set) & 0xFFFF));
}

static void dump_reg(const char *name, u32 adr)
{
	u32 v = 0;

	if (pwrap_read(adr, &v) == 0)
		pr_info("mt6353: %-24s [0x%04x] = 0x%04x\n", name, adr, v);
	else
		pr_info("mt6353: %-24s [0x%04x] read failed\n", name, adr);
}

/* LK pchr_turn_on_charging() sequence -- also used on VBUS replug */
static void charger_reenable(void)
{
	/* leave USBDL (usb download lock) mode */
	pwrap_update(MT6353_CHR_CON16, BIT(2), BIT(2));
	/* BC1.2 detection reset */
	pwrap_update(MT6353_CHR_CON20, BIT(1), BIT(1));

	/* watchdog: 32 s timeout, arm it and enable */
	pwrap_update(MT6353_CHR_CON13, 0xF, 0x3);
	pwrap_update(MT6353_CHR_CON13, CHRWDT_WR | CHRWDT_EN, CHRWDT_WR | CHRWDT_EN);
	pwrap_update(MT6353_CHR_CON15, BIT(0), BIT(0));

	/*
	 * Input/charge current limit.  CS_VTH is a 4 bit field; the board
	 * used to run at 0xC ("450 mA" per MTK's table), which is less than
	 * this device draws with the panel on (console + USB net + CPU), so
	 * it drained even while plugged in.  Run at the top step instead.
	 */
	pwrap_update(MT6353_CHR_CON4, 0xF, 0xF);

	/* the actual switch */
	pwrap_update(MT6353_CHR_CON0, RG_CSDAC_EN | RG_CHR_EN,
		     RG_CSDAC_EN | RG_CHR_EN);
	pwrap_update(MT6353_CHR_CON25, BIT(2), BIT(2));

	/* battery CV + current sense on */
	pwrap_update(MT6353_CHR_CON2, RG_VBAT_CV_EN | RG_CS_EN,
		     RG_VBAT_CV_EN | RG_CS_EN);
	pwrap_update(MT6353_CHR_CON0,
		     RG_VCDT_HV_EN | RG_PCHR_AUTOMODE | RG_CHR_EN,
		     RG_VCDT_HV_EN | RG_PCHR_AUTOMODE | RG_CHR_EN);
}

static int auxadc_read_checked(int ch, u32 out_reg);
static void bar_backlight_set(int level);

static void charger_wdt_kick(struct work_struct *w);

static DECLARE_DELAYED_WORK(wdt_kick, charger_wdt_kick);

static void charger_wdt_kick(struct work_struct *w)
{
	u32 v = 0;

	if (pwrap_base) {
		pwrap_update(MT6353_CHR_CON13, CHRWDT_WR, CHRWDT_WR);

		/*
		 * VBUS removal turns the charger hardware off; on replug
		 * nothing re-enables it.  Detect and run the bring-up
		 * sequence again so charging survives unplug/replug.
		 */
		if (pwrap_read(MT6353_CHR_CON0, &v) == 0 &&
		    (v & RGS_CHRDET) && !(v & RG_CHR_EN)) {
			pr_info("mt6353: vbus back, charger off -- re-enabling\n");
			charger_reenable();
		}
	}
	/*
	 * Safety net: never let the pack run down to the preloader's
	 * emergency level again (an overnight session on the console used
	 * to leave it at ~3.0 V).  Shut down cleanly instead.
	 */
	{
		static unsigned int lowbat_hits;
		int mv = auxadc_read_checked(0, MT6353_AUXADC_ADC23);

		if (mv > 0 && mv < 3400) {
			if (++lowbat_hits >= 6) {	/* ~60 s below 3.4 V */
				pr_emerg("mt6353: battery %d mV -- shutting down\n", mv);
				orderly_poweroff(true);
			}
		} else {
			lowbat_hits = 0;
		}
	}

	/* normal operation: turn the panel backlight off when idle */
	if (!chgmode && bl_user_on && mt6353_bl_idle_sec > 0) {
		if (++bl_idle_ticks >= mt6353_bl_idle_sec / 10) {
			bl_user_on = false;
			bl_idle_ticks = 0;
			bar_backlight_set(0);
			pr_info("mt6353: panel idle, backlight off\n");
		}
	}

	schedule_delayed_work(&wdt_kick, KICK_INTERVAL);
}

/*
 * AUXADC: clear the request bit first, then set it.  The _SET register is
 * write-1-to-set: re-writing an already-set bit does not start a new
 * conversion, the RDY flag stays up and we keep reading the very first
 * sample (the "frozen battery voltage" bug).  Channels 0/1 convert with
 * raw * 3 * 1800 / 32768 (matches the preloader: raw 20432 -> 3367 mV).
 */
static int auxadc_read_mv(int ch, u32 out_reg)
{
	u32 v;
	int tries = 30;

	pwrap_write(MT6353_AUXADC_RQST0_CLR, 1u << ch);
	pwrap_write(MT6353_AUXADC_RQST0_SET, 1u << ch);

	/* wait for the new conversion to start (RDY drops) ... */
	while (tries-- > 0) {
		if (pwrap_read(out_reg, &v) != 0)
			return -EIO;
		if (!(v & BIT(15)))
			break;
		udelay(50);
	}
	/* ... and to finish (RDY rises again) */
	tries = 50;
	while (tries-- > 0) {
		if (pwrap_read(out_reg, &v) != 0)
			return -EIO;
		if (v & BIT(15))
			break;
		msleep(1);
	}
	if (tries < 0)
		return -ETIMEDOUT;

	v &= 0x7FFF;
	return (int)(v * 3 * 1800 / 32768);
}

static int auxadc_read_checked(int ch, u32 out_reg)
{
	int mv = auxadc_read_mv(ch, out_reg);

	if (mv < 0 || mv > 6000)
		return -1;
	return mv;
}

static bool charger_active(void)
{
	u32 v = 0;

	if (pwrap_read(MT6353_CHR_CON0, &v) != 0)
		return false;
	return (v & (RGS_CHRDET | RG_CHR_EN)) == (RGS_CHRDET | RG_CHR_EN);
}

static int bat_get_prop(struct power_supply *psy,
			enum power_supply_property psp,
			union power_supply_propval *val)
{
	int mv_bat, mv_i;

	switch (psp) {
	case POWER_SUPPLY_PROP_STATUS:
		val->intval = charger_active() ?
			      POWER_SUPPLY_STATUS_CHARGING :
			      POWER_SUPPLY_STATUS_DISCHARGING;
		break;
	case POWER_SUPPLY_PROP_PRESENT:
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = 1;
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		mv_bat = auxadc_read_checked(0, MT6353_AUXADC_ADC23);
		val->intval = (mv_bat > 0) ? mv_bat * 1000 : 0;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		mv_bat = auxadc_read_checked(0, MT6353_AUXADC_ADC23);
		mv_i = auxadc_read_checked(1, MT6353_AUXADC_ADC25);
		if (mv_bat < 0 || mv_i < 0) {
			val->intval = 0;
		} else {
			/* 68 mOhm sense resistor, LK CUST_R_SENSE */
			val->intval = (mv_i - mv_bat) * 1000 / 68 * 1000;
		}
		break;
	case POWER_SUPPLY_PROP_CAPACITY:
		mv_bat = auxadc_read_checked(0, MT6353_AUXADC_ADC23);
		if (mv_bat < 0) {
			val->intval = 0;
		} else {
			int cap = (mv_bat - 3400) * 100 / (4200 - 3400);

			val->intval = clamp(cap, 0, 100);
		}
		break;
	case POWER_SUPPLY_PROP_TECHNOLOGY:
		val->intval = POWER_SUPPLY_TECHNOLOGY_LIPO;
		break;
	default:
		return -EINVAL;
	}
	return 0;
}

static enum power_supply_property bat_props[] = {
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_PRESENT,
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_CAPACITY,
	POWER_SUPPLY_PROP_TECHNOLOGY,
};

static const struct power_supply_desc bat_desc = {
	.name = "battery",
	.type = POWER_SUPPLY_TYPE_BATTERY,
	.properties = bat_props,
	.num_properties = ARRAY_SIZE(bat_props),
	.get_property = bat_get_prop,
};

/* one-shot battery snapshot for the charging-mode panel */
void mt6353_bat_get(int *mv, int *ma, int *cap, int *chg)
{
	int mv_bat = auxadc_read_checked(0, MT6353_AUXADC_ADC23);
	int mv_i = auxadc_read_checked(1, MT6353_AUXADC_ADC25);

	*mv = mv_bat;
	*ma = (mv_bat > 0 && mv_i > 0) ? (mv_i - mv_bat) * 1000 / 68 : 0;
	*cap = (mv_bat > 0) ? clamp((mv_bat - 3400) * 100 / 800, 0, 100) : -1;
	*chg = charger_active() ? 1 : 0;
}
EXPORT_SYMBOL_GPL(mt6353_bat_get);

/* ---- charging mode: cpu7 only, screen off, PWR = info / hold = reboot ---- */

static void bar_backlight_set(int level_1024)
{
	if (!pwm_base)
		return;
	writel(0, pwm_base + PWM_COMMIT_OFF);
	writel((level_1024 << 16) | 0x3FF, pwm_base + PWM_CON1_OFF);
	writel(level_1024 > 0 ? 1 : 0, pwm_base + PWM_EN_OFF);
	writel(1, pwm_base + PWM_COMMIT_OFF);
	writel(0, pwm_base + PWM_COMMIT_OFF);
}

static void chgmode_exit_locked(void)
{
	int i;

	chgmode = false;
	chg_screen_on = false;
	for (i = 0; i < 8; i++) {
		if (!cpu_online(i) && cpu_possible(i))
			add_cpu(i);
	}
	bar_backlight_set(PWM_LEVEL_DEFAULT);
	pr_info("mt6353: charging mode OFF (all cpus online, backlight on)\n");
}

static void pwrkey_poll(struct work_struct *w);

static DECLARE_DELAYED_WORK(pwrkey_work, pwrkey_poll);

static void chg_screen_refresh(void)
{
	mt6755_disp_chgmode_screen(chg_screen_on ? 1 : 0);
	bar_backlight_set(chg_screen_on ? PWM_LEVEL_DEFAULT : 0);
}

static void pwrkey_poll(struct work_struct *w)
{
	u32 v = 0;
	int bit;

	if (pwrap_base && pwrap_read(MT6353_TOPSTATUS, &v) == 0)
		bit = (v & PWRKEY_DEB) ? 1 : 0;
	else
		bit = 0;

	if (!chgmode) {
		/*
		 * Power key toggles the panel backlight.  Act on RELEASE:
		 * the key-up edge is the deliberate action, holding the key
		 * must not flicker the panel (and toggling on both edges
		 * made it look like the key had to stay pressed).
		 */
		if (pwrkey_baseline < 0)
			pwrkey_baseline = bit;

		if (bit != pwrkey_baseline && !pwrkey_down) {
			pwrkey_down = true;	/* pressed, wait for release */
		} else if (bit == pwrkey_baseline && pwrkey_down) {
			pwrkey_down = false;
			bl_user_on = !bl_user_on;
			bl_idle_ticks = 0;
			bar_backlight_set(bl_user_on ? PWM_LEVEL_DEFAULT : 0);
			pr_info("mt6353: backlight %s by key\n",
				bl_user_on ? "on" : "off");
		}
		schedule_delayed_work(&pwrkey_work, msecs_to_jiffies(300));
		return;
	}

	if (pwrkey_baseline < 0)
		pwrkey_baseline = bit;

	if (bit != pwrkey_baseline) {
		/* pressed (debounced: 2 ticks) */
		if (!pwrkey_down && ++pwrkey_press_ticks < 2) {
			schedule_delayed_work(&pwrkey_work,
					      msecs_to_jiffies(300));
			return;
		}
		pwrkey_down = true;
		pwrkey_press_ticks++;

		/* held ~8 s (27 ticks of 300 ms): reboot to leave charging mode */
		if (pwrkey_press_ticks >= 27) {
			pr_info("mt6353: power key held 8s, rebooting\n");
			kernel_restart("charging-mode-exit");
		}
	} else if (pwrkey_down) {
		/* released: short press lights the battery page for 6 s */
		if (pwrkey_press_ticks < 20) {
			chg_screen_on = true;
			chg_screen_deadline = jiffies + 6 * HZ;
			pr_info("mt6353: battery page on for 6s\n");
			chg_screen_refresh();
		}
		pwrkey_down = false;
		pwrkey_press_ticks = 0;
	} else {
		pwrkey_press_ticks = 0;
	}

	/* the info page only lives 6 s, then the backlight goes out */
	if (chg_screen_on && chg_screen_deadline &&
	    time_after(jiffies, chg_screen_deadline)) {
		chg_screen_on = false;
		chg_screen_deadline = 0;
		pr_info("mt6353: battery page timeout, screen off\n");
		chg_screen_refresh();
	}

	/* keep the info page live while visible */
	if (chg_screen_on)
		chg_screen_refresh();

	schedule_delayed_work(&pwrkey_work, msecs_to_jiffies(300));
}

static void chgmode_enter(void)
{
	int i;

	if (chgmode)
		return;
	chgmode = true;
	chg_screen_on = false;
	pwrkey_baseline = -1;
	pwrkey_hold_polls = 0;
	pwrkey_press_ticks = 0;
	pwrkey_down = false;
	/* keep only CPU7 */
	for (i = 0; i < 8; i++) {
		if (i == 7)
			continue;
		if (cpu_online(i))
			remove_cpu(i);
	}
	mt6755_disp_chgmode_screen(0);
	bar_backlight_set(0);
	pr_info("mt6353: charging mode ON (cpu7 only, screen off, PWR=info, hold 4s=reboot)\n");
}

/* ---- sysfs: /sys/kernel/mt6353/{chgmode,pwrkey,tz_offset_min} ---- */

static ssize_t chgmode_show(struct kobject *kobj, struct kobj_attribute *a,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", chgmode ? 1 : 0);
}

static ssize_t chgmode_store(struct kobject *kobj, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	if (count > 0 && buf[0] == '1') {
		chgmode_enter();
	} else if (count > 0 && buf[0] == '0') {
		if (chgmode)
			chgmode_exit_locked();
	} else {
		return -EINVAL;
	}
	return count;
}

static ssize_t pwrkey_show(struct kobject *kobj, struct kobj_attribute *a,
			   char *buf)
{
	u32 v = 0;

	if (pwrap_base && pwrap_read(MT6353_TOPSTATUS, &v) != 0)
		return -EIO;
	return scnprintf(buf, PAGE_SIZE, "%d\n", (v & PWRKEY_DEB) ? 1 : 0);
}

static ssize_t tz_show(struct kobject *kobj, struct kobj_attribute *a,
		       char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", mt6353_tz_offset_min);
}

static ssize_t tz_store(struct kobject *kobj, struct kobj_attribute *a,
			const char *buf, size_t count)
{
	int v;

	if (kstrtoint(buf, 10, &v) == 0 && v > -1440 && v < 1440)
		mt6353_tz_offset_min = v;
	return count;
}

static ssize_t bl_idle_show(struct kobject *kobj, struct kobj_attribute *a,
			    char *buf)
{
	return scnprintf(buf, PAGE_SIZE, "%d\n", mt6353_bl_idle_sec);
}

static ssize_t bl_idle_store(struct kobject *kobj, struct kobj_attribute *a,
			     const char *buf, size_t count)
{
	int v;

	if (kstrtoint(buf, 10, &v) == 0 && v >= 0 && v <= 86400) {
		mt6353_bl_idle_sec = v;
		bl_idle_ticks = 0;
		if (v == 0 && !bl_user_on) {	/* disabling: light it up */
			bl_user_on = true;
			bar_backlight_set(PWM_LEVEL_DEFAULT);
		}
	}
	return count;
}

static struct kobj_attribute chgmode_attr = __ATTR(chgmode, 0644,
						   chgmode_show, chgmode_store);
static struct kobj_attribute pwrkey_attr = __ATTR(pwrkey, 0444,
						  pwrkey_show, NULL);
static struct kobj_attribute tz_attr = __ATTR(tz_offset_min, 0644,
					      tz_show, tz_store);
static struct kobj_attribute bl_idle_attr = __ATTR(bl_idle_sec, 0644,
						   bl_idle_show, bl_idle_store);

static struct attribute *mt6353_attrs[] = {
	&chgmode_attr.attr,
	&pwrkey_attr.attr,
	&tz_attr.attr,
	&bl_idle_attr.attr,
	NULL
};

static const struct attribute_group mt6353_attr_group = {
	.name = "mt6353",
	.attrs = mt6353_attrs,
};

static int __init mt6353_pmic_init(void)
{
	u32 v;
	int i;

	pwrap_base = ioremap(PWRAP_BASE, PWRAP_SIZE);
	if (!pwrap_base) {
		pr_err("mt6353: cannot ioremap PWRAP\n");
		return 0;
	}

	/* sanity: read EN_STATUS1 -- fails if PWRAP is not alive */
	if (pwrap_read(MT6353_EN_STATUS1, &v) != 0) {
		pr_info("mt6353: PWRAP not responding, PMIC dump skipped\n");
		iounmap(pwrap_base);
		pwrap_base = NULL;
		return 0;
	}

	pr_info("mt6353: PWRAP access ok, dumping charger block\n");
	for (i = 0; i < 10; i++)
		dump_reg("CHR_CON", MT6353_CHR_CON0 + i * 2);

	if (pwrap_read(MT6353_CHR_CON0, &v) == 0) {
		pr_info("mt6353: VBUS %s, charger HW %s, auto-mode %s\n",
			(v & RGS_CHRDET) ? "present" : "absent",
			(v & RG_CHR_EN) ? "on" : "off",
			(v & RG_PCHR_AUTOMODE) ? "on" : "off");

		if (!(v & RG_CHR_EN)) {
			charger_reenable();
			pwrap_read(MT6353_CHR_CON0, &v);
			pr_info("mt6353: charging requested, CHR_CON0 now %#05x\n", v);
		}
	}

	dump_reg("EN_STATUS1", MT6353_EN_STATUS1);
	dump_reg("EN_STATUS2", MT6353_EN_STATUS2);

	/* backlight control + power-key polling + charging-mode sysfs */
	pwm_base = ioremap(DISPSYS_PWM0_BASE, PWM_SIZE);
	if (!pwm_base)
		pr_info("mt6353: PWM ioremap failed, backlight control disabled\n");

	if (sysfs_create_group(kernel_kobj, &mt6353_attr_group) != 0)
		pr_info("mt6353: sysfs group creation failed\n");

	schedule_delayed_work(&wdt_kick, KICK_INTERVAL);
	schedule_delayed_work(&pwrkey_work, msecs_to_jiffies(300));

	/* /sys/class/power_supply/battery -- standard battery query point */
	{
		struct platform_device *pdev;

		pdev = platform_device_register_simple("mt6353-battery", -1,
						       NULL, 0);
		if (!IS_ERR(pdev)) {
			bat_psy = devm_power_supply_register(&pdev->dev,
							     &bat_desc, NULL);
			if (IS_ERR(bat_psy))
				bat_psy = NULL;
		}
		if (bat_psy)
			pr_info("mt6353: battery registered: cat /sys/class/power_supply/battery/uevent\n");
	}

	pr_info("mt6353: probe done\n");
	return 0;
}
late_initcall(mt6353_pmic_init);

MODULE_DESCRIPTION("MT6353 PMIC/PWRAP bring-up driver (charger + battery + chgmode)");
MODULE_LICENSE("GPL");
