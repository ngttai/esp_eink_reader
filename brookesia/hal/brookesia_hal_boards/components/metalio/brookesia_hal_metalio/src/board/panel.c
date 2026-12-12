/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/panel.h"
#include "io_expander_private.h"

typedef struct {
    esp_metalio_panel_guard_cb_t begin;
    esp_metalio_panel_guard_cb_t end;
    void *ctx;
} guard_t;

static StaticSemaphore_t s_mutex_storage;
static SemaphoreHandle_t s_mutex;        /* ops and VCOM */
static StaticSemaphore_t s_guard_mutex_storage;
static SemaphoreHandle_t s_guard_mutex;  /* guard list; held from run(true) to run(false) */
static portMUX_TYPE s_init_mux = portMUX_INITIALIZER_UNLOCKED;
static const char *TAG = "metalio_panel";
static esp_metalio_panel_ops_t s_ops;
static bool s_ops_set;
static int s_vcom_mv;                    /* 0: never set */
static guard_t s_guards[ESP_METALIO_PANEL_GUARD_MAX];
static bool s_p07_masked; /* P07 masked by prepare_sleep */
static bool s_spare_masked; /* P06/P15 masked by prepare_sleep */
static bool s_park_in_progress; /* register_ops is handing the parked state over to the driver */
static esp_metalio_panel_ops_t s_blocked_ops; /* Ops used by block_refresh(true), for the matching unblock */
static StaticSemaphore_t s_block_sem_storage;
static SemaphoreHandle_t s_block_sem;     /* One blocker at a time */
static TaskHandle_t s_block_owner;        /* Task that holds the block (it holds the driver lock) */

#define BLOCK_WAIT_MS (10000)

/* Without a panel driver: still mask P07 (PWR_GOOD) as a low output so it cannot raise INT during sleep
 * (stock ioexp_mask_for_sleep()); resume returns it to input and reads port 0 to release INT. */
static esp_err_t mask_p07(bool mask)
{
    void *tca = esp_metalio_io_expander_get_instance();
    if (tca == NULL) {
        return ESP_OK; /* No expander: nothing to mask */
    }
    const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P07);
    esp_err_t ret;
    if (mask) {
        ret = esp_metalio_io_expander_write_outputs(tca, bit, 0);
        if (ret == ESP_OK) {
            ret = esp_metalio_io_expander_set_direction(tca, bit, 0);
        }
    } else {
        ret = esp_metalio_io_expander_set_direction(tca, bit, bit);
        uint8_t port0 = 0;
        if (ret == ESP_OK) {
            ret = esp_metalio_io_expander_read_port(tca, 0, &port0);
        }
    }
    return ret;
}

/* P06 and P15 have no owner (not connected to a feature). Stock ioexp_mask_for_sleep() drives every TCA pin it
 * does not need as an input to a low output for sleep (epd_board_metalio_eink4_plus.c v2.0.83, MIT), and
 * ioexp_restore_keys() turns them back to inputs: same here, latch 0 first, then output. */
#define SPARE_MASK (ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P06) | \
                    ESP_METALIO_IO_EXPANDER_BIT(ESP_METALIO_IO_EXPANDER_P15))

/* Called with s_mutex held (io_expander only, never the driver). */
static void mask_spare_locked(bool mask)
{
    void *tca = esp_metalio_io_expander_get_instance();
    if ((tca == NULL) || (mask == s_spare_masked)) {
        return;
    }
    esp_err_t ret;
    if (mask) {
        ret = esp_metalio_io_expander_write_outputs(tca, SPARE_MASK, 0);
        if (ret == ESP_OK) {
            ret = esp_metalio_io_expander_set_direction(tca, SPARE_MASK, 0);
        }
        /* A failed direction write may still have switched one port: resume puts both back to input. */
        s_spare_masked = true;
    } else {
        ret = esp_metalio_io_expander_set_direction(tca, SPARE_MASK, SPARE_MASK);
        s_spare_masked = (ret != ESP_OK);
    }
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "P06/P15 %s: %s", mask ? "mask" : "unmask", esp_err_to_name(ret));
    }
}

static void init_mutexes(void)
{
    portENTER_CRITICAL(&s_init_mux);
    if (s_mutex == NULL) {
        s_mutex = xSemaphoreCreateRecursiveMutexStatic(&s_mutex_storage);
        s_block_sem = xSemaphoreCreateBinaryStatic(&s_block_sem_storage);
        xSemaphoreGive(s_block_sem);
        s_guard_mutex = xSemaphoreCreateRecursiveMutexStatic(&s_guard_mutex_storage);
    }
    portEXIT_CRITICAL(&s_init_mux);
}

static void lock(void)
{
    init_mutexes();
    xSemaphoreTakeRecursive(s_mutex, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGiveRecursive(s_mutex);
}

/*
 * Locking rule: s_mutex only protects this module's state (ops table, P07 flag, VCOM value). No driver
 * operation is ever called while s_mutex is held: the operations take the driver's hardware lock, which the
 * refresh blocker holds for seconds, and the blocker itself takes s_mutex (deadlock otherwise). Ops are copied
 * under s_mutex and called after releasing it. VCOM updates use s_vcom_mutex, which no hardware lock holder
 * ever waits for (apply_vcom_mv does not block).
 */
static StaticSemaphore_t s_vcom_mutex_storage;
static SemaphoreHandle_t s_vcom_mutex;

static void vcom_lock(void)
{
    portENTER_CRITICAL(&s_init_mux);
    if (s_vcom_mutex == NULL) {
        s_vcom_mutex = xSemaphoreCreateMutexStatic(&s_vcom_mutex_storage);
    }
    portEXIT_CRITICAL(&s_init_mux);
    xSemaphoreTake(s_vcom_mutex, portMAX_DELAY);
}

static void vcom_unlock(void)
{
    xSemaphoreGive(s_vcom_mutex);
}

esp_err_t esp_metalio_panel_register_ops(const esp_metalio_panel_ops_t *ops)
{
    vcom_lock();
    lock();
    bool park = false;
    if (ops == NULL) {
        s_ops_set = false;
        memset(&s_ops, 0, sizeof(s_ops));
    } else {
        s_ops = *ops;
        s_ops_set = true;
        park = s_p07_masked; /* Sleep was prepared without a driver: hand the parked state over */
        s_park_in_progress = park;
    }
    const esp_metalio_panel_ops_t copy = s_ops;
    const int vcom = s_vcom_mv;
    unlock();
    if ((ops != NULL) && (vcom != 0) && (copy.apply_vcom_mv != NULL)) {
        copy.apply_vcom_mv(vcom);
    }
    vcom_unlock();
    if (park) {
        /* The driver masks P07 again (idempotent) and blocks init/commit until resume. On failure P07 stays
         * masked here and resume unmasks it. */
        const bool parked = (copy.prepare_sleep != NULL) && (copy.prepare_sleep() == ESP_OK);
        lock();
        if (parked) {
            s_p07_masked = false;
        }
        s_park_in_progress = false;
        unlock();
    }
    return ESP_OK;
}

esp_err_t esp_metalio_panel_prepare_sleep(void)
{
    lock();
    mask_spare_locked(true); /* not fatal: P06/P15 only cost a little current when left floating */
    if (s_ops_set && (s_ops.prepare_sleep != NULL)) {
        /* The driver masks P07 itself under its hardware lock: masking it here could race a running power-up,
         * which polls PWR_GOOD on P07. Called without s_mutex (see the locking rule). Deciding under s_mutex keeps
         * this consistent with register_ops: either the driver parks, or P07 is masked here before the driver
         * registers and register_ops hands the parked state over. */
        const esp_metalio_panel_ops_t ops = s_ops;
        unlock();
        const esp_err_t ret = ops.prepare_sleep();
        if (ret != ESP_OK) {
            lock();
            mask_spare_locked(false); /* not parked: the caller will not resume, give P06/P15 back */
            unlock();
        }
        return ret;
    }
    esp_err_t ret = ESP_OK;
    if (!s_p07_masked) {
        ret = mask_p07(true); /* io_expander only: takes the I2C bus lock, never the hardware lock */
        s_p07_masked = (ret == ESP_OK);
    }
    if (ret != ESP_OK) {
        mask_spare_locked(false);
    }
    unlock();
    return ret;
}

esp_err_t esp_metalio_panel_resume(void)
{
    for (;;) {
        lock();
        if (!s_park_in_progress) {
            break; /* Keep s_mutex */
        }
        /* register_ops is parking the driver: wait so the driver is resumed after it parked. */
        unlock();
        vTaskDelay(pdMS_TO_TICKS(1));
    }
    esp_err_t ret = ESP_OK;
    if (s_p07_masked) {
        /* Masked here while no driver was registered (or the hand-over failed). */
        ret = mask_p07(false);
        s_p07_masked = (ret != ESP_OK);
    }
    mask_spare_locked(false);
    const bool set = s_ops_set;
    const esp_metalio_panel_ops_t ops = s_ops;
    unlock();
    if ((ret == ESP_OK) && set && (ops.resume != NULL)) {
        ret = ops.resume();
    }
    return ret;
}

esp_err_t esp_metalio_panel_block_refresh(bool block)
{
    init_mutexes();
    const TaskHandle_t self = xTaskGetCurrentTaskHandle();
    if (block) {
        if (__atomic_load_n(&s_block_owner, __ATOMIC_ACQUIRE) == self) {
            return ESP_ERR_INVALID_STATE; /* Nested block */
        }
        /* A second blocker waits for the first one; the driver lock is taken outside s_mutex (a refresh never
         * takes s_mutex, and holding s_mutex for the whole block would stall unrelated callers). */
        if (xSemaphoreTake(s_block_sem, pdMS_TO_TICKS(BLOCK_WAIT_MS)) != pdTRUE) {
            return ESP_ERR_TIMEOUT;
        }
        lock();
        if (s_ops_set) {
            s_blocked_ops = s_ops;
        } else {
            memset(&s_blocked_ops, 0, sizeof(s_blocked_ops));
        }
        const esp_metalio_panel_ops_t ops = s_blocked_ops;
        unlock();
        if (ops.lock_hw != NULL) {
            ops.lock_hw();
        }
        __atomic_store_n(&s_block_owner, self, __ATOMIC_RELEASE);
        return ESP_OK;
    }
    if (__atomic_load_n(&s_block_owner, __ATOMIC_ACQUIRE) != self) {
        return ESP_ERR_INVALID_STATE; /* Not blocked by this task: never unlock a lock another task holds */
    }
    /* s_blocked_ops belongs to the block owner (guarded by s_block_sem): release the hardware lock first,
     * without taking s_mutex. */
    const esp_metalio_panel_ops_t ops = s_blocked_ops;
    if (ops.unlock_hw != NULL) {
        ops.unlock_hw();
    }
    memset(&s_blocked_ops, 0, sizeof(s_blocked_ops));
    __atomic_store_n(&s_block_owner, NULL, __ATOMIC_RELEASE);
    xSemaphoreGive(s_block_sem);
    return ESP_OK;
}

esp_err_t esp_metalio_panel_set_vcom_mv(int vcom_mv)
{
    if ((vcom_mv < ESP_METALIO_PANEL_VCOM_MIN_MV) || (vcom_mv > ESP_METALIO_PANEL_VCOM_MAX_MV) ||
            ((vcom_mv % ESP_METALIO_PANEL_VCOM_STEP_MV) != 0)) {
        return ESP_ERR_INVALID_ARG;
    }
    /* s_vcom_mutex keeps stored and applied values in the same order; apply_vcom_mv never blocks. */
    vcom_lock();
    lock();
    s_vcom_mv = vcom_mv;
    const bool set = s_ops_set;
    const esp_metalio_panel_ops_t ops = s_ops;
    unlock();
    if (set && (ops.apply_vcom_mv != NULL)) {
        ops.apply_vcom_mv(vcom_mv);
    }
    vcom_unlock();
    return ESP_OK;
}

int esp_metalio_panel_get_vcom_mv(int default_mv)
{
    lock();
    const int value = (s_vcom_mv != 0) ? s_vcom_mv : default_mv;
    unlock();
    return value;
}

esp_err_t esp_metalio_panel_add_refresh_guard(esp_metalio_panel_guard_cb_t begin, esp_metalio_panel_guard_cb_t end,
                                              void *user_ctx)
{
    if ((begin == NULL) && (end == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    init_mutexes();
    xSemaphoreTakeRecursive(s_guard_mutex, portMAX_DELAY);
    esp_err_t ret = ESP_ERR_NO_MEM;
    for (int i = 0; i < ESP_METALIO_PANEL_GUARD_MAX; ++i) {
        if ((s_guards[i].begin == begin) && (s_guards[i].end == end) && (s_guards[i].ctx == user_ctx)) {
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
    }
    for (int i = 0; (ret == ESP_ERR_NO_MEM) && (i < ESP_METALIO_PANEL_GUARD_MAX); ++i) {
        if ((s_guards[i].begin == NULL) && (s_guards[i].end == NULL)) {
            s_guards[i] = (guard_t) {
                .begin = begin, .end = end, .ctx = user_ctx
            };
            ret = ESP_OK;
        }
    }
    xSemaphoreGiveRecursive(s_guard_mutex);
    return ret;
}

esp_err_t esp_metalio_panel_remove_refresh_guard(esp_metalio_panel_guard_cb_t begin,
                                                 esp_metalio_panel_guard_cb_t end, void *user_ctx)
{
    init_mutexes();
    xSemaphoreTakeRecursive(s_guard_mutex, portMAX_DELAY);
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < ESP_METALIO_PANEL_GUARD_MAX; ++i) {
        if ((s_guards[i].begin == begin) && (s_guards[i].end == end) && (s_guards[i].ctx == user_ctx)) {
            memset(&s_guards[i], 0, sizeof(s_guards[i]));
            ret = ESP_OK;
            break;
        }
    }
    xSemaphoreGiveRecursive(s_guard_mutex);
    return ret;
}

void esp_metalio_panel_run_refresh_guards(bool enter)
{
    init_mutexes();
    if (enter) {
        /* Held until the matching end call, so begin/end stay paired. */
        xSemaphoreTakeRecursive(s_guard_mutex, portMAX_DELAY);
        for (int i = 0; i < ESP_METALIO_PANEL_GUARD_MAX; ++i) {
            if (s_guards[i].begin != NULL) {
                s_guards[i].begin(s_guards[i].ctx);
            }
        }
        return;
    }
    for (int i = ESP_METALIO_PANEL_GUARD_MAX - 1; i >= 0; --i) {
        if (s_guards[i].end != NULL) {
            s_guards[i].end(s_guards[i].ctx);
        }
    }
    xSemaphoreGiveRecursive(s_guard_mutex);
}
