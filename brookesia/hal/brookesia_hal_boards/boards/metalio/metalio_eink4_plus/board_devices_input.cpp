/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Input feature: `keys` and `touch` custom devices, and the standard display::TouchIface provider
 * (`MetalioTouch` device plugin) on top of `touch`.
 */
#include <array>
#include <memory>
#include <new>
#include <string>
#include <utility>
#include <vector>
#include "esp_board_manager.h"
#include "esp_err.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "gen_board_device_custom.h"
#include "brookesia/hal_adaptor/board_manager.h"
#include "brookesia/hal_interface/device.hpp"
#include "brookesia/hal_interface/interfaces/display/touch.hpp"
#include "brookesia/hal_metalio/board/input_keys.h"
#include "brookesia/hal_metalio/board/input_touch.h"
#if __has_include("brookesia/hal_metalio/board/power.h")
#include "brookesia/hal_metalio/board/power.h"
#define METALIO_INPUT_HAS_POWER_HOOKS 1
#else
#define METALIO_INPUT_HAS_POWER_HOOKS 0
#endif

namespace {

constexpr const char *TAG = "metalio_input";
constexpr const char *IO_EXPANDER_NAME = "io_expander";
constexpr const char *TOUCH_DEVICE_NAME = "touch";

int keys_init(void *config, int cfg_size, void **device_handle);
int keys_deinit(void *device_handle);
int touch_init(void *config, int cfg_size, void **device_handle);

} // namespace

CUSTOM_DEVICE_IMPLEMENT(keys, keys_init, keys_deinit);
CUSTOM_DEVICE_IMPLEMENT(touch, touch_init, esp_metalio_touch_deinit);

namespace {

template <typename Config>
const Config *get_config(void *config, int cfg_size)
{
    return (config != nullptr && cfg_size == static_cast<int>(sizeof(Config))) ?
           static_cast<const Config *>(config) : nullptr;
}

#if METALIO_INPUT_HAS_POWER_HOOKS
// Sleep hooks of the power feature (run under the power mutex, from the sleeping task): stop touch reads first
// (barrier), then mask P10/P11. Wake-up in reverse order.
esp_err_t input_sleep_prepare(bool deep, void *user_ctx)
{
    (void)deep;
    (void)user_ctx;
    (void)esp_metalio_touch_pause(true);
    const esp_err_t ret = esp_metalio_keys_prepare_sleep();
    if (ret != ESP_OK) {
        (void)esp_metalio_keys_resume(); // prepare_sleep marks the pins masked even on error
        (void)esp_metalio_touch_pause(false);
        return ret;
    }
    return ESP_OK;
}

void input_sleep_resume(void *user_ctx)
{
    (void)user_ctx;
    const esp_err_t ret = esp_metalio_keys_resume();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "keys resume: %s", esp_err_to_name(ret));
    }
    (void)esp_metalio_touch_pause(false);
}
#endif

int keys_deinit(void *device_handle)
{
#if METALIO_INPUT_HAS_POWER_HOOKS
    const esp_err_t hook_ret = esp_metalio_power_remove_sleep_hook(input_sleep_prepare, input_sleep_resume, nullptr);
    if (hook_ret != ESP_OK) {
        ESP_LOGW(TAG, "remove sleep hook: %s", esp_err_to_name(hook_ret));
    }
#endif
    return esp_metalio_keys_deinit(device_handle);
}

int keys_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_config<dev_custom_keys_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    // `depends_on: [io_expander]` initialized it before this device.
    void *io_expander = nullptr;
    esp_err_t ret = esp_board_manager_get_device_handle(IO_EXPANDER_NAME, &io_expander);
    if ((ret != ESP_OK) || (io_expander == nullptr)) {
        ESP_LOGE(TAG, "io_expander handle unavailable: %s", esp_err_to_name(ret));
        return (ret != ESP_OK) ? ret : ESP_ERR_INVALID_STATE;
    }
    const esp_metalio_keys_config_t parameters = {
        .io_expander = io_expander,
        .vol_up_pin = static_cast<uint8_t>(source->vol_up_pin),
        .vol_down_pin = static_cast<uint8_t>(source->vol_down_pin),
        .power_pin = static_cast<uint8_t>(source->power_pin),
        .user_gpio_num = static_cast<gpio_num_t>(source->user_gpio_num),
        .debounce_ms = static_cast<uint16_t>(source->debounce_ms),
        .long_ms = static_cast<uint16_t>(source->long_ms),
        .hold_ms = static_cast<uint16_t>(source->hold_ms),
    };
    ret = esp_metalio_keys_init(&parameters, device_handle);
#if METALIO_INPUT_HAS_POWER_HOOKS
    if (ret == ESP_OK) {
        const esp_err_t hook_ret = esp_metalio_power_add_sleep_hook(input_sleep_prepare, input_sleep_resume, nullptr);
        if (hook_ret != ESP_OK) {
            ESP_LOGE(TAG, "add sleep hook: %s", esp_err_to_name(hook_ret));
            (void)esp_metalio_keys_deinit(*device_handle);
            *device_handle = nullptr;
            ret = hook_ret;
        }
    }
#endif
    return ret;
}

int touch_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_config<dev_custom_touch_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_metalio_touch_config_t parameters = {
        .i2c_addr = static_cast<uint8_t>(source->i2c_addr),
        .int_gpio_num = static_cast<gpio_num_t>(source->int_gpio_num),
        .reset_on_init = (source->reset_on_init != 0),
        .width = static_cast<uint16_t>(source->width),
        .height = static_cast<uint16_t>(source->height),
        .rotation = static_cast<esp_metalio_touch_rotation_t>(source->rotation),
        .offset_x = static_cast<int16_t>(source->offset_x),
        .offset_y = static_cast<int16_t>(source->offset_y),
        .vk_y = static_cast<uint16_t>(source->vk_y),
        .vk_tolerance = static_cast<uint16_t>(source->vk_tolerance),
        .vk_home_x = static_cast<uint16_t>(source->vk_home_x),
        .vk_prev_x = static_cast<uint16_t>(source->vk_prev_x),
        .vk_next_x = static_cast<uint16_t>(source->vk_next_x),
    };
    return esp_metalio_touch_init(&parameters, device_handle);
}

} // namespace

namespace esp_brookesia::hal {

namespace {

// TouchIface over the `touch` device: points come from the driver snapshot (no bus transfer); the interrupt
// handler is called from the touch task after each sample that changes the points (release included).
class MetalioTouchImpl : public display::TouchIface {
public:
    explicit MetalioTouchImpl(Info info)
        : display::TouchIface(std::move(info))
    {
    }

    ~MetalioTouchImpl() override
    {
        (void)register_interrupt_handler(nullptr, nullptr);
    }

    bool read_points(std::vector<Point> &points) override
    {
        std::array<esp_metalio_touch_point_t, ESP_METALIO_TOUCH_MAX_POINTS> data{};
        uint8_t count = 0;
        if (esp_metalio_touch_get_points(data.data(), static_cast<uint8_t>(data.size()), &count) != ESP_OK) {
            return false;
        }
        points.resize(count);
        for (uint8_t i = 0; i < count; ++i) {
            points[i] = Point {
                .x = data[i].x,
                .y = data[i].y,
                .pressure = data[i].weight,
                .track_id = data[i].track_id,
            };
        }
        return true;
    }

    bool register_interrupt_handler(InterruptHandler handler, void *ctx) override
    {
        // Clear the driver callback first: after it returns, on_update() is not running any more.
        if (handler == nullptr) {
            if (esp_metalio_touch_set_update_callback(nullptr, nullptr) != ESP_OK) {
                return false;
            }
        }
        portENTER_CRITICAL(&lock_);
        interrupt_handler_ = handler;
        interrupt_handler_ctx_ = ctx;
        portEXIT_CRITICAL(&lock_);
        if (handler != nullptr) {
            return esp_metalio_touch_set_update_callback(&MetalioTouchImpl::on_update, this) == ESP_OK;
        }
        return true;
    }

private:
    static bool on_update(void *ctx)
    {
        auto *self = static_cast<MetalioTouchImpl *>(ctx);
        portENTER_CRITICAL(&self->lock_);
        InterruptHandler handler = self->interrupt_handler_;
        void *handler_ctx = self->interrupt_handler_ctx_;
        portEXIT_CRITICAL(&self->lock_);
        return (handler != nullptr) && handler(handler_ctx);
    }

    portMUX_TYPE lock_ = portMUX_INITIALIZER_UNLOCKED;
};

} // namespace

// Device plugin publishing the touch interface; initializes the Board Manager `touch` device on first acquire.
class MetalioTouchDevice : public Device {
public:
    static constexpr const char *DEVICE_NAME = "MetalioTouch";
    static constexpr const char *TOUCH_IMPL_NAME = "MetalioTouch:Touch";

    MetalioTouchDevice(const MetalioTouchDevice &) = delete;
    MetalioTouchDevice &operator=(const MetalioTouchDevice &) = delete;
    MetalioTouchDevice(MetalioTouchDevice &&) = delete;
    MetalioTouchDevice &operator=(MetalioTouchDevice &&) = delete;

    static MetalioTouchDevice &get_instance()
    {
        static MetalioTouchDevice instance;
        return instance;
    }

private:
    MetalioTouchDevice()
        : Device(std::string(DEVICE_NAME))
    {
    }
    ~MetalioTouchDevice() = default;

    bool probe() override
    {
        return brookesia_hal_board_manager_check_name(TOUCH_DEVICE_NAME);
    }

    std::vector<InterfaceSpec> get_interface_specs() const override
    {
        return {{display::TouchIface::NAME, TOUCH_IMPL_NAME}};
    }

    bool on_init() override
    {
        if (is_iface_initialized(TOUCH_IMPL_NAME)) {
            return true;
        }
        esp_err_t ret = brookesia_hal_board_manager_init_device_by_name(TOUCH_DEVICE_NAME);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "touch device init failed: %s", esp_err_to_name(ret));
            return false;
        }
        device_initialized_ = true;

        dev_custom_touch_config_t *config = nullptr;
        ret = brookesia_hal_board_manager_get_device_config(TOUCH_DEVICE_NAME, reinterpret_cast<void **>(&config));
        uint16_t width = 0;
        uint16_t height = 0;
        (void)esp_metalio_touch_get_geometry(nullptr, &width, &height);
        display::TouchIface::Info info{};
        info.x_max = width;
        info.y_max = height;
        info.max_points = ESP_METALIO_TOUCH_MAX_POINTS;
        info.operation_mode = display::TouchIface::OperationMode::Interrupt;
        info.group_id = ((ret == ESP_OK) && (config != nullptr) && (config->group_id != nullptr)) ?
                        config->group_id : "";

        std::shared_ptr<MetalioTouchImpl> iface(new (std::nothrow) MetalioTouchImpl(info));
        if (iface == nullptr) {
            ESP_LOGE(TAG, "no memory for the touch interface");
            deinit_board_device();
            return false;
        }
        interfaces_.emplace(TOUCH_IMPL_NAME, iface);
        ESP_LOGI(TAG, "TouchIface ready: %ux%u, group '%s'", width, height, info.group_id.c_str());
        return true;
    }

    void on_deinit() override
    {
        interfaces_.erase(TOUCH_IMPL_NAME); // the destructor clears the driver callback
        deinit_board_device();
    }

    void deinit_board_device()
    {
        if (!device_initialized_) {
            return;
        }
        const esp_err_t ret = brookesia_hal_board_manager_deinit_device_by_name(TOUCH_DEVICE_NAME);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "touch device deinit: %s", esp_err_to_name(ret));
        }
        device_initialized_ = false;
    }

    bool device_initialized_ = false;
};

BROOKESIA_PLUGIN_REGISTER_SINGLETON(
    Device, MetalioTouchDevice, MetalioTouchDevice::DEVICE_NAME, MetalioTouchDevice::get_instance()
);

} // namespace esp_brookesia::hal
