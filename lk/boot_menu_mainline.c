/*
 * mainline boot menu (r107) -- standalone, does not touch boot_mode_menu.c.
 *
 * Eight entries.  KEY SITUATION ON THIS BOARD:
 *   - mtk_detect_key(17) / PMIC HOME line floats, always reports pressed;
 *   - the keypad matrix volume positions (row 7, bits 2/3) read 0 forever,
 *     i.e. the volume keys also look permanently pressed in LK.
 * So the menu is designed as a single-key (power) menu:
 *   - the selection auto-advances every 2 s,
 *   - a fresh power-key press confirms,
 *   - Reboot / Power Off need a double press within 2 s,
 *   - 20 s without input -> misc default (no action).
 *
 * Opened from boot_mode.c when the power key is held at boot, or when
 * misc slot == 2 ("dualboot menu" from Linux/Android).
 *
 * The selection is persisted into misc (magic MTK2BOOT + u32 slot):
 *   slot 0 = boot (Android)   slot 1 = boot_linux (mainline)   slot 2 = menu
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

static int menu_pwr_pressed(void)
{
	/* PMIC PWRKEY, debounced in hardware (TOPSTATUS bit1) */
	return mtk_detect_key(MTK_PMIC_PWR_KEY) ? 1 : 0;
}

/* PSCI SYSTEM_OFF (ATF is resident while LK runs) */
static void menu_psci_power_off(void)
{
	register unsigned long r0 __asm__("r0") = 0x84000008u;

	__asm__ __volatile__("smc #0" : : "r"(r0) : "memory");
}

static void menu_draw(int select, const char *note)
{
	int i;

	video_clean_screen();
	video_set_cursor(video_get_rows() / 2, 0);
	video_printf("=== k50v1 boot menu ===\n");
	video_printf("[PWR = OK, auto-advance 2s]\n\n");
	for (i = 0; i < MAINLINE_MENU_ITEMS; i++)
		video_printf("%s %s\n", (i == select) ? ">>" : "  ", menu_items[i]);
	if (note)
		video_printf("\n%s\n", note);
}

void boot_menu_mainline_select(void)
{
	unsigned long long t_last, t_start, t_arm = 0;
	int select = 0, prev = 1, armed = 0;
	int i;

	mt65xx_backlight_on();
	menu_draw(select, NULL);

	/* the power key may still be held from the power-on press */
	for (i = 0; i < 60 && menu_pwr_pressed(); i++)
		mdelay(50);

	t_last = get_timer(0);
	t_start = t_last;
	prev = menu_pwr_pressed();

	while (1) {
		int pk = menu_pwr_pressed();

		if (pk && !prev) {		/* fresh press */
			mdelay(60);
			if (!menu_pwr_pressed()) {
				prev = 0;
				continue;
			}
			if (select < 6)
				break;		/* boot entries: single press */
			/* destructive entries: double press within 2 s */
			if (armed && get_timer(t_arm) < 2000)
				break;
			armed = 1;
			t_arm = get_timer(0);
			menu_draw(select, "press PWR again to confirm");
		}
		prev = pk;

		if (get_timer(t_last) > 2000) {
			select = (select + 1) % MAINLINE_MENU_ITEMS;
			armed = 0;
			menu_draw(select, NULL);
			t_last = get_timer(0);
		}
		if (get_timer(t_start) > 20000) {
			select = -1;	/* timeout: misc default applies */
			break;
		}

		mdelay(50);
	}

	video_clean_screen();
	if (select < 0)
		return;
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
