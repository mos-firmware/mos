/* Mos board facts for the Metalio E-Ink 4 Plus (470, ESP32-S31).
 *
 * Values extracted from the vendor tree (main/boards/metalio-e-ink4-plus/config.h,
 * schematic V1.5). Never copy pins between the 470 and the 397 boards.
 */
#pragma once

#include <driver/gpio.h>

/* Panel: 4.7" ED047TC2 / E0470A14-AF, 1216x684 native (landscape buffer),
 * UI is the same panel rotated to 684x1216 portrait. */
#define MOS_PANEL_NATIVE_W 1216
#define MOS_PANEL_NATIVE_H 684
#define MOS_PANEL_UI_W 684
#define MOS_PANEL_UI_H 1216

/* Parallel EPD bus */
#define MOS_EPD_D0 GPIO_NUM_8
#define MOS_EPD_D1 GPIO_NUM_9
#define MOS_EPD_D2 GPIO_NUM_10
#define MOS_EPD_D3 GPIO_NUM_11
#define MOS_EPD_D4 GPIO_NUM_12
#define MOS_EPD_D5 GPIO_NUM_13
#define MOS_EPD_D6 GPIO_NUM_14
#define MOS_EPD_D7 GPIO_NUM_15
#define MOS_EPD_XCL GPIO_NUM_16
#define MOS_EPD_XLE GPIO_NUM_17
#define MOS_EPD_XOE GPIO_NUM_18
#define MOS_EPD_XSTL GPIO_NUM_4
#define MOS_EPD_MODE GPIO_NUM_19
#define MOS_EPD_CKV GPIO_NUM_40
#define MOS_EPD_SPV GPIO_NUM_35
#define MOS_EPD_BORDER GPIO_NUM_37

/* Shared I2C bus: TPS65185, PCA9555 expander, FT6336U touch, BQ27220 gauge,
 * CX25601N charger all live here. */
#define MOS_I2C_SDA GPIO_NUM_0
#define MOS_I2C_SCL GPIO_NUM_1
#define MOS_I2C_PORT 1
#define MOS_I2C_HZ 100000
#define MOS_IOEXP_INT GPIO_NUM_2
#define MOS_ANA_SW GPIO_NUM_36

/* PCA9555 (TCA9555-compatible) pin numbers: P00..P07, P10..P17 -> 0..15 */
#define MOS_IO_VCOM_CTRL 0   /* P00 -> TPS VCOM_CTRL */
#define MOS_IO_PWRUP 1       /* P01 -> TPS PWRUP */
#define MOS_IO_WAKEUP 2      /* P02 -> TPS WAKEUP */
#define MOS_IO_MOTOR 3       /* P03 vibration motor, high active */
#define MOS_IO_PA_EN 4       /* P04 speaker amp enable */
#define MOS_IO_CAM_SCR 5     /* P05 camera/panel rail, high active */
#define MOS_IO_AUDIO_SEL 6   /* P06 audio route: 0 BT chip, 1 cellular */
#define MOS_IO_PWR_GOOD 7    /* P07 <- TPS power good */
#define MOS_IO_VOL_UP 8      /* P10 volume up, low active */
#define MOS_IO_VOL_DOWN 9    /* P11 volume down, low active */
#define MOS_IO_TP_RST 10     /* P12 touch/4G shared reset, low active */
#define MOS_IO_PWR_PULSE 11  /* P13 shutdown pulse, high pulse */
#define MOS_IO_BT_PA_PWR 12  /* P14 cellular/BT/PA rail, high active */
#define MOS_IO_RTC_INT 14    /* P16 <- PCF8563 INT */
#define MOS_IO_POWER 15      /* P17 power key, low active */

/* TPS65185 */
#define MOS_TPS_ADDR 0x68
#define MOS_TPS_VCOM_MV 1200
#define MOS_TPS_WAKEUP_DELAY_US 4000
#define MOS_TPS_RAIL_SETTLE_MS 80

/* Touch */
#define MOS_TOUCH_ADDR 0x38
#define MOS_TOUCH_INT GPIO_NUM_5

/* Keys.
 *
 * Two physical side keys. From top to bottom: the AI key (GPIO61, the vendor's
 * assistant key and also the ESP32-S31 BOOT strap), then volume up/down, then
 * the power/standby key on PCA9555 P17. Both side keys are low active.
 * Mos uses the top AI key for screen sleep/wake and P17 to go Home. */
#define MOS_AI_KEY_GPIO GPIO_NUM_61
#define MOS_BOOT_GPIO MOS_AI_KEY_GPIO

/* Frontlight (YX6016N, cool/warm PWM) */
#define MOS_FL_COOL GPIO_NUM_6
#define MOS_FL_WARM GPIO_NUM_7
#define MOS_FL_MAX_OUTPUT_PERCENT 10

/* microSD, SDMMC slot 0, 4-bit */
#define MOS_SD_CLK GPIO_NUM_24
#define MOS_SD_CMD GPIO_NUM_25
#define MOS_SD_D0 GPIO_NUM_20
#define MOS_SD_D1 GPIO_NUM_21
#define MOS_SD_D2 GPIO_NUM_22
#define MOS_SD_D3 GPIO_NUM_23
#define MOS_SD_MOUNT_POINT "/sdcard"

/* Battery gauge / charger */
#define MOS_BQ27220_ADDR 0x55
#define MOS_CX25601N_ADDR 0x6B
