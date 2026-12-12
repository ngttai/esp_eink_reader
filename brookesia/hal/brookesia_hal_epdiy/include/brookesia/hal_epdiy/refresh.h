/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Mark the next `commit()` as a screen change.
 *
 * As the stock firmware: the next commit pushes white over the panel and reveals the new screen with the
 * vendor wipe waveforms, which drives every pixel and clears the trace of the previous screen.
 */
void brookesia_hal_epdiy_request_screen_change(void);

#ifdef __cplusplus
}
#endif
