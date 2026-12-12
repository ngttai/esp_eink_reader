/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared by audio_device.c, audio_link.c and audio_i2s.c.
 */
#pragma once

#include "brookesia/hal_metalio/board/audio.h"

/** @brief Configuration of the initialized device (valid while bt_audio_ready()). */
const esp_metalio_bt_audio_config_t *bt_audio_config(void);
bool bt_audio_ready(void);
/** @brief Device mutex (recursive); lock order: device -> AT transaction -> I2S control. */
void bt_audio_dev_lock(void);
void bt_audio_dev_unlock(void);
/** @brief I2S may run: initialized, not between prepare_sleep and resume. Call with the device mutex held. */
bool bt_audio_i2s_allowed(void);

/* audio_link.c */
esp_err_t bt_link_start(const esp_metalio_bt_audio_config_t *config);
void bt_link_stop(void);
/** @brief Take / give the transaction mutex (recursive) around a power cycle. */
void bt_link_lock(void);
void bt_link_unlock(void);
/** @brief While the chip is unpowered: TX released (input), RX pulled up. */
void bt_link_detach_pins(void);
/** @brief Pins back to the UART, input flushed, partial line dropped; `chip_reset`: mode and link unknown. */
void bt_link_attach_pins(bool chip_reset);

/* audio_i2s.c */
/** @brief Stop I2S for reset / sleep / deinit; the user's wish (bt_i2s_wanted()) is kept. */
void bt_i2s_suspend(void);
/** @brief A user started I2S and did not stop it (esp_metalio_bt_audio_i2s_stop()). */
bool bt_i2s_wanted(void);
