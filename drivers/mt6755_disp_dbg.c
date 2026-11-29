// SPDX-License-Identifier: GPL-2.0
/*
 * Reuse the display pipeline that the MediaTek LK bootloader left running.
 *
 * LK programs MMSYS/DSI, starts the video stream and points OVL0 at a fixed
 * framebuffer; simplefb claims that buffer and fbcon draws the console into
 * it.  Two pieces of LK's overlay configuration have to be corrected:
 *
 *   l0con  = 0x21ff -> AEN = 1, constant alpha 0xff (fbcon pixels otherwise
 *            end up transparent and the console never shows up)
 *   srccon = 0x9    -> 0x1          (L3 still shows LK's own buffer, which is
 *            why the unlock warning survived a full L0 wipe)
 *
 * The top 80 pixel rows of the framebuffer are reserved as a permanent
 * status bar: the simplefb node starts 80 rows into the same memory, so
 * fbcon can never touch them, no matter how far the console scrolls.  The
 * bar is drawn here (postcore, before fbcon) and refreshed once a second:
 *
 *   [ tux ][ tux ][ tux ]  mtk6755 mainline Linux
 *                          6.12.115 by yao140514
 *                          [bat] 3.82V 53% Chg  ######
 *                          21:03:44   bld Nov 22 2026 20:50
 *
 * The penguins come from the kernel's own CLUT224 boot logo, the glyphs
 * from font_vga_8x16.  The logo data is __initconst, so the penguins are
 * blitted once during init; the per-second refresh only rewrites the
 * dynamic columns (battery + clock).  Delete once a real DRM/KMS driver
 * owns the display.
 */

#include <linux/font.h>
#include <linux/init.h>
#include <linux/io.h>
#include <linux/gpio.h>
#include <linux/kernel.h>
#include <linux/power_supply.h>
#include <linux/time64.h>
#include <linux/workqueue.h>

#include "mt6755_buildstamp.h"
#include "mt6755_tux_logo.h"

#define DISP_OVL0_BASE	0x14008000

#define LKFB_ADDR	0x7fa50000UL
#define LKFB_WIDTH	480
#define LKFB_HEIGHT	800

#define BAR_ROWS	80	/* reserved top rows, console starts below */
#define BAR_TXT_X	250

#define OVL_SRC_CON	0x02c
#define OVL_L0_CON	0x030
#define OVL_L0_ADDR	0xf40

#define L_CON_AEN	(1u << 8)	/* alpha blending enable */
#define L_CON_APHA	0xffu		/* constant alpha */

static void __iomem *fb;
extern int mt6353_tz_offset_min;
extern void mt6353_bat_get(int *mv, int *ma, int *cap, int *chg);
extern bool mt6353_chgmode_active(void);  /* /sys/kernel/mt6353/tz_offset_min */
#define tz_offset_min mt6353_tz_offset_min

static void bar_refresh(struct work_struct *w);
static DECLARE_DELAYED_WORK(bar_work, bar_refresh);

static void bar_pixel(int x, int y, u32 c)
{
	if (x < 0 || x >= LKFB_WIDTH || y < 0 || y >= LKFB_HEIGHT)
		return;
	writel(c, fb + (y * LKFB_WIDTH + x) * 4);
}

static void bar_fill(int x, int y, int w, int h, u32 c)
{
	int i, j;

	for (j = 0; j < h; j++)
		for (i = 0; i < w; i++)
			bar_pixel(x + i, y + j, c);
}

static void bar_text(int x, int y, const char *s, u32 fg)
{
	const unsigned char *glyphs = font_vga_8x16.data;

	for (; *s; s++, x += 8) {
		const unsigned char *g = glyphs + (unsigned char)(*s) * 16;
		int row, col;

		for (row = 0; row < 16; row++) {
			unsigned char bits = g[row];

			for (col = 0; col < 8; col++)
				if (bits & (0x80 >> col))
					bar_pixel(x + col, y + row, fg);
		}
	}
}

/*
 * Blit the original 80x80 kernel boot logo (logo_linux_clut224.ppm, baked
 * as raw RGB in mt6755_tux_logo.h).  Its background is pure black, which
 * matches the bar, so the tuxes sit on the bar seamlessly -- and unlike
 * the CLUT224 palette path, the colors cannot come out wrong.
 */
static void bar_tux(int x0)
{
	int px, py;

	for (py = 0; py < 80; py++)
		for (px = 0; px < 80; px++) {
			const unsigned char *rgb = &tux_rgb[(py * 80 + px) * 3];

			bar_pixel(x0 + px, py,
				  0xff000000u | (rgb[0] << 16) |
				  (rgb[1] << 8) | rgb[2]);
		}
}

static void bar_text_scale(int x, int y, const char *s, int scale, u32 fg)
{
	const unsigned char *glyphs = font_vga_8x16.data;
	int row, col, dx, dy;

	for (; *s; s++, x += 8 * scale) {
		const unsigned char *g = glyphs + (unsigned char)(*s) * 16;

		for (row = 0; row < 16; row++) {
			unsigned char bits = g[row];

			for (col = 0; col < 8; col++) {
				if (!(bits & (0x80 >> col)))
					continue;
				for (dy = 0; dy < scale; dy++)
					for (dx = 0; dx < scale; dx++)
						bar_pixel(x + col * scale + dx,
							  y + row * scale + dy, fg);
			}
		}
	}
}

/*
 * Charging-mode panel: full-screen battery page (voltage, percentage,
 * charge current) or a blank screen.  Called from the PMIC driver on
 * power-key presses; the backlight is handled there.
 */
void mt6755_disp_chgmode_screen(int on)
{
	int mv, ma, cap, chg;
	char buf[64];
	time64_t now;
	struct tm tm;
	int bx = 120, by = 230, bw = 240, bh = 110;
	int fill;

	if (!fb)
		return;

	bar_fill(0, 0, LKFB_WIDTH, LKFB_HEIGHT, 0xff000000);
	if (!on)
		return;

	mt6353_bat_get(&mv, &ma, &cap, &chg);

	bar_text_scale(40, 50, "k50v1", 2, 0xffffd000u);
	bar_text_scale(40, 90, "charging mode", 2, 0xffffffffu);

	/* battery outline + terminal */
	bar_fill(bx, by, bw, bh, 0xffffffffu);
	bar_fill(bx + 3, by + 3, bw - 6, bh - 6, 0xff000000u);
	bar_fill(bx + bw, by + bh / 3, 8, bh / 3, 0xffffffffu);

	/* fill proportional to capacity */
	if (cap >= 0) {
		fill = (bw - 10) * cap / 100;
		bar_fill(bx + 5, by + 5, fill, bh - 10,
			 chg ? 0xff00e000u : 0xffffffffu);
	}

	/* percentage */
	if (cap >= 0)
		snprintf(buf, sizeof(buf), "%d%%", cap);
	else
		snprintf(buf, sizeof(buf), "--");
	bar_text_scale(bx + 60, by + bh + 30, buf, 3,
		       chg ? 0xff00ff00u : 0xffffffffu);

	/* voltage / current / state */
	if (mv > 0)
		snprintf(buf, sizeof(buf), "%d.%02d V", mv / 1000,
			 (mv % 1000) / 10);
	else
		snprintf(buf, sizeof(buf), "no battery data");
	bar_text_scale(bx + 20, by + bh + 100, buf, 2, 0xffffffffu);

	if (ma != 0) {
		snprintf(buf, sizeof(buf), "%d mA %s", ma > 0 ? ma : -ma,
			 ma > 0 ? "charging" : "discharging");
	} else {
		snprintf(buf, sizeof(buf), "current n/a");
	}
	bar_text_scale(bx + 20, by + bh + 145, buf, 2,
		       (ma > 0) ? 0xff00ff00u : 0xffc0c0c0u);

	/*
	 * Charge speed and time-to-full.  The pack is the Desheng 505060P:
	 * 2000 mAh nominal, 4.2 V charge limit.
	 */
	if (ma > 0 && cap >= 0) {
		int remain = (2000 * (100 - cap) + 99) / 100;
		int mins = (remain * 60) / ma;

		snprintf(buf, sizeof(buf), "ETA %dh%02dm, %d mAh left",
			 mins / 60, mins % 60, remain);
	} else {
		snprintf(buf, sizeof(buf), "ETA --");
	}
	bar_text_scale(bx + 20, by + bh + 190, buf, 2, 0xff00d0ffu);

	/* clock */
	now = ktime_get_real_seconds() + (time64_t)mt6353_tz_offset_min * 60;
	time64_to_tm(now, 0, &tm);
	snprintf(buf, sizeof(buf), "%02d:%02d", tm.tm_hour, tm.tm_min);
	bar_text_scale(170, 640, buf, 3, 0xffffff00u);

	/* hint */
	bar_text(60, 760, "PWR: screen on/off    hold PWR 8s: reboot",
		 0xff808080u);
}

/* battery line + clock line: everything that changes over time */
static void bar_dynamic(bool battery_ok)
{
	char buf[64];
	int mv = -1, cap = -1;
	bool charging = false;

	/* battery: 3.82V 53% Chg */
	if (battery_ok) {
		struct power_supply *psy = power_supply_get_by_name("battery");
		union power_supply_propval p;

		if (psy) {
			if (power_supply_get_property(psy,
			    POWER_SUPPLY_PROP_STATUS, &p) == 0)
				charging = p.intval ==
					   POWER_SUPPLY_STATUS_CHARGING;
			if (power_supply_get_property(psy,
			    POWER_SUPPLY_PROP_VOLTAGE_NOW, &p) == 0)
				mv = p.intval / 1000;
			if (power_supply_get_property(psy,
			    POWER_SUPPLY_PROP_CAPACITY, &p) == 0)
				cap = p.intval;
			power_supply_put(psy);
		}
	}

	bar_fill(BAR_TXT_X, 44, LKFB_WIDTH - BAR_TXT_X, 16, 0xff000000u);
	if (mv > 0)
		snprintf(buf, sizeof(buf), "%d.%02dV %d%% %s",
			 mv / 1000, (mv % 1000) / 10, (int)cap,
			 charging ? "Chg" : "Dis");
	else
		snprintf(buf, sizeof(buf), "bat: waiting for driver");
	bar_text(BAR_TXT_X, 44, buf,
		 charging ? 0xff00ff00u : 0xffffffffu);

	/* small rainbow */
	{
		static const u32 rainbow[] = {
			0xffff0000u, 0xffff7f00u, 0xffffff00u, 0xff00ff00u,
			0xff00ffffu, 0xff0000ffu, 0xffff00ffu,
		};
		int i, sx = BAR_TXT_X + 160;

		for (i = 0; i < 7; i++)
			bar_fill(sx + i * 12, 46, 10, 12, rainbow[i]);
	}

	/* live clock (system time, CST) + build stamp */
	bar_fill(BAR_TXT_X, 62, LKFB_WIDTH - BAR_TXT_X, 18, 0xff000000u);
	{
		time64_t now = ktime_get_real_seconds() + tz_offset_min * 60;
		struct tm tm;

		time64_to_tm(now, 0, &tm);
		snprintf(buf, sizeof(buf), "%02d:%02d:%02d",
			 tm.tm_hour, tm.tm_min, tm.tm_sec);
		bar_text(BAR_TXT_X, 62, buf, 0xffffff00u);
	}
	{
		time64_t bld = BUILD_EPOCH + tz_offset_min * 60;
		struct tm bt;

		time64_to_tm(bld, 0, &bt);
		snprintf(buf, sizeof(buf),
			 "bld %04d-%02d-%02d %02d:%02d",
			 bt.tm_year + 1900, bt.tm_mon + 1, bt.tm_mday,
			 bt.tm_hour, bt.tm_min);
		bar_text(BAR_TXT_X + 8 * 9 + 8, 62, buf, 0xff808080u);
	}
}

static void bar_refresh(struct work_struct *w)
{
	/* the charging-mode panel owns the whole screen */
	if (!mt6353_chgmode_active())
		bar_dynamic(true);
	schedule_delayed_work(&bar_work, msecs_to_jiffies(1000));
}

static int __init mt6755_disp_fixup(void)
{
	void __iomem *ovl;
	u32 con, addr, new, src;

	ovl = ioremap(DISP_OVL0_BASE, 0x2000);
	if (!ovl) {
		pr_err("mt6755-disp: cannot map OVL0\n");
		return 0;
	}

	con = readl(ovl + OVL_L0_CON);
	addr = readl(ovl + OVL_L0_ADDR);
	new = (con & ~(L_CON_AEN | L_CON_APHA)) | L_CON_APHA;
	writel(new, ovl + OVL_L0_CON);

	/*
	 * LK leaves more than one overlay layer enabled (src_con = 0x9 means
	 * L0 plus L3).  The extra layer still shows whatever LK last put in
	 * its own buffer, which is why "Your device has been unlocked"
	 * survived a full wipe of L0.  We only need L0: the console lives
	 * there.  Keep bit 0, drop the rest.
	 */
	src = readl(ovl + OVL_SRC_CON);
	if (src & ~1u) {
		writel(src & 1u, ovl + OVL_SRC_CON);
		pr_info("mt6755-disp: ovl srccon %#x -> %#x (only L0)\n",
			src, readl(ovl + OVL_SRC_CON));
	}

	pr_info("mt6755-disp: OVL0 srccon=%#x l0addr=%#x l0con %#x -> %#x\n",
		readl(ovl + OVL_SRC_CON), addr, con,
		readl(ovl + OVL_L0_CON));

	iounmap(ovl);

	/*
	 * fbcon only paints the character cells it outputs, so whatever LK
	 * left in the rest of the buffer stays visible underneath the log.
	 * Wipe the whole buffer to opaque black once, then paint the status
	 * bar into the top rows -- the console (simplefb starts 80 rows down)
	 * can never overwrite them, so the bar is truly resident.
	 */
	fb = ioremap_wc(LKFB_ADDR, LKFB_WIDTH * LKFB_HEIGHT * 4);
	if (fb) {
		u32 *p = (u32 *)fb;
		int i;

		for (i = 0; i < LKFB_WIDTH * LKFB_HEIGHT; i++)
			p[i] = 0xff000000;

		/* static content: penguins + version lines */
		bar_tux(6);
		bar_tux(94);
		bar_tux(182);
		bar_text(BAR_TXT_X, 6, "mtk6755 mainline Linux", 0xffffffffu);
		bar_text(BAR_TXT_X, 26, "6.12.115 by yao140514", 0xffffffffu);
		bar_dynamic(false);

		pr_info("mt6755-disp: status bar drawn, console starts at row %d\n",
			BAR_ROWS);

		schedule_delayed_work(&bar_work, msecs_to_jiffies(2000));
	} else {
		pr_info("mt6755-disp: framebuffer wipe skipped (no map)\n");
	}

	return 0;
}
postcore_initcall(mt6755_disp_fixup);

/*
 * The touch reset line must be released AFTER the pinctrl/gpiochip drivers
 * are up (postcore is far too early -- gpio_request() fails there).
 */
#if 0  /* driver owns the reset line now */
static int __init ctp_rst_late(void)
{
	/* pinctrl base is 512 on this board: pin 10 -> gpio 522 */
	if (!gpio_request(512 + 10, "ctp_rst_release")) {
		gpio_direction_output(512 + 10, 0);
		gpio_free(512 + 10);	/* hand the line over to the touch driver */
		pr_info("mt6755-disp: ctp reset released and freed (gpio522=0)\n");
	} else {
		pr_info("mt6755-disp: gpio10 still busy\n");
	}
	return 0;
}
#endif

