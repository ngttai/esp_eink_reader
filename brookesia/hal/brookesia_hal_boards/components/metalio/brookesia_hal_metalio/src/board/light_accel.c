/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * SC7A20H accelerometer (LIS2DH12 register map). Register values, address order and the INT1 release sequence
 * follow the stock firmware common/sensor/sc7a20h.cc and periph/metalio_accel.cc; orientation thresholds follow
 * book_reader_orient.cc (Metalio-E-INK4-Plus v2.0.83, MIT), rewritten.
 */
#include <stdlib.h>
#include "driver/gpio.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/light_accel.h"
#include "io_expander_private.h"

static const char *TAG = "metalio_accel";

#define REG_WHO_AM_I (0x0F)
#define REG_CTRL1    (0x20)
#define REG_CTRL2    (0x21)
#define REG_CTRL3    (0x22)
#define REG_CTRL4    (0x23)
#define REG_CTRL5    (0x24)
#define REG_CTRL6    (0x25)
#define REG_OUT_X_L  (0x28)
#define REG_AOI1_CFG (0x30)
#define REG_AOI1_SRC (0x31)
#define REG_AOI1_THS (0x32)
#define REG_AOI1_DUR (0x33)
#define AUTO_INC     (0x80)

#define CTRL1_25HZ_XYZ  (0x37) /* The reader polls every 50 ms: 25 Hz is enough (stock: 100 Hz, 0x57) */
#define CTRL1_1HZ_OFF   (0x10) /* No power-down: it can clamp the shared INT (stock) */
#define CTRL2_HPIS1     (0x01) /* AOI1 on high-pass data: gravity does not trigger it */
#define CTRL3_I1_AOI1   (0x40)
#define CTRL4_BDU_HR_2G (0x88)
#define CTRL5_LIR_INT1  (0x08) /* Latched until AOI1_SRC is read */
#define CTRL6_OD_LOW    (0x03) /* INT1 open drain, active low (wired-AND with the TCA9555 INT) */
#define AOI1_CFG_OR_XYZ_HIGH (0x2A)
#define AOI1_SRC_IA     (0x40)
#define AOI1_MG_PER_LSB (16)   /* +-2 g */

#define XFER_TIMEOUT_MS (50)
#define MOTION_TASK_STACK (3072)
#define MOTION_TASK_PRIORITY (5)

/* Core with ESP_METALIO_IO_EXPANDER_INT_ON_LINE calls subscribers also for an SC7A20H-only INT (changed == 0):
 * no GPIO2 polling needed. Older core: poll the line level every ESP_METALIO_ACCEL_INT_POLL_MS. */
#if defined(ESP_METALIO_IO_EXPANDER_INT_ON_LINE)
#define MOTION_POLL_LINE (0)
#else
#define MOTION_POLL_LINE (1)
#endif

typedef struct {
    bool initialized;
    bool sampling;
    uint8_t addr;
    uint8_t who_am_i;
    esp_metalio_accel_config_t config;
} accel_t;

static accel_t s_accel;
static StaticSemaphore_t s_mutex_storage;
static SemaphoreHandle_t s_mutex;
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;

/* Motion interrupt. Fields read by the INT subscriber and the task are written only while they are stopped. */
static TaskHandle_t s_motion_task;
static SemaphoreHandle_t s_motion_exit;
static volatile bool s_motion_stop;
static esp_metalio_accel_motion_cb_t s_motion_cb;
static void *s_motion_ctx;
static uint8_t s_motion_addr;
static gpio_num_t s_int_gpio = GPIO_NUM_NC;
static void *s_motion_tca;
static uint16_t s_motion_threshold_mg;

static void lock(void)
{
    portENTER_CRITICAL(&s_init_mux);
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateMutexStatic(&s_mutex_storage);
    }
    portEXIT_CRITICAL(&s_init_mux);
    xSemaphoreTake(s_mutex, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s_mutex);
}

static esp_err_t wr(uint8_t addr, uint8_t reg, uint8_t value)
{
    return esp_metalio_i2c_bus_write_reg(addr, reg, &value, 1, XFER_TIMEOUT_MS);
}

static esp_err_t rd(uint8_t addr, uint8_t reg, uint8_t *data, size_t len)
{
    /* Repeated start, as the stock power_i2c_write_read(). */
    return esp_metalio_i2c_bus_read_reg(addr, reg, data, len, false, XFER_TIMEOUT_MS);
}

/* Keep the first error, run every step (stock WriteSilenceRegs ignores errors). */
static void keep_first(esp_err_t *ret, esp_err_t step)
{
    if (*ret == ESP_OK) {
        *ret = step;
    }
}

/* AOI1 and INT1 off, latch cleared, sampling off, INT1 push-pull idle (stock WriteSilenceRegs order). */
static esp_err_t silence(uint8_t addr)
{
    esp_err_t ret = ESP_OK;
    uint8_t src = 0;
    keep_first(&ret, wr(addr, REG_AOI1_CFG, 0x00));
    keep_first(&ret, wr(addr, REG_CTRL3, 0x00));
    keep_first(&ret, wr(addr, REG_CTRL5, 0x00));
    keep_first(&ret, rd(addr, REG_AOI1_SRC, &src, 1));
    keep_first(&ret, wr(addr, REG_CTRL1, CTRL1_1HZ_OFF));
    keep_first(&ret, wr(addr, REG_CTRL6, 0x00));
    return ret;
}

static esp_err_t start_sampling(uint8_t addr)
{
    esp_err_t ret = wr(addr, REG_CTRL4, CTRL4_BDU_HR_2G);
    if (ret == ESP_OK) {
        ret = wr(addr, REG_CTRL1, CTRL1_25HZ_XYZ);
    }
    return ret;
}

esp_err_t esp_metalio_accel_init(const esp_metalio_accel_config_t *config, void **device_handle)
{
    if ((config == NULL) || (device_handle == NULL) || (config->i2c_addr == 0) || (config->i2c_addr > 0x7f) ||
            (config->i2c_addr_alt > 0x7f)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (esp_metalio_io_expander_get_instance() == NULL) {
        return ESP_ERR_INVALID_STATE; /* Bus attached by io_expander: depends_on: [io_expander] */
    }
    lock();
    if (s_accel.initialized) {
        const bool same = (s_accel.config.i2c_addr == config->i2c_addr) &&
                          (s_accel.config.i2c_addr_alt == config->i2c_addr_alt);
        unlock();
        if (!same) {
            return ESP_ERR_INVALID_STATE;
        }
        *device_handle = &s_accel;
        return ESP_OK;
    }
    const uint8_t addrs[2] = {config->i2c_addr, config->i2c_addr_alt};
    uint8_t addr = 0;
    for (int i = 0; i < 2; ++i) {
        if ((addrs[i] != 0) && (esp_metalio_i2c_bus_probe(addrs[i], XFER_TIMEOUT_MS) == ESP_OK)) {
            addr = addrs[i];
            break;
        }
    }
    if (addr == 0) {
        unlock();
        ESP_LOGW(TAG, "SC7A20H not found @0x%02x/0x%02x", config->i2c_addr, config->i2c_addr_alt);
        return ESP_ERR_NOT_FOUND;
    }
    uint8_t who = 0;
    esp_err_t ret = rd(addr, REG_WHO_AM_I, &who, 1);
    if (ret == ESP_OK) {
        /* INT1 stays released (core silenced it at boot); make sure, then sample. */
        ret = silence(addr);
    }
    if (ret == ESP_OK) {
        ret = start_sampling(addr);
    }
    if (ret == ESP_OK) {
        s_accel.config = *config;
        s_accel.addr = addr;
        s_accel.who_am_i = who;
        s_accel.sampling = true;
        s_accel.initialized = true;
    }
    unlock();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "SC7A20H @0x%02x setup failed: %s", addr, esp_err_to_name(ret));
        return ret;
    }
    const bool known = (who == 0x11) || (who == 0x33) || (who == 0x32) || (who == 0x44);
    ESP_LOGI(TAG, "SC7A20H @0x%02x WHO_AM_I=0x%02x%s", addr, who, known ? "" : " (unknown, best effort)");
    *device_handle = &s_accel;
    return ESP_OK;
}

esp_err_t esp_metalio_accel_deinit(void *device_handle)
{
    if (device_handle != &s_accel) {
        return ESP_ERR_INVALID_ARG;
    }
    const esp_err_t ret = esp_metalio_accel_release_int_line();
    lock();
    s_accel.initialized = false;
    s_accel.sampling = false;
    unlock();
    if (ret != ESP_OK) {
        /* Board Manager must still drop the device: a bus error here is not fatal. */
        ESP_LOGW(TAG, "deinit: INT1 release failed: %s", esp_err_to_name(ret));
    }
    return ESP_OK;
}

esp_err_t esp_metalio_accel_get_id(uint8_t *addr, uint8_t *who_am_i)
{
    lock();
    const bool ok = s_accel.initialized;
    if (addr != NULL) {
        *addr = s_accel.addr;
    }
    if (who_am_i != NULL) {
        *who_am_i = s_accel.who_am_i;
    }
    unlock();
    return ok ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_metalio_accel_set_sampling(bool enable)
{
    lock();
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    if (s_accel.initialized) {
        ret = enable ? start_sampling(s_accel.addr) : wr(s_accel.addr, REG_CTRL1, CTRL1_1HZ_OFF);
        if (ret == ESP_OK) {
            s_accel.sampling = enable;
        }
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_accel_read_mg(int16_t *x, int16_t *y, int16_t *z)
{
    lock();
    esp_err_t ret = ESP_ERR_INVALID_STATE;
    uint8_t buf[6] = {0};
    if (s_accel.initialized && s_accel.sampling) {
        ret = rd(s_accel.addr, REG_OUT_X_L | AUTO_INC, buf, sizeof(buf));
    }
    unlock();
    if (ret != ESP_OK) {
        return ret;
    }
    /* 12-bit left-justified, 1 mg/LSB in HR +-2 g. */
    const int16_t rx = (int16_t)(((uint16_t)buf[1] << 8) | buf[0]);
    const int16_t ry = (int16_t)(((uint16_t)buf[3] << 8) | buf[2]);
    const int16_t rz = (int16_t)(((uint16_t)buf[5] << 8) | buf[4]);
    if (x != NULL) {
        *x = (int16_t)(rx / 16);
    }
    if (y != NULL) {
        *y = (int16_t)(ry / 16);
    }
    if (z != NULL) {
        *z = (int16_t)(rz / 16);
    }
    return ESP_OK;
}

esp_metalio_accel_orient_t esp_metalio_accel_orient_from_mg(int16_t x, int16_t y, int16_t z)
{
    const int ax = abs(x);
    const int ay = abs(y);
    const int az = abs(z);
    const int th = ESP_METALIO_ACCEL_ORIENT_THRESHOLD_MG;
    const int dom = ESP_METALIO_ACCEL_ORIENT_DOMINANCE_MG;
    /* X/Y as the stock reader (no Z condition); flat only when neither X nor Y dominates. */
    if ((ay >= th) && (ay >= ax + dom)) {
        return (y > 0) ? ESP_METALIO_ACCEL_ORIENT_LANDSCAPE_LEFT : ESP_METALIO_ACCEL_ORIENT_LANDSCAPE_RIGHT;
    }
    if ((ax >= th) && (ax >= ay + dom)) {
        return (x > 0) ? ESP_METALIO_ACCEL_ORIENT_PORTRAIT : ESP_METALIO_ACCEL_ORIENT_PORTRAIT_INV;
    }
    if ((az >= th) && (az >= ax + dom) && (az >= ay + dom)) {
        return ESP_METALIO_ACCEL_ORIENT_FLAT;
    }
    return ESP_METALIO_ACCEL_ORIENT_UNKNOWN;
}

esp_err_t esp_metalio_accel_get_orientation(esp_metalio_accel_orient_t *orient, int16_t *x, int16_t *y, int16_t *z)
{
    if (orient == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    int16_t sx = 0;
    int16_t sy = 0;
    int16_t sz = 0;
    const esp_err_t ret = esp_metalio_accel_read_mg(&sx, &sy, &sz);
    if (ret != ESP_OK) {
        return ret;
    }
    *orient = esp_metalio_accel_orient_from_mg(sx, sy, sz);
    if (x != NULL) {
        *x = sx;
    }
    if (y != NULL) {
        *y = sy;
    }
    if (z != NULL) {
        *z = sz;
    }
    return ESP_OK;
}

const char *esp_metalio_accel_orient_name(esp_metalio_accel_orient_t orient)
{
    switch (orient) {
    case ESP_METALIO_ACCEL_ORIENT_PORTRAIT:
        return "portrait";
    case ESP_METALIO_ACCEL_ORIENT_PORTRAIT_INV:
        return "portrait_inv";
    case ESP_METALIO_ACCEL_ORIENT_LANDSCAPE_LEFT:
        return "land_left";
    case ESP_METALIO_ACCEL_ORIENT_LANDSCAPE_RIGHT:
        return "land_right";
    case ESP_METALIO_ACCEL_ORIENT_FLAT:
        return "flat";
    default:
        return "unknown";
    }
}

/* io_expander INT task: only wake the accel task (no I2C here, no module mutex). */
static void int_subscriber(uint16_t levels, uint16_t changed, void *user_ctx)
{
    (void)levels;
    (void)changed;
    (void)user_ctx;
    TaskHandle_t task = s_motion_task;
    if (task != NULL) {
        xTaskNotifyGive(task);
    }
}

static void motion_task(void *arg)
{
    (void)arg;
    while (!s_motion_stop) {
#if MOTION_POLL_LINE
        const uint32_t notified = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(ESP_METALIO_ACCEL_INT_POLL_MS));
        if (s_motion_stop) {
            break;
        }
        /* Read only (the core INT task skips subscribers when no TCA pin changed). */
        const bool line_low = (s_int_gpio != GPIO_NUM_NC) && (gpio_get_level(s_int_gpio) == 0);
#else
        const uint32_t notified = ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        if (s_motion_stop) {
            break;
        }
        const bool line_low = false;
#endif
        if ((notified == 0) && !line_low) {
            continue;
        }
        uint8_t src = 0;
        /* Reading AOI1_SRC clears the latch and releases INT1. */
        if (rd(s_motion_addr, REG_AOI1_SRC, &src, 1) != ESP_OK) {
            continue;
        }
        if ((src & AOI1_SRC_IA) && (s_motion_cb != NULL)) {
            s_motion_cb(src, s_motion_ctx);
        }
        if (line_low) {
            /* Line held by the TCA9555 (pending change for the core INT task) or released now: no busy loop. */
            vTaskDelay(pdMS_TO_TICKS(10));
        }
    }
    xSemaphoreGive(s_motion_exit);
    vTaskDelete(NULL);
}

/* Called with the module mutex held. */
static void stop_motion_locked(void)
{
    if (s_motion_task == NULL) {
        return;
    }
    (void)esp_metalio_io_expander_remove_int_callback(s_motion_tca, int_subscriber, NULL);
    s_motion_stop = true;
    xTaskNotifyGive(s_motion_task);
    (void)xSemaphoreTake(s_motion_exit, portMAX_DELAY);
    s_motion_task = NULL;
    s_motion_cb = NULL;
    s_motion_ctx = NULL;
}

esp_err_t esp_metalio_accel_enable_motion_int(uint16_t threshold_mg, esp_metalio_accel_motion_cb_t cb, void *user_ctx)
{
    void *tca = esp_metalio_io_expander_get_instance();
    lock();
    if (!s_accel.initialized || (s_motion_task != NULL) || (tca == NULL)) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    esp_metalio_io_expander_state_t state = {0};
    esp_err_t ret = esp_metalio_io_expander_get_state(tca, &state);
    if ((ret == ESP_OK) && (s_motion_exit == NULL)) {
        s_motion_exit = xSemaphoreCreateBinary();
        ret = (s_motion_exit != NULL) ? ESP_OK : ESP_ERR_NO_MEM;
    }
    if (ret != ESP_OK) {
        unlock();
        return ret;
    }
    s_motion_tca = tca;
    s_int_gpio = state.int_gpio_num;
    s_motion_addr = s_accel.addr;
    s_motion_cb = cb;
    s_motion_ctx = user_ctx;
    s_motion_threshold_mg = threshold_mg;
    s_motion_stop = false;
    if (xTaskCreate(motion_task, "accel_int", MOTION_TASK_STACK, NULL, MOTION_TASK_PRIORITY, &s_motion_task) != pdPASS) {
        s_motion_task = NULL;
        unlock();
        return ESP_ERR_NO_MEM;
    }
    /* Subscribe before INT1 is enabled, so a latched event is always seen. */
#if MOTION_POLL_LINE
    ret = esp_metalio_io_expander_add_int_callback(tca, int_subscriber, NULL);
#else
    ret = esp_metalio_io_expander_add_int_callback_ex(tca, int_subscriber, NULL, ESP_METALIO_IO_EXPANDER_INT_ON_LINE);
#endif
    uint32_t ths = threshold_mg / AOI1_MG_PER_LSB;
    ths = (ths < 1) ? 1 : ((ths > 0x7f) ? 0x7f : ths);
    if (ret == ESP_OK) {
        /* Output stage first (open drain, active low), routing to INT1 last. */
        uint8_t src = 0;
        keep_first(&ret, wr(s_accel.addr, REG_CTRL6, CTRL6_OD_LOW));
        keep_first(&ret, wr(s_accel.addr, REG_CTRL2, CTRL2_HPIS1));
        keep_first(&ret, wr(s_accel.addr, REG_CTRL5, CTRL5_LIR_INT1));
        keep_first(&ret, wr(s_accel.addr, REG_AOI1_THS, (uint8_t)ths));
        keep_first(&ret, wr(s_accel.addr, REG_AOI1_DUR, 0x00));
        keep_first(&ret, wr(s_accel.addr, REG_AOI1_CFG, AOI1_CFG_OR_XYZ_HIGH));
        keep_first(&ret, start_sampling(s_accel.addr));
        keep_first(&ret, rd(s_accel.addr, REG_AOI1_SRC, &src, 1));
        keep_first(&ret, wr(s_accel.addr, REG_CTRL3, CTRL3_I1_AOI1));
    }
    if (ret != ESP_OK) {
        stop_motion_locked();
        (void)silence(s_accel.addr);
        if (s_accel.sampling) {
            (void)start_sampling(s_accel.addr);
        }
        unlock();
        ESP_LOGE(TAG, "motion INT setup failed: %s", esp_err_to_name(ret));
        return ret;
    }
    s_accel.sampling = true;
    unlock();
    ESP_LOGI(TAG, "motion INT on: threshold %u mg (THS=0x%02x), INT GPIO%d", (unsigned)(ths * AOI1_MG_PER_LSB),
             (unsigned)ths, (int)s_int_gpio);
    return ESP_OK;
}

esp_err_t esp_metalio_accel_disable_motion_int(void)
{
    lock();
    if (!s_accel.initialized || (s_motion_task == NULL)) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    /* INT1 off first, then unsubscribe; the silence sequence also stops sampling: restart it if it was on. */
    esp_err_t ret = silence(s_accel.addr);
    stop_motion_locked();
    if (s_accel.sampling) {
        keep_first(&ret, start_sampling(s_accel.addr));
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_accel_get_run_state(esp_metalio_accel_run_state_t *state)
{
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *state = (esp_metalio_accel_run_state_t) {
        0
    };
    lock();
    const bool ok = s_accel.initialized;
    if (ok) {
        state->sampling = s_accel.sampling;
        state->motion_int = (s_motion_task != NULL);
        state->threshold_mg = s_motion_threshold_mg;
        state->cb = s_motion_cb;
        state->user_ctx = s_motion_ctx;
    }
    unlock();
    return ok ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_metalio_accel_release_int_line(void)
{
    if (esp_metalio_io_expander_get_instance() == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    esp_err_t ret = ESP_OK;
    if (s_accel.initialized) {
        ret = silence(s_accel.addr);
        stop_motion_locked();
        s_accel.sampling = false;
        unlock();
        ESP_LOGI(TAG, "INT1 released @0x%02x: %s", s_accel.addr, esp_err_to_name(ret));
        return ret;
    }
    /* Not initialized: probe the board addresses (stock SilenceSharedInt). */
    const uint8_t addrs[2] = {0x19, 0x18};
    ret = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < 2; ++i) {
        if (esp_metalio_i2c_bus_probe(addrs[i], XFER_TIMEOUT_MS) == ESP_OK) {
            ret = silence(addrs[i]);
            ESP_LOGI(TAG, "INT1 released @0x%02x (not initialized): %s", addrs[i], esp_err_to_name(ret));
            break;
        }
    }
    unlock();
    return ret;
}
