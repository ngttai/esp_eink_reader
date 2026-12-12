/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * FT6336U (`touch` device). Written from the FocalTech register map; timing, G_MODE, coordinate mapping and the
 * cover virtual keys follow the stock firmware (metalio_touch.c, config.h, MIT) and the input-light spike.
 */
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/board_boot.h"
#include "brookesia/hal_metalio/board/i2c_bus.h"
#include "brookesia/hal_metalio/board/input_keys.h"
#include "brookesia/hal_metalio/board/input_touch.h"
#include "brookesia/hal_metalio/board/shared_pins.h"

static const char *TAG = "metalio_touch";

#define REG_GEST_ID      (0x01) /* 0x01 gesture, 0x02 status, 0x03..0x08 P1, 0x09..0x0E P2 */
#define REG_LIB_VER_H    (0xA1)
#define REG_CHIP_ID      (0xA3)
#define REG_G_MODE       (0xA4)
#define REG_FW_VER       (0xA6)
#define REG_VENDOR_ID    (0xA8)
#define CHIP_ID_FT6336U  (0x64)
#define FRAME_LEN        (14)
#define EVT_PRESS_DOWN   (0)
#define EVT_CONTACT      (2)
#define XFER_MS          (50)
#define SAMPLE_MS        (10)   /* while touched */
#define IDLE_MS          (100)  /* idle: check the INT level only */
#define IDLE_READ_EVERY  (10)   /* idle fallback read every 10 idle periods (1 s) */
#define NO_INT_POLL_MS   (20)
#define MAX_READ_FAILS   (5)
#define PROBE_TRIES      (3)
#define TASK_STACK       (3072)
#define TASK_PRIO        (5)

typedef struct {
    uint16_t x;
    uint16_t y;
    uint8_t id;
    uint8_t weight;
} raw_point_t;

static portMUX_TYPE s_create_mux = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t s_life_mutex_buf;
static SemaphoreHandle_t s_life_mutex;
static StaticSemaphore_t s_cb_mutex_buf;
static SemaphoreHandle_t s_cb_mutex;

static esp_metalio_touch_config_t s_cfg;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_wake;
static SemaphoreHandle_t s_task_done;
static bool s_isr_added;
static atomic_bool s_stop;
static atomic_int s_pause;
static atomic_int s_rotation;
static atomic_uint s_samples;
static atomic_uint s_read_errors;
static atomic_uint s_irqs;

/* Snapshot shared with readers. */
static portMUX_TYPE s_snap_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_metalio_touch_point_t s_snap[ESP_METALIO_TOUCH_MAX_POINTS];
static uint8_t s_snap_count;
/* Short press latch (stock s_replay_press / s_replay_release): a press released before any reader saw it is
 * delivered once (latched points), then the release. */
static esp_metalio_touch_point_t s_latched[ESP_METALIO_TOUCH_MAX_POINTS];
static uint8_t s_latched_count;
static bool s_seen;
static bool s_replay_press;
static bool s_replay_release;
static atomic_bool s_renotify; /* a replayed press was read: notify once more for its release */
static uint8_t s_raw_count;
static uint8_t s_max_td_status; /* under s_snap_mux */
static uint16_t s_raw_x;
static uint16_t s_raw_y;

static esp_metalio_touch_update_cb_t s_update_cb;
static void *s_update_ctx;

/* Task-only state. */
static esp_metalio_key_t s_vk = ESP_METALIO_KEY_NUM; /* pressed virtual key, NUM = none */
static bool s_suppress;                               /* press started on the cover strip: wait for release */
static uint32_t s_fails;

static void create_mutexes(void)
{
    if (s_life_mutex == NULL) {
        portENTER_CRITICAL(&s_create_mux);
        if (s_life_mutex == NULL) {
            s_life_mutex = xSemaphoreCreateMutexStatic(&s_life_mutex_buf);
            s_cb_mutex = xSemaphoreCreateMutexStatic(&s_cb_mutex_buf);
        }
        portEXIT_CRITICAL(&s_create_mux);
    }
}

static esp_err_t read_regs(uint8_t reg, uint8_t *buf, size_t len)
{
    return esp_metalio_i2c_bus_read_reg(s_cfg.i2c_addr, reg, buf, len, false, XFER_MS);
}

static esp_err_t write_reg(uint8_t reg, uint8_t value)
{
    return esp_metalio_i2c_bus_write_reg(s_cfg.i2c_addr, reg, &value, 1, XFER_MS);
}

static int int_level(void)
{
    return (s_cfg.int_gpio_num == GPIO_NUM_NC) ? -1 : gpio_get_level(s_cfg.int_gpio_num);
}

static void IRAM_ATTR on_int_isr(void *arg)
{
    (void)arg;
    atomic_fetch_add(&s_irqs, 1);
    SemaphoreHandle_t wake = s_wake;
    if (wake == NULL) {
        return;
    }
    BaseType_t woken = pdFALSE;
    (void)xSemaphoreGiveFromISR(wake, &woken);
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static int clamp(int value, int low, int high)
{
    return (value < low) ? low : ((value > high) ? high : value);
}

/* Stock map_to_logical(): the controller normally reports portrait; a report with x beyond the width is rotated. */
static esp_metalio_touch_point_t map_point(const raw_point_t *raw)
{
    const int w = s_cfg.width;
    const int h = s_cfg.height;
    int x = raw->x;
    int y = raw->y;
    if (raw->x >= w) {
        x = w - 1 - raw->y;
        y = raw->x;
    }
    x = clamp(x + s_cfg.offset_x, 0, w - 1);
    y = clamp(y + s_cfg.offset_y, 0, h - 1);
    int rx = x;
    int ry = y;
    switch ((esp_metalio_touch_rotation_t)atomic_load(&s_rotation)) {
    case ESP_METALIO_TOUCH_ROTATION_90:
        rx = h - 1 - y;
        ry = x;
        break;
    case ESP_METALIO_TOUCH_ROTATION_180:
        rx = w - 1 - x;
        ry = h - 1 - y;
        break;
    case ESP_METALIO_TOUCH_ROTATION_270:
        rx = y;
        ry = w - 1 - x;
        break;
    default:
        break;
    }
    return (esp_metalio_touch_point_t) {
        .x = (int16_t)rx, .y = (int16_t)ry, .weight = raw->weight, .track_id = raw->id,
    };
}

static bool on_cover_strip(const raw_point_t *raw)
{
    return (s_cfg.vk_y != 0) && (raw->y + s_cfg.vk_tolerance >= s_cfg.vk_y);
}

static esp_metalio_key_t hit_virtual_key(const raw_point_t *raw)
{
    if ((s_cfg.vk_y == 0) || (abs((int)raw->y - (int)s_cfg.vk_y) > s_cfg.vk_tolerance)) {
        return ESP_METALIO_KEY_NUM;
    }
    const struct {
        uint16_t x;
        esp_metalio_key_t key;
    } keys[] = {
        {s_cfg.vk_home_x, ESP_METALIO_KEY_VK_HOME},
        {s_cfg.vk_prev_x, ESP_METALIO_KEY_VK_PREV},
        {s_cfg.vk_next_x, ESP_METALIO_KEY_VK_NEXT},
    };
    for (size_t i = 0; i < sizeof(keys) / sizeof(keys[0]); ++i) {
        if (abs((int)raw->x - (int)keys[i].x) <= s_cfg.vk_tolerance) {
            return keys[i].key;
        }
    }
    ESP_LOGD(TAG, "cover touch outside the keys, raw=(%u,%u)", raw->x, raw->y);
    return ESP_METALIO_KEY_NUM;
}

static void set_virtual_key(esp_metalio_key_t key)
{
    if (key == s_vk) {
        return;
    }
    if (s_vk != ESP_METALIO_KEY_NUM) {
        esp_metalio_keys_inject_virtual(s_vk, false);
    }
    if (key != ESP_METALIO_KEY_NUM) {
        esp_metalio_keys_inject_virtual(key, true);
    }
    s_vk = key;
}

static void notify_update(void)
{
    xSemaphoreTake(s_cb_mutex, portMAX_DELAY);
    if (s_update_cb != NULL) {
        (void)s_update_cb(s_update_ctx);
    }
    xSemaphoreGive(s_cb_mutex);
}

/*
 * Publish the on-screen points; notify when they changed. `drop` (cover key, pause, bus failure, stop) also
 * discards a pending replay so no UI tap is invented.
 */
static void publish(const esp_metalio_touch_point_t *points, uint8_t count, bool drop)
{
    bool changed = false;
    portENTER_CRITICAL(&s_snap_mux);
    if (count != s_snap_count) {
        changed = true;
    }
    if (count > 0) {
        if (s_snap_count == 0) {
            s_seen = false; /* new press */
            s_replay_press = false;
            s_replay_release = false;
        }
        for (uint8_t i = 0; i < count; ++i) {
            s_latched[i] = points[i];
        }
        s_latched_count = count;
    } else if ((s_snap_count > 0) && !s_seen && !drop) {
        s_replay_press = true;
        s_replay_release = true;
    }
    if (drop) {
        s_replay_press = false;
        s_replay_release = false;
    }
    for (uint8_t i = 0; i < count; ++i) {
        if ((s_snap[i].x != points[i].x) || (s_snap[i].y != points[i].y) ||
                (s_snap[i].track_id != points[i].track_id)) {
            changed = true;
        }
        s_snap[i] = points[i];
    }
    s_snap_count = count;
    portEXIT_CRITICAL(&s_snap_mux);
    if (changed) {
        notify_update();
    }
}

static void drop_state(void)
{
    set_virtual_key(ESP_METALIO_KEY_NUM);
    s_suppress = false;
    publish(NULL, 0, true);
}

static void process(const uint8_t *frame)
{
    raw_point_t raw[ESP_METALIO_TOUCH_MAX_POINTS];
    uint8_t count = frame[1] & 0x0F;
    if (count > ESP_METALIO_TOUCH_MAX_POINTS) {
        count = 0; /* 0x0F after reset: invalid */
    }
    uint8_t valid = 0;
    for (uint8_t i = 0; i < count; ++i) {
        const uint8_t *p = &frame[2 + 6 * i];
        const uint8_t event = p[0] >> 6;
        if ((event != EVT_PRESS_DOWN) && (event != EVT_CONTACT)) {
            continue;
        }
        raw[valid++] = (raw_point_t) {
            .x = (uint16_t)(((p[0] & 0x0F) << 8) | p[1]),
            .y = (uint16_t)(((p[2] & 0x0F) << 8) | p[3]),
            .id = (uint8_t)(p[2] >> 4),
            .weight = p[4],
        };
    }
    portENTER_CRITICAL(&s_snap_mux);
    s_raw_count = valid;
    if (count > s_max_td_status) {
        s_max_td_status = count;
    }
    if (valid > 0) {
        s_raw_x = raw[0].x;
        s_raw_y = raw[0].y;
    }
    portEXIT_CRITICAL(&s_snap_mux);

    if (valid == 0) {
        set_virtual_key(ESP_METALIO_KEY_NUM);
        const bool drop = s_suppress;
        s_suppress = false;
        publish(NULL, 0, drop);
        return;
    }
    /* First finger on (or just left) the cover keys: never leak it into the UI; wait for release. */
    const esp_metalio_key_t key = hit_virtual_key(&raw[0]);
    if ((key != ESP_METALIO_KEY_NUM) || (s_vk != ESP_METALIO_KEY_NUM)) {
        set_virtual_key(key);
        s_suppress = true;
        publish(NULL, 0, true);
        return;
    }
    if (s_suppress) {
        return;
    }
    esp_metalio_touch_point_t points[ESP_METALIO_TOUCH_MAX_POINTS];
    uint8_t n = 0;
    for (uint8_t i = 0; i < valid; ++i) {
        if (on_cover_strip(&raw[i])) {
            if (i == 0) {
                s_suppress = true; /* press started on the strip between the keys */
                publish(NULL, 0, true);
                return;
            }
            continue; /* second finger resting on the strip */
        }
        points[n++] = map_point(&raw[i]);
    }
    publish(points, n, false);
}

static void touch_task(void *arg)
{
    (void)arg;
    uint32_t idle_periods = 0;
    while (!atomic_load(&s_stop)) {
        const bool active = (s_snap_count > 0) || (s_vk != ESP_METALIO_KEY_NUM) || s_suppress;
        TickType_t wait = pdMS_TO_TICKS(active ? SAMPLE_MS : IDLE_MS);
        if (s_cfg.int_gpio_num == GPIO_NUM_NC) {
            wait = pdMS_TO_TICKS(NO_INT_POLL_MS);
        }
        const bool woken = (xSemaphoreTake(s_wake, (wait > 0) ? wait : 1) == pdTRUE);
        if (atomic_load(&s_stop)) {
            break;
        }
        if (atomic_exchange(&s_renotify, false)) {
            notify_update(); /* the replayed press was read: let the reader fetch its release */
        }
        if (atomic_load(&s_pause) > 0) {
            if (active) {
                drop_state();
            }
            continue;
        }
        if (!active && !woken && (s_cfg.int_gpio_num != GPIO_NUM_NC) && (int_level() != 0)) {
            /* Idle with INT high: no touch. Read once a second anyway in case the INT line is broken. */
            if (++idle_periods < IDLE_READ_EVERY) {
                continue;
            }
        }
        idle_periods = 0;
        uint8_t frame[FRAME_LEN];
        esp_err_t ret = ESP_ERR_TIMEOUT;
        if (esp_metalio_i2c_bus_lock(XFER_MS)) {
            /* Recheck under the bus lock: esp_metalio_touch_pause(true) takes the lock after raising s_pause, so
             * no read starts after it returns (stock ft_read). */
            if (atomic_load(&s_pause) > 0) {
                esp_metalio_i2c_bus_unlock();
                continue;
            }
            ret = read_regs(REG_GEST_ID, frame, sizeof(frame));
            esp_metalio_i2c_bus_unlock();
        }
        if (ret != ESP_OK) {
            const unsigned errors = atomic_fetch_add(&s_read_errors, 1);
            if ((errors % 100) == 0) {
                ESP_LOGW(TAG, "read failed: %s (%u)", esp_err_to_name(ret), errors + 1);
            }
            if (++s_fails == MAX_READ_FAILS) {
                drop_state(); /* chip reset behind us or bus failure: never keep a stale press */
            }
            continue;
        }
        s_fails = 0;
        atomic_fetch_add(&s_samples, 1);
        process(frame);
    }
    drop_state();
    xSemaphoreGive(s_task_done);
    vTaskDelete(NULL);
}

static esp_err_t probe(esp_metalio_touch_chip_info_t *info)
{
    esp_err_t ret = ESP_FAIL;
    for (int i = 0; (i < PROBE_TRIES) && (ret != ESP_OK); ++i) {
        if (i > 0) {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        ret = esp_metalio_touch_read_chip_info(info);
    }
    return ret;
}

static void cleanup(void)
{
    if (s_isr_added) {
        (void)gpio_isr_handler_remove(s_cfg.int_gpio_num);
        gpio_set_intr_type(s_cfg.int_gpio_num, GPIO_INTR_DISABLE);
        s_isr_added = false;
    }
    if (s_task != NULL) {
        atomic_store(&s_stop, true);
        xSemaphoreGive(s_wake);
        (void)xSemaphoreTake(s_task_done, portMAX_DELAY); /* never free what the task may still use */
        s_task = NULL;
    }
    if (s_wake != NULL) {
        vSemaphoreDelete(s_wake);
        s_wake = NULL;
    }
    if (s_task_done != NULL) {
        vSemaphoreDelete(s_task_done);
        s_task_done = NULL;
    }
}

esp_err_t esp_metalio_touch_init(const esp_metalio_touch_config_t *config, void **device_handle)
{
    ESP_RETURN_ON_FALSE((config != NULL) && (device_handle != NULL), ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    ESP_RETURN_ON_FALSE((config->width > 0) && (config->height > 0) &&
                        (config->rotation < ESP_METALIO_TOUCH_ROTATION_NUM), ESP_ERR_INVALID_ARG, TAG,
                        "invalid geometry");
    ESP_RETURN_ON_FALSE((config->int_gpio_num == GPIO_NUM_NC) || GPIO_IS_VALID_GPIO(config->int_gpio_num),
                        ESP_ERR_INVALID_ARG, TAG, "invalid INT GPIO");
    create_mutexes();
    xSemaphoreTake(s_life_mutex, portMAX_DELAY);
    if (s_task != NULL) {
        xSemaphoreGive(s_life_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    s_cfg = *config;
    atomic_store(&s_rotation, (int)config->rotation);
    atomic_store(&s_stop, false);
    atomic_store(&s_pause, 0);
    s_vk = ESP_METALIO_KEY_NUM;
    s_suppress = false;
    s_fails = 0;
    atomic_store(&s_renotify, false);
    portENTER_CRITICAL(&s_snap_mux);
    s_snap_count = 0;
    s_latched_count = 0;
    s_seen = false;
    s_replay_press = false;
    s_replay_release = false;
    s_raw_count = 0;
    s_max_td_status = 0;
    portEXIT_CRITICAL(&s_snap_mux);

    esp_err_t ret = ESP_OK;
    s_wake = xSemaphoreCreateBinary();
    s_task_done = xSemaphoreCreateBinary();
    ESP_GOTO_ON_FALSE((s_wake != NULL) && (s_task_done != NULL), ESP_ERR_NO_MEM, err, TAG, "no memory");

    if (s_cfg.int_gpio_num != GPIO_NUM_NC) {
        const gpio_config_t io = {
            .pin_bit_mask = 1ULL << s_cfg.int_gpio_num,
            .mode = GPIO_MODE_INPUT,
            .pull_up_en = GPIO_PULLUP_ENABLE,
            .pull_down_en = GPIO_PULLDOWN_DISABLE,
            .intr_type = GPIO_INTR_NEGEDGE,
        };
        ESP_GOTO_ON_ERROR(gpio_config(&io), err, TAG, "INT GPIO%d", s_cfg.int_gpio_num);
    }

    /* Stock order: reset (Trst >= 5 ms, then >= 300 ms before I2C), then probe. Without the initial reset, a
     * controller that does not answer gets one reset. */
    esp_metalio_touch_chip_info_t info = {0};
    if (s_cfg.reset_on_init) {
        ret = esp_metalio_board_pulse_shared_reset();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "shared reset: %s", esp_err_to_name(ret));
        }
    }
    ret = probe(&info);
    if ((ret != ESP_OK) && !s_cfg.reset_on_init) {
        ESP_LOGW(TAG, "no answer (%s), pulsing the shared reset", esp_err_to_name(ret));
        if (esp_metalio_board_pulse_shared_reset() == ESP_OK) {
            ret = probe(&info);
        }
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "FT6336U @0x%02X not answering (%s), INT=%d", s_cfg.i2c_addr, esp_err_to_name(ret),
                 int_level());
        ret = ESP_ERR_NOT_FOUND;
        goto err;
    }
    /* G_MODE 0: INT stays low while touched; the task samples until release. */
    ret = write_reg(REG_G_MODE, 0x00);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "G_MODE write: %s", esp_err_to_name(ret));
        ret = ESP_OK;
    }
    if (info.chip_id != CHIP_ID_FT6336U) {
        ESP_LOGW(TAG, "chip id 0x%02X, expected 0x%02X (FT6336U); continuing", info.chip_id, CHIP_ID_FT6336U);
    }

    ESP_GOTO_ON_FALSE(xTaskCreate(touch_task, "metalio_touch", TASK_STACK, NULL, TASK_PRIO, &s_task) == pdPASS,
                      ESP_ERR_NO_MEM, err, TAG, "task");
    if (s_cfg.int_gpio_num != GPIO_NUM_NC) {
        ret = esp_metalio_board_gpio_isr_service_ensure();
        if (ret == ESP_OK) {
            ret = gpio_isr_handler_add(s_cfg.int_gpio_num, on_int_isr, NULL);
        }
        if (ret == ESP_OK) {
            s_isr_added = true;
        } else {
            /* The idle fallback read still catches touches, one second late. */
            ESP_LOGW(TAG, "INT ISR unavailable (%s)", esp_err_to_name(ret));
            gpio_set_intr_type(s_cfg.int_gpio_num, GPIO_INTR_DISABLE);
            ret = ESP_OK;
        }
        if (int_level() == 0) {
            xSemaphoreGive(s_wake); /* already touched: do not wait for an edge */
        }
    }
    ESP_LOGI(TAG, "FT6336U @0x%02X ready: chip=0x%02X fw=0x%02X vendor=0x%02X lib=0x%04X INT=GPIO%d level=%d "
             "rotation=%d", s_cfg.i2c_addr, info.chip_id, info.fw_ver, info.vendor_id, info.lib_ver,
             s_cfg.int_gpio_num, int_level(), (int)s_cfg.rotation * 90);
    *device_handle = &s_cfg;
    xSemaphoreGive(s_life_mutex);
    return ESP_OK;

err:
    cleanup();
    xSemaphoreGive(s_life_mutex);
    return ret;
}

esp_err_t esp_metalio_touch_deinit(void *device_handle)
{
    ESP_RETURN_ON_FALSE(device_handle == &s_cfg, ESP_ERR_INVALID_ARG, TAG, "invalid handle");
    create_mutexes();
    xSemaphoreTake(s_life_mutex, portMAX_DELAY);
    const bool initialized = (s_task != NULL);
    if (initialized) {
        cleanup();
    }
    xSemaphoreGive(s_life_mutex);
    return initialized ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_metalio_touch_get_points(esp_metalio_touch_point_t *points, uint8_t max, uint8_t *count)
{
    ESP_RETURN_ON_FALSE((count != NULL) && ((points != NULL) || (max == 0)), ESP_ERR_INVALID_ARG, TAG,
                        "invalid argument");
    bool replayed = false;
    uint8_t n = 0;
    portENTER_CRITICAL(&s_snap_mux);
    if (s_replay_press) {
        /* Short press released before anyone read it: deliver it once, the release on the next read. */
        s_replay_press = false;
        replayed = true;
        n = (s_latched_count < max) ? s_latched_count : max;
        for (uint8_t i = 0; i < n; ++i) {
            points[i] = s_latched[i];
        }
    } else if (s_snap_count > 0) {
        s_seen = true;
        n = (s_snap_count < max) ? s_snap_count : max;
        for (uint8_t i = 0; i < n; ++i) {
            points[i] = s_snap[i];
        }
    } else {
        s_replay_release = false;
    }
    portEXIT_CRITICAL(&s_snap_mux);
    if (replayed) {
        atomic_store(&s_renotify, true);
    }
    *count = n;
    return ESP_OK;
}

esp_err_t esp_metalio_touch_set_update_callback(esp_metalio_touch_update_cb_t cb, void *user_ctx)
{
    create_mutexes();
    ESP_RETURN_ON_FALSE((s_task == NULL) || (xTaskGetCurrentTaskHandle() != s_task), ESP_ERR_INVALID_STATE, TAG,
                        "called from the touch task");
    xSemaphoreTake(s_cb_mutex, portMAX_DELAY); /* waits for a running call */
    s_update_cb = cb;
    s_update_ctx = user_ctx;
    xSemaphoreGive(s_cb_mutex);
    return ESP_OK;
}

esp_err_t esp_metalio_touch_set_rotation(esp_metalio_touch_rotation_t rotation)
{
    ESP_RETURN_ON_FALSE(rotation < ESP_METALIO_TOUCH_ROTATION_NUM, ESP_ERR_INVALID_ARG, TAG, "invalid rotation");
    atomic_store(&s_rotation, (int)rotation);
    return ESP_OK;
}

esp_err_t esp_metalio_touch_get_geometry(esp_metalio_touch_rotation_t *rotation, uint16_t *width, uint16_t *height)
{
    const esp_metalio_touch_rotation_t r = (esp_metalio_touch_rotation_t)atomic_load(&s_rotation);
    const bool landscape = (r == ESP_METALIO_TOUCH_ROTATION_90) || (r == ESP_METALIO_TOUCH_ROTATION_270);
    if (rotation != NULL) {
        *rotation = r;
    }
    if (width != NULL) {
        *width = landscape ? s_cfg.height : s_cfg.width;
    }
    if (height != NULL) {
        *height = landscape ? s_cfg.width : s_cfg.height;
    }
    return ESP_OK;
}

esp_err_t esp_metalio_touch_read_chip_info(esp_metalio_touch_chip_info_t *info)
{
    ESP_RETURN_ON_FALSE(info != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    ESP_RETURN_ON_FALSE(s_cfg.i2c_addr != 0, ESP_ERR_INVALID_STATE, TAG, "not configured");
    uint8_t lib[2] = {0};
    esp_metalio_touch_chip_info_t out = {0};
    esp_err_t ret = read_regs(REG_CHIP_ID, &out.chip_id, 1);
    if (ret == ESP_OK) {
        ret = read_regs(REG_FW_VER, &out.fw_ver, 1);
    }
    if (ret == ESP_OK) {
        ret = read_regs(REG_VENDOR_ID, &out.vendor_id, 1);
    }
    if (ret == ESP_OK) {
        ret = read_regs(REG_LIB_VER_H, lib, sizeof(lib));
    }
    if (ret == ESP_OK) {
        ret = read_regs(REG_G_MODE, &out.g_mode, 1);
    }
    out.lib_ver = (uint16_t)((lib[0] << 8) | lib[1]);
    *info = out;
    return ret;
}

esp_err_t esp_metalio_touch_get_stats(esp_metalio_touch_stats_t *stats)
{
    ESP_RETURN_ON_FALSE(stats != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    esp_metalio_touch_stats_t out = {
        .samples = atomic_load(&s_samples),
        .read_errors = atomic_load(&s_read_errors),
        .irqs = atomic_load(&s_irqs),
        .int_level = int_level(),
    };
    portENTER_CRITICAL(&s_snap_mux);
    out.raw_count = s_raw_count;
    out.raw_x = s_raw_x;
    out.raw_y = s_raw_y;
    out.max_td_status = s_max_td_status;
    portEXIT_CRITICAL(&s_snap_mux);
    *stats = out;
    return ESP_OK;
}

esp_err_t esp_metalio_touch_pause(bool pause)
{
    if (pause) {
        atomic_fetch_add(&s_pause, 1);
        /* Barrier: wait for a read already holding the bus (the task rechecks s_pause under the lock). */
        if (esp_metalio_i2c_bus_lock(-1)) {
            esp_metalio_i2c_bus_unlock();
        }
    } else if (atomic_fetch_sub(&s_pause, 1) <= 0) {
        atomic_fetch_add(&s_pause, 1); /* unbalanced resume: undo */
        return ESP_ERR_INVALID_STATE;
    }
    create_mutexes();
    xSemaphoreTake(s_life_mutex, portMAX_DELAY);
    if (s_wake != NULL) {
        xSemaphoreGive(s_wake); /* drop the state now / sample right away */
    }
    xSemaphoreGive(s_life_mutex);
    return ESP_OK;
}
