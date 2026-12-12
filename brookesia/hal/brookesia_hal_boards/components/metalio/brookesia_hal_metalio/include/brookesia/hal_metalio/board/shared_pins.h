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
 * @brief TCA9555 pins shared by several features: reference-counted power rails and the shared reset.
 *
 * Need the `io_expander` device initialized (declare `depends_on: [io_expander]`). Each function serializes
 * the rails and the shared reset with separate mutexes and may block (settle, off and pulse delays): call
 * from a task, never while holding the I2C bus lock.
 */

/** @brief Shared power rails. */
typedef enum {
    ESP_METALIO_POWER_RAIL_P14 = 0, /*!< TCA P14: 4G modem + BT audio chip + speaker amplifier supply */
    ESP_METALIO_POWER_RAIL_NUM,
} esp_metalio_power_rail_t;

/** @brief Settle time after a rail is switched on, in milliseconds (stock POWER_RAIL_SETTLE_MS). */
#define ESP_METALIO_POWER_RAIL_SETTLE_MS (80)
/** @brief Floor for the time a rail stays low before it is switched on again. */
#define ESP_METALIO_POWER_RAIL_MIN_OFF_MS (1000)
/** @brief BT power reset: P14 low time (stock epd_board_metalio_eink4_plus.c kBtResetLowMs). */
#define ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS (3000)
/** @brief BT power reset: motor discharge pulse on P03 (stock config.h POWER_DISCHARGE_MOTOR_PULSE_MS). */
#define ESP_METALIO_POWER_RAIL_BT_DISCHARGE_MS (3000)

/*
 * Boot policy (stock firmware code): the io_expander defaults drive P14 high at boot and it is never
 * power-cycled then ("do not reset P14 at boot"). The first use of this API therefore finds one implicit boot
 * reference, so a user's acquire/release pair does not switch the rail off. The owner of the policy (power, or
 * audio once it holds its own reference) drops it with esp_metalio_power_rail_drop_boot_ref().
 *
 * P14 also feeds the TPS65185 (measured on the unit: with P14 low the TPS65185 does not answer on I2C and the
 * next refresh fails). Like the stock firmware, P14 therefore stays on while the chip runs: releasing the last
 * reference (or dropping the boot reference) keeps it on. It goes low only during esp_metalio_power_rail_cycle()
 * (refreshes blocked) and in esp_metalio_power_rail_release_for_deep_sleep() (panel already parked).
 */

/**
 * @brief Take a reference; the first one drives the rail high, after it has been low for at least
 *        ESP_METALIO_POWER_RAIL_MIN_OFF_MS, and waits for it to settle.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (no io_expander), or a bus error (no reference
 *         is taken on error).
 */
esp_err_t esp_metalio_power_rail_acquire(esp_metalio_power_rail_t rail);

/**
 * @brief Drop a reference taken with acquire. The last reference does not switch P14 off (see above); if an
 *        earlier switch failed, it drives P14 high again.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (no own reference), or a bus error (the reference
 *         is dropped anyway; the next acquire retries the switch-on).
 */
esp_err_t esp_metalio_power_rail_release(esp_metalio_power_rail_t rail);

/** @brief Drop the implicit boot reference (P14 stays on, see above). ESP_ERR_INVALID_STATE when there is none. */
esp_err_t esp_metalio_power_rail_drop_boot_ref(esp_metalio_power_rail_t rail);

/**
 * @brief Deep sleep only, with the panel parked: drop the boot reference if it is still held, then switch the
 *        rail off when no reference is left (also when it was only kept on). With other holders (an initialized
 *        `bt_audio` keeps its own reference) it returns ESP_OK and leaves the rail on.
 *
 * If the sleep is aborted afterwards, take and release one reference before resuming the panel: that drives
 * the rail high again (after ESP_METALIO_POWER_RAIL_MIN_OFF_MS) and leaves it kept on.
 *
 * @param[out] boot_ref_dropped Optional: true when the boot reference was dropped here.
 * @param[out] switched_off     Optional: true when the rail was driven low.
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (no io_expander), or a bus error (the boot
 *         reference stays dropped, the level is unknown).
 */
esp_err_t esp_metalio_power_rail_release_for_deep_sleep(esp_metalio_power_rail_t rail, bool *boot_ref_dropped,
                                                       bool *switched_off);

/**
 * @brief Called while the rail is low during esp_metalio_power_rail_cycle(), for example to run the motor.
 *
 * It must not call esp_metalio_power_rail_* (the rail mutex is held) nor the panel (refreshes are blocked), and
 * it must retry its own P03 writes on a bus timeout.
 */
typedef void (*esp_metalio_power_rail_discharge_cb_t)(void *user_ctx);

/** @brief Same signature, for the provider side (the light feature's motor pulse). */
typedef esp_metalio_power_rail_discharge_cb_t esp_metalio_discharge_fn_t;

/** @brief No-op discharge. */
void esp_metalio_discharge_none(void *user_ctx);

/** @brief Pass as `discharge_cb` to esp_metalio_power_rail_cycle() for no discharge (NULL selects the default). */
#define ESP_METALIO_DISCHARGE_NONE (esp_metalio_discharge_none)

/**
 * @brief Register the discharge used by esp_metalio_power_rail_cycle() when the caller passes NULL.
 *
 * Split so audio and light do not depend on each other: light registers its motor pulse (P03 for
 * ESP_METALIO_POWER_RAIL_BT_DISCHARGE_MS) from its device init; audio calls cycle with discharge_cb = NULL.
 * Without a registration the cycle runs without discharge. Pass NULL to unregister.
 */
esp_err_t esp_metalio_power_rail_set_default_discharge(esp_metalio_power_rail_t rail,
                                                       esp_metalio_discharge_fn_t discharge_cb, void *user_ctx);

/**
 * @brief Power-cycle a rail (stock BT reset): block panel refreshes, drive the rail low, call `discharge_cb`
 *        (for example the light feature's motor pulse, P03 for ESP_METALIO_POWER_RAIL_BT_DISCHARGE_MS; core never
 *        writes P03), keep it low for max(`low_ms`, ESP_METALIO_POWER_RAIL_MIN_OFF_MS) (use
 *        ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS for the BT reset), drive it high, wait for it to settle, and
 *        unblock refreshes.
 *
 * The caller must hold the only reference (refs == 1, no boot reference) and switch the amplifier off (P04)
 * first, as the stock firmware does. Other acquirers wait meanwhile. Do not call it while holding the panel,
 * a guard or the I2C bus lock (lock order: panel -> rail -> bus).
 *
 * `discharge_cb` NULL selects the one registered with esp_metalio_power_rail_set_default_discharge().
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (other holders, no io_expander, or the calling task
 *         already blocks refreshes), ESP_ERR_TIMEOUT (another task blocks refreshes for more than 10 s), or a
 *         bus error. On a switch-on error the caller keeps its reference and the rail stays low; the next acquire
 *         (by anyone) retries the switch-on.
 */
esp_err_t esp_metalio_power_rail_cycle(esp_metalio_power_rail_t rail, uint32_t low_ms,
                                       esp_metalio_power_rail_discharge_cb_t discharge_cb, void *user_ctx);

/** @brief Current reference count, including the boot reference. */
esp_err_t esp_metalio_power_rail_get_refs(esp_metalio_power_rail_t rail, uint32_t *refs);

/** @brief True when the rail is known to be driven high (it can be on with no reference: kept on). */
esp_err_t esp_metalio_power_rail_is_on(esp_metalio_power_rail_t rail, bool *on);

/**
 * @brief Pulse the shared reset (TCA P12): low 10 ms, high, then wait 300 ms (FT6336U Trst >= 5 ms,
 *        Trsi >= 300 ms).
 *
 * P12 also resets the 4G modem and the camera: the caller must make sure they tolerate it.
 */
esp_err_t esp_metalio_board_pulse_shared_reset(void);

#ifdef __cplusplus
}
#endif
