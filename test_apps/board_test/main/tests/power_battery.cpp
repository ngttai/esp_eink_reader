/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Power: battery through the standard power::BatteryIface (HAL device `MetalioPower`). C++ because the interface
 * is; called from tests/power.c.
 */
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_interface/interfaces/power/battery.hpp"
#include "bm_test.h"

using esp_brookesia::hal::power::BatteryIface;

extern "C" esp_err_t bm_test_power_battery_print(void);

namespace {

esp_brookesia::hal::InterfaceHandle<BatteryIface> s_battery;

const char *charge_state_str(BatteryIface::ChargeState state)
{
    switch (state) {
    case BatteryIface::ChargeState::NotCharging:
        return "not charging";
    case BatteryIface::ChargeState::Charging:
        return "charging";
    case BatteryIface::ChargeState::Trickle:
        return "trickle";
    case BatteryIface::ChargeState::PreCharge:
        return "pre-charge";
    case BatteryIface::ChargeState::ConstantCurrent:
        return "CC";
    case BatteryIface::ChargeState::ConstantVoltage:
        return "CV";
    case BatteryIface::ChargeState::Full:
        return "full";
    case BatteryIface::ChargeState::Fault:
        return "fault";
    default:
        return "unknown";
    }
}

const char *source_str(BatteryIface::PowerSource source)
{
    switch (source) {
    case BatteryIface::PowerSource::Battery:
        return "battery";
    case BatteryIface::PowerSource::External:
        return "external";
    default:
        return "unknown";
    }
}

esp_err_t print_state()
{
    if (!s_battery) {
        s_battery = esp_brookesia::hal::acquire_first_interface<BatteryIface>();
    }
    if (!s_battery) {
        bm_test_log("bat: no BatteryIface (MetalioPower / fuel_gauge init failed)");
        return ESP_ERR_NOT_FOUND;
    }
    BatteryIface &battery = *s_battery.get();
    BatteryIface::State state{};
    if (!battery.get_state(state)) {
        bm_test_log("bat: BatteryIface get_state failed");
        return ESP_FAIL;
    }
    bm_test_log("bat: iface %s: present=%d source=%s charge=%s voltage=%ld mV level=%d %% (voltage curve) low=%d "
                "critical=%d", battery.get_info().name.c_str(), state.is_present, source_str(state.power_source),
                charge_state_str(state.charge_state),
                state.voltage_mv.has_value() ? static_cast<long>(state.voltage_mv.value()) : -1L,
                state.percentage.has_value() ? static_cast<int>(state.percentage.value()) : -1, state.is_low,
                state.is_critical);
    BatteryIface::ChargeConfig config{};
    if (battery.get_charge_config(config)) {
        bm_test_log("bat: charger config (read only): enabled=%d VREG=%lu mV ICHG=%lu mA ITERM=%lu mA",
                    config.enabled, static_cast<unsigned long>(config.target_voltage_mv),
                    static_cast<unsigned long>(config.charge_current_ma),
                    static_cast<unsigned long>(config.termination_current_ma));
    }
    if (!state.is_present || !state.voltage_mv.has_value() || (state.voltage_mv.value() < 2500) ||
            (state.voltage_mv.value() > 4500)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

struct Job {
    SemaphoreHandle_t done;
    esp_err_t result;
};

void job_task(void *arg)
{
    auto *job = static_cast<Job *>(arg);
    job->result = print_state();
    xSemaphoreGive(job->done);
    vTaskDelete(nullptr);
}

} // namespace

// The HAL acquire path needs more stack than the console task has: run it in a helper task.
extern "C" esp_err_t bm_test_power_battery_print(void)
{
    static StaticSemaphore_t sem_storage;
    Job job{xSemaphoreCreateBinaryStatic(&sem_storage), ESP_FAIL};
    if (xTaskCreate(job_task, "bmt_bat", 8192, &job, 5, nullptr) != pdPASS) {
        bm_test_log("bat: no memory for the helper task");
        return ESP_ERR_NO_MEM;
    }
    // The task always gives the semaphore; wait for it so `job` stays valid.
    (void)xSemaphoreTake(job.done, portMAX_DELAY);
    return job.result;
}
