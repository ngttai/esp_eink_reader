#pragma once

#include "epd_board.h"

#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdbool.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/** Metalio E-Ink4-Plus board definition (parallel ED047TC2) */
extern const EpdBoardDefinition epd_board_metalio_eink4_plus;


/**
 * @brief Whether the most recent TPS65185 poweron succeeded
 */
bool epd_board_metalio_eink4_plus_tps_ok(void);

/**
 * @brief Whether the TCA9555 has been probed and configured successfully
 */
bool epd_board_metalio_eink4_plus_ioexp_ok(void);



/*
 * brookesia_hal_epdiy: this driver owns TCA P00..P02 (TPS65185 controls), P05 (camera/screen power) and reads
 * P07 (PWR_GOOD). Motor, PA, shared reset, power-off pulse, P14 rail and keys belong to board features (TCA API
 * in brookesia_hal_metalio); the stock helpers for them were removed.
 */

/**
 * @brief Turn off P5 camera/panel power on sleep
 * @return ESP_OK on success; on failure some rails may already be off and the caller must restore them
 */
esp_err_t epd_board_metalio_eink4_plus_sleep_cut_rails(void);

/**
 * @brief Restore P5 before leaving standby or drawing the shutdown screen, keep P14 state
 * @return ESP_OK on success, the corresponding error on failure
 */
esp_err_t epd_board_metalio_eink4_plus_sleep_restore_rails(void);

/**
 * @brief Sleep mask of P07 (PWR_GOOD): true drives it as a low output, false returns it to input and reads
 *        port 0 to release the INT raised by the direction change. Needs only the io_expander handle (works
 *        before the board init).
 */
esp_err_t epd_board_metalio_eink4_plus_pwrgood_mask(bool mask);

/**
 * @brief Read the input level of a TCA expander pin (0..15; port=io>>3, bit=io&7)
 * @param io Expander pin number (e.g. EPD_IO_VOL_UP)
 * @return true for high level; keeps the last successful value (default high) if TCA is not ready or the read fails
 */
bool epd_board_metalio_eink4_plus_ioexp_get_level(int io);

/**
 * @brief Read a whole TCA input port (returns false on failure, *out unchanged)
 */
bool epd_board_metalio_eink4_plus_ioexp_read_port(int port, uint8_t* out);


/**
 * @brief Put TPS65185 into SLEEP per datasheet: PWRUP/VCOM↓ → WAKEUP↓ → wait ≥100ms
 * @note Call before deep sleep; after SLEEP, I2C is unavailable and registers are reset
 * @return ESP_OK on success; on failure, do not proceed with further sleep steps
 */
esp_err_t epd_board_metalio_eink4_plus_tps_enter_sleep(void);

/**
 * @brief Before sleep: release the LCD peripheral and drive all panel parallel bus pins low
 * @note D0..D7/XCL/XLE/XOE/XSTL/SPV/CKV/MODE/BORDER
 */
void epd_board_metalio_eink4_plus_bus_hold_low(void);

/**
 * @brief Release the deep-sleep holds of the panel bus pins (runs from the board init).
 * @note brookesia_hal_epdiy: retained GPIO interrupts, UHCI and SD/I2C/frontlight holds are cleaned by the board
 *       layer (Board Manager device `board_boot`).
 */
void epd_board_metalio_eink4_plus_boot_release_holds(void);

/**
 * @brief Before sleep: gpio_hold_en keeps bus pins low (deep/light sleep)
 */
void epd_board_metalio_eink4_plus_bus_latch_for_sleep(void);

/**
 * @brief After light sleep wake: release hold and re-run epd_lcd_init
 */
void epd_board_metalio_eink4_plus_bus_restore(void);


#ifdef __cplusplus
}
#endif
