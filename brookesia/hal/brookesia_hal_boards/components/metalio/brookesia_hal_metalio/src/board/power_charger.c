/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Charger (stock name CX25601N). Register layout from the stock firmware cx25601n.cc (v2.0.83, MIT); re-written,
 * no code copied. Writes: the low-battery BATFET shutdown (power_sleep.c battery_cut) and the charge current
 * (ICHG + IINDPM, as the stock settings tab). Never the charge voltage.
 */
#include <stddef.h>
#include "esp_board_manager.h"
#include "esp_log.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/power_charger.h"
#include "power_private.h"

static const char *TAG = "metalio_charger";

enum {
    REG_ICHG_LO = 0x02,
    REG_ICHG_HI = 0x03,
    REG_VREG_LO = 0x04,
    REG_VREG_HI = 0x05,
    REG_IINDPM_LO = 0x06,
    REG_IINDPM_HI = 0x07,
    REG_ITERM_LO = 0x12,
    REG_ITERM_HI = 0x13,
    REG_CHG_CTRL1 = 0x16,
    REG_STATUS1 = 0x1E,
    REG_PART_INFO = 0x38,
};

#define XFER_TIMEOUT_MS (50)

typedef struct {
    uint8_t addr;
    bool initialized;
} charger_t;

static charger_t s_charger;

static charger_t *get_charger(void *device_handle)
{
    charger_t *charger = device_handle;
    return ((charger == &s_charger) && charger->initialized) ? charger : NULL;
}

static esp_err_t read_byte(uint8_t addr, uint8_t reg, uint8_t *value)
{
    return esp_metalio_i2c_bus_read_reg(addr, reg, value, 1, false, XFER_TIMEOUT_MS);
}

/* Read, change the bits under `mask << shift`, write back. */
static esp_err_t update_bits(uint8_t addr, uint8_t reg, uint8_t mask, uint8_t shift, uint8_t field)
{
    uint8_t value = 0;
    esp_err_t ret = read_byte(addr, reg, &value);
    if (ret != ESP_OK) {
        return ret;
    }
    const uint8_t m = (uint8_t)(mask << shift);
    value = (uint8_t)((value & (uint8_t)~m) | ((uint8_t)(field << shift) & m));
    return esp_metalio_i2c_bus_write_reg(addr, reg, &value, 1, XFER_TIMEOUT_MS);
}

bool metalio_power_charger_get_addr(uint8_t *addr)
{
    if (!s_charger.initialized) {
        return false;
    }
    *addr = s_charger.addr;
    return true;
}

esp_err_t esp_metalio_charger_init(const esp_metalio_charger_config_t *config, void **device_handle)
{
    if ((config == NULL) || (device_handle == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    *device_handle = NULL;
    if (s_charger.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    void *tca = NULL;
    esp_err_t ret = esp_board_manager_get_device_handle("io_expander", &tca);
    if ((ret != ESP_OK) || (tca == NULL)) {
        ESP_LOGE(TAG, "io_expander unavailable (declare depends_on: [io_expander])");
        return ESP_ERR_INVALID_STATE;
    }
    /* P13 is owned by power: latch low first, then output, so it never pulses. */
    const uint16_t p13 = ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P13);
    ret = esp_metalio_io_expander_write_outputs(tca, p13, 0);
    if (ret == ESP_OK) {
        ret = esp_metalio_io_expander_set_direction(tca, p13, 0);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "P13 setup failed: %s", esp_err_to_name(ret));
        return ret;
    }

    const uint8_t addr = (config->i2c_addr != 0) ? config->i2c_addr : ESP_METALIO_CHARGER_I2C_ADDR;
    i2c_master_dev_handle_t device = NULL;
    ret = esp_metalio_i2c_bus_get_device(addr, config->frequency_hz, &device);
    uint8_t part = 0;
    if (ret == ESP_OK) {
        ret = read_byte(addr, REG_PART_INFO, &part);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Charger probe @0x%02X failed: %s", addr, esp_err_to_name(ret));
        return ret;
    }
    s_charger = (charger_t) {
        .addr = addr, .initialized = true
    };
    *device_handle = &s_charger;
    ESP_LOGI(TAG, "Charger @0x%02X ready, PART_INFO=0x%02X", addr, part);
    const esp_err_t guard = metalio_battery_guard_start(&config->guard);
    if (guard != ESP_OK) {
        ESP_LOGE(TAG, "Battery protect not started: %s", esp_err_to_name(guard));
    }
    return ESP_OK;
}

esp_err_t esp_metalio_charger_deinit(void *device_handle)
{
    if (get_charger(device_handle) == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_charger.initialized = false;
    return ESP_OK;
}

esp_err_t esp_metalio_charger_set_current_ma(void *device_handle, uint32_t ma)
{
    const charger_t *charger = get_charger(device_handle);
    if ((charger == NULL) || ((ma != 500) && (ma != 1000) && (ma != 1500))) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint32_t ichg = ma / 80;               /* 6, 12, 18 */
    const uint32_t iindpm = (ichg * 80) / 20;    /* the limit follows the applied current, as stock */
    esp_err_t ret = update_bits(charger->addr, REG_ICHG_LO, 0x03, 6, (uint8_t)(ichg & 0x03));
    if (ret == ESP_OK) {
        ret = update_bits(charger->addr, REG_ICHG_HI, 0x0F, 0, (uint8_t)((ichg >> 2) & 0x0F));
    }
    if (ret == ESP_OK) {
        ret = update_bits(charger->addr, REG_IINDPM_LO, 0x0F, 4, (uint8_t)(iindpm & 0x0F));
    }
    if (ret == ESP_OK) {
        ret = update_bits(charger->addr, REG_IINDPM_HI, 0x0F, 0, (uint8_t)((iindpm >> 4) & 0x0F));
    }
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "Charge current %lu mA (ICHG %lu, IINDPM %lu mA)", (unsigned long)(ichg * 80),
                 (unsigned long)ichg, (unsigned long)(iindpm * 20));
    } else {
        ESP_LOGE(TAG, "Charge current write failed: %s", esp_err_to_name(ret));
    }
    return ret;
}

esp_err_t esp_metalio_charger_read_reg(void *device_handle, uint8_t reg, uint8_t *value)
{
    const charger_t *charger = get_charger(device_handle);
    if ((charger == NULL) || (value == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    return read_byte(charger->addr, reg, value);
}

esp_err_t esp_metalio_charger_get_status(void *device_handle, esp_metalio_charger_status_t *status)
{
    const charger_t *charger = get_charger(device_handle);
    if ((charger == NULL) || (status == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    static const uint8_t regs[] = {
        REG_PART_INFO, REG_STATUS1, REG_CHG_CTRL1, REG_VREG_LO, REG_VREG_HI, REG_ICHG_LO, REG_ICHG_HI,
        REG_ITERM_LO, REG_ITERM_HI,
    };
    uint8_t v[sizeof(regs)] = {0};
    for (size_t i = 0; i < sizeof(regs); ++i) {
        const esp_err_t ret = read_byte(charger->addr, regs[i], &v[i]);
        if (ret != ESP_OK) {
            return ret;
        }
    }
    const uint32_t vreg_code = (uint32_t)((v[3] >> 3) & 0x1F) | ((uint32_t)(v[4] & 0x0F) << 5);
    const uint32_t ichg_code = (uint32_t)((v[5] >> 6) & 0x03) | ((uint32_t)(v[6] & 0x0F) << 2);
    const uint32_t iterm_code = (uint32_t)((v[7] >> 3) & 0x1F) | ((uint32_t)(v[8] & 0x01) << 5);
    *status = (esp_metalio_charger_status_t) {
        .part_info = v[0],
        .status1 = v[1],
        .chg_stat = (uint8_t)((v[1] >> 3) & 0x03),
        .vbus_stat = (uint8_t)(v[1] & 0x07),
        .charge_enabled = ((v[2] >> 5) & 0x01) != 0,
        .hiz = ((v[2] >> 4) & 0x01) != 0,
        .vreg_mv = vreg_code * 10,
        .ichg_ma = ichg_code * 80,
        .iterm_ma = iterm_code * 10,
    };
    return ESP_OK;
}

const char *esp_metalio_charger_stat_str(uint8_t chg_stat)
{
    switch (chg_stat) {
    case ESP_METALIO_CHARGER_STAT_NOT:
        return "not charging";
    case ESP_METALIO_CHARGER_STAT_CC:
        return "pre/CC";
    case ESP_METALIO_CHARGER_STAT_CV:
        return "CV";
    case ESP_METALIO_CHARGER_STAT_TOPOFF:
        return "top-off";
    default:
        return "?";
    }
}

const char *esp_metalio_charger_vbus_str(uint8_t vbus_stat)
{
    switch (vbus_stat) {
    case 0:
        return "none";
    case 1:
        return "SDP";
    case 2:
        return "CDP";
    case 3:
        return "DCP";
    case 4:
        return "unknown adapter";
    case 5:
        return "non-standard adapter";
    case 7:
        return "OTG";
    default:
        return "adapter";
    }
}
