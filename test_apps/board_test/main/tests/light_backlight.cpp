/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Feature `light`: front light through the standard display::BacklightIface ("MetalioFrontlight:Backlight").
 */
#include "esp_err.h"
#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_interface/interfaces/display/backlight.hpp"
#include "bm_test.h"

using esp_brookesia::hal::display::BacklightIface;

namespace {

constexpr const char *BACKLIGHT_IMPL_NAME = "MetalioFrontlight:Backlight";

esp_brookesia::hal::InterfaceHandle<BacklightIface> s_backlight;

BacklightIface *get_backlight()
{
    if (!s_backlight) {
        s_backlight = esp_brookesia::hal::acquire_interface<BacklightIface>(BACKLIGHT_IMPL_NAME);
    }
    return s_backlight ? s_backlight.get().get() : nullptr;
}

} // namespace

// percent < 0: keep brightness; on < 0: keep on/off.
extern "C" esp_err_t bm_test_light_backlight(int percent, int on)
{
    BacklightIface *backlight = get_backlight();
    if (backlight == nullptr) {
        bm_test_log("fl: no BacklightIface %s", BACKLIGHT_IMPL_NAME);
        return ESP_ERR_NOT_FOUND;
    }
    bool ok = true;
    if (percent >= 0) {
        ok = backlight->set_brightness(static_cast<uint8_t>(percent));
    }
    if (ok && (on >= 0)) {
        ok = backlight->set_light_on_off(on != 0);
    }
    uint8_t current = 0;
    ok = backlight->get_brightness(current) && ok;
    bm_test_log("fl: BacklightIface group=%s brightness=%u on=%d supported=%d -> %s",
                backlight->get_info().group_id.c_str(), static_cast<unsigned>(current), backlight->is_light_on(),
                backlight->is_light_on_off_supported(), ok ? "ok" : "FAILED");
    return ok ? ESP_OK : ESP_FAIL;
}
