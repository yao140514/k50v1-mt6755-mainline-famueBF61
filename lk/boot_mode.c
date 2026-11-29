/* Copyright Statement:
*
* This software/firmware and related documentation ("MediaTek Software") are
* protected under relevant copyright laws. The information contained herein
* is confidential and proprietary to MediaTek Inc. and/or its licensors.
* Without the prior written permission of MediaTek inc. and/or its licensors,
* any reproduction, modification, use or disclosure of MediaTek Software,
* and information contained herein, in whole or in part, shall be strictly prohibited.
*/
/* MediaTek Inc. (C) 2015. All rights reserved.
*
* BY OPENING THIS FILE, RECEIVER HEREBY UNEQUIVOCALLY ACKNOWLEDGES AND AGREES
* THAT THE SOFTWARE/FIRMWARE AND ITS DOCUMENTATIONS ("MEDIATEK SOFTWARE")
* RECEIVED FROM MEDIATEK AND/OR ITS REPRESENTATIVES ARE PROVIDED TO RECEIVER ON
* AN "AS-IS" BASIS ONLY. MEDIATEK EXPRESSLY DISCLAIMS ANY AND ALL WARRANTIES,
* EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE IMPLIED WARRANTIES OF
* MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE OR NONINFRINGEMENT.
* NEITHER DOES MEDIATEK PROVIDE ANY WARRANTY WHATSOEVER WITH RESPECT TO THE
* SOFTWARE OF ANY THIRD PARTY WHICH MAY BE USED BY, INCORPORATED IN, OR
* SUPPLIED WITH THE MEDIATEK SOFTWARE, AND RECEIVER AGREES TO LOOK ONLY TO SUCH
* THIRD PARTY FOR ANY WARRANTY CLAIM RELATING THERETO. RECEIVER EXPRESSLY ACKNOWLEDGES
* THAT IT IS RECEIVER'S SOLE RESPONSIBILITY TO OBTAIN FROM ANY THIRD PARTY ALL PROPER LICENSES
* CONTAINED IN MEDIATEK SOFTWARE. MEDIATEK SHALL ALSO NOT BE RESPONSIBLE FOR ANY MEDIATEK
* SOFTWARE RELEASES MADE TO RECEIVER'S SPECIFICATION OR TO CONFORM TO A PARTICULAR
* STANDARD OR OPEN FORUM. RECEIVER'S SOLE AND EXCLUSIVE REMEDY AND MEDIATEK'S ENTIRE AND
* CUMULATIVE LIABILITY WITH RESPECT TO THE MEDIATEK SOFTWARE RELEASED HEREUNDER WILL BE,
* AT MEDIATEK'S OPTION, TO REVISE OR REPLACE THE MEDIATEK SOFTWARE AT ISSUE,
* OR REFUND ANY SOFTWARE LICENSE FEES OR SERVICE CHARGE PAID BY RECEIVER TO
* MEDIATEK FOR SUCH MEDIATEK SOFTWARE AT ISSUE.
*/

/*This file implements MTK boot mode.*/

#include <sys/types.h>
#include <debug.h>
#include <err.h>
#include <reg.h>

#include <platform/mt_typedefs.h>
#include <platform/boot_mode.h>
#include <platform/mt_reg_base.h>
#include <target/cust_key.h>
#include <meta.h>
#include <dev/mrdump.h>
#include <platform/mt_rtc.h>
#include <platform/mtk_key.h>
#include <platform/mt_gpt.h>
#include <platform/mtk_wdt.h>
#include <platform/mt_logo.h>
#include <target/board.h>
#include <platform/mt_disp_drv.h>
#include <part_interface.h>
#include <platform/mt_leds.h>

// global variable for specifying boot mode (default = NORMAL)
extern  int unshield_recovery_detection(void);
extern  void mtk_wdt_disable(void);
extern  void boot_mode_menu_select();
extern void boot_menu_mainline_select(void);
extern void cmdline_append(const char *append_string);
extern char g_bootimg_part_override[24];
BOOTMODE g_boot_mode = NORMAL_BOOT;
#ifdef MTK_KERNEL_POWER_OFF_CHARGING
extern BOOL kernel_power_off_charging_detection(void);
#endif

BOOL meta_mode_check(void)
{
	if (g_boot_mode == META_BOOT || g_boot_mode == ADVMETA_BOOT || g_boot_mode ==ATE_FACTORY_BOOT || g_boot_mode == FACTORY_BOOT) {
		return TRUE;
	} else {
		return FALSE;
	}
}

extern BOOT_ARGUMENT *g_boot_arg;
#define MODULE_NAME "[FACTORY]"
// check the boot mode : (1) meta mode or (2) recovery mode ...

static int mrdump_check(void)
{
	if (mrdump_detection()) {
		mt65xx_backlight_on();
		mrdump_run2();
		return 1;
	} else {
		return 0;
	}
}

void boot_mode_select(void)
{
	int factory_forbidden = 0;
	//  int forbid_mode;
	/*We put conditions here to filer some cases that can not do key detection*/
	extern int kedump_mini(void) __attribute__((weak));
	if (kedump_mini) {
		if (kedump_mini()) {
			mt65xx_backlight_on();
			mrdump_check();
#ifdef MTK_PMIC_FULL_RESET
			dprintf(CRITICAL, "kedump:full pmic reset!\n");
			mtk_arch_full_reset();
#else
			dprintf(CRITICAL, "kedump:sw reset!\n");
			mtk_arch_reset(1);
#endif
			return;
		}
	}
	if (meta_detection()) {
		return;
	}

#if defined (HAVE_LK_TEXT_MENU)
	/*Check RTC to know if system want to reboot to Fastboot*/
	if (Check_RTC_PDN1_bit13()) {
		dprintf(CRITICAL, "[FASTBOOT] reboot to boot loader\n");
		g_boot_mode = FASTBOOT;
		Set_Clr_RTC_PDN1_bit13(false);
		return;
	}
	/*If forbidden mode is factory, cacel the factory key detection*/
	if (g_boot_arg->sec_limit.magic_num == 0x4C4C4C4C) {
		if (g_boot_arg->sec_limit.forbid_mode == F_FACTORY_MODE) {
			//Forbid to enter factory mode
			dprintf(CRITICAL, "%s Forbidden\n",MODULE_NAME);
			factory_forbidden=1;
		}
	}
	//  forbid_mode = g_boot_arg->boot_mode &= 0x000000FF;
	/*If boot reason is power key + volumn down, then
	 disable factory mode dectection*/
	if (mtk_detect_pmic_just_rst()) {
		factory_forbidden=1;
	}
	/*Check RTC to know if system want to reboot to Recovery*/
	if (Check_RTC_Recovery_Mode()) {
		g_boot_mode = RECOVERY_BOOT;
		return;
	}
	/*If MISC Write has not completed  in recovery mode
	 before system reboot, go to recovery mode to
	finish remain tasks*/
	if (unshield_recovery_detection()) {
		return;
	}
	ulong begin = get_timer(0);

	/*we put key dectection here to detect key which is pressed*/
	dprintf(INFO, "eng build\n");
#ifdef MT65XX_FACTORY_KEY
	dprintf(CRITICAL, "MT65XX_FACTORY_KEY 0x%x\n",MT65XX_FACTORY_KEY);
#endif
#ifdef MT65XX_BOOT_MENU_KEY
	dprintf(CRITICAL, "MT65XX_BOOT_MENU_KEY 0x%x\n",MT65XX_BOOT_MENU_KEY);
#endif
#ifdef MT65XX_RECOVERY_KEY
	dprintf(CRITICAL, "MT65XX_RECOVERY_KEY 0x%x\n",MT65XX_RECOVERY_KEY);
#endif
	while (get_timer(begin)<50) {


		if (!factory_forbidden) {
			/*
			 * Power-off charging (KPOC) must NOT be disturbed: the
			 * charger was detected before we got here and the LK has
			 * to keep booting the charging image.  Showing our menu
			 * in that state is what left the battery flat and forced
			 * a reflash of the stock LK to charge.
			 */
			if (g_boot_mode == KERNEL_POWER_OFF_CHARGING_BOOT) {
				dprintf(CRITICAL,
					"[LK] power-off charging, menu skipped\n");
				return;
			}
			if (mtk_detect_key(MT65XX_FACTORY_KEY)) {
				dprintf(CRITICAL, "%s Detect key\n",MODULE_NAME);
				dprintf(CRITICAL, "%s Enable factory mode\n",MODULE_NAME);
				g_boot_mode = FACTORY_BOOT;
				//video_printf("%s : detect factory mode !\n",MODULE_NAME);
				return;
			}
		}

		/*
		 * mainline boot menu (r105): open when volume-up is detected
		 * in 4 consecutive 50 ms windows (a stable ~200 ms hold --
		 * this board saw spurious single-shot detections during
		 * bring-up), or when misc slot == 2 ("dualboot menu" written
		 * from Linux/Android).
		 */
		/*
		 * Boot selection:
		 *  - misc holds a ONE-SHOT request (magic MTK2BOOT + u32 slot,
		 *    written with "dualboot linux|android" from Linux/Android).
		 *    It is consumed here and erased, so the next boot returns
		 *    to the menu.
		 *  - otherwise the menu is shown (default boot path), then the
		 *    boot logo goes up while the image loads.
		 */
		{
			u8 mbuf[512];
			u32 slot = 0;
			int have = 0;

			memset(mbuf, 0, sizeof(mbuf));
			if (partition_exists("misc") == PART_OK &&
			    partition_read("misc", 0, mbuf, sizeof(mbuf)) > 0 &&
			    memcmp(mbuf, "MTK2BOOT", 8) == 0) {
				slot = (u32)mbuf[8] | ((u32)mbuf[9] << 8) |
				       ((u32)mbuf[10] << 16) |
				       ((u32)mbuf[11] << 24);
				/*
				 * slot: 0 = Android, 1 = Linux,
				 *       3 = Android charging, 4 = Linux charging
				 */
				if (slot == 0 || slot == 1 ||
				    slot == 3 || slot == 4)
					have = 1;
			}

			if (have) {
				dprintf(CRITICAL,
					"[LK] misc one-shot: slot=%u, erasing\n",
					slot);
				/* slot 0/3 = Android -> "boot"
				 * slot 1/4 = Linux   -> "boot_linux" */
				if (slot == 1 || slot == 4)
					strcpy(g_bootimg_part_override,
					       "boot_linux");
				else
					g_bootimg_part_override[0] = 0;

				if (slot == 3) {
					/* Android power-off charging (KPOC) */
					g_boot_mode =
						KERNEL_POWER_OFF_CHARGING_BOOT;
				} else if (slot == 4) {
					/* mainline charging mode */
					g_boot_mode = NORMAL_BOOT;
					cmdline_append("mtk_chgmode=1");
				} else {
					g_boot_mode = NORMAL_BOOT;
				}
				memset(mbuf, 0, sizeof(mbuf));
				if (partition_exists("misc") == PART_OK)
					partition_write("misc", 0, mbuf,
							sizeof(mbuf));
			} else {
				dprintf(CRITICAL,
					"[LK] no misc request -> boot menu\n");
				mtk_wdt_disable();
				mt65xx_backlight_on();
				boot_menu_mainline_select();
				mtk_wdt_init();
			}

			/*
			 * Boot logo while the kernel image loads.  Only paint
			 * the framebuffer: the overlay scans it continuously
			 * in video mode, so no explicit mt_disp_update() is
			 * needed -- and that extra commit is what hung on the
			 * DSI trigger (busy forever -> watchdog reset -> boot
			 * loop) on this board.
			 */
			/*
			 * Guarantee a console: append the serial parameters to
			 * whatever cmdline LK assembled.  If they are missing
			 * (header cmdline without console=/earlycon) the kernel
			 * boots completely silent -- no serial, no fbcon.
			 */
			/*
			 * Per-slot device tree.  load_device_tree() is called
			 * very early and always reads the DTB from "boot", so a
			 * kernel booted from another partition used to get a
			 * foreign DTB (silent early death when they differ).
			 * Re-load the DTB from the partition we are booting.
			 */
			if (g_bootimg_part_override[0]) {
				extern int bldr_load_dtb(char *bl_part);

				if (bldr_load_dtb(g_bootimg_part_override) < 0)
					dprintf(CRITICAL,
						"[LK] dtb reload from %s failed\n",
						g_bootimg_part_override);
				else
					dprintf(CRITICAL,
						"[LK] dtb reloaded from %s\n",
						g_bootimg_part_override);
			}

			cmdline_append(" console=ttyS0,921600n8 console=tty0 earlycon loglevel=8 ignore_loglevel fw_devlink=permissive");

			/*
			 * Splash while the image loads.  NOT
			 * mt_disp_show_boot_logo(): the logo animation DB on
			 * this device is invalid ("fb: no logo" at init) and
			 * the animation path dereferences garbage ->
			 * "data abort, halting" -> watchdog boot loop.
			 * Paint a text splash with the same path the menu
			 * already uses, which is known good.
			 */
#ifndef MACH_FPGA_NO_DISPLAY
			video_clean_screen();
			video_set_cursor(video_get_rows() / 3, 0);
			video_printf("\n     Booting %s ...\n",
				     g_bootimg_part_override[0] ?
				     g_bootimg_part_override : "Android");
#endif
#ifndef MACH_FPGA
			mt65xx_backlight_on();
#endif
			return;
		}
#ifdef MT65XX_RECOVERY_KEY
		if (0 && mtk_detect_key(MT65XX_RECOVERY_KEY)) /* disabled for bring-up */ {
			dprintf(CRITICAL, "%s Detect cal key\n",MODULE_NAME);
			dprintf(CRITICAL, "%s Enable recovery mode\n",MODULE_NAME);
			g_boot_mode = RECOVERY_BOOT;
			//video_printf("%s : detect recovery mode !\n",MODULE_NAME);
			return;
		}
#endif
	}
#else

	/*We put conditions here to filer some cases that can not do key detection*/

	/*Check RTC to know if system want to reboot to Fastboot*/
#ifdef MTK_FASTBOOT_SUPPORT
	if (Check_RTC_PDN1_bit13()) {
		dprintf(INFO,"[FASTBOOT] reboot to boot loader\n");
		g_boot_mode = FASTBOOT;
		Set_Clr_RTC_PDN1_bit13(false);
		return TRUE;
	}
#endif

	/*If forbidden mode is factory, cacel the factory key detection*/
	if (g_boot_arg->sec_limit.magic_num == 0x4C4C4C4C) {
		if (g_boot_arg->sec_limit.forbid_mode == F_FACTORY_MODE) {
			//Forbid to enter factory mode
			dprintf(INFO, "%s Forbidden\n",MODULE_NAME);
			factory_forbidden=1;
		}
	}
//    forbid_mode = g_boot_arg->boot_mode &= 0x000000FF;
	/*If boot reason is power key + volumn down, then
	 disable factory mode dectection*/
	if (mtk_detect_pmic_just_rst()) {
		factory_forbidden=1;
	}
	/*Check RTC to know if system want to reboot to Recovery*/
	if (Check_RTC_Recovery_Mode()) {
		g_boot_mode = RECOVERY_BOOT;
		return TRUE;
	}
	/*If MISC Write has not completed  in recovery mode
	 and interrupted by system reboot, go to recovery mode to
	finish remain tasks*/
	if (unshield_recovery_detection()) {
		return TRUE;
	}
	ulong begin = get_timer(0);
	/*we put key dectection here to detect key which is pressed*/
	while (get_timer(begin)<50) {
#ifdef MTK_FASTBOOT_SUPPORT
		if (mtk_detect_key(MT_CAMERA_KEY)) {
			dprintf(INFO,"[FASTBOOT]Key Detect\n");
			g_boot_mode = FASTBOOT;
			return TRUE;
		}
#endif
		if (!factory_forbidden) {
			if (mtk_detect_key(MT65XX_FACTORY_KEY)) {
				dprintf(INFO, "%s Detect key\n",MODULE_NAME);
				dprintf(INFO, "%s Enable factory mode\n",MODULE_NAME);
				g_boot_mode = FACTORY_BOOT;
				//video_printf("%s : detect factory mode !\n",MODULE_NAME);
				return TRUE;
			}
		}
#ifdef MT65XX_RECOVERY_KEY
		if (0 && mtk_detect_key(MT65XX_RECOVERY_KEY)) /* disabled for bring-up */ {
			dprintf(INFO, "%s Detect cal key\n",MODULE_NAME);
			dprintf(INFO, "%s Enable recovery mode\n",MODULE_NAME);
			g_boot_mode = RECOVERY_BOOT;
			//video_printf("%s : detect recovery mode !\n",MODULE_NAME);
			return TRUE;
		}
#endif
	}

#endif

#ifdef MTK_KERNEL_POWER_OFF_CHARGING
	if (kernel_power_off_charging_detection()) {
		dprintf(CRITICAL, " < Kernel Power Off Charging Detection Ok> \n");
		return;
	} else {
		dprintf(CRITICAL, "< Kernel Enter Normal Boot > \n");
	}
#endif
}

#if 1
unsigned int get_chip_sw_ver_code(void)
{
	return DRV_Reg32(APSW_VER);
}

CHIP_SW_VER mt_get_chip_sw_ver(void)
{
	return (CHIP_SW_VER)get_chip_sw_ver_code();
}

unsigned int mt_get_chip_hw_code(void)
{
	return DRV_Reg32(APHW_CODE);
}

CHIP_HW_VER mt_get_chip_hw_ver(void)
{
	return DRV_Reg32(APHW_VER);
}

#endif
