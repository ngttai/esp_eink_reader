/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared I2C1 bus lock and device cache. The lock timing (flash windows not charged to a waiter's timeout)
 * follows the stock firmware's metalio_i2c1 driver (Metalio-E-INK4-Plus v2.0.83, MIT), rewritten on top of
 * the Board Manager bus and a recursive mutex.
 */
#include <string.h>
#include "esp_board_periph.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "i2c_bus_private.h"

static const char *TAG = "metalio_i2c_bus";

#define DEVICE_SLOTS (16)
#define SCL_WAIT_US (10000) /* BQ27220 can stretch SCL for more than 4 ms. */

typedef struct {
    TickType_t wall;  /* Same time base as RTOS waits */
    TickType_t flash; /* Cumulative flash-window occupancy, including a window not yet ended */
} wait_time_t;

typedef struct {
    uint8_t addr;
    uint32_t scl_hz;
    i2c_master_dev_handle_t handle;
} device_slot_t;

static StaticSemaphore_t s_mutex_storage;
static SemaphoreHandle_t s_mutex;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_time_mux = portMUX_INITIALIZER_UNLOCKED;
/* Fields below are protected by s_mutex, except the flash timing fields (s_time_mux). */
static uint32_t s_depth;
static TickType_t s_flash_ticks;
static TickType_t s_flash_started;
static bool s_flash_active;
static const char *s_periph_name;
static i2c_master_bus_handle_t s_bus;
static uint32_t s_default_scl_hz = ESP_METALIO_I2C_BUS_DEFAULT_SCL_HZ;
static device_slot_t s_devices[DEVICE_SLOTS];

static SemaphoreHandle_t get_mutex(void)
{
    SemaphoreHandle_t mutex = __atomic_load_n(&s_mutex, __ATOMIC_ACQUIRE);
    if (mutex != NULL) {
        return mutex;
    }
    portENTER_CRITICAL(&s_init_mux);
    if (s_mutex == NULL) {
        /* Static creation: no heap allocation inside the critical section. */
        __atomic_store_n(&s_mutex, xSemaphoreCreateRecursiveMutexStatic(&s_mutex_storage), __ATOMIC_RELEASE);
    }
    mutex = s_mutex;
    portEXIT_CRITICAL(&s_init_mux);
    return mutex;
}

static wait_time_t wait_time_snapshot(void)
{
    portENTER_CRITICAL(&s_time_mux);
    const TickType_t now = xTaskGetTickCount();
    const wait_time_t result = {
        .wall = now,
        .flash = s_flash_ticks + (s_flash_active ? now - s_flash_started : 0),
    };
    portEXIT_CRITICAL(&s_time_mux);
    return result;
}

static bool take_mutex(SemaphoreHandle_t mutex, int32_t timeout_ms)
{
    if (xSemaphoreTakeRecursive(mutex, 0) == pdTRUE) {
        return true;
    }
    if (timeout_ms == 0) {
        return false;
    }
    if (timeout_ms < 0) {
        return xSemaphoreTakeRecursive(mutex, portMAX_DELAY) == pdTRUE;
    }
    /* Widen before converting so a large millisecond budget does not overflow TickType_t. */
    uint64_t remaining = (uint64_t)timeout_ms * configTICK_RATE_HZ / 1000;
    if (remaining == 0) {
        remaining = 1;
    }
    wait_time_t previous = wait_time_snapshot();
    while (remaining != 0) {
        const TickType_t chunk = (remaining >= portMAX_DELAY) ? (portMAX_DELAY - 1) : (TickType_t)remaining;
        if (xSemaphoreTakeRecursive(mutex, chunk) == pdTRUE) {
            return true;
        }
        const wait_time_t current = wait_time_snapshot();
        const TickType_t elapsed = current.wall - previous.wall;
        const TickType_t excluded = current.flash - previous.flash;
        const TickType_t charged = elapsed - excluded;
        if ((charged >= remaining) || ((excluded == 0) && (remaining <= chunk))) {
            return false;
        }
        remaining -= charged;
        previous = current;
    }
    return false;
}

bool esp_metalio_i2c_bus_lock(int32_t timeout_ms)
{
    SemaphoreHandle_t mutex = get_mutex();
    if ((mutex == NULL) || !take_mutex(mutex, timeout_ms)) {
        return false;
    }
    s_depth++;
    return true;
}

bool esp_metalio_i2c_bus_lock_for_flash(int32_t timeout_ms)
{
    SemaphoreHandle_t mutex = get_mutex();
    if ((mutex == NULL) || (xSemaphoreGetMutexHolder(mutex) == xTaskGetCurrentTaskHandle())) {
        return false;
    }
    if (!esp_metalio_i2c_bus_lock(timeout_ms)) {
        return false;
    }
    portENTER_CRITICAL(&s_time_mux);
    s_flash_started = xTaskGetTickCount();
    s_flash_active = true;
    portEXIT_CRITICAL(&s_time_mux);
    /* The stock driver also masked the idle I2C interrupt here. Not done: Board Manager devices on this bus
     * (for example lcd_touch_i2c) do not take this lock and may be mid-transfer; IDF 6.2 enables and disables
     * the controller interrupt per transfer itself. */
    return true;
}

void esp_metalio_i2c_bus_unlock(void)
{
    SemaphoreHandle_t mutex = __atomic_load_n(&s_mutex, __ATOMIC_ACQUIRE);
    if ((mutex == NULL) || (xSemaphoreGetMutexHolder(mutex) != xTaskGetCurrentTaskHandle()) || (s_depth == 0)) {
        return;
    }
    if (--s_depth == 0) {
        portENTER_CRITICAL(&s_time_mux);
        if (s_flash_active) {
            s_flash_ticks += xTaskGetTickCount() - s_flash_started;
            s_flash_active = false;
        }
        portEXIT_CRITICAL(&s_time_mux);
    }
    xSemaphoreGiveRecursive(mutex);
}

esp_err_t esp_metalio_i2c_bus_attach(const char *peripheral_name, uint32_t default_scl_hz)
{
    if ((peripheral_name == NULL) || (peripheral_name[0] == '\0')) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_metalio_i2c_bus_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = ESP_OK;
    if (s_bus != NULL) {
        /* Still attached (for example after a detach that could not remove every device): reuse it. */
        ret = (strcmp(s_periph_name, peripheral_name) == 0) ? ESP_OK : ESP_ERR_NOT_SUPPORTED;
        goto out;
    }
    void *handle = NULL;
    ret = esp_board_periph_ref_handle(peripheral_name, &handle);
    if ((ret != ESP_OK) || (handle == NULL)) {
        ESP_LOGE(TAG, "Failed to reference I2C peripheral %s: %s", peripheral_name, esp_err_to_name(ret));
        ret = (ret != ESP_OK) ? ret : ESP_ERR_INVALID_STATE;
        goto out;
    }
    s_bus = (i2c_master_bus_handle_t)handle;
    s_periph_name = peripheral_name;
    s_default_scl_hz = (default_scl_hz != 0) ? default_scl_hz : ESP_METALIO_I2C_BUS_DEFAULT_SCL_HZ;
    ESP_LOGI(TAG, "Attached %s, default %u Hz", peripheral_name, (unsigned)s_default_scl_hz);
out:
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_i2c_bus_detach(void)
{
    if (!esp_metalio_i2c_bus_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = ESP_OK;
    if (s_bus != NULL) {
        /* Remove every cached device; keep the bus attached (and referenced) if any removal fails, so a later
         * attach of the same peripheral reuses it instead of leaking the reference. */
        for (int i = 0; i < DEVICE_SLOTS; ++i) {
            if (s_devices[i].handle == NULL) {
                continue;
            }
            const esp_err_t rm_ret = i2c_master_bus_rm_device(s_devices[i].handle);
            if (rm_ret == ESP_OK) {
                s_devices[i].handle = NULL;
            } else if (ret == ESP_OK) {
                ret = rm_ret;
            }
        }
        if (ret == ESP_OK) {
            s_bus = NULL;
            ret = esp_board_periph_unref_handle(s_periph_name);
            s_periph_name = NULL;
        } else {
            ESP_LOGE(TAG, "Detach incomplete: %s", esp_err_to_name(ret));
        }
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_i2c_bus_get_handle(i2c_master_bus_handle_t *bus)
{
    if (bus == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *bus = __atomic_load_n(&s_bus, __ATOMIC_ACQUIRE);
    return (*bus != NULL) ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_metalio_i2c_bus_get_device(uint8_t addr, uint32_t scl_speed_hz, i2c_master_dev_handle_t *device)
{
    if ((device == NULL) || (addr > 0x7f)) {
        return ESP_ERR_INVALID_ARG;
    }
    *device = NULL;
    if (!esp_metalio_i2c_bus_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t ret = ESP_OK;
    const uint32_t scl_hz = (scl_speed_hz != 0) ? scl_speed_hz : s_default_scl_hz;
    int free_slot = -1;
    if (s_bus == NULL) {
        ret = ESP_ERR_INVALID_STATE;
        goto out;
    }
    for (int i = 0; i < DEVICE_SLOTS; ++i) {
        if ((s_devices[i].handle != NULL) && (s_devices[i].addr == addr)) {
            if ((scl_speed_hz != 0) && (s_devices[i].scl_hz != scl_hz)) {
                ret = ESP_ERR_INVALID_STATE;
            } else {
                *device = s_devices[i].handle;
            }
            goto out;
        }
        if ((s_devices[i].handle == NULL) && (free_slot < 0)) {
            free_slot = i;
        }
    }
    if (free_slot < 0) {
        ret = ESP_ERR_NO_MEM;
        goto out;
    }
    const i2c_device_config_t config = {
        .dev_addr_length = I2C_ADDR_BIT_LEN_7,
        .device_address = addr,
        .scl_speed_hz = scl_hz,
        .scl_wait_us = SCL_WAIT_US,
    };
    ret = i2c_master_bus_add_device(s_bus, &config, device);
    if (ret == ESP_OK) {
        s_devices[free_slot].addr = addr;
        s_devices[free_slot].scl_hz = scl_hz;
        s_devices[free_slot].handle = *device;
    }
out:
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_i2c_bus_probe(uint8_t addr, int timeout_ms)
{
    if (addr > 0x7f) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_metalio_i2c_bus_lock(timeout_ms)) {
        return ESP_ERR_TIMEOUT;
    }
    const esp_err_t ret = (s_bus != NULL) ? i2c_master_probe(s_bus, addr, timeout_ms) : ESP_ERR_INVALID_STATE;
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_i2c_bus_write_reg(uint8_t addr, uint8_t reg, const uint8_t *data, size_t len,
                                        int timeout_ms)
{
    if ((len != 0) && (data == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_metalio_i2c_bus_lock(timeout_ms)) {
        return ESP_ERR_TIMEOUT;
    }
    i2c_master_dev_handle_t device = NULL;
    esp_err_t ret = esp_metalio_i2c_bus_get_device(addr, 0, &device);
    if (ret == ESP_OK) {
        i2c_master_transmit_multi_buffer_info_t buffers[] = {
            {.write_buffer = &reg, .buffer_size = 1},
            {.write_buffer = (uint8_t *)data, .buffer_size = len},
        };
        ret = i2c_master_multi_buffer_transmit(device, buffers, (len != 0) ? 2 : 1, timeout_ms);
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_i2c_bus_read_reg(uint8_t addr, uint8_t reg, uint8_t *data, size_t len, bool stop,
                                       int timeout_ms)
{
    if ((data == NULL) || (len == 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!esp_metalio_i2c_bus_lock(timeout_ms)) {
        return ESP_ERR_TIMEOUT;
    }
    i2c_master_dev_handle_t device = NULL;
    esp_err_t ret = esp_metalio_i2c_bus_get_device(addr, 0, &device);
    if (ret == ESP_OK) {
        if (stop) {
            ret = i2c_master_transmit(device, &reg, 1, timeout_ms);
            if (ret == ESP_OK) {
                ret = i2c_master_receive(device, data, len, timeout_ms);
            }
        } else {
            ret = i2c_master_transmit_receive(device, &reg, 1, data, len, timeout_ms);
        }
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}
