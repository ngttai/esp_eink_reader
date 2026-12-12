/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Metalio E-Ink 4 Plus (hardware rev 1.4) pin map used by the EPD board driver.
 * Subset of the stock firmware board header (Metalio-E-INK4-Plus v2.0.83,
 * main/boards/metalio-e-ink4-plus/config.h); only the macros this driver uses.
 * Pin values from that file: Copyright (c) 2025 Shenzhen Xinzhi Future Technology, MIT License.
 */
#pragma once

#include <driver/gpio.h>
#include "sdkconfig.h"

/* Panel: native landscape 1216x684. No reserved white border. */
#define DISPLAY_WHITE_BORDER_PIXELS 0
/* Default VCOM (mV). The calibrated per-device value lives in the BT audio chip (not read here). */
#define EPD_VCOM_MV CONFIG_BROOKESIA_HAL_EPDIY_VCOM_MV

/* Parallel bus (D0..D7 via LCD IOMUX) and control */
#define EPD_PIN_D0     GPIO_NUM_8
#define EPD_PIN_D1     GPIO_NUM_9
#define EPD_PIN_D2     GPIO_NUM_10
#define EPD_PIN_D3     GPIO_NUM_11
#define EPD_PIN_D4     GPIO_NUM_12
#define EPD_PIN_D5     GPIO_NUM_13
#define EPD_PIN_D6     GPIO_NUM_14
#define EPD_PIN_D7     GPIO_NUM_15
#define EPD_PIN_XCL    GPIO_NUM_16
#define EPD_PIN_XLE    GPIO_NUM_17
#define EPD_PIN_XOE    GPIO_NUM_18
#define EPD_PIN_XSTL   GPIO_NUM_4  /* rev 1.3/1.4 */
#define EPD_PIN_MODE   GPIO_NUM_19 /* rev 1.4 */
#define EPD_PIN_CKV    GPIO_NUM_40
#define EPD_PIN_SPV    GPIO_NUM_35
#define EPD_PIN_BORDER GPIO_NUM_37

/* TCA9555 (I2C 0x20) pin numbers: Pxy = x * 8 + y */
#define EPD_TPS_IO_VCOM_CTRL 0  /* P00 */
#define EPD_TPS_IO_PWRUP     1  /* P01 */
#define EPD_TPS_IO_WAKEUP    2  /* P02 */
#define EPD_IO_MOTOR         3  /* P03 vibration motor, active high */
#define EPD_IO_PA_EN         4  /* P04 speaker PA enable */
#define EPD_IO_CAM_SCR_EN    5  /* P05 camera/display power */
#define EPD_TPS_IO_PWR_GOOD  7  /* P07 */
#define EPD_IO_VOL_UP        8  /* P10 */
#define EPD_IO_VOL_DOWN      9  /* P11 */
#define EPD_IO_TP_RST        10 /* P12 touch/4G shared reset, keep high */
#define EPD_IO_PWR_PULSE     11 /* P13 power-off pulse, default low */
#define EPD_IO_BT_PA_PWR     12 /* P14 4G + BT + PA shared power */
#define EPD_TPS_IO_INT       15 /* P17 (power key on rev 1.4) */
#define EPD_IO_POWER         15 /* P17 power key */

#define POWER_DISCHARGE_MOTOR_PULSE_MS 3000
#define POWER_RAIL_SETTLE_MS           80
#define PWR_PULSE_INTERVAL_MS          100
#define PWR_PULSE_COUNT                15

/* I2C1 shared by TPS65185, TCA9555, FT6336U, BQ27220, PCF8563, SC7A20H */
#define I2C_SDA_PIN          GPIO_NUM_0
#define I2C_SCL_PIN          GPIO_NUM_1
#define IO_EXPANDER_INT_GPIO GPIO_NUM_2

/* Other GPIOs the board init touches (interrupt cleanup / holds) */
#define TOUCH_INT_PIN    GPIO_NUM_5
#define FL_COOL_PIN      GPIO_NUM_6
#define FL_WARM_PIN      GPIO_NUM_7
#define ANA_SW_GPIO      GPIO_NUM_36
#define BOOT_BUTTON_GPIO GPIO_NUM_61
#define NT26_SRDY_PIN    GPIO_NUM_3
