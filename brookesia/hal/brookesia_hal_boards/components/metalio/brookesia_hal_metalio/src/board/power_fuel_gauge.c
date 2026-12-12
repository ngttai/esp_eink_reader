/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * BQ27220 fuel gauge, read only. Command codes from the TI BQ27220 TRM (SLUUBD4), cross-checked with the stock
 * firmware (0x08, 0x0C) and the esp_reader power spike. No register is ever written.
 */
#include <stddef.h>
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/power_fuel_gauge.h"
#include "power_private.h"

static const char *TAG = "metalio_fuel_gauge";

enum {
    CMD_TEMPERATURE = 0x06,
    CMD_VOLTAGE = 0x08,
    CMD_BATTERY_STATUS = 0x0A,
    CMD_CURRENT = 0x0C,
    CMD_REMAINING_CAP = 0x10,
    CMD_FULL_CHARGE_CAP = 0x12,
    CMD_AVERAGE_CURRENT = 0x14,
    CMD_TIME_TO_EMPTY = 0x16,
    CMD_TIME_TO_FULL = 0x18,
    CMD_CYCLE_COUNT = 0x2A,
    CMD_STATE_OF_CHARGE = 0x2C,
    CMD_STATE_OF_HEALTH = 0x2E,
    CMD_OPERATION_STATUS = 0x3A,
    CMD_DESIGN_CAPACITY = 0x3C,
};

#define BS_DSG          (1U << 0)
#define BS_BATTPRES     (1U << 3)
#define BS_FC           (1U << 9)
#define OS_SEC_SHIFT    (1)
#define OS_SEC_MASK     (0x3U)
#define OS_CFGUPDATE    (1U << 10)

/* Covers gauge clock stretching; short enough not to starve the EPD power sequence for long. */
#define XFER_TIMEOUT_MS (50)
/* TRM: at least 66 us of bus-free time between two gauge transactions. */
#define INTER_XFER_US   (100)

typedef struct {
    uint8_t addr;
    bool initialized;
} fuel_gauge_t;

static fuel_gauge_t s_gauge;

static esp_err_t read_word(const fuel_gauge_t *gauge, uint8_t cmd, uint16_t *value)
{
    uint8_t buf[2] = {0};
    const esp_err_t ret = esp_metalio_i2c_bus_read_reg(gauge->addr, cmd, buf, sizeof(buf), false, XFER_TIMEOUT_MS);
    esp_rom_delay_us(INTER_XFER_US);
    if (ret == ESP_OK) {
        *value = (uint16_t)buf[0] | (uint16_t)((uint16_t)buf[1] << 8);
    }
    return ret;
}

void *metalio_power_fuel_gauge_get_handle(void)
{
    return s_gauge.initialized ? &s_gauge : NULL;
}

static fuel_gauge_t *get_gauge(void *device_handle)
{
    fuel_gauge_t *gauge = device_handle;
    return ((gauge == &s_gauge) && gauge->initialized) ? gauge : NULL;
}

esp_err_t esp_metalio_fuel_gauge_init(const esp_metalio_fuel_gauge_config_t *config, void **device_handle)
{
    if ((config == NULL) || (device_handle == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    *device_handle = NULL;
    if (s_gauge.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t addr = (config->i2c_addr != 0) ? config->i2c_addr : ESP_METALIO_FUEL_GAUGE_I2C_ADDR;
    i2c_master_dev_handle_t device = NULL;
    esp_err_t ret = esp_metalio_i2c_bus_get_device(addr, config->frequency_hz, &device);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "No bus device for 0x%02X: %s", addr, esp_err_to_name(ret));
        return ret;
    }
    fuel_gauge_t probe = {.addr = addr, .initialized = true};
    uint16_t mv = 0;
    ret = read_word(&probe, CMD_VOLTAGE, &mv);
    if ((ret == ESP_OK) && ((mv < 2500) || (mv > 5000))) {
        ESP_LOGW(TAG, "Voltage %u mV out of range", mv);
        ret = ESP_ERR_INVALID_RESPONSE;
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "BQ27220 probe @0x%02X failed: %s", addr, esp_err_to_name(ret));
        return ret;
    }
    s_gauge = probe;
    *device_handle = &s_gauge;
    ESP_LOGI(TAG, "BQ27220 @0x%02X ready, %u mV", addr, mv);
    return ESP_OK;
}

esp_err_t esp_metalio_fuel_gauge_deinit(void *device_handle)
{
    if (get_gauge(device_handle) == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_gauge.initialized = false;
    return ESP_OK;
}

esp_err_t esp_metalio_fuel_gauge_read_vi(void *device_handle, uint16_t *voltage_mv, int16_t *current_ma)
{
    const fuel_gauge_t *gauge = get_gauge(device_handle);
    if ((gauge == NULL) || (voltage_mv == NULL) || (current_ma == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    uint16_t v = 0;
    uint16_t i = 0;
    esp_err_t ret = read_word(gauge, CMD_VOLTAGE, &v);
    if (ret == ESP_OK) {
        ret = read_word(gauge, CMD_CURRENT, &i);
    }
    if (ret == ESP_OK) {
        *voltage_mv = v;
        *current_ma = (int16_t)i;
    }
    return ret;
}

esp_err_t esp_metalio_fuel_gauge_read(void *device_handle, esp_metalio_fuel_gauge_snapshot_t *snapshot)
{
    const fuel_gauge_t *gauge = get_gauge(device_handle);
    if ((gauge == NULL) || (snapshot == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    static const uint8_t cmds[] = {
        CMD_TEMPERATURE, CMD_VOLTAGE, CMD_BATTERY_STATUS, CMD_CURRENT, CMD_REMAINING_CAP, CMD_FULL_CHARGE_CAP,
        CMD_AVERAGE_CURRENT, CMD_TIME_TO_EMPTY, CMD_TIME_TO_FULL, CMD_CYCLE_COUNT, CMD_STATE_OF_CHARGE,
        CMD_STATE_OF_HEALTH, CMD_OPERATION_STATUS, CMD_DESIGN_CAPACITY,
    };
    uint16_t v[sizeof(cmds)] = {0};
    for (size_t k = 0; k < sizeof(cmds); ++k) {
        const esp_err_t ret = read_word(gauge, cmds[k], &v[k]);
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Read 0x%02X failed: %s", cmds[k], esp_err_to_name(ret));
            return ret;
        }
    }
    esp_metalio_fuel_gauge_snapshot_t s = {
        .temperature_dc = (int16_t)((int32_t)v[0] - 2731),
        .voltage_mv = v[1],
        .battery_status = v[2],
        .current_ma = (int16_t)v[3],
        .remaining_mah = v[4],
        .full_charge_mah = v[5],
        .avg_current_ma = (int16_t)v[6],
        .time_to_empty_min = v[7],
        .time_to_full_min = v[8],
        .cycle_count = v[9],
        .soc_pct = (uint8_t)((v[10] > 100) ? 100 : v[10]),
        .soh_pct = (uint8_t)((v[11] > 100) ? 100 : v[11]),
        .operation_status = v[12],
        .design_mah = v[13],
    };
    s.present = (s.battery_status & BS_BATTPRES) != 0;
    s.discharging = (s.battery_status & BS_DSG) != 0;
    s.full_charge = (s.battery_status & BS_FC) != 0;
    s.cfg_update = (s.operation_status & OS_CFGUPDATE) != 0;
    s.security = (uint8_t)((s.operation_status >> OS_SEC_SHIFT) & OS_SEC_MASK);
    *snapshot = s;
    return ESP_OK;
}

uint8_t esp_metalio_battery_percent_from_mv(uint32_t voltage_mv, bool charging)
{
    if (charging) {
        if (voltage_mv <= 3300) {
            return 0;
        }
        if (voltage_mv >= 4300) {
            return 100;
        }
        return (uint8_t)((voltage_mv - 3300) / 10);
    }
    /* Stock firmware discharge table (0, 10, ..., 100 %). */
    static const uint16_t table_mv[] = {3300, 3481, 3565, 3624, 3663, 3702, 3757, 3828, 3919, 4021, 4211};
    const size_t last = sizeof(table_mv) / sizeof(table_mv[0]) - 1;
    if (voltage_mv <= table_mv[0]) {
        return 0;
    }
    if (voltage_mv >= table_mv[last]) {
        return 100;
    }
    size_t i = 0;
    while (voltage_mv >= table_mv[i + 1]) {
        ++i;
    }
    const uint32_t span = (uint32_t)(table_mv[i + 1] - table_mv[i]);
    return (uint8_t)(i * 10 + ((voltage_mv - table_mv[i]) * 10) / span);
}
