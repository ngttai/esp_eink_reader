#include "pca9555.h"
#include "metalio_i2c1.h"

#include <driver/i2c_master.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <stdint.h>
#include "brookesia/hal_metalio/board/io_expander.h"

/* brookesia_hal_epdiy: register access moved to the board layer's TCA9555 driver. */

static uint32_t s_next_error_log_ms;

static void log_i2c_error(const char* op, int high_port, int64_t start_us, esp_err_t err) {
    const int64_t end_us = esp_timer_get_time();
    const uint32_t now_ms = (uint32_t)(end_us / 1000);
    uint32_t next_ms = __atomic_load_n(&s_next_error_log_ms, __ATOMIC_RELAXED);
    if ((next_ms && (int32_t)(now_ms - next_ms) < 0) ||
        !__atomic_compare_exchange_n(&s_next_error_log_ms, &next_ms, now_ms + 1000,
                                     false, __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        return;
    }
    ESP_LOGW("PCA9555", "%s port=%d us=%lld task=%s core=%d prio=%u: %s", op, high_port,
             (long long)(end_us - start_us), pcTaskGetName(NULL), xPortGetCoreID(),
             (unsigned)uxTaskPriorityGet(NULL), esp_err_to_name(err));
}

static void* expander_for(i2c_port_t port, int high_port) {
    if (port != I2C_NUM_1 || high_port < 0 || high_port > 1) return NULL;
    return metalio_io_expander();
}

uint8_t pca9555_get_addr(void) {
    esp_metalio_io_expander_state_t state = {0};
    void* tca = metalio_io_expander();
    return (tca != NULL && esp_metalio_io_expander_get_state(tca, &state) == ESP_OK) ? state.i2c_addr : 0;
}

esp_err_t pca9555_get_output_latch(i2c_port_t port, int high_port, uint8_t* out) {
    void* tca = expander_for(port, high_port);
    if (tca == NULL || out == NULL) return ESP_ERR_INVALID_ARG;
    esp_metalio_io_expander_state_t state = {0};
    const esp_err_t ret = esp_metalio_io_expander_get_state(tca, &state);
    if (ret != ESP_OK) return ret;
    if (!state.output_valid) return ESP_ERR_INVALID_STATE;
    *out = (uint8_t)(state.output >> (8 * high_port));
    return ESP_OK;
}

static esp_err_t write_masked(const char* op, bool direction, i2c_port_t port, uint8_t mask, uint8_t value,
                              int high_port) {
    void* tca = expander_for(port, high_port);
    if (tca == NULL) return ESP_ERR_INVALID_STATE;
    if (mask == 0) return ESP_OK;
    const int shift = 8 * high_port;
    const int64_t start_us = esp_timer_get_time();
    const uint16_t mask16 = (uint16_t)(mask << shift);
    const uint16_t value16 = (uint16_t)(value << shift);
    const esp_err_t ret = direction ? esp_metalio_io_expander_set_direction(tca, mask16, value16)
                                    : esp_metalio_io_expander_write_outputs(tca, mask16, value16);
    if (ret != ESP_OK) log_i2c_error(op, high_port, start_us, ret);
    return ret;
}

esp_err_t pca9555_set_value_masked(i2c_port_t port, uint8_t mask, uint8_t value, int high_port) {
    return write_masked("output", false, port, mask, value, high_port);
}

esp_err_t pca9555_set_config_masked(i2c_port_t port, uint8_t mask, uint8_t input_bits, int high_port) {
    return write_masked("config", true, port, mask, input_bits, high_port);
}

uint8_t pca9555_read_input(i2c_port_t i2c_port, int high_port) {
    uint8_t v = 0;
    if (pca9555_read_input_ex(i2c_port, high_port, &v) != ESP_OK) {
        return 0;
    }
    return v;
}

esp_err_t pca9555_read_input_ex(i2c_port_t i2c_port, int high_port, uint8_t* out) {
    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    void* tca = expander_for(i2c_port, high_port);
    if (tca == NULL) return ESP_ERR_INVALID_STATE;
    const int64_t start_us = esp_timer_get_time();
    const esp_err_t err = esp_metalio_io_expander_read_port(tca, (uint8_t)high_port, out);
    if (err != ESP_OK) {
        log_i2c_error("read", high_port, start_us, err);
    }
    return err;
}
