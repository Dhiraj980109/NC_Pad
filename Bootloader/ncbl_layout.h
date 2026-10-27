/*
 * NC_PAd UART bootloader - flash layout and app/bootloader handshake.
 *
 * Shared by the bootloader and the application so both agree on addresses.
 * Keep in sync with Bootloader/bootloader.ld, STM32G474RETX_FLASH.ld and
 * VECT_TAB_OFFSET in Core/Src/system_stm32g4xx.c.
 *
 *   0x08000000  32 KB   bootloader
 *   0x08008000  476 KB  application
 *   0x0807F000  4 KB    update state: app record { "NCOK", size, crc32,
 *                       ~crc32 } checked on every boot, or the update-in-
 *                       progress marker. No valid record = stay in bootloader.
 */
#ifndef NCBL_LAYOUT_H
#define NCBL_LAYOUT_H

#define NCBL_FLASH_BASE        0x08000000UL
#define NCBL_FLASH_SIZE        (512UL * 1024UL)
#define NCBL_BOOT_SIZE         (32UL * 1024UL)
#define NCBL_STATE_SIZE        (4UL * 1024UL)

#define NCBL_APP_START         (NCBL_FLASH_BASE + NCBL_BOOT_SIZE)
#define NCBL_STATE_ADDR        (NCBL_FLASH_BASE + NCBL_FLASH_SIZE - NCBL_STATE_SIZE)
#define NCBL_APP_MAX_SIZE      (NCBL_STATE_ADDR - NCBL_APP_START)

/* Written by the app to TAMP->BKP0R before a software reset to ask the
   bootloader to wait for an update. Backup registers survive system reset. */
#define NCBL_ENTER_MAGIC       0x4E43424CUL   /* "NCBL" */

#endif /* NCBL_LAYOUT_H */
