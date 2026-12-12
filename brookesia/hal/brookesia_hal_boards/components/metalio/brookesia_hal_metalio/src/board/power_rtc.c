/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * PCF8563 RTC. Register map from the NXP PCF8563 datasheet (rev. 11). Alarm and timer are one-shot: the INT
 * handler disables the source that fired.
 */
#include <stddef.h>
#include "esp_board_manager.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/power_rtc.h"
#include "power_private.h"

static const char *TAG = "metalio_rtc";

enum {
    REG_CTRL1 = 0x00,
    REG_CTRL2 = 0x01,
    REG_SECONDS = 0x02,
    REG_MINUTE_ALARM = 0x09,
    REG_TIMER_CTRL = 0x0E,
    REG_TIMER = 0x0F,
};

#define CTRL1_STOP      (1U << 5)
#define CTRL2_TIE       (1U << 0)
#define CTRL2_AIE       (1U << 1)
#define CTRL2_TF        (1U << 2)
#define CTRL2_AF        (1U << 3)
#define CTRL2_TI_TP     (1U << 4)
#define SECONDS_VL      (1U << 7)
#define MONTHS_CENTURY  (1U << 7)
#define ALARM_DISABLE   (1U << 7)
#define TIMER_TE        (1U << 7)
#define TIMER_TD_1HZ    (0x2U)
#define TIMER_TD_1_60HZ (0x3U)

#define XFER_TIMEOUT_MS (20)
#define LOCK_TIMEOUT_MS (200)

typedef struct {
    uint8_t addr;
    uint8_t int_pin;
    void *tca;
    bool initialized;
    esp_metalio_rtc_cb_t cb;
    void *cb_ctx;
} rtc_t;

static rtc_t s_rtc;
static portMUX_TYPE s_cb_mux = portMUX_INITIALIZER_UNLOCKED;

static rtc_t *get_rtc(void *device_handle)
{
    rtc_t *rtc = device_handle;
    return ((rtc == &s_rtc) && rtc->initialized) ? rtc : NULL;
}

void *metalio_power_rtc_get_handle(void)
{
    return s_rtc.initialized ? &s_rtc : NULL;
}

uint8_t metalio_power_rtc_int_pin(void)
{
    return s_rtc.int_pin;
}

static uint8_t bcd_to_bin(uint8_t v)
{
    return (uint8_t)((v >> 4) * 10 + (v & 0x0F));
}

static uint8_t bin_to_bcd(int v)
{
    return (uint8_t)(((v / 10) << 4) | (v % 10));
}

static esp_err_t read_regs(const rtc_t *rtc, uint8_t reg, uint8_t *data, size_t len)
{
    return esp_metalio_i2c_bus_read_reg(rtc->addr, reg, data, len, false, XFER_TIMEOUT_MS);
}

static esp_err_t write_regs(const rtc_t *rtc, uint8_t reg, const uint8_t *data, size_t len)
{
    return esp_metalio_i2c_bus_write_reg(rtc->addr, reg, data, len, XFER_TIMEOUT_MS);
}

/*
 * CTRL2 read-modify-write under the bus lock. AF/TF are cleared by writing 0 and kept by writing 1, so keep
 * both set in `value` unless the caller clears them on purpose.
 */
static esp_err_t update_ctrl2(const rtc_t *rtc, uint8_t clear_bits, uint8_t set_bits, uint8_t *before)
{
    if (!esp_metalio_i2c_bus_lock(LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    uint8_t ctrl2 = 0;
    esp_err_t ret = read_regs(rtc, REG_CTRL2, &ctrl2, 1);
    if (ret == ESP_OK) {
        if (before != NULL) {
            *before = ctrl2;
        }
        uint8_t value = (uint8_t)(ctrl2 | CTRL2_AF | CTRL2_TF);
        value = (uint8_t)((value & (uint8_t)~clear_bits) | set_bits);
        value &= 0x1F; /* bits 7:5 are unused, write 0 */
        ret = write_regs(rtc, REG_CTRL2, &value, 1);
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}

/* io_expander INT task: a P16 change means AF or TF may have changed (TI_TP = 0, level mode). */
static void rtc_int_cb(uint16_t levels, uint16_t changed, void *user_ctx)
{
    rtc_t *rtc = user_ctx;
    const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(rtc->int_pin);
    /* Either edge, CTRL2 decides (no flag: nothing to do). On the user's unit P16 reads active HIGH (idle 0, TF set
     * -> 1; HW 2026-11-28), not the active-low level of the stock 1.4 notes, so the level is not trusted. */
    (void)levels;
    if ((changed & bit) == 0) {
        return;
    }
    uint8_t ctrl2 = 0;
    esp_err_t ret = ESP_FAIL;
    for (int attempt = 0; (attempt < 2) && (ret != ESP_OK); ++attempt) {
        if (!esp_metalio_i2c_bus_lock(LOCK_TIMEOUT_MS)) {
            ret = ESP_ERR_TIMEOUT;
            continue;
        }
        ret = read_regs(rtc, REG_CTRL2, &ctrl2, 1);
        if (ret == ESP_OK) {
            /* One-shot: drop the flags that fired and their interrupt enables. */
            uint8_t value = (uint8_t)(ctrl2 | CTRL2_AF | CTRL2_TF);
            if ((ctrl2 & CTRL2_AF) != 0) {
                value &= (uint8_t)~(CTRL2_AF | CTRL2_AIE);
            }
            if ((ctrl2 & CTRL2_TF) != 0) {
                value &= (uint8_t)~(CTRL2_TF | CTRL2_TIE);
            }
            value &= 0x1F;
            ret = write_regs(rtc, REG_CTRL2, &value, 1);
            if ((ret == ESP_OK) && ((ctrl2 & CTRL2_TF) != 0)) {
                const uint8_t timer_off = TIMER_TD_1_60HZ; /* TE = 0, lowest-power source */
                ret = write_regs(rtc, REG_TIMER_CTRL, &timer_off, 1);
            }
        }
        esp_metalio_i2c_bus_unlock();
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "INT: flag clear failed: %s", esp_err_to_name(ret));
        return;
    }
    uint32_t flags = 0;
    flags |= ((ctrl2 & CTRL2_AF) != 0) ? ESP_METALIO_RTC_FLAG_ALARM : 0;
    flags |= ((ctrl2 & CTRL2_TF) != 0) ? ESP_METALIO_RTC_FLAG_TIMER : 0;
    if (flags == 0) {
        return;
    }
    portENTER_CRITICAL(&s_cb_mux);
    const esp_metalio_rtc_cb_t cb = rtc->cb;
    void *ctx = rtc->cb_ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    if (cb != NULL) {
        cb(flags, ctx);
    } else {
        ESP_LOGI(TAG, "INT: flags 0x%02x (no callback)", (unsigned)flags);
    }
}

esp_err_t esp_metalio_rtc_init(const esp_metalio_rtc_config_t *config, void **device_handle)
{
    if ((config == NULL) || (device_handle == NULL) || (config->int_pin >= ESP_METALIO_IO_EXPANDER_PIN_NUM)) {
        return ESP_ERR_INVALID_ARG;
    }
    *device_handle = NULL;
    if (s_rtc.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    void *tca = NULL;
    esp_err_t ret = esp_board_manager_get_device_handle("io_expander", &tca);
    if ((ret != ESP_OK) || (tca == NULL)) {
        ESP_LOGE(TAG, "io_expander unavailable (declare depends_on: [io_expander])");
        return ESP_ERR_INVALID_STATE;
    }
    const uint8_t addr = (config->i2c_addr != 0) ? config->i2c_addr : ESP_METALIO_RTC_I2C_ADDR;
    i2c_master_dev_handle_t device = NULL;
    ret = esp_metalio_i2c_bus_get_device(addr, config->frequency_hz, &device);
    rtc_t probe = {.addr = addr, .int_pin = config->int_pin, .tca = tca, .initialized = true};
    uint8_t ctrl[2] = {0};
    uint8_t seconds = 0;
    if (ret == ESP_OK) {
        ret = read_regs(&probe, REG_CTRL1, ctrl, sizeof(ctrl));
    }
    if (ret == ESP_OK) {
        ret = read_regs(&probe, REG_SECONDS, &seconds, 1);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "PCF8563 probe @0x%02X failed: %s", addr, esp_err_to_name(ret));
        return ret;
    }
    /* P16 is owned by power: input (the core default), INT is open drain with an external pull-up. */
    const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(config->int_pin);
    ret = esp_metalio_io_expander_set_direction(tca, bit, bit);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "INT pin setup failed: %s", esp_err_to_name(ret));
        return ret;
    }
    portENTER_CRITICAL(&s_cb_mux);
    s_rtc = probe;
    portEXIT_CRITICAL(&s_cb_mux);
    ret = esp_metalio_io_expander_add_int_callback(tca, rtc_int_cb, &s_rtc);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "INT subscribe failed: %s", esp_err_to_name(ret));
        s_rtc.initialized = false;
        return ret;
    }
    *device_handle = &s_rtc;
    ESP_LOGI(TAG, "PCF8563 @0x%02X ready, CTRL1=0x%02X (STOP=%d) CTRL2=0x%02X%s", addr, ctrl[0],
             (ctrl[0] & CTRL1_STOP) != 0, ctrl[1], ((seconds & SECONDS_VL) != 0) ? ", VL set (time not valid)" : "");
    return ESP_OK;
}

esp_err_t esp_metalio_rtc_deinit(void *device_handle)
{
    rtc_t *rtc = get_rtc(device_handle);
    if (rtc == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t ret = esp_metalio_io_expander_remove_int_callback(rtc->tca, rtc_int_cb, rtc);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "INT unsubscribe failed: %s", esp_err_to_name(ret));
    }
    portENTER_CRITICAL(&s_cb_mux);
    rtc->initialized = false;
    rtc->cb = NULL;
    rtc->cb_ctx = NULL;
    portEXIT_CRITICAL(&s_cb_mux);
    return ret;
}

esp_err_t esp_metalio_rtc_get_time(void *device_handle, struct tm *time, bool *valid)
{
    const rtc_t *rtc = get_rtc(device_handle);
    if ((rtc == NULL) || (time == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t r[7] = {0};
    const esp_err_t ret = read_regs(rtc, REG_SECONDS, r, sizeof(r)); /* one burst: the chip freezes the time */
    if (ret != ESP_OK) {
        return ret;
    }
    *time = (struct tm) {
        .tm_sec = bcd_to_bin(r[0] & 0x7F),
        .tm_min = bcd_to_bin(r[1] & 0x7F),
        .tm_hour = bcd_to_bin(r[2] & 0x3F),
        .tm_mday = bcd_to_bin(r[3] & 0x3F),
        .tm_wday = r[4] & 0x07,
        .tm_mon = bcd_to_bin(r[5] & 0x1F) - 1,
        .tm_year = 100 + bcd_to_bin(r[6]) + (((r[5] & MONTHS_CENTURY) != 0) ? 100 : 0),
    };
    if (valid != NULL) {
        *valid = (r[0] & SECONDS_VL) == 0;
    }
    return ESP_OK;
}

esp_err_t esp_metalio_rtc_set_time(void *device_handle, const struct tm *time)
{
    const rtc_t *rtc = get_rtc(device_handle);
    if ((rtc == NULL) || (time == NULL) || (time->tm_year < 100) || (time->tm_year > 299) ||
            (time->tm_mon < 0) || (time->tm_mon > 11) || (time->tm_mday < 1) || (time->tm_mday > 31) ||
            (time->tm_hour < 0) || (time->tm_hour > 23) || (time->tm_min < 0) || (time->tm_min > 59) ||
            (time->tm_sec < 0) || (time->tm_sec > 59) || (time->tm_wday < 0) || (time->tm_wday > 6)) {
        return ESP_ERR_INVALID_ARG;
    }
    const int year = time->tm_year - 100; /* 0..199 */
    const uint8_t r[7] = {
        bin_to_bcd(time->tm_sec), /* VL = 0 */
        bin_to_bcd(time->tm_min),
        bin_to_bcd(time->tm_hour),
        bin_to_bcd(time->tm_mday),
        (uint8_t)time->tm_wday,
        (uint8_t)(bin_to_bcd(time->tm_mon + 1) | ((year >= 100) ? MONTHS_CENTURY : 0)),
        bin_to_bcd(year % 100),
    };
    /* CTRL1 = 0x00 clears STOP (oscillator runs) and the test bits, as the stock pcf8563.cc init. */
    const uint8_t ctrl1 = 0x00;
    if (!esp_metalio_i2c_bus_lock(LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = write_regs(rtc, REG_CTRL1, &ctrl1, 1);
    if (ret == ESP_OK) {
        ret = write_regs(rtc, REG_SECONDS, r, sizeof(r));
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_rtc_start_timer(void *device_handle, uint32_t seconds)
{
    const rtc_t *rtc = get_rtc(device_handle);
    if ((rtc == NULL) || (seconds > ESP_METALIO_RTC_TIMER_MAX_S)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_metalio_i2c_bus_lock(LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    /* Stop, drop TF/TIE, load the count, then start. */
    uint8_t ctrl = TIMER_TD_1_60HZ;
    esp_err_t ret = write_regs(rtc, REG_TIMER_CTRL, &ctrl, 1);
    if (ret == ESP_OK) {
        ret = update_ctrl2(rtc, CTRL2_TF | CTRL2_TIE | CTRL2_TI_TP, 0, NULL);
    }
    if ((ret == ESP_OK) && (seconds != 0)) {
        uint8_t count = 0;
        if (seconds <= 255) {
            count = (uint8_t)seconds;
            ctrl = TIMER_TE | TIMER_TD_1HZ;
        } else {
            count = (uint8_t)((seconds + 59) / 60);
            ctrl = TIMER_TE | TIMER_TD_1_60HZ;
        }
        ret = write_regs(rtc, REG_TIMER, &count, 1);
        if (ret == ESP_OK) {
            ret = update_ctrl2(rtc, 0, CTRL2_TIE, NULL);
        }
        if (ret == ESP_OK) {
            ret = write_regs(rtc, REG_TIMER_CTRL, &ctrl, 1);
        }
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_rtc_set_alarm(void *device_handle, const struct tm *time)
{
    const rtc_t *rtc = get_rtc(device_handle);
    if ((rtc == NULL) || (time == NULL) || (time->tm_min < 0) || (time->tm_min > 59) || (time->tm_hour < 0) ||
            (time->tm_hour > 23) || (time->tm_mday < 1) || (time->tm_mday > 31)) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint8_t alarm[4] = {
        bin_to_bcd(time->tm_min),
        bin_to_bcd(time->tm_hour),
        bin_to_bcd(time->tm_mday),
        ALARM_DISABLE, /* weekday ignored */
    };
    if (!esp_metalio_i2c_bus_lock(LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = update_ctrl2(rtc, CTRL2_AF | CTRL2_AIE | CTRL2_TI_TP, 0, NULL);
    if (ret == ESP_OK) {
        ret = write_regs(rtc, REG_MINUTE_ALARM, alarm, sizeof(alarm));
    }
    if (ret == ESP_OK) {
        ret = update_ctrl2(rtc, 0, CTRL2_AIE, NULL);
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_rtc_cancel(void *device_handle)
{
    const rtc_t *rtc = get_rtc(device_handle);
    if (rtc == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    static const uint8_t alarm_off[4] = {ALARM_DISABLE, ALARM_DISABLE, ALARM_DISABLE, ALARM_DISABLE};
    const uint8_t timer_off = TIMER_TD_1_60HZ;
    if (!esp_metalio_i2c_bus_lock(LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = write_regs(rtc, REG_TIMER_CTRL, &timer_off, 1);
    if (ret == ESP_OK) {
        ret = write_regs(rtc, REG_MINUTE_ALARM, alarm_off, sizeof(alarm_off));
    }
    if (ret == ESP_OK) {
        ret = update_ctrl2(rtc, CTRL2_AF | CTRL2_TF | CTRL2_AIE | CTRL2_TIE | CTRL2_TI_TP, 0, NULL);
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_rtc_get_flags(void *device_handle, uint32_t *flags)
{
    const rtc_t *rtc = get_rtc(device_handle);
    if ((rtc == NULL) || (flags == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t ctrl2 = 0;
    const esp_err_t ret = read_regs(rtc, REG_CTRL2, &ctrl2, 1);
    if (ret == ESP_OK) {
        *flags = (((ctrl2 & CTRL2_AF) != 0) ? ESP_METALIO_RTC_FLAG_ALARM : 0) |
                 (((ctrl2 & CTRL2_TF) != 0) ? ESP_METALIO_RTC_FLAG_TIMER : 0);
    }
    return ret;
}

esp_err_t esp_metalio_rtc_set_callback(void *device_handle, esp_metalio_rtc_cb_t cb, void *user_ctx)
{
    rtc_t *rtc = get_rtc(device_handle);
    if (rtc == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_cb_mux);
    rtc->cb = cb;
    rtc->cb_ctx = user_ctx;
    portEXIT_CRITICAL(&s_cb_mux);
    return ESP_OK;
}

esp_err_t metalio_power_rtc_mask_int(uint8_t *saved)
{
    const rtc_t *rtc = get_rtc(metalio_power_rtc_get_handle());
    if ((rtc == NULL) || (saved == NULL)) {
        return ESP_ERR_INVALID_STATE;
    }
    uint8_t before = 0;
    const esp_err_t ret = update_ctrl2(rtc, CTRL2_AIE | CTRL2_TIE, 0, &before);
    if (ret == ESP_OK) {
        *saved = (uint8_t)(before & (CTRL2_AIE | CTRL2_TIE));
    }
    return ret;
}

esp_err_t metalio_power_rtc_unmask_int(uint8_t saved)
{
    const rtc_t *rtc = get_rtc(metalio_power_rtc_get_handle());
    if (rtc == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    return update_ctrl2(rtc, 0, (uint8_t)(saved & (CTRL2_AIE | CTRL2_TIE)), NULL);
}
