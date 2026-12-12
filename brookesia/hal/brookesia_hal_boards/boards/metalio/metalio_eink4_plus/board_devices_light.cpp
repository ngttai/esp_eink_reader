/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Light feature: `frontlight`, `vibrator`, `accel` custom devices, the P14 discharge registration and the
 * standard display::BacklightIface ("MetalioFrontlight" device plugin).
 */
#include <memory>
#include <new>
#include <string>
#include <vector>
#include "esp_board_manager.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_private/esp_sys_event_app_init.h"
#include "dev_ledc_ctrl.h"
#include "periph_ledc.h"
#include "gen_board_device_custom.h"
#include "brookesia/hal_adaptor/board_manager.h"
#include "brookesia/hal_interface/device.hpp"
#include "brookesia/hal_interface/interfaces/display/backlight.hpp"
#include "brookesia/hal_metalio/board/light.h"
#include "brookesia/hal_metalio/board/shared_pins.h"
#if __has_include("brookesia/hal_metalio/board/power.h")
#include "brookesia/hal_metalio/board/power.h"
#define METALIO_LIGHT_HAS_POWER_HOOKS 1
#else
#define METALIO_LIGHT_HAS_POWER_HOOKS 0
#endif

namespace {

constexpr const char *TAG = "metalio_light";
constexpr const char *FRONTLIGHT_DEVICE = "frontlight";

int frontlight_init(void *config, int cfg_size, void **device_handle);
int vibrator_init(void *config, int cfg_size, void **device_handle);
int accel_init(void *config, int cfg_size, void **device_handle);

} // namespace

CUSTOM_DEVICE_IMPLEMENT(frontlight, frontlight_init, esp_metalio_frontlight_deinit);
CUSTOM_DEVICE_IMPLEMENT(vibrator, vibrator_init, esp_metalio_vibrator_deinit);
CUSTOM_DEVICE_IMPLEMENT(accel, accel_init, esp_metalio_accel_deinit);

#if METALIO_LIGHT_HAS_POWER_HOOKS
namespace {

// Accelerometer state saved by the prepare hook, restored by the resume hook (only the sleeping task touches it,
// under the power mutex).
esp_metalio_accel_run_state_t s_accel_before_sleep;

// Power sleep hooks (light, deep, and the abort path). They hold no light mutex themselves: each call below takes
// and releases its own module mutex. Work whether or not the light devices are initialized: front light skipped,
// P03 masked through the io_expander, SC7A20H INT1 released by probing the board addresses.
esp_err_t light_sleep_prepare(bool deep, void *user_ctx)
{
    (void)user_ctx;
    (void)esp_metalio_accel_get_run_state(&s_accel_before_sleep); // cleared when `accel` is not initialized
    // Deep sleep: GPIO6/7 held low until board_boot releases them.
    const esp_err_t ret = esp_metalio_light_prepare_sleep(deep);
    if (ret != ESP_OK) {
        // Not fatal (stock PrepareSleep ignores it too); a stuck INT1 still stops the sleep at the INT line check.
        ESP_LOGW(TAG, "light prepare sleep: %s", esp_err_to_name(ret));
    }
    return ESP_OK;
}

void light_sleep_resume(void *user_ctx)
{
    (void)user_ctx;
    esp_err_t ret = esp_metalio_light_resume();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "front light resume: %s", esp_err_to_name(ret));
    }
    const esp_metalio_accel_run_state_t before = s_accel_before_sleep;
    s_accel_before_sleep = {};
    if (before.motion_int) {
        ret = esp_metalio_accel_enable_motion_int(before.threshold_mg, before.cb, before.user_ctx);
    } else if (before.sampling) {
        ret = esp_metalio_accel_set_sampling(true);
    } else {
        ret = ESP_OK;
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "accel restore (motion %d, sampling %d): %s", before.motion_int, before.sampling,
                 esp_err_to_name(ret));
    }
}

} // namespace
#endif

// The BT power reset (audio: esp_metalio_power_rail_cycle(P14, ..., NULL, NULL)) must discharge through the motor
// even if nobody has initialized `vibrator`; the discharge drives P03 through the io_expander directly. Only the
// rail mutex is taken here (no I2C). The light sleep hooks are added here too, so P03, the front light and INT1 are
// handled on every sleep even when no light device was initialized (first hook: prepared first, resumed last,
// after the panel).
ESP_PRE_APP_MAIN_HANDLER_REGISTER(metalio_light_discharge_early, 910)
{
    (void)user_arg;
    (void)ctx;
    esp_err_t ret = esp_metalio_power_rail_set_default_discharge(ESP_METALIO_POWER_RAIL_P14,
                                                                 esp_metalio_vibrator_discharge, nullptr);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "P14 discharge registration failed: %s", esp_err_to_name(ret));
    }
#if METALIO_LIGHT_HAS_POWER_HOOKS
    ret = esp_metalio_power_add_sleep_hook(light_sleep_prepare, light_sleep_resume, nullptr);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "light sleep hook registration failed: %s", esp_err_to_name(ret));
    }
#endif
    return ESP_OK;
}

namespace {

template <typename Config>
const Config *get_config(void *config, int cfg_size)
{
    return (config != nullptr && cfg_size == static_cast<int>(sizeof(Config))) ?
           static_cast<const Config *>(config) : nullptr;
}

// Resolve one LEDC channel from an initialized ledc_ctrl device (dependency of `frontlight`).
esp_err_t resolve_channel(const char *device, esp_metalio_frontlight_channel_t *out)
{
    void *handle = nullptr;
    esp_err_t ret = esp_board_manager_get_device_handle(device, &handle);
    if ((ret != ESP_OK) || (handle == nullptr)) {
        ESP_LOGE(TAG, "%s: no handle (%s)", device, esp_err_to_name(ret));
        return (ret != ESP_OK) ? ret : ESP_ERR_INVALID_STATE;
    }
    dev_ledc_ctrl_config_t *dev_cfg = nullptr;
    ret = esp_board_manager_get_device_config(device, reinterpret_cast<void **>(&dev_cfg));
    if ((ret != ESP_OK) || (dev_cfg == nullptr) || (dev_cfg->ledc_name == nullptr)) {
        return (ret != ESP_OK) ? ret : ESP_ERR_INVALID_STATE;
    }
    periph_ledc_config_t *periph_cfg = nullptr;
    ret = esp_board_manager_get_periph_config(dev_cfg->ledc_name, reinterpret_cast<void **>(&periph_cfg));
    if ((ret != ESP_OK) || (periph_cfg == nullptr)) {
        return (ret != ESP_OK) ? ret : ESP_ERR_INVALID_STATE;
    }
    const auto *ledc = static_cast<const periph_ledc_handle_t *>(handle);
    out->speed_mode = ledc->speed_mode;
    out->channel = ledc->channel;
    out->duty_resolution_bits = static_cast<uint8_t>(periph_cfg->duty_resolution);
    out->gpio_num = static_cast<gpio_num_t>(periph_cfg->gpio_num);
    return ESP_OK;
}

int frontlight_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_config<dev_custom_frontlight_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_metalio_frontlight_config_t parameters = {};
    esp_err_t ret = resolve_channel(source->cool_device, &parameters.cool);
    if (ret == ESP_OK) {
        ret = resolve_channel(source->warm_device, &parameters.warm);
    }
    if (ret != ESP_OK) {
        return ret;
    }
    parameters.max_output_permille = static_cast<uint16_t>(source->max_output_permille);
    parameters.ramp_step_ms = static_cast<uint8_t>(source->ramp_step_ms);
    parameters.default_warmth = static_cast<uint8_t>(source->default_warmth);
    return esp_metalio_frontlight_init(&parameters, device_handle);
}

int vibrator_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_config<dev_custom_vibrator_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_metalio_vibrator_config_t parameters = {
        .tca_pin = static_cast<uint8_t>(source->tca_pin),
        .pulse_ms = static_cast<uint16_t>(source->pulse_ms),
        .discharge_ms = static_cast<uint16_t>(source->discharge_ms),
    };
    return esp_metalio_vibrator_init(&parameters, device_handle);
}

int accel_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_config<dev_custom_accel_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_metalio_accel_config_t parameters = {
        .i2c_addr = static_cast<uint8_t>(source->i2c_addr),
        .i2c_addr_alt = static_cast<uint8_t>(source->i2c_addr_alt),
    };
    return esp_metalio_accel_init(&parameters, device_handle);
}

} // namespace

namespace esp_brookesia::hal {

namespace {

// Same group as the EPD panel (EpdiyDisplayDevice::GROUP_ID, brookesia_hal_epdiy), without depending on it.
constexpr const char *EPD_GROUP_ID = "EpdiyDisplay";

// Front light as the standard backlight. Brightness 0..100 and on/off map to the hal_metalio API; warmth stays
// on esp_metalio_frontlight_set() / _set_warmth().
class MetalioFrontlightBacklight : public display::BacklightIface {
public:
    MetalioFrontlightBacklight()
        : display::BacklightIface(display::BacklightIface::Info{.group_id = EPD_GROUP_ID})
    {
    }

    bool set_brightness(uint8_t percent) override
    {
        return esp_metalio_frontlight_set_brightness(percent) == ESP_OK;
    }

    bool get_brightness(uint8_t &percent) override
    {
        return esp_metalio_frontlight_get(&percent, nullptr, nullptr) == ESP_OK;
    }

    bool is_light_on_off_supported() override
    {
        return true;
    }

    bool set_light_on_off(bool on) override
    {
        return esp_metalio_frontlight_set_on(on) == ESP_OK;
    }

    bool is_light_on() const override
    {
        bool on = false;
        return (esp_metalio_frontlight_get(nullptr, nullptr, &on) == ESP_OK) && on;
    }
};

class MetalioFrontlightDevice : public Device {
public:
    static constexpr const char *DEVICE_NAME = "MetalioFrontlight";
    static constexpr const char *BACKLIGHT_IMPL_NAME = "MetalioFrontlight:Backlight";

    MetalioFrontlightDevice(const MetalioFrontlightDevice &) = delete;
    MetalioFrontlightDevice &operator=(const MetalioFrontlightDevice &) = delete;
    MetalioFrontlightDevice(MetalioFrontlightDevice &&) = delete;
    MetalioFrontlightDevice &operator=(MetalioFrontlightDevice &&) = delete;

    static MetalioFrontlightDevice &get_instance()
    {
        static MetalioFrontlightDevice instance;
        return instance;
    }

private:
    MetalioFrontlightDevice()
        : Device(std::string(DEVICE_NAME))
    {
    }
    ~MetalioFrontlightDevice() = default;

    bool probe() override
    {
        return brookesia_hal_board_manager_check_name(FRONTLIGHT_DEVICE);
    }

    std::vector<InterfaceSpec> get_interface_specs() const override
    {
        return {
            {display::BacklightIface::NAME, BACKLIGHT_IMPL_NAME},
        };
    }

    bool on_init() override
    {
        if (is_iface_initialized(BACKLIGHT_IMPL_NAME)) {
            return true;
        }
        const esp_err_t ret = brookesia_hal_board_manager_init_device_by_name(FRONTLIGHT_DEVICE);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "init %s failed: %s", FRONTLIGHT_DEVICE, esp_err_to_name(ret));
            return false;
        }
        std::shared_ptr<MetalioFrontlightBacklight> iface(new (std::nothrow) MetalioFrontlightBacklight());
        if (!iface) {
            (void)brookesia_hal_board_manager_deinit_device_by_name(FRONTLIGHT_DEVICE);
            return false;
        }
        interfaces_.emplace(BACKLIGHT_IMPL_NAME, iface);
        device_ref_held_ = true;
        return true;
    }

    void on_deinit() override
    {
        interfaces_.erase(BACKLIGHT_IMPL_NAME);
        if (device_ref_held_) {
            (void)brookesia_hal_board_manager_deinit_device_by_name(FRONTLIGHT_DEVICE);
            device_ref_held_ = false;
        }
    }

    bool device_ref_held_ = false;
};

} // namespace

BROOKESIA_PLUGIN_REGISTER_SINGLETON_WITH_SYMBOL(
    Device, MetalioFrontlightDevice, MetalioFrontlightDevice::DEVICE_NAME, MetalioFrontlightDevice::get_instance(),
    metalio_frontlight_device_plugin_symbol
);

} // namespace esp_brookesia::hal
