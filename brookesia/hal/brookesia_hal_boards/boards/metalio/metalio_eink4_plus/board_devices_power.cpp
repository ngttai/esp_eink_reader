/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Power feature: Board Manager custom devices `fuel_gauge` (BQ27220), `charger`, `rtc` (PCF8563), and the HAL device
 * `MetalioPower` that publishes `power::BatteryIface` from them. The adaptor's BQ27220 battery only reports the
 * voltage, so this board provides its own implementation (level from the voltage curve, charge state from the
 * charger). This directory is linked with WHOLE_ARCHIVE, which keeps the plugin registration.
 */
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include "esp_board_manager.h"
#include "esp_err.h"
#include "esp_log.h"
#include "gen_board_device_custom.h"
#include "brookesia/hal_adaptor/board_manager.h"
#include "brookesia/hal_interface/device.hpp"
#include "brookesia/hal_interface/interfaces/power/battery.hpp"
#include "brookesia/hal_interface/lifecycle.h"
#include "brookesia/hal_metalio/board/power_charger.h"
#include "brookesia/hal_metalio/board/power_fuel_gauge.h"
#include "brookesia/hal_metalio/board/power_rtc.h"

namespace {

static int fuel_gauge_init(void *config, int cfg_size, void **device_handle);
static int charger_init(void *config, int cfg_size, void **device_handle);
static int rtc_device_init(void *config, int cfg_size, void **device_handle);

} // namespace

CUSTOM_DEVICE_IMPLEMENT(fuel_gauge, fuel_gauge_init, esp_metalio_fuel_gauge_deinit);
CUSTOM_DEVICE_IMPLEMENT(charger, charger_init, esp_metalio_charger_deinit);
CUSTOM_DEVICE_IMPLEMENT(rtc, rtc_device_init, esp_metalio_rtc_deinit);

namespace {

constexpr const char *TAG = "metalio_power_dev";

template <typename Config>
static const Config *get_power_config(void *config, int cfg_size)
{
    return (config != nullptr && cfg_size == static_cast<int>(sizeof(Config))) ?
           static_cast<const Config *>(config) : nullptr;
}

static int fuel_gauge_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_power_config<dev_custom_fuel_gauge_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_metalio_fuel_gauge_config_t parameters = {
        .i2c_addr = static_cast<uint8_t>(source->i2c_addr),
        .frequency_hz = static_cast<uint32_t>(source->frequency_hz),
    };
    return esp_metalio_fuel_gauge_init(&parameters, device_handle);
}

static int charger_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_power_config<dev_custom_charger_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_metalio_charger_config_t parameters = {
        .i2c_addr = static_cast<uint8_t>(source->i2c_addr),
        .frequency_hz = static_cast<uint32_t>(source->frequency_hz),
        .guard = {
            .enabled = (source->battery_guard != 0),
            .low_mv = static_cast<uint16_t>((source->battery_guard_low_mv > 0) ? source->battery_guard_low_mv : 0),
            .notice_ms = static_cast<uint32_t>((source->battery_guard_notice_ms > 0) ? source->battery_guard_notice_ms : 0),
        },
    };
    return esp_metalio_charger_init(&parameters, device_handle);
}

static int rtc_device_init(void *config, int cfg_size, void **device_handle)
{
    const auto *source = get_power_config<dev_custom_rtc_config_t>(config, cfg_size);
    if (source == nullptr) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_metalio_rtc_config_t parameters = {
        .i2c_addr = static_cast<uint8_t>(source->i2c_addr),
        .frequency_hz = static_cast<uint32_t>(source->frequency_hz),
        .int_pin = static_cast<uint8_t>(source->int_pin),
    };
    return esp_metalio_rtc_init(&parameters, device_handle);
}

} // namespace

namespace esp_brookesia::hal {

namespace {

constexpr const char *FUEL_GAUGE_DEVICE = "fuel_gauge";
constexpr const char *CHARGER_DEVICE = "charger";
constexpr uint32_t LOW_VOLTAGE_MV = 3500;
constexpr uint32_t CRITICAL_VOLTAGE_MV = 3300;
constexpr int16_t CHARGING_CURRENT_MA = 5; // stock: charging when current > +5 mA

using power::BatteryIface;

// Battery from BQ27220 (voltage, current, flags) and the charger (CHG_STAT, VBUS_STAT). Read only: charger
// configuration is never written (VREG 4.40 V of the stock firmware is above the 4.30 V the cell was tested to).
class BatteryMetalioImpl : public BatteryIface {
public:
    BatteryMetalioImpl(void *gauge, void *charger)
        : BatteryIface(make_info())
        , gauge_(gauge)
        , charger_(charger)
    {
    }

    bool get_state(State &state) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        esp_metalio_fuel_gauge_snapshot_t gauge = {};
        esp_err_t ret = esp_metalio_fuel_gauge_read(gauge_, &gauge);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Gauge read failed: %s", esp_err_to_name(ret));
            return false;
        }
        esp_metalio_charger_status_t chg = {};
        const bool has_charger = (charger_ != nullptr) && (esp_metalio_charger_get_status(charger_, &chg) == ESP_OK);

        const bool current_in = gauge.current_ma > CHARGING_CURRENT_MA;
        const bool vbus = has_charger && (chg.vbus_stat != 0) && (chg.vbus_stat != 7);
        const bool external = vbus || (has_charger && (chg.chg_stat != ESP_METALIO_CHARGER_STAT_NOT)) || current_in;

        State next{};
        next.is_present = gauge.present;
        next.power_source = external ? PowerSource::External : PowerSource::Battery;
        if (has_charger) {
            switch (chg.chg_stat) {
            case ESP_METALIO_CHARGER_STAT_CC: // trickle / pre-charge / CC: reported as CC
                next.charge_state = ChargeState::ConstantCurrent;
                break;
            case ESP_METALIO_CHARGER_STAT_TOPOFF:
                next.charge_state = ChargeState::Charging;
                break;
            case ESP_METALIO_CHARGER_STAT_CV:
                next.charge_state = ChargeState::ConstantVoltage;
                break;
            default:
                next.charge_state = (external && gauge.full_charge) ? ChargeState::Full : ChargeState::NotCharging;
                break;
            }
        } else if (current_in) {
            next.charge_state = ChargeState::Charging;
        } else {
            next.charge_state = (external && gauge.full_charge) ? ChargeState::Full : ChargeState::NotCharging;
        }
        const bool charging = (next.charge_state != ChargeState::NotCharging) &&
                              (next.charge_state != ChargeState::Full);
        if (gauge.present) {
            next.voltage_mv = gauge.voltage_mv;
            next.level_source = LevelSource::VoltageCurve;
            next.percentage = (next.charge_state == ChargeState::Full) ? 100 :
                              esp_metalio_battery_percent_from_mv(gauge.voltage_mv, charging);
            next.is_critical = gauge.voltage_mv <= CRITICAL_VOLTAGE_MV;
            next.is_low = gauge.voltage_mv <= LOW_VOLTAGE_MV;
        }
        state = next;
        return true;
    }

    bool get_charge_config(ChargeConfig &config) override
    {
        std::lock_guard<std::mutex> lock(mutex_);
        esp_metalio_charger_status_t chg = {};
        if ((charger_ == nullptr) || (esp_metalio_charger_get_status(charger_, &chg) != ESP_OK)) {
            return false;
        }
        config = ChargeConfig{};
        config.enabled = chg.charge_enabled && !chg.hiz;
        config.target_voltage_mv = chg.vreg_mv;
        config.charge_current_ma = chg.ichg_ma;
        config.termination_current_ma = chg.iterm_ma;
        return true;
    }

    bool set_charge_config(const ChargeConfig &config) override
    {
        (void)config;
        ESP_LOGW(TAG, "Charger configuration is read only on this board");
        return false;
    }

    bool set_charging_enabled(bool enabled) override
    {
        (void)enabled;
        ESP_LOGW(TAG, "Charger control is read only on this board");
        return false;
    }

private:
    static Info make_info()
    {
        return {
            .name = "Metalio BQ27220",
            .chemistry = "Li-ion",
            .abilities = {Ability::Voltage, Ability::Percentage, Ability::PowerSource, Ability::ChargeState},
        };
    }

    std::mutex mutex_;
    void *gauge_;
    void *charger_;
};

} // namespace

/**
 * @brief HAL device publishing `power::BatteryIface` (`MetalioPower:Battery`). Initializes `fuel_gauge`
 *        (required) and `charger` (optional) on first acquire; releases them on the last release.
 */
class MetalioPowerDevice : public Device {
public:
    static constexpr const char *DEVICE_NAME = "MetalioPower";
    static constexpr const char *BATTERY_IMPL_NAME = "MetalioPower:Battery";

    MetalioPowerDevice(const MetalioPowerDevice &) = delete;
    MetalioPowerDevice &operator=(const MetalioPowerDevice &) = delete;
    MetalioPowerDevice(MetalioPowerDevice &&) = delete;
    MetalioPowerDevice &operator=(MetalioPowerDevice &&) = delete;

    static MetalioPowerDevice &get_instance()
    {
        static MetalioPowerDevice instance;
        return instance;
    }

private:
    MetalioPowerDevice()
        : Device(std::string(DEVICE_NAME))
    {
    }
    ~MetalioPowerDevice() = default;

    bool probe() override
    {
        return brookesia_hal_board_manager_check_name(FUEL_GAUGE_DEVICE);
    }

    std::vector<InterfaceSpec> get_interface_specs() const override
    {
        return {
            {BatteryIface::NAME, BATTERY_IMPL_NAME},
        };
    }

    bool on_init() override
    {
        if (is_iface_initialized(BATTERY_IMPL_NAME)) {
            return true;
        }
        void *gauge = nullptr;
        void *charger = nullptr;
        {
            detail::LifecycleGuard lifecycle_guard;
            esp_err_t ret = brookesia_hal_board_manager_init_device_by_name(FUEL_GAUGE_DEVICE);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "Init %s failed: %s", FUEL_GAUGE_DEVICE, esp_err_to_name(ret));
                return false;
            }
            gauge_initialized_ = true;
            ret = brookesia_hal_board_manager_get_device_handle(FUEL_GAUGE_DEVICE, &gauge);
            if ((ret != ESP_OK) || (gauge == nullptr)) {
                ESP_LOGE(TAG, "No %s handle", FUEL_GAUGE_DEVICE);
                release_devices();
                return false;
            }
            if (brookesia_hal_board_manager_check_name(CHARGER_DEVICE) &&
                    (brookesia_hal_board_manager_init_device_by_name(CHARGER_DEVICE) == ESP_OK)) {
                charger_initialized_ = true;
                if (brookesia_hal_board_manager_get_device_handle(CHARGER_DEVICE, &charger) != ESP_OK) {
                    charger = nullptr;
                }
            } else {
                ESP_LOGW(TAG, "No charger: charge state from the gauge current only");
            }
        }
        std::shared_ptr<BatteryMetalioImpl> iface(new (std::nothrow) BatteryMetalioImpl(gauge, charger));
        if (iface == nullptr) {
            release_devices();
            return false;
        }
        interfaces_.emplace(BATTERY_IMPL_NAME, iface);
        ESP_LOGI(TAG, "BatteryIface ready (charger %s)", (charger != nullptr) ? "yes" : "no");
        return true;
    }

    void on_deinit() override
    {
        interfaces_.erase(BATTERY_IMPL_NAME);
        release_devices();
    }

    void release_devices()
    {
        detail::LifecycleGuard lifecycle_guard;
        if (charger_initialized_) {
            (void)brookesia_hal_board_manager_deinit_device_by_name(CHARGER_DEVICE);
            charger_initialized_ = false;
        }
        if (gauge_initialized_) {
            (void)brookesia_hal_board_manager_deinit_device_by_name(FUEL_GAUGE_DEVICE);
            gauge_initialized_ = false;
        }
    }

    bool gauge_initialized_ = false;
    bool charger_initialized_ = false;
};

BROOKESIA_PLUGIN_REGISTER_SINGLETON(
    Device, MetalioPowerDevice, MetalioPowerDevice::DEVICE_NAME, MetalioPowerDevice::get_instance()
);

} // namespace esp_brookesia::hal
