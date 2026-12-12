/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Core device registration. Features register their devices in board_devices_<feature>.cpp.
 */
#include "esp_board_manager.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_private/esp_sys_event_app_init.h"
#include "gen_board_device_custom.h"
#include "brookesia/hal_metalio/board/board_boot.h"
#include "brookesia/hal_metalio/board/io_expander.h"

namespace {

static int board_boot_init(void *config, int cfg_size, void **device_handle);
static int io_expander_init(void *config, int cfg_size, void **device_handle);

} // namespace

CUSTOM_DEVICE_IMPLEMENT(board_boot, board_boot_init, esp_metalio_board_boot_deinit);
CUSTOM_DEVICE_IMPLEMENT(io_expander, io_expander_init, esp_metalio_io_expander_deinit);

// Run the boot cleanup in the main task right before app_main, before any application or HAL code can
// initialize another device. The reference is kept for the whole run. Runs for every app built for this
// board (this directory is linked with WHOLE_ARCHIVE by gen_bmgr_codes).
ESP_PRE_APP_MAIN_HANDLER_REGISTER(metalio_board_boot_early, 900)
{
    (void)user_arg;
    (void)ctx;
    const esp_err_t ret = esp_board_manager_init_device_by_name("board_boot");
    if (ret != ESP_OK) {
        ESP_LOGE("metalio_board", "board_boot init failed: %s", esp_err_to_name(ret));
    }
    return ESP_OK; // Never abort the boot for this cleanup.
}

namespace {

// Generated field widths can change with the YAML; convert fields explicitly so the shared component
// depends only on its own configuration types.
template <typename Config>
static const Config *get_config(void *config, int cfg_size)
{
    return (config != nullptr && cfg_size == static_cast<int>(sizeof(Config))) ?
           static_cast<const Config *>(config) : nullptr;
}

static int board_boot_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_config<dev_custom_board_boot_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_metalio_board_boot_config_t parameters = {
        .hold_release_gpio_mask_low = static_cast<uint32_t>(source->hold_release_gpio_mask_low),
        .hold_release_gpio_mask_high = static_cast<uint32_t>(source->hold_release_gpio_mask_high),
        .irq_clear_gpio_mask_low = static_cast<uint32_t>(source->irq_clear_gpio_mask_low),
        .irq_clear_gpio_mask_high = static_cast<uint32_t>(source->irq_clear_gpio_mask_high),
    };
    return esp_metalio_board_boot_init(&parameters, device_handle);
}

static int io_expander_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_config<dev_custom_io_expander_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_metalio_io_expander_config_t parameters = {
        .peripheral_name = source->peripheral_name,
        .i2c_addr = static_cast<uint8_t>(source->i2c_addr),
        .frequency_hz = static_cast<uint32_t>(source->frequency_hz),
        .int_gpio_num = static_cast<gpio_num_t>(source->int_gpio_num),
        .output_mask = static_cast<uint16_t>(source->output_mask),
        .output_levels = static_cast<uint16_t>(source->output_levels),
        .input_mask = static_cast<uint16_t>(source->input_mask),
        .accel_i2c_addr = static_cast<uint8_t>(source->accel_i2c_addr),
        .accel_i2c_addr_alt = static_cast<uint8_t>(source->accel_i2c_addr_alt),
    };
    return esp_metalio_io_expander_init(&parameters, device_handle);
}

} // namespace
