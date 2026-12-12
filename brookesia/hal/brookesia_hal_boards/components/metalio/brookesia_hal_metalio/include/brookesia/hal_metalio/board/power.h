/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Sleep, wake-up and power-off of the Metalio E-Ink 4 Plus (order of the stock power_hw.cc).
 *
 * Needs the `io_expander` device initialized. Light sleep:
 *  1. all ESP sleep wake-up sources are disabled (leftovers);
 *  2. feature hooks (esp_metalio_power_add_sleep_hook(), in order): each pin owner masks its own TCA pins (input:
 *     P10/P11 latch 1 then output, P17 stays input) and may arm its own wake-up source; every chip is still
 *     powered here (P05 on);
 *  3. P16 (power): kept as input when `wake_on_rtc`; otherwise, if the `rtc` device is initialized, the RTC
 *     interrupt enables are cleared (INT released) and P16 is masked as an output high; without the `rtc`
 *     device P16 stays input (it has a pull-up);
 *  4. esp_metalio_panel_prepare_sleep() (TPS65185 SLEEP, P05 off, P07 masked; core masks the unowned P06/P15),
 *     last as the stock CutStandbyRails (unlike stock, before the INT wait, so an INT caused by the cut is caught);
 *  5. waits up to 600 ms for the INT line (GPIO2) to be high;
 *  6. timer and esp_metalio_io_expander_enable_wakeup(true) (light) or _enable_deep_wakeup(true) (deep);
 *  7. sleep; on wake-up (or on an error at any step) everything done is undone in reverse order:
 *     enable_wakeup(false), timer off, panel resume (P05 back on), P16, then the hooks in reverse order.
 *
 * P14 policy: light sleep keeps P14 as it is (stock: the BT chip keeps its state and VCOM, no BT reset needed).
 * Deep sleep keeps it unless `drop_p14_boot_ref`; then, after the panel is parked (P14 also feeds the TPS65185),
 * the boot reference is dropped and the rail switches off only when nobody else holds a reference (an initialized
 * `bt_audio` keeps its own one, so P14 then stays on). While the chip runs P14 never switches off. The
 * next boot drives P14 high again (io_expander default).
 *
 * The USB-Serial/JTAG console is lost while the chip sleeps.
 */

/** @brief Sleep parameters. */
typedef struct {
    uint32_t timer_ms; /*!< Timer wake-up after this time, 0 for none */
    bool wake_on_int;  /*!< Wake on the INT line (GPIO2: TCA9555 inputs such as POWER P17, RTC P16, SC7A20H) */
    bool wake_on_rtc;  /*!< Keep P16 as input so an RTC alarm/timer wakes the chip (needs wake_on_int) */
    bool drop_p14_boot_ref; /*!< Deep sleep only: after the panel park, drop the P14 boot reference and cut P14 when
                                 no reference is left */
} esp_metalio_power_sleep_config_t;

/** @brief Default: INT line and RTC wake-up, no timer, P14 kept. */
#define ESP_METALIO_POWER_SLEEP_CONFIG_DEFAULT() { \
        .timer_ms = 0, .wake_on_int = true, .wake_on_rtc = true, .drop_p14_boot_ref = false, \
    }

/**
 * @brief Prepare hook of a feature, called before sleep (before the panel is parked: P05 still on). Mask own TCA pins, arm own
 *        wake-up sources. Return an error to abort the sleep (the hooks already called are resumed).
 * Called from the sleeping task while the power mutex is held (no other lock): must not call esp_metalio_power_*,
 * in particular not esp_metalio_power_add_sleep_hook() / _remove_sleep_hook() (deadlock).
 */
typedef esp_err_t (*esp_metalio_power_prepare_hook_t)(bool deep, void *user_ctx);

/** @brief Resume hook, called after light-sleep wake-up (or on abort), after esp_metalio_panel_resume(), in reverse
 *         order, under the power mutex: same rules as the prepare hook. */
typedef void (*esp_metalio_power_resume_hook_t)(void *user_ctx);

/** @brief Maximum number of sleep hooks. */
#define ESP_METALIO_POWER_SLEEP_HOOK_MAX (6)

/**
 * @brief Add a hook pair (either may be NULL).
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (same triple already added), ESP_ERR_NO_MEM (full).
 */
esp_err_t esp_metalio_power_add_sleep_hook(esp_metalio_power_prepare_hook_t prepare,
                                           esp_metalio_power_resume_hook_t resume, void *user_ctx);

/** @brief Remove a hook pair; waits for a running sleep. */
esp_err_t esp_metalio_power_remove_sleep_hook(esp_metalio_power_prepare_hook_t prepare,
                                              esp_metalio_power_resume_hook_t resume, void *user_ctx);

/**
 * @brief Enter light sleep and return after wake-up, with the board restored.
 *
 * Call from a task whose stack is in internal RAM, not while holding the I2C bus, panel or rail locks.
 *
 * @param[in] config Parameters (NULL selects ESP_METALIO_POWER_SLEEP_CONFIG_DEFAULT()).
 * @param[out] wakeup_causes Optional bitmap of esp_sleep_get_wakeup_causes() (bit `1 << ESP_SLEEP_WAKEUP_*`).
 * @return ESP_OK, ESP_ERR_INVALID_ARG (no wake-up source), ESP_ERR_INVALID_STATE (no io_expander, INT line stuck
 *         low, another sleep running), or the error of a failed step (the board is restored).
 */
esp_err_t esp_metalio_power_light_sleep(const esp_metalio_power_sleep_config_t *config,
                                        uint32_t *wakeup_causes);

/**
 * @brief Enter deep sleep (the chip reboots on wake-up). Returns only on error, with the board restored.
 */
esp_err_t esp_metalio_power_deep_sleep(const esp_metalio_power_sleep_config_t *config);

/** @brief Power-off method. */
typedef enum {
    ESP_METALIO_POWER_OFF_PULSE = 0, /*!< Stock power-off: P13 pulse train to the power-key chip
                                          (15 x 100 ms high / 100 ms low), repeated. The BATFET shutdown is only
                                          used by the low-battery protection (power_battery_guard.h), as stock */
} esp_metalio_power_off_mode_t;

/** @brief Number of P13 pulse trains before esp_metalio_power_off() gives up (about 3 s each). */
#define ESP_METALIO_POWER_OFF_PULSE_TRAINS (5)

/**
 * @brief Switch the device off. Amplifier (P04) off, front light low (held), motor off, then the panel is parked
 *        (the image stays); draw the power-off screen before. Sleep hooks are not called. If it returns, the
 *        panel and the front light are restored and the amplifier is switched on again if it was on; the motor
 *        stays off. Takes the power mutex (waits up to 5 s for a light/deep sleep call or the low-battery guard).
 *
 * @return Only when the device is still running: ESP_ERR_INVALID_ARG (unknown mode), ESP_ERR_TIMEOUT (pulse
 *         trains done), ESP_ERR_INVALID_STATE (no io_expander, or the power mutex is busy), or a bus error.
 */
esp_err_t esp_metalio_power_off(esp_metalio_power_off_mode_t mode);

#ifdef __cplusplus
}
#endif
