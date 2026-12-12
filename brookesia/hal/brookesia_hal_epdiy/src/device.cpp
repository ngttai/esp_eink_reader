/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#include <cstring>
#include <memory>
#include "private/utils.hpp"
#include "brookesia/hal_adaptor/board_manager.h"
#include "brookesia/lib_utils/function_guard.hpp"
#include "brookesia/hal_metalio/board/panel.h"
#include "brookesia/hal_epdiy/device.hpp"
#include "panel_impl.hpp"

extern "C" {
#include "epd_board_metalio_eink4_plus.h"
#include "metalio_i2c1.h"
}

using namespace esp_brookesia;

namespace esp_brookesia::hal {

namespace {

constexpr uint16_t NATIVE_W = 1216;
constexpr uint16_t NATIVE_H = 684;

// The board IO expander device attaches the shared I2C bus and drives the TPS65185 control pins. epdiy cannot
// be deinitialized, so the device reference is taken once and kept.
bool init_board_device()
{
#if CONFIG_BROOKESIA_HAL_EPDIY_INIT_BOARD_DEVICE
    static bool initialized = false;
    const char *name = CONFIG_BROOKESIA_HAL_EPDIY_BOARD_DEVICE_NAME;
    if (initialized || (std::strlen(name) == 0)) {
        return true;
    }
    esp_err_t ret = brookesia_hal_board_manager_init_device_by_name(name);
    BROOKESIA_CHECK_FALSE_RETURN(
        ret == ESP_OK, false, "Failed to init board device %1%: %2%", name, esp_err_to_name(ret)
    );
    void *handle = nullptr;
    ret = brookesia_hal_board_manager_get_device_handle(name, &handle);
    BROOKESIA_CHECK_FALSE_RETURN(
        (ret == ESP_OK) && (handle != nullptr), false, "Board device %1% has no handle", name
    );
    metalio_io_set_expander(handle);
    initialized = true;
#endif
    return true;
}

EpdiyPanelImpl::Rotation configured_rotation()
{
#if CONFIG_BROOKESIA_HAL_EPDIY_ROTATION_LANDSCAPE
    return EpdiyPanelImpl::Rotation::Landscape;
#elif CONFIG_BROOKESIA_HAL_EPDIY_ROTATION_PORTRAIT_INVERTED
    return EpdiyPanelImpl::Rotation::PortraitInverted;
#else
    return EpdiyPanelImpl::Rotation::Portrait;
#endif
}

} // namespace

bool EpdiyDisplayDevice::probe()
{
    return true;
}

std::vector<InterfaceSpec> EpdiyDisplayDevice::get_interface_specs() const
{
    return {
        {display::PanelIface::NAME, PANEL_IMPL_NAME},
    };
}

bool EpdiyDisplayDevice::on_init()
{
    if (is_iface_initialized(PANEL_IMPL_NAME)) {
        return true;
    }

    BROOKESIA_CHECK_FALSE_RETURN(init_board_device(), false, "EPD board device unavailable");
    // Board-level sleep/VCOM entry points (features call brookesia_hal_metalio, not this component). The
    // operations use file-level state only, so they stay valid after the panel object is destroyed.
    const esp_metalio_panel_ops_t ops = {
        .prepare_sleep = epdiy_prepare_sleep,
        .resume = epdiy_resume,
        .apply_vcom_mv = epdiy_apply_vcom_mv,
        .lock_hw = epdiy_lock_hw,
        .unlock_hw = epdiy_unlock_hw,
    };
    (void)esp_metalio_panel_register_ops(&ops);

    const auto rotation = configured_rotation();
    const bool landscape = (rotation == EpdiyPanelImpl::Rotation::Landscape);
    display::PanelIface::Info info{};
    info.h_res = landscape ? NATIVE_W : NATIVE_H;
    info.v_res = landscape ? NATIVE_H : NATIVE_W;
    info.pixel_format = display::PanelIface::PixelFormat::GRAY8;
    info.group_id = GROUP_ID;
    info.persistent = true;

    std::shared_ptr<EpdiyPanelImpl> iface = nullptr;
    BROOKESIA_CHECK_EXCEPTION_RETURN(
        iface = std::make_shared<EpdiyPanelImpl>(info, rotation), false, "Failed to create EPD panel interface"
    );
    lib_utils::FunctionGuard iface_delete_guard([&iface]() {
        iface.reset();
    });
    BROOKESIA_CHECK_FALSE_RETURN(iface->init(), false, "Failed to init EPD panel");

    interfaces_.emplace(PANEL_IMPL_NAME, iface);
    iface_delete_guard.release();
    BROOKESIA_LOGI("EPD panel ready: %1%x%2% GRAY8", info.h_res, info.v_res);
    return true;
}

void EpdiyDisplayDevice::on_deinit()
{
    auto it = interfaces_.find(PANEL_IMPL_NAME);
    if (it != interfaces_.end()) {
        auto panel = std::static_pointer_cast<EpdiyPanelImpl>(it->second);
        panel->deinit();
        interfaces_.erase(it);
    }
}

#if CONFIG_BROOKESIA_HAL_EPDIY_ENABLE_DISPLAY_DEVICE
BROOKESIA_PLUGIN_REGISTER_SINGLETON_WITH_SYMBOL(
    Device, EpdiyDisplayDevice, EpdiyDisplayDevice::DEVICE_NAME, EpdiyDisplayDevice::get_instance(),
    BROOKESIA_HAL_EPDIY_DISPLAY_DEVICE_PLUGIN_SYMBOL
);
#endif

} // namespace esp_brookesia::hal
