/*
 * mainline boot menu (r105) -- standalone, does not touch boot_mode_menu.c.
 *
 * Eight entries, VOL_UP = next, power key = confirm.  The selection is
 * persisted into misc (magic MTK2BOOT + u32 slot) so it survives the
 * reboot into the chosen system:
 *
 *   slot 0 = boot      (Android)        slot 1 = boot_linux (mainline)
 *   slot 2 = open this menu again on the next boot
 *
 * Opened from boot_mode.c when volume-up is held ~200 ms, or when misc
 * slot == 2 ("dualboot menu" from Linux/Android).
 */

#include <sys/types.h>
#include <debug.h>
#include <string.h>
#include <video.h>
#include <platform/mt_typedefs.h>
#include <platform/boot_mode.h>
#include <platform/mtk_key.h>
#include <target/cust_key.h>
#include <platform/mtk_wdt.h>
#include <platform/mt_leds.h>
#include <platform/mt6353_hw.h>
#include <platform/mt_pmic.h>
#include <part_interface.h>

#define MAINLINE_MENU_ITEMS 8
static const char *menu_items[MAINLINE_MENU_ITEMS] = {
	"Android Boot", "Linux Boot", "Android Charging", "Linux Charging",
	"Bootloader", "Recovery", "Reboot", "Power Off",
};

extern char g_bootimg_part_override[24];
extern void cmdline_append(const char *append_string);

static int menu_misc_write(unsigned int slot)
{
	unsigned char buf[512];

	memset(buf, 0, sizeof(buf));
	memcpy(buf, "MTK2BOOT", 8);
	buf[8] = slot & 0xff;
	return (partition_write("misc", 0, buf, sizeof(buf)) > 0) ? 0 : -1;
}

/*
 * MT6353 TOPSTATUS bit1 = debounced power key.  Polarity-agnostic use:
 * the menu captures the idle level at entry and treats a stable flip as
 * a press, so it works whichever way the line idles.
 */
static int menu_pwrkey_level(void)
{
	unsigned int v = 0;

	pmic_read_interface(MT6353_TOPSTATUS, &v, 0x1, 1);
	return (int)(v & 0x1);
}

/* PSCI SYSTEM_OFF (ATF is resident while LK runs) */
static void menu_psci_power_off(void)
{
	register unsigned long r0 __asm__("r0") = 0x84000008u;

	__asm__ __volatile__("smc #0" : : "r"(r0) : "memory");
}

static void menu_draw(int select)
{
	int i;

	video_clean_screen();
	video_set_cursor(video_get_rows() / 2, 0);
	video_printf("=== k50v1 boot menu ===\n");
	video_printf("[VOL_UP next / PWR select]\n\n");
	for (i = 0; i < MAINLINE_MENU_ITEMS; i++)
		video_printf("%s %s\n", (i == select) ? ">>" : "  ", menu_items[i]);
}

void boot_menu_mainline_select(void)
{
	int select = 0;
	int base, press = 0;
	unsigned int v = 0;
	int i;

	mt65xx_backlight_on();
	menu_draw(select);
	base = menu_pwrkey_level();

	while (1) {
		if (mtk_detect_key(MT65XX_BOOT_MENU_KEY)) {
			select = (select + 1) % MAINLINE_MENU_ITEMS;
			menu_draw(select);
			mdelay(350);	/* key repeat guard */
			continue;
		}

		v = (unsigned int)menu_pwrkey_level();
		if ((int)v == base) {
			press = 0;
		} else {
			press++;
			if (press == 3)		/* stable ~150 ms: confirmed */
				break;
		}
		mdelay(50);
	}

	video_clean_screen();
	switch (select) {
	case 0:	/* Android Boot */
		menu_misc_write(0);
		g_bootimg_part_override[0] = 0;
		g_boot_mode = NORMAL_BOOT;
		break;
	case 1:	/* Linux Boot */
		menu_misc_write(1);
		strcpy(g_bootimg_part_override, "boot_linux");
		g_boot_mode = NORMAL_BOOT;
		break;
	case 2:	/* Android Charging (MTK power-off charging) */
		menu_misc_write(0);
		g_bootimg_part_override[0] = 0;
		g_boot_mode = KERNEL_POWER_OFF_CHARGING_BOOT;
		break;
	case 3:	/* Linux Charging */
		menu_misc_write(1);
		strcpy(g_bootimg_part_override, "boot_linux");
		g_boot_mode = NORMAL_BOOT;
		cmdline_append("mtk_chgmode=1");
		break;
	case 4:	/* Bootloader (fastboot) */
		g_boot_mode = FASTBOOT;
		break;
	case 5:	/* Recovery */
		g_boot_mode = RECOVERY_BOOT;
		break;
	case 6:	/* Reboot */
		video_printf("Rebooting...\n");
		mtk_wdt_sw_reset();
		while (1)
			;	/* not reached */
	case 7:	/* Power Off */
		video_printf("Powering off...\n");
		menu_psci_power_off();
		while (1)
			;	/* PSCI failed -- stay here */
	}
}
