/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

/** @brief The initialized `io_expander` handle, or NULL. For board-level helpers in this component. */
void *esp_metalio_io_expander_get_instance(void);

#ifdef __cplusplus
}
#endif
