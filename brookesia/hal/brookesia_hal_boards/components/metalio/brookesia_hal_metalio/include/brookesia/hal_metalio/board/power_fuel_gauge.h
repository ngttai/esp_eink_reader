/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief BQ27220 fuel gauge on I2C1 (Board Manager device `fuel_gauge`, `depends_on: [io_expander]`).
 *
 * Read only: no Control() subcommand, no Data Memory write. The gauge is not calibrated on this board (the stock
 * firmware never writes Design Capacity or chemistry), so StateOfCharge is reported raw and the battery level
 * of `BatteryIface` comes from the voltage curve (esp_metalio_battery_percent_from_mv()).
 *
 * Standard applications use `esp_brookesia::hal::power::BatteryIface` (device `MetalioPower`); this API adds the
 * fields the interface does not have (current, temperature, raw gauge registers). Every read takes the shared
 * I2C bus lock per word (the gauge may stretch the clock), so a snapshot is not atomic across registers.
 */

/** @brief Default seven-bit address. */
#define ESP_METALIO_FUEL_GAUGE_I2C_ADDR (0x55)

/** @brief Device parameters, converted from the generated Board Manager config. */
typedef struct {
    uint8_t i2c_addr;      /*!< Seven-bit address, 0 selects ESP_METALIO_FUEL_GAUGE_I2C_ADDR */
    uint32_t frequency_hz; /*!< I2C clock, 0 selects the bus default (100 kHz) */
} esp_metalio_fuel_gauge_config_t;

/** @brief Gauge registers converted to integer units. */
typedef struct {
    uint16_t voltage_mv;        /*!< Voltage() 0x08 */
    int16_t current_ma;         /*!< Current() 0x0C, positive while charging */
    int16_t avg_current_ma;     /*!< AverageCurrent() 0x14 */
    int16_t temperature_dc;     /*!< Temperature() 0x06, in 0.1 degree Celsius */
    uint8_t soc_pct;            /*!< StateOfCharge() 0x2C, raw (gauge not calibrated) */
    uint8_t soh_pct;            /*!< StateOfHealth() 0x2E */
    uint16_t remaining_mah;     /*!< RemainingCapacity() 0x10 */
    uint16_t full_charge_mah;   /*!< FullChargeCapacity() 0x12 */
    uint16_t design_mah;        /*!< DesignCapacity() 0x3C */
    uint16_t time_to_empty_min; /*!< TimeToEmpty() 0x16, 0xFFFF = not available */
    uint16_t time_to_full_min;  /*!< TimeToFull() 0x18, 0xFFFF = not available */
    uint16_t cycle_count;       /*!< CycleCount() 0x2A */
    uint16_t battery_status;    /*!< BatteryStatus() 0x0A */
    uint16_t operation_status;  /*!< OperationStatus() 0x3A */
    bool present;               /*!< BatteryStatus BATTPRES */
    bool discharging;           /*!< BatteryStatus DSG */
    bool full_charge;           /*!< BatteryStatus FC */
    bool cfg_update;            /*!< OperationStatus CFGUPDATE: gauge left in CONFIG UPDATE, SOC meaningless */
    uint8_t security;           /*!< OperationStatus SEC: 1 full access, 2 unsealed, 3 sealed */
} esp_metalio_fuel_gauge_snapshot_t;

/**
 * @brief Add the gauge on the shared bus and probe it (one voltage read in 2500..5000 mV). Singleton.
 *
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (bus not attached, or already initialized),
 *         ESP_ERR_INVALID_RESPONSE (voltage out of range), or a bus error.
 */
esp_err_t esp_metalio_fuel_gauge_init(const esp_metalio_fuel_gauge_config_t *config, void **device_handle);

/** @brief Release the handle (the cached bus device stays with the bus). */
esp_err_t esp_metalio_fuel_gauge_deinit(void *device_handle);

/** @brief Read voltage and current only (2 transfers). */
esp_err_t esp_metalio_fuel_gauge_read_vi(void *device_handle, uint16_t *voltage_mv, int16_t *current_ma);

/** @brief Read the whole snapshot (14 transfers); fails as a whole if one read fails. */
esp_err_t esp_metalio_fuel_gauge_read(void *device_handle, esp_metalio_fuel_gauge_snapshot_t *snapshot);

/**
 * @brief Battery level estimated from the voltage, as the stock firmware does.
 *
 * Not charging: 11-point table of the stock firmware (cell 424860-2000 discharged at about 1 A to 3.3 V):
 * 3300, 3481, 3565, 3624, 3663, 3702, 3757, 3828, 3919, 4021, 4211 mV for 0, 10, ..., 100 %, linear in between.
 * Charging: linear 3300..4300 mV. No filtering: apply smoothing in the application.
 */
uint8_t esp_metalio_battery_percent_from_mv(uint32_t voltage_mv, bool charging);

#ifdef __cplusplus
}
#endif
