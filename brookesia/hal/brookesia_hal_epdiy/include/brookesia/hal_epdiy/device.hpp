/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <string>
#include <vector>
#include "brookesia/hal_interface/device.hpp"

namespace esp_brookesia::hal {

/**
 * @brief E-paper display device backed by epdiy (parallel bus + TPS65185).
 *
 * Publishes one `display::PanelIface` (`PANEL_IMPL_NAME`). epdiy cannot be re-initialized, so the device stays
 * initialized after the last reference is released.
 */
class EpdiyDisplayDevice : public Device {
public:
    static constexpr const char *DEVICE_NAME = "EpdiyDisplay";
    static constexpr const char *PANEL_IMPL_NAME = "EpdiyDisplay:Panel";
    static constexpr const char *GROUP_ID = "EpdiyDisplay";

    EpdiyDisplayDevice(const EpdiyDisplayDevice &) = delete;
    EpdiyDisplayDevice &operator=(const EpdiyDisplayDevice &) = delete;
    EpdiyDisplayDevice(EpdiyDisplayDevice &&) = delete;
    EpdiyDisplayDevice &operator=(EpdiyDisplayDevice &&) = delete;

    static EpdiyDisplayDevice &get_instance()
    {
        static EpdiyDisplayDevice instance;
        return instance;
    }

private:
    EpdiyDisplayDevice()
        : Device(std::string(DEVICE_NAME))
    {
    }
    ~EpdiyDisplayDevice() = default;

    bool probe() override;
    std::vector<InterfaceSpec> get_interface_specs() const override;
    bool deinit_on_zero_references() const override
    {
        return false;
    }
    bool on_init() override;
    void on_deinit() override;
};

} // namespace esp_brookesia::hal
