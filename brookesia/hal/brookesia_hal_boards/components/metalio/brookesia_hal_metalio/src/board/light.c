/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Light feature sleep entry points. Order as the stock power_hw.cc: front light ForceAllLow, motor off,
 * MetalioAccel_ReleaseIntLine() right before the wake pins are armed.
 */
#include "esp_log.h"
#include "brookesia/hal_metalio/board/light.h"

static const char *TAG = "metalio_light";

esp_err_t esp_metalio_light_prepare_sleep(bool hold_frontlight)
{
    esp_err_t ret = ESP_OK;
    esp_err_t step = esp_metalio_frontlight_prepare_sleep(hold_frontlight);
    if ((step != ESP_OK) && (step != ESP_ERR_INVALID_STATE)) {
        ret = step;
    }
    step = esp_metalio_vibrator_prepare_sleep();
    if ((ret == ESP_OK) && (step != ESP_OK) && (step != ESP_ERR_INVALID_STATE)) {
        ret = step;
    }
    step = esp_metalio_accel_release_int_line();
    if ((ret == ESP_OK) && (step != ESP_OK) && (step != ESP_ERR_NOT_FOUND) && (step != ESP_ERR_INVALID_STATE)) {
        ret = step;
    }
    ESP_LOGI(TAG, "prepare sleep (hold=%d): %s", hold_frontlight, esp_err_to_name(ret));
    return ret;
}

esp_err_t esp_metalio_light_resume(void)
{
    const esp_err_t ret = esp_metalio_frontlight_resume();
    return (ret == ESP_ERR_INVALID_STATE) ? ESP_OK : ret;
}
