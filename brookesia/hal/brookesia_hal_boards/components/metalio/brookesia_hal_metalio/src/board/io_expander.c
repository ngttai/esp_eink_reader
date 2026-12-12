/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * TCA9555 driver for the Board Manager `io_expander` device. Register map from the TI TCA9555 datasheet;
 * register access style (pointer write + STOP before reads) follows the stock firmware pca9555 driver
 * (Metalio-E-INK4-Plus v2.0.83, MIT).
 */
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_sleep.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/board_boot.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "i2c_bus_private.h"
#include "io_expander_private.h"

static const char *TAG = "metalio_io_expander";

#define REG_INPUT     (0x00)
#define REG_OUTPUT    (0x02)
#define REG_DIRECTION (0x06)
#define XFER_TIMEOUT_MS (50)
#define LOCK_TIMEOUT_MS (100)
#define INT_CALLBACK_SLOTS (8)
#define INT_TASK_STACK (4096)
#define INT_TASK_PRIORITY (10)
#define INT_STUCK_POLL_MIN_MS (50)   /* First poll period while the shared line stays low */
#define INT_STUCK_POLL_MAX_MS (1000) /* Poll period doubles up to this */
#define INT_STUCK_RETRIES (2)
/* SC7A20H registers (stock sc7a20h.cc WriteSilenceRegs) */
#define ACCEL_REG_CTRL1    (0x20)
#define ACCEL_REG_CTRL3    (0x22)
#define ACCEL_REG_CTRL5    (0x24)
#define ACCEL_REG_CTRL6    (0x25)
#define ACCEL_REG_AOI1_CFG (0x30)
#define ACCEL_REG_AOI1_SRC (0x31)

typedef struct {
    esp_metalio_io_expander_int_cb_t cb;
    void *ctx;
    bool initial_pending; /* Call once with the current levels and changed = 0xFFFF */
    uint32_t flags;       /* ESP_METALIO_IO_EXPANDER_INT_* */
} int_subscriber_t;

typedef struct {
    bool initialized;
    esp_metalio_io_expander_config_t config;
    uint16_t output;
    uint16_t direction;
    uint8_t output_valid;    /* Bit per port: latch confirmed by the last write */
    uint8_t direction_valid; /* Bit per port */
} io_expander_t;

static io_expander_t s_dev;
/* Defaults are applied once per boot: a later re-init must not overwrite pins set by features. */
static bool s_defaults_applied;

/* INT line: the ISR only notifies the task; subscribers run in the task, under s_sub_mutex (recursive, so a
 * callback may add or remove subscribers). */
static StaticSemaphore_t s_sub_mutex_storage;
static SemaphoreHandle_t s_sub_mutex;
static int_subscriber_t s_subscribers[INT_CALLBACK_SLOTS];
static TaskHandle_t s_int_task;
static volatile bool s_int_stop;
static StaticSemaphore_t s_int_exit_storage;
static SemaphoreHandle_t s_int_exit;    /* Given by the INT task right before it deletes itself */
static StaticSemaphore_t s_wake_mutex_storage;
static SemaphoreHandle_t s_wake_mutex; /* enable_wakeup / enable_deep_wakeup */
static gpio_num_t s_int_gpio = GPIO_NUM_NC;
/* Input levels: s_int_last is what the subscribers were last told; s_cache is the latest value read from the
 * chip by anyone. Any read releases the TCA9555 INT, so a read by another task records the level and every pin
 * that toggled since the last report (s_pending_toggle), then notifies the INT task. All under s_cache_mux;
 * cache updates happen with the I2C bus lock held, in read order (s_read_seq). */
static portMUX_TYPE s_cache_mux = portMUX_INITIALIZER_UNLOCKED;
static uint16_t s_int_last;
static bool s_int_last_valid;
static uint16_t s_cache;
static uint16_t s_cache_valid;    /* Bit per pin */
static uint16_t s_pending_toggle; /* Pins that changed in reads since the last report */
static uint32_t s_read_seq;       /* Incremented under the bus lock for every input read */
static uint32_t s_cache_seq;      /* Sequence of the read stored in s_cache */
static bool s_notify_enabled;     /* INT task running and accepting notifications */
static bool s_wakeup_enabled;
static bool s_deep_wakeup_enabled;

static bool is_handle(void *device_handle)
{
    return (device_handle == &s_dev) && s_dev.initialized;
}

static uint8_t port_byte(uint16_t value, int port)
{
    return (uint8_t)(value >> (8 * port));
}

/* Called with the bus lock held. Writes one or both ports of a register pair in one transaction. */
static esp_err_t write_pair_locked(uint8_t reg, uint16_t value, uint8_t ports)
{
    const uint8_t data[2] = {port_byte(value, 0), port_byte(value, 1)};
    if (ports == 0x3) {
        return esp_metalio_i2c_bus_write_reg(s_dev.config.i2c_addr, reg, data, 2, XFER_TIMEOUT_MS);
    }
    const int port = (ports == 0x2) ? 1 : 0;
    return esp_metalio_i2c_bus_write_reg(s_dev.config.i2c_addr, (uint8_t)(reg + port), &data[port], 1,
                                         XFER_TIMEOUT_MS);
}

/* Ports touched by mask whose shadow changes (or is not confirmed). */
static uint8_t ports_to_write(uint16_t mask, uint16_t old_value, uint16_t new_value, uint8_t valid)
{
    uint8_t ports = 0;
    for (int port = 0; port < 2; ++port) {
        if (port_byte(mask, port) == 0) {
            continue;
        }
        if (!(valid & (1U << port)) || (port_byte(old_value, port) != port_byte(new_value, port))) {
            ports |= (uint8_t)(1U << port);
        }
    }
    return ports;
}

static esp_err_t update_locked(uint8_t reg, uint16_t *shadow, uint8_t *valid, uint16_t mask, uint16_t value)
{
    const uint16_t next = (uint16_t)((*shadow & ~mask) | (value & mask));
    const uint8_t ports = ports_to_write(mask, *shadow, next, *valid);
    *shadow = next;
    if (ports == 0) {
        return ESP_OK;
    }
    const esp_err_t ret = write_pair_locked(reg, next, ports);
    if (ret == ESP_OK) {
        *valid |= ports;
    } else {
        *valid &= (uint8_t)~ports;
    }
    return ret;
}

static esp_err_t read_pair_locked(uint8_t reg, uint16_t *value)
{
    uint8_t data[2] = {0};
    const esp_err_t ret = esp_metalio_i2c_bus_read_reg(s_dev.config.i2c_addr, reg, data, 2, true, XFER_TIMEOUT_MS);
    if (ret == ESP_OK) {
        *value = (uint16_t)(data[0] | (data[1] << 8));
    }
    return ret;
}

static esp_err_t probe_with_recovery(void)
{
    esp_err_t ret = esp_metalio_i2c_bus_probe(s_dev.config.i2c_addr, XFER_TIMEOUT_MS);
    if (ret == ESP_OK) {
        return ESP_OK;
    }
    /* A half-powered slave may hold SDA low after a reset: clock the bus free and retry once. This runs only at
     * init, before the devices that depend on io_expander use the bus. */
    i2c_master_bus_handle_t bus = NULL;
    if (esp_metalio_i2c_bus_get_handle(&bus) == ESP_OK) {
        ESP_LOGW(TAG, "No ACK at 0x%02x (%s), resetting the bus", s_dev.config.i2c_addr, esp_err_to_name(ret));
        (void)i2c_master_bus_reset(bus);
        ret = esp_metalio_i2c_bus_probe(s_dev.config.i2c_addr, XFER_TIMEOUT_MS);
    }
    return ret;
}

static void IRAM_ATTR int_isr(void *arg)
{
    (void)arg;
    BaseType_t woken = pdFALSE;
    if (s_int_task != NULL) {
        vTaskNotifyGiveFromISR(s_int_task, &woken);
    }
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

/* Record levels read from the chip (`mask` pins) by read number `seq`; called with the bus lock held. Wakes the
 * INT task when something was not reported yet. */
static void cache_update(uint16_t mask, uint16_t value, uint32_t seq, bool notify)
{
    TaskHandle_t wake = NULL;
    portENTER_CRITICAL(&s_cache_mux);
    /* Output pins read back their latch: their changes are not input events. s_dev.direction (1 = input) is
     * written under the bus lock, which every caller holds. */
    const uint16_t inputs = s_dev.direction;
    if ((int32_t)(seq - s_cache_seq) > 0) {
        s_pending_toggle |= (uint16_t)((s_cache ^ value) & mask & s_cache_valid & inputs);
        s_cache = (uint16_t)((s_cache & ~mask) | (value & mask));
        s_cache_valid |= mask;
        s_cache_seq = seq;
    }
    if (notify && s_notify_enabled && s_int_last_valid &&
            ((((s_cache ^ s_int_last) | s_pending_toggle) & mask & inputs) != 0)) {
        wake = s_int_task; /* Captured inside the critical section: teardown clears s_notify_enabled first */
    }
    portEXIT_CRITICAL(&s_cache_mux);
    if (wake != NULL) {
        xTaskNotifyGive(wake);
    }
}

static void cache_reset(void)
{
    portENTER_CRITICAL(&s_cache_mux);
    s_int_last_valid = false;
    s_cache_valid = 0;
    s_pending_toggle = 0;
    portEXIT_CRITICAL(&s_cache_mux);
}

static void sub_lock(void)
{
    xSemaphoreTakeRecursive(s_sub_mutex, portMAX_DELAY);
}

static void sub_unlock(void)
{
    xSemaphoreGiveRecursive(s_sub_mutex);
}

/* Read both ports (releases INT) and run the subscribers. Called from the INT task only. `line_event`: the INT
 * line was low when this cycle started (ON_LINE subscribers are called even without a TCA change).
 * Returns DISPATCH_READ_FAILED (bus busy or I2C error) or DISPATCH_PENDING (something still unreported). */
typedef enum {
    DISPATCH_DONE,
    DISPATCH_PENDING,
    DISPATCH_READ_FAILED,
} dispatch_result_t;

static dispatch_result_t int_dispatch(bool line_event)
{
    uint16_t levels = 0;
    if (!esp_metalio_i2c_bus_lock(LOCK_TIMEOUT_MS)) {
        return DISPATCH_READ_FAILED;
    }
    const esp_err_t ret = s_dev.initialized ? read_pair_locked(REG_INPUT, &levels) : ESP_ERR_INVALID_STATE;
    if (ret != ESP_OK) {
        esp_metalio_i2c_bus_unlock();
        return DISPATCH_READ_FAILED;
    }
    /* Compare with what the subscribers were last told, not with the last chip read: another task's read may
     * already have released INT for this change. A pin that changed twice (short press) keeps its level but
     * is in s_pending_toggle. */
    cache_update(0xFFFF, levels, ++s_read_seq, false);
    portENTER_CRITICAL(&s_cache_mux);
    const uint16_t changed = s_int_last_valid ?
                             (uint16_t)(((levels ^ s_int_last) | s_pending_toggle) & s_dev.direction) : 0xFFFF;
    s_pending_toggle = 0;
    s_int_last = levels;
    s_int_last_valid = true;
    portEXIT_CRITICAL(&s_cache_mux);
    esp_metalio_i2c_bus_unlock();
    sub_lock();
    for (int i = 0; i < INT_CALLBACK_SLOTS; ++i) {
        int_subscriber_t *sub = &s_subscribers[i];
        if (sub->cb == NULL) {
            continue;
        }
        const uint16_t sub_changed = sub->initial_pending ? 0xFFFF : changed;
        sub->initial_pending = false;
        if ((sub_changed != 0) || (line_event && (sub->flags & ESP_METALIO_IO_EXPANDER_INT_ON_LINE))) {
            sub->cb(levels, sub_changed, sub->ctx);
        }
    }
    sub_unlock();
    /* A read by another task during the callbacks may have recorded something new. */
    portENTER_CRITICAL(&s_cache_mux);
    const bool pending = (((s_cache ^ s_int_last) | s_pending_toggle) & s_dev.direction) != 0;
    portEXIT_CRITICAL(&s_cache_mux);
    return pending ? DISPATCH_PENDING : DISPATCH_DONE;
}

static void int_task(void *arg)
{
    (void)arg;
    TickType_t wait = portMAX_DELAY;
    uint32_t poll_ms = INT_STUCK_POLL_MIN_MS;
    uint32_t fail_ms = INT_STUCK_POLL_MIN_MS; /* Backoff while reads fail (expander unpowered, bus stuck) */
    bool warned = false;
    bool fail_warned = false;
    while (!s_int_stop) {
        (void)ulTaskNotifyTake(pdTRUE, wait);
        if (s_int_stop) {
            break;
        }
        /* One line event per cycle (edge, or poll period while the line stays low). */
        const bool line_low = (s_int_gpio != GPIO_NUM_NC) && (gpio_get_level(s_int_gpio) == 0);
        dispatch_result_t result = int_dispatch(line_low);
        /* An edge can be missed while the line is already low: re-read until it is released. */
        int retries = 0;
        while ((s_int_gpio != GPIO_NUM_NC) && (gpio_get_level(s_int_gpio) == 0) && (retries < INT_STUCK_RETRIES)) {
            result = int_dispatch(false);
            ++retries;
        }
        if (result == DISPATCH_READ_FAILED) {
            /* Reads fail: back off (50 ms doubling to 1 s) so a dead expander does not hold the bus or keep the
             * chip awake. */
            if (!fail_warned) {
                ESP_LOGW(TAG, "INT read failed: retrying with backoff");
                fail_warned = true;
            }
            wait = pdMS_TO_TICKS(fail_ms);
            fail_ms = (fail_ms * 2 > INT_STUCK_POLL_MAX_MS) ? INT_STUCK_POLL_MAX_MS : fail_ms * 2;
            continue;
        }
        fail_ms = INT_STUCK_POLL_MIN_MS;
        fail_warned = false;
        if ((s_int_gpio != GPIO_NUM_NC) && (gpio_get_level(s_int_gpio) == 0)) {
            /* Still low: another source (SC7A20H INT1) holds the line. Poll with a growing period so TCA changes
             * are still seen, without loading the bus. */
            if (!warned) {
                ESP_LOGW(TAG, "INT GPIO%d stays low (not the TCA9555): polling", (int)s_int_gpio);
                warned = true;
            }
            wait = pdMS_TO_TICKS(poll_ms);
            poll_ms = (poll_ms * 2 > INT_STUCK_POLL_MAX_MS) ? INT_STUCK_POLL_MAX_MS : poll_ms * 2;
        } else if (result == DISPATCH_PENDING) {
            /* A change is still unreported while the line is already high: no edge will come, retry soon. */
            wait = pdMS_TO_TICKS(INT_STUCK_POLL_MIN_MS);
        } else {
            wait = portMAX_DELAY;
            poll_ms = INT_STUCK_POLL_MIN_MS;
            warned = false;
        }
    }
    xSemaphoreGive(s_int_exit);
    vTaskDelete(NULL);
}

/* Release the shared INT line from the SC7A20H at boot (stock Sc7a20h::SilenceSharedInt); the light feature
 * configures the accelerometer again later. Called with the bus lock held. */
static void silence_accel_int(void)
{
    const uint8_t addrs[2] = {s_dev.config.accel_i2c_addr, s_dev.config.accel_i2c_addr_alt};
    for (int i = 0; i < 2; ++i) {
        const uint8_t addr = addrs[i];
        if ((addr == 0) || (addr > 0x7f) || (esp_metalio_i2c_bus_probe(addr, XFER_TIMEOUT_MS) != ESP_OK)) {
            continue;
        }
        const uint8_t zero = 0x00;
        const uint8_t odr_1hz_xyz_off = 0x10; /* No power-down: it can clamp the shared INT */
        uint8_t src = 0;
        /* Like WriteSilenceRegs: write the whole sequence, in this order, even if one access fails; report the
         * first error. */
        esp_err_t ret = ESP_OK;
        esp_err_t step = esp_metalio_i2c_bus_write_reg(addr, ACCEL_REG_AOI1_CFG, &zero, 1, XFER_TIMEOUT_MS);
        ret = (ret == ESP_OK) ? step : ret;
        step = esp_metalio_i2c_bus_write_reg(addr, ACCEL_REG_CTRL3, &zero, 1, XFER_TIMEOUT_MS);
        ret = (ret == ESP_OK) ? step : ret;
        step = esp_metalio_i2c_bus_write_reg(addr, ACCEL_REG_CTRL5, &zero, 1, XFER_TIMEOUT_MS);
        ret = (ret == ESP_OK) ? step : ret;
        step = esp_metalio_i2c_bus_read_reg(addr, ACCEL_REG_AOI1_SRC, &src, 1, true, XFER_TIMEOUT_MS);
        ret = (ret == ESP_OK) ? step : ret;
        step = esp_metalio_i2c_bus_write_reg(addr, ACCEL_REG_CTRL1, &odr_1hz_xyz_off, 1, XFER_TIMEOUT_MS);
        ret = (ret == ESP_OK) ? step : ret;
        step = esp_metalio_i2c_bus_write_reg(addr, ACCEL_REG_CTRL6, &zero, 1, XFER_TIMEOUT_MS);
        ret = (ret == ESP_OK) ? step : ret;
        ESP_LOGI(TAG, "SC7A20H @0x%02x INT1 released: %s", addr, esp_err_to_name(ret));
        return;
    }
}

/* The INT line is open drain (TCA9555 and SC7A20H INT1 wired together): input with pull-up, falling edge. */
static esp_err_t int_setup(gpio_num_t pin)
{
    if ((pin < 0) || !GPIO_IS_VALID_GPIO(pin)) {
        return ESP_OK; /* No INT line configured. */
    }
    s_int_stop = false;

    if (xTaskCreate(int_task, "tca_int", INT_TASK_STACK, NULL, INT_TASK_PRIORITY, &s_int_task) != pdPASS) {
        s_int_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    const gpio_config_t config = {
        .pin_bit_mask = 1ULL << pin,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };
    esp_err_t ret = gpio_config(&config);
    if (ret == ESP_OK) {
        ret = esp_metalio_board_gpio_isr_service_ensure();
    }
    if (ret == ESP_OK) {
        ret = gpio_isr_handler_add(pin, int_isr, NULL);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "INT GPIO%d setup failed: %s", (int)pin, esp_err_to_name(ret));
        return ret;
    }
    s_int_gpio = pin;
    portENTER_CRITICAL(&s_cache_mux);
    s_notify_enabled = true;
    portEXIT_CRITICAL(&s_cache_mux);
    /* ISR attached first, then the initial read (in the task), so no change is lost. */
    xTaskNotifyGive(s_int_task);
    return ESP_OK;
}

static void int_teardown(void)
{
    /* No more notifications from readers: cache updates run with the bus lock held, so taking it here closes
     * the window between a reader's check and its notify. */
    /* The INT task never holds the bus lock while calling subscribers, and the lock is recursive: wait for it. */
    const bool bus_locked = esp_metalio_i2c_bus_lock(-1);
    if (!bus_locked) {
        ESP_LOGE(TAG, "Teardown: bus lock unavailable");
    }
    portENTER_CRITICAL(&s_cache_mux);
    s_notify_enabled = false;
    portEXIT_CRITICAL(&s_cache_mux);
    if (bus_locked) {
        esp_metalio_i2c_bus_unlock();
    }
    if (s_int_gpio != GPIO_NUM_NC) {
        (void)gpio_isr_handler_remove(s_int_gpio);
        (void)gpio_intr_disable(s_int_gpio);
        s_int_gpio = GPIO_NUM_NC;
    }
    if (s_int_task != NULL) {
        s_int_stop = true;
        xTaskNotifyGive(s_int_task);
        /* Wait for the task to really leave its loop (it may be inside a subscriber callback). */
        xSemaphoreTake(s_int_exit, portMAX_DELAY);
        s_int_task = NULL;
    }
    sub_lock();
    memset(s_subscribers, 0, sizeof(s_subscribers));
    sub_unlock();
    s_wakeup_enabled = false;
    cache_reset();
}

static esp_err_t enter(void *device_handle);

void *esp_metalio_io_expander_get_instance(void)
{
    return s_dev.initialized ? &s_dev : NULL;
}

esp_err_t esp_metalio_io_expander_init(const esp_metalio_io_expander_config_t *config, void **device_handle)
{
    if ((config == NULL) || (device_handle == NULL) || (config->peripheral_name == NULL) ||
            (config->i2c_addr > 0x7f) || ((config->output_mask & config->input_mask) != 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    *device_handle = NULL;
    if (s_dev.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_sub_mutex == NULL) {
        s_sub_mutex = xSemaphoreCreateRecursiveMutexStatic(&s_sub_mutex_storage);
        s_int_exit = xSemaphoreCreateBinaryStatic(&s_int_exit_storage);
        s_wake_mutex = xSemaphoreCreateMutexStatic(&s_wake_mutex_storage);
    }

    esp_err_t ret = esp_metalio_i2c_bus_attach(config->peripheral_name, config->frequency_hz);
    if (ret != ESP_OK) {
        return ret;
    }
    if (!esp_metalio_i2c_bus_lock(1000)) {
        (void)esp_metalio_i2c_bus_detach();
        return ESP_ERR_TIMEOUT;
    }
    memset(&s_dev, 0, sizeof(s_dev));
    s_dev.config = *config;
    cache_reset();

    uint16_t output = 0xffff;
    uint16_t direction = 0xffff;
    ret = probe_with_recovery();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "TCA9555 not found at 0x%02x: %s", config->i2c_addr, esp_err_to_name(ret));
        ret = ESP_ERR_NOT_FOUND;
        goto fail;
    }
    /* The chip keeps its registers across an ESP reset: start from the current values. */
    ret = read_pair_locked(REG_OUTPUT, &output);
    if (ret == ESP_OK) {
        ret = read_pair_locked(REG_DIRECTION, &direction);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Read registers failed: %s", esp_err_to_name(ret));
        goto fail;
    }
    s_dev.output = output;
    s_dev.direction = direction;
    s_dev.output_valid = 0x3;
    s_dev.direction_valid = 0x3;
    if (!s_defaults_applied) {
        /* Latch first, then direction: a pin switched to output never drives a stale level. */
        ret = update_locked(REG_OUTPUT, &s_dev.output, &s_dev.output_valid, config->output_mask,
                            config->output_levels);
        if (ret == ESP_OK) {
            ret = update_locked(REG_DIRECTION, &s_dev.direction, &s_dev.direction_valid,
                                config->output_mask | config->input_mask, config->input_mask);
        }
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "Apply defaults failed: %s", esp_err_to_name(ret));
            goto fail;
        }
        /* Also once per boot: after that the light feature owns the accelerometer configuration. */
        silence_accel_int();
        s_defaults_applied = true;
    }
    s_dev.initialized = true;
    esp_metalio_i2c_bus_unlock();
    ret = int_setup(config->int_gpio_num);
    if (ret != ESP_OK) {
        (void)esp_metalio_i2c_bus_lock(1000);
        goto fail;
    }
    ESP_LOGI(TAG, "TCA9555 @0x%02x ready: out 0x%04x -> 0x%04x, dir 0x%04x -> 0x%04x, INT GPIO%d",
             config->i2c_addr, output, s_dev.output, direction, s_dev.direction, (int)config->int_gpio_num);
    *device_handle = &s_dev;
    return ESP_OK;

fail:
    esp_metalio_i2c_bus_unlock();
    int_teardown();
    memset(&s_dev, 0, sizeof(s_dev));
    (void)esp_metalio_i2c_bus_detach();
    return ret;
}

esp_err_t esp_metalio_io_expander_deinit(void *device_handle)
{
    if (!is_handle(device_handle)) {
        return ESP_ERR_INVALID_ARG;
    }
    int_teardown();
    if (!esp_metalio_i2c_bus_lock(1000)) {
        return ESP_ERR_TIMEOUT;
    }
    memset(&s_dev, 0, sizeof(s_dev));
    esp_metalio_i2c_bus_unlock();
    return esp_metalio_i2c_bus_detach();
}

esp_err_t esp_metalio_io_expander_add_int_callback(void *device_handle, esp_metalio_io_expander_int_cb_t cb,
                                                   void *user_ctx)
{
    return esp_metalio_io_expander_add_int_callback_ex(device_handle, cb, user_ctx, 0);
}

esp_err_t esp_metalio_io_expander_add_int_callback_ex(void *device_handle, esp_metalio_io_expander_int_cb_t cb,
                                                      void *user_ctx, uint32_t flags)
{
    if ((cb == NULL) || ((flags & ~(uint32_t)ESP_METALIO_IO_EXPANDER_INT_ON_LINE) != 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!is_handle(device_handle) || (s_int_task == NULL)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_ERR_NO_MEM;
    sub_lock();
    for (int i = 0; i < INT_CALLBACK_SLOTS; ++i) {
        if ((s_subscribers[i].cb == cb) && (s_subscribers[i].ctx == user_ctx)) {
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
    }
    for (int i = 0; (ret == ESP_ERR_NO_MEM) && (i < INT_CALLBACK_SLOTS); ++i) {
        if (s_subscribers[i].cb == NULL) {
            s_subscribers[i] = (int_subscriber_t) {
                .cb = cb, .ctx = user_ctx, .initial_pending = true, .flags = flags
            };
            ret = ESP_OK;
        }
    }
    sub_unlock();
    if (ret == ESP_OK) {
        xTaskNotifyGive(s_int_task); /* The task delivers the current levels to the new subscriber. */
    }
    return ret;
}

esp_err_t esp_metalio_io_expander_remove_int_callback(void *device_handle, esp_metalio_io_expander_int_cb_t cb,
                                                      void *user_ctx)
{
    if (!is_handle(device_handle)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    sub_lock();
    for (int i = 0; i < INT_CALLBACK_SLOTS; ++i) {
        if ((s_subscribers[i].cb == cb) && (s_subscribers[i].ctx == user_ctx)) {
            memset(&s_subscribers[i], 0, sizeof(s_subscribers[i]));
            ret = ESP_OK;
            break;
        }
    }
    sub_unlock();
    return ret;
}

esp_err_t esp_metalio_io_expander_int_line_level(void *device_handle, int *level)
{
    if (level == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!is_handle(device_handle) || (s_int_gpio == GPIO_NUM_NC)) {
        return ESP_ERR_INVALID_STATE;
    }
    *level = gpio_get_level(s_int_gpio); /* Read only: no I2C access, INT not released */
    return ESP_OK;
}

esp_err_t esp_metalio_io_expander_enable_wakeup(void *device_handle, bool enable)
{
    if (!is_handle(device_handle) || (s_int_gpio == GPIO_NUM_NC)) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_wake_mutex, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (enable && !s_wakeup_enabled) {
        /* Level wake-up replaces the edge interrupt type: keep the ISR quiet while armed. */
        ret = gpio_intr_disable(s_int_gpio);
        if (ret == ESP_OK) {
            ret = gpio_wakeup_enable(s_int_gpio, GPIO_INTR_LOW_LEVEL);
        }
        if (ret == ESP_OK) {
            ret = esp_sleep_enable_gpio_wakeup();
        }
        s_wakeup_enabled = (ret == ESP_OK);
    } else if (!enable && s_wakeup_enabled) {
        ret = gpio_wakeup_disable(s_int_gpio);
        if (ret == ESP_OK) {
            ret = gpio_set_intr_type(s_int_gpio, GPIO_INTR_NEGEDGE);
        }
        if (ret == ESP_OK) {
            ret = gpio_intr_enable(s_int_gpio);
        }
        s_wakeup_enabled = false;
        xTaskNotifyGive(s_int_task); /* Re-read: changes during sleep produced no edge. */
    }
    xSemaphoreGive(s_wake_mutex);
    return ret;
}

esp_err_t esp_metalio_io_expander_enable_deep_wakeup(void *device_handle, bool enable)
{
    if (!is_handle(device_handle) || (s_int_gpio == GPIO_NUM_NC)) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!esp_sleep_is_valid_wakeup_gpio(s_int_gpio)) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    xSemaphoreTake(s_wake_mutex, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    const uint64_t mask = 1ULL << s_int_gpio;
    if (enable) {
        /* Stock power_hw.cc EnableGpio2Wake(): EXT1 ANY_LOW on GPIO2, nothing else (the stock firmware sets no
         * extra RTC pull; to be confirmed on hardware that the line stays high in deep sleep). */
        ret = esp_sleep_enable_ext1_wakeup_io(mask, ESP_EXT1_WAKEUP_ANY_LOW);
        s_deep_wakeup_enabled = (ret == ESP_OK);
    } else if (s_deep_wakeup_enabled) {
        ret = esp_sleep_disable_ext1_wakeup_io(mask);
        s_deep_wakeup_enabled = false;
    }
    xSemaphoreGive(s_wake_mutex);
    return ret;
}

/* Lock and validate; on success the caller must unlock. */
static esp_err_t enter(void *device_handle)
{
    if (!esp_metalio_i2c_bus_lock(LOCK_TIMEOUT_MS)) {
        return ESP_ERR_TIMEOUT;
    }
    if (!is_handle(device_handle)) {
        esp_metalio_i2c_bus_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    return ESP_OK;
}

esp_err_t esp_metalio_io_expander_read_inputs(void *device_handle, uint16_t *levels)
{
    if (levels == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = enter(device_handle);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = read_pair_locked(REG_INPUT, levels);
    if (ret == ESP_OK) {
        cache_update(0xFFFF, *levels, ++s_read_seq, true);
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_io_expander_get_cached_inputs(void *device_handle, uint16_t *levels)
{
    if (levels == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!is_handle(device_handle)) {
        return ESP_ERR_INVALID_STATE;
    }
    portENTER_CRITICAL(&s_cache_mux);
    const bool valid = (s_cache_valid == 0xFFFF);
    *levels = s_cache;
    portEXIT_CRITICAL(&s_cache_mux);
    return valid ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_metalio_io_expander_read_port(void *device_handle, uint8_t port, uint8_t *levels)
{
    if ((levels == NULL) || (port > 1)) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = enter(device_handle);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = esp_metalio_i2c_bus_read_reg(s_dev.config.i2c_addr, (uint8_t)(REG_INPUT + port), levels, 1, true,
                                       XFER_TIMEOUT_MS);
    if (ret == ESP_OK) {
        cache_update((uint16_t)(0xFF << (8 * port)), (uint16_t)(*levels << (8 * port)), ++s_read_seq, true);
    }
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_io_expander_get_level(void *device_handle, uint8_t pin, bool *level)
{
    if ((level == NULL) || (pin >= ESP_METALIO_IO_EXPANDER_PIN_NUM)) {
        return ESP_ERR_INVALID_ARG;
    }
    uint8_t value = 0;
    const esp_err_t ret = esp_metalio_io_expander_read_port(device_handle, pin >> 3, &value);
    if (ret == ESP_OK) {
        *level = (value & (1U << (pin & 7))) != 0;
    }
    return ret;
}

esp_err_t esp_metalio_io_expander_write_outputs(void *device_handle, uint16_t mask, uint16_t levels)
{
    esp_err_t ret = enter(device_handle);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = update_locked(REG_OUTPUT, &s_dev.output, &s_dev.output_valid, mask, levels);
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_io_expander_set_level(void *device_handle, uint8_t pin, bool level)
{
    if (pin >= ESP_METALIO_IO_EXPANDER_PIN_NUM) {
        return ESP_ERR_INVALID_ARG;
    }
    const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(pin);
    return esp_metalio_io_expander_write_outputs(device_handle, bit, level ? bit : 0);
}

esp_err_t esp_metalio_io_expander_set_direction(void *device_handle, uint16_t mask, uint16_t input_bits)
{
    esp_err_t ret = enter(device_handle);
    if (ret != ESP_OK) {
        return ret;
    }
    ret = update_locked(REG_DIRECTION, &s_dev.direction, &s_dev.direction_valid, mask, input_bits);
    esp_metalio_i2c_bus_unlock();
    return ret;
}

esp_err_t esp_metalio_io_expander_get_state(void *device_handle, esp_metalio_io_expander_state_t *state)
{
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    esp_err_t ret = enter(device_handle);
    if (ret != ESP_OK) {
        return ret;
    }
    *state = (esp_metalio_io_expander_state_t) {
        .i2c_addr = s_dev.config.i2c_addr,
        .int_gpio_num = s_dev.config.int_gpio_num,
        .output = s_dev.output,
        .direction = s_dev.direction,
        .output_valid = (s_dev.output_valid == 0x3),
    };
    esp_metalio_i2c_bus_unlock();
    return ESP_OK;
}
