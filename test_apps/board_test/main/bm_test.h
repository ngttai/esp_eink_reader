/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Board test framework. Each feature owns one file `tests/<feature>.c` that defines
 * `bm_test_register_<feature>()`: it registers console commands with bm_test_register_cmd() and at most one
 * selftest with bm_test_add_selftest(). A selftest runs without manual action and returns ESP_OK on pass.
 */
#pragma once

#include <stdbool.h>
#include "esp_console.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/** @brief Selftest entry; print details with bm_test_log(), return ESP_OK on pass. */
typedef esp_err_t (*bm_test_selftest_fn_t)(void);

/** @brief Register a console command (wrapper around esp_console_cmd_register() with an error log). */
esp_err_t bm_test_register_cmd(const esp_console_cmd_t *cmd);

/** @brief Add the selftest of a feature; `feature` must be a string literal. Up to 16 entries. */
esp_err_t bm_test_add_selftest(const char *feature, bm_test_selftest_fn_t fn);

/**
 * @brief Initialize a Board Manager device through brookesia_hal_adaptor (reference kept) and get its handle.
 *
 * `name` must be a string literal (stored). Handles are cached per name.
 * @return The device handle, or NULL (the error is logged).
 */
void *bm_test_get_device(const char *name);

/** @brief Printf-style line for test output, prefixed with "[BMT] ". */
void bm_test_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/** @brief Parse a TCA9555 pin: "P00".."P07", "P10".."P17" or "0".."15". @return pin, or -1. */
int bm_test_parse_tca_pin(const char *text);

/* One per feature, called by app_main in this order. */
void bm_test_register_core(void);
void bm_test_register_input(void);
void bm_test_register_power(void);
void bm_test_register_storage(void);
void bm_test_register_audio(void);
void bm_test_register_light(void);

#ifdef __cplusplus
}
#endif
