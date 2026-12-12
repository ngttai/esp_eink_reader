/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Keys (`keys` device): TCA9555 VOL+/VOL-/POWER through the io_expander INT subscriber, USER on GPIO61,
 * cover virtual keys from the touch device. Rewritten from the input-light spike (keys.c) for the board API.
 */
#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/board_boot.h"
#include "brookesia/hal_metalio/board/input_keys.h"
#include "brookesia/hal_metalio/board/io_expander.h"

static const char *TAG = "metalio_keys";

#define DEFAULT_DEBOUNCE_MS (30)
#define DEFAULT_LONG_MS     (500)
#define DEFAULT_HOLD_MS     (3000)
#define POLL_ACTIVE_MS      (10)    /* while a key is pressed or bouncing */
#define POLL_IDLE_MS        (200)   /* USER level fallback when its edge ISR is missed */
#define RESYNC_MS           (200)   /* after init/resume: presses that start now are taken as already held */
#define USER_RELEARN_MS     (60000) /* USER "held" this long: polarity was sampled while pressed, relearn */
#define MAX_CALLBACKS       (4)
#define QUEUE_LEN           (32)
#define TASK_STACK          (3072)
#define TASK_PRIO           (6)

typedef enum {
    MSG_TCA = 0,  /* TCA input levels */
    MSG_USER,     /* USER GPIO edge: wake only, the level is sampled by the task */
    MSG_VIRTUAL,  /* cover virtual key edge */
    MSG_SLEEP,    /* drop every state, ignore TCA until resume */
    MSG_RESUME,   /* resync */
    MSG_STOP,
} msg_kind_t;

typedef struct {
    uint8_t kind;
    uint8_t key;
    uint8_t down;
    uint16_t levels;
    uint16_t changed;
} key_msg_t;

typedef struct {
    bool raw;            /* last sampled level (true = pressed) */
    bool stable;         /* debounced state */
    bool ignore;         /* held since init/resume: no event until released */
    bool long_fired;
    bool hold_fired;
    int64_t raw_since_us;
    int64_t down_us;
} key_state_t;

typedef struct {
    esp_metalio_key_cb_t cb;
    void *ctx;
} callback_t;

static const char *const k_key_names[ESP_METALIO_KEY_NUM] = {
    "POWER", "VOL+", "VOL-", "USER", "VK_HOME", "VK_PREV", "VK_NEXT",
};
static const char *const k_event_names[ESP_METALIO_KEY_EVENT_NUM] = {"DOWN", "UP", "SHORT", "LONG", "HOLD"};

/* Callback table: recursive mutex, held while dispatching so remove() is a barrier. Created on first use. */
static portMUX_TYPE s_create_mux = portMUX_INITIALIZER_UNLOCKED;
static StaticSemaphore_t s_cb_mutex_buf;
static SemaphoreHandle_t s_cb_mutex;
static callback_t s_callbacks[MAX_CALLBACKS];

/* Lifecycle (caller side). */
static StaticSemaphore_t s_life_mutex_buf;
static SemaphoreHandle_t s_life_mutex;
static esp_metalio_keys_config_t s_cfg;
static void *s_tca;
static QueueHandle_t s_queue;
static TaskHandle_t s_task;
static SemaphoreHandle_t s_task_done;
static bool s_user_isr;
static bool s_tca_subscribed;
static bool s_sleeping;

/* Shared with the INT subscriber / ISR. */
static atomic_uint s_tca_last;       /* last TCA levels seen by the INT subscriber */
static atomic_uint s_vk_raw;         /* virtual key levels, fallback for a dropped edge message */
static atomic_uint s_down_mask;      /* debounced, not ignored */
static atomic_bool s_user_idle_high;
static atomic_bool s_active;         /* task running and accepting messages */

/* Task-only state. */
static key_state_t s_keys[ESP_METALIO_KEY_NUM];
static bool s_tca_synced;
static bool s_tca_paused;
static unsigned s_tca_applied;
static int64_t s_resync_until_us;
static bool s_user_relearn_allowed; /* until the first USER press after init ends */

static SemaphoreHandle_t get_cb_mutex(void)
{
    if (s_cb_mutex == NULL) {
        portENTER_CRITICAL(&s_create_mux);
        if (s_cb_mutex == NULL) {
            s_cb_mutex = xSemaphoreCreateRecursiveMutexStatic(&s_cb_mutex_buf);
            s_life_mutex = xSemaphoreCreateMutexStatic(&s_life_mutex_buf);
        }
        portEXIT_CRITICAL(&s_create_mux);
    }
    return s_cb_mutex;
}

static SemaphoreHandle_t get_life_mutex(void)
{
    (void)get_cb_mutex();
    return s_life_mutex;
}

static bool is_virtual(esp_metalio_key_t key)
{
    return key >= ESP_METALIO_KEY_VK_HOME;
}

static uint8_t tca_pin(esp_metalio_key_t key)
{
    switch (key) {
    case ESP_METALIO_KEY_POWER:
        return s_cfg.power_pin;
    case ESP_METALIO_KEY_VOL_UP:
        return s_cfg.vol_up_pin;
    default:
        return s_cfg.vol_down_pin;
    }
}

static uint16_t tca_mask(void)
{
    return (uint16_t)(ESP_METALIO_IO_EXPANDER_BIT(s_cfg.power_pin) | ESP_METALIO_IO_EXPANDER_BIT(s_cfg.vol_up_pin) |
                      ESP_METALIO_IO_EXPANDER_BIT(s_cfg.vol_down_pin));
}

static uint16_t sleep_mask(void)
{
    return (uint16_t)(ESP_METALIO_IO_EXPANDER_BIT(s_cfg.vol_up_pin) | ESP_METALIO_IO_EXPANDER_BIT(s_cfg.vol_down_pin));
}

static void set_down_mask(esp_metalio_key_t key, bool down)
{
    if (down) {
        atomic_fetch_or(&s_down_mask, 1U << key);
    } else {
        atomic_fetch_and(&s_down_mask, ~(1U << key));
    }
}

static void emit(esp_metalio_key_t key, esp_metalio_key_event_type_t type, uint32_t hold_ms)
{
    const esp_metalio_key_event_t event = {.key = key, .type = type, .hold_ms = hold_ms};
    ESP_LOGD(TAG, "%s %s %" PRIu32 " ms", k_key_names[key], k_event_names[type], hold_ms);
    SemaphoreHandle_t mutex = get_cb_mutex();
    xSemaphoreTakeRecursive(mutex, portMAX_DELAY);
    for (int i = 0; i < MAX_CALLBACKS; ++i) {
        if (s_callbacks[i].cb != NULL) {
            s_callbacks[i].cb(&event, s_callbacks[i].ctx);
        }
    }
    xSemaphoreGiveRecursive(mutex);
}

/* Take a key as-is, without events: a pressed key is ignored until released. */
static void adopt(esp_metalio_key_t key, bool pressed, int64_t now)
{
    s_keys[key] = (key_state_t) {
        .raw = pressed, .stable = pressed, .ignore = pressed, .raw_since_us = now, .down_us = now,
    };
    set_down_mask(key, false);
}

static uint32_t elapsed_ms(int64_t since, int64_t now)
{
    return (uint32_t)((now - since) / 1000);
}

/* Debounce and DOWN/UP/SHORT/LONG/HOLD. Returns true while the key needs fast polling. */
static bool step(esp_metalio_key_t key, bool raw, int64_t now, uint32_t debounce_ms)
{
    key_state_t *k = &s_keys[key];
    if (raw != k->raw) {
        k->raw = raw;
        k->raw_since_us = now;
    }
    if ((k->raw != k->stable) && ((now - k->raw_since_us) >= (int64_t)debounce_ms * 1000)) {
        k->stable = k->raw;
        if (k->stable) {
            k->down_us = now;
            k->long_fired = false;
            k->hold_fired = false;
            /* A press that starts during the resync window may have been held across init/resume. */
            k->ignore = !is_virtual(key) && (now < s_resync_until_us);
            if (!k->ignore) {
                set_down_mask(key, true);
                emit(key, ESP_METALIO_KEY_EVENT_DOWN, 0);
            }
        } else {
            const uint32_t held = elapsed_ms(k->down_us, now);
            set_down_mask(key, false);
            if (key == ESP_METALIO_KEY_USER) {
                s_user_relearn_allowed = false; /* first press after init is over: polarity confirmed */
            }
            if (k->ignore) {
                k->ignore = false;
                ESP_LOGD(TAG, "%s released (ignored press)", k_key_names[key]);
            } else {
                emit(key, ESP_METALIO_KEY_EVENT_UP, held);
                if (!k->long_fired) {
                    emit(key, ESP_METALIO_KEY_EVENT_SHORT, held);
                }
            }
        }
    }
    if (k->stable && !k->ignore) {
        const uint32_t held = elapsed_ms(k->down_us, now);
        if (!k->long_fired && (held >= s_cfg.long_ms)) {
            k->long_fired = true;
            emit(key, ESP_METALIO_KEY_EVENT_LONG, held);
        }
        if (!k->hold_fired && (held >= s_cfg.hold_ms)) {
            k->hold_fired = true;
            emit(key, ESP_METALIO_KEY_EVENT_HOLD, held);
        }
        return !k->hold_fired || (key == ESP_METALIO_KEY_USER);
    }
    return (k->raw != k->stable) || (k->stable && (key == ESP_METALIO_KEY_USER));
}

static bool user_pressed(void)
{
    if (s_cfg.user_gpio_num == GPIO_NUM_NC) {
        return false;
    }
    return (gpio_get_level(s_cfg.user_gpio_num) != 0) != atomic_load(&s_user_idle_high);
}

/* Release every physical key (sleep, resume): UP (no SHORT) for a key reported down, then forget it. */
static void drop_physical(int64_t now)
{
    for (int i = ESP_METALIO_KEY_POWER; i <= ESP_METALIO_KEY_USER; ++i) {
        const key_state_t *k = &s_keys[i];
        if (k->stable && !k->ignore) {
            emit((esp_metalio_key_t)i, ESP_METALIO_KEY_EVENT_UP, elapsed_ms(k->down_us, now));
        }
        adopt((esp_metalio_key_t)i, false, now);
    }
}

/*
 * The pin toggled twice since the previous report (io_expander contract: `changed` bit set, level unchanged).
 * Released key: a short press the chip reads missed, so DOWN, UP, SHORT (never LONG/HOLD). Held key or a key
 * still bouncing: a glitch, ignored. Presses inside the resync window are taken as held across init/resume.
 */
static void double_toggle(esp_metalio_key_t key, int64_t now)
{
    key_state_t *k = &s_keys[key];
    if (k->stable || k->raw || k->ignore || (now < s_resync_until_us)) {
        return;
    }
    emit(key, ESP_METALIO_KEY_EVENT_DOWN, 0);
    emit(key, ESP_METALIO_KEY_EVENT_UP, 0);
    emit(key, ESP_METALIO_KEY_EVENT_SHORT, 0);
}

/*
 * `changed` follows the io_expander contract: 0xFFFF = initial state only; a set bit whose level equals the
 * previously applied one = the pin toggled twice. 0 for internal re-evaluations.
 */
static bool apply_tca(unsigned levels, uint16_t changed, int64_t now)
{
    const unsigned previous = s_tca_applied;
    s_tca_applied = levels;
    bool busy = false;
    for (int i = ESP_METALIO_KEY_POWER; i <= ESP_METALIO_KEY_VOL_DOWN; ++i) {
        const uint16_t bit = ESP_METALIO_IO_EXPANDER_BIT(tca_pin((esp_metalio_key_t)i));
        const bool pressed = (levels & bit) == 0;
        if (!s_tca_synced) {
            adopt((esp_metalio_key_t)i, pressed, now);
            continue;
        }
        if ((changed != 0xFFFF) && ((changed & bit) != 0) && (((previous ^ levels) & bit) == 0)) {
            double_toggle((esp_metalio_key_t)i, now);
        }
        busy |= step((esp_metalio_key_t)i, pressed, now, s_cfg.debounce_ms);
    }
    if (!s_tca_synced) {
        s_tca_synced = true;
        ESP_LOGI(TAG, "TCA keys synced, levels=0x%04X", levels);
    }
    return busy;
}

static void keys_task(void *arg)
{
    (void)arg;
    bool fast = false;
    bool running = true;
    while (running) {
        key_msg_t msg;
        const TickType_t wait = pdMS_TO_TICKS(fast ? POLL_ACTIVE_MS : POLL_IDLE_MS);
        bool got = (xQueueReceive(s_queue, &msg, (wait > 0) ? wait : 1) == pdTRUE);
        bool busy = false;
        bool tca_seen = false;
        while (got) {
            const int64_t now = esp_timer_get_time();
            switch (msg.kind) {
            case MSG_TCA:
                if (!s_tca_paused) {
                    busy |= apply_tca(msg.levels, msg.changed, now);
                    tca_seen = true;
                }
                break;
            case MSG_VIRTUAL:
                if ((msg.key >= ESP_METALIO_KEY_VK_HOME) && (msg.key < ESP_METALIO_KEY_NUM)) {
                    /* Edges in order: a tap shorter than one loop still gives DOWN/UP/SHORT. */
                    busy |= step((esp_metalio_key_t)msg.key, msg.down != 0, now, 0);
                }
                break;
            case MSG_SLEEP:
                s_tca_paused = true;
                drop_physical(now);
                break;
            case MSG_RESUME:
                s_tca_paused = false;
                s_resync_until_us = now + (int64_t)RESYNC_MS * 1000;
                drop_physical(now);
                /* Levels seen while paused (for example the POWER wake press) go through the resync window. */
                busy |= apply_tca(atomic_load(&s_tca_last), 0, now);
                tca_seen = true;
                break;
            case MSG_STOP:
                running = false;
                break;
            default: /* MSG_USER: wake only */
                break;
            }
            got = running && (xQueueReceive(s_queue, &msg, 0) == pdTRUE);
        }
        if (!running) {
            break;
        }
        const int64_t now = esp_timer_get_time();
        /* Fallback for a dropped TCA message: the subscriber always stores the last levels. */
        const unsigned last = atomic_load(&s_tca_last);
        if (!s_tca_paused && s_tca_synced && !tca_seen && (last != s_tca_applied)) {
            busy |= apply_tca(last, 0, now);
        } else if (!s_tca_paused && s_tca_synced) {
            for (int i = ESP_METALIO_KEY_POWER; i <= ESP_METALIO_KEY_VOL_DOWN; ++i) {
                busy |= step((esp_metalio_key_t)i, s_keys[i].raw, now, s_cfg.debounce_ms);
            }
        }
        if (!s_tca_paused) {
            busy |= step(ESP_METALIO_KEY_USER, user_pressed(), now, s_cfg.debounce_ms);
            key_state_t *user = &s_keys[ESP_METALIO_KEY_USER];
            if (s_user_relearn_allowed && user->stable && (elapsed_ms(user->down_us, now) >= USER_RELEARN_MS)) {
                /* Only the first "press" after init: a USER key held at init gives an inverted idle level. */
                s_user_relearn_allowed = false;
                const bool idle_high = !atomic_load(&s_user_idle_high);
                atomic_store(&s_user_idle_high, idle_high);
                ESP_LOGW(TAG, "USER held %d s: idle level relearned, idle=%d", USER_RELEARN_MS / 1000, idle_high);
                if (!user->ignore) {
                    emit(ESP_METALIO_KEY_USER, ESP_METALIO_KEY_EVENT_UP, elapsed_ms(user->down_us, now));
                }
                adopt(ESP_METALIO_KEY_USER, false, now);
            }
        }
        /* Level fallback for a dropped virtual edge, and LONG/HOLD timers of the virtual keys. */
        const unsigned vk = atomic_load(&s_vk_raw);
        for (int i = ESP_METALIO_KEY_VK_HOME; i < ESP_METALIO_KEY_NUM; ++i) {
            busy |= step((esp_metalio_key_t)i, (vk & (1U << i)) != 0, now, 0);
        }
        fast = busy || (now < s_resync_until_us);
    }
    const int64_t now = esp_timer_get_time();
    for (int i = 0; i < ESP_METALIO_KEY_NUM; ++i) {
        adopt((esp_metalio_key_t)i, false, now);
    }
    xSemaphoreGive(s_task_done);
    vTaskDelete(NULL);
}

static bool post(const key_msg_t *msg)
{
    return atomic_load(&s_active) && (s_queue != NULL) && (xQueueSend(s_queue, msg, 0) == pdTRUE);
}

/* io_expander INT task context: store the levels and post them, never wait. */
static void on_tca_int(uint16_t levels, uint16_t changed, void *user_ctx)
{
    (void)user_ctx;
    atomic_store(&s_tca_last, levels);
    if ((changed & tca_mask()) == 0) {
        return;
    }
    const key_msg_t msg = {.kind = MSG_TCA, .levels = levels, .changed = changed};
    (void)post(&msg); /* full queue: the task applies s_tca_last on its next wake */
}

static void IRAM_ATTR on_user_isr(void *arg)
{
    (void)arg;
    QueueHandle_t queue = s_queue;
    if (queue == NULL) {
        return;
    }
    const key_msg_t msg = {.kind = MSG_USER};
    BaseType_t woken = pdFALSE;
    (void)xQueueSendFromISR(queue, &msg, &woken);
    if (woken == pdTRUE) {
        portYIELD_FROM_ISR();
    }
}

static esp_err_t setup_user_gpio(gpio_num_t gpio)
{
    const gpio_config_t io = {
        .pin_bit_mask = 1ULL << gpio,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "USER GPIO%d config", gpio);
    /* Majority of 5 samples over ~50 ms after the pull-up settles (stock firmware samples once). A press during
     * this window flips the polarity; a first "press" held 60 s relearns it. */
    int highs = 0;
    for (int i = 0; i < 5; ++i) {
        vTaskDelay(pdMS_TO_TICKS(10) > 0 ? pdMS_TO_TICKS(10) : 1);
        highs += (gpio_get_level(gpio) != 0) ? 1 : 0;
    }
    atomic_store(&s_user_idle_high, highs >= 3);
    esp_err_t ret = esp_metalio_board_gpio_isr_service_ensure();
    if (ret == ESP_OK) {
        ret = gpio_isr_handler_add(gpio, on_user_isr, NULL);
    }
    if (ret != ESP_OK) {
        /* The idle poll still samples the level every POLL_IDLE_MS. */
        ESP_LOGW(TAG, "USER ISR unavailable (%s), polling only", esp_err_to_name(ret));
        gpio_set_intr_type(gpio, GPIO_INTR_DISABLE);
    } else {
        s_user_isr = true;
    }
    ESP_LOGI(TAG, "USER GPIO%d idle=%d (%d/5 high)", gpio, highs >= 3, highs);
    return ESP_OK;
}

static void cleanup(void)
{
    atomic_store(&s_active, false); /* inject/INT posts stop first */
    if (s_tca_subscribed) {
        (void)esp_metalio_io_expander_remove_int_callback(s_tca, on_tca_int, NULL);
        s_tca_subscribed = false;
    }
    if (s_user_isr) {
        (void)gpio_isr_handler_remove(s_cfg.user_gpio_num);
        gpio_set_intr_type(s_cfg.user_gpio_num, GPIO_INTR_DISABLE);
        s_user_isr = false;
    }
    if (s_task != NULL) {
        /* Front of the queue, waiting for room if needed; then wait for the task to exit before freeing. */
        const key_msg_t stop = {.kind = MSG_STOP};
        (void)xQueueSendToFront(s_queue, &stop, portMAX_DELAY);
        (void)xSemaphoreTake(s_task_done, portMAX_DELAY);
        s_task = NULL;
    }
    if (s_queue != NULL) {
        vQueueDelete(s_queue);
        s_queue = NULL;
    }
    if (s_task_done != NULL) {
        vSemaphoreDelete(s_task_done);
        s_task_done = NULL;
    }
    s_tca = NULL;
    s_sleeping = false;
}

esp_err_t esp_metalio_keys_init(const esp_metalio_keys_config_t *config, void **device_handle)
{
    ESP_RETURN_ON_FALSE((config != NULL) && (device_handle != NULL) && (config->io_expander != NULL),
                        ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    ESP_RETURN_ON_FALSE((config->vol_up_pin < ESP_METALIO_IO_EXPANDER_PIN_NUM) &&
                        (config->vol_down_pin < ESP_METALIO_IO_EXPANDER_PIN_NUM) &&
                        (config->power_pin < ESP_METALIO_IO_EXPANDER_PIN_NUM), ESP_ERR_INVALID_ARG, TAG,
                        "invalid TCA pin");
    ESP_RETURN_ON_FALSE((config->user_gpio_num == GPIO_NUM_NC) || GPIO_IS_VALID_GPIO(config->user_gpio_num),
                        ESP_ERR_INVALID_ARG, TAG, "invalid USER GPIO");
    SemaphoreHandle_t life = get_life_mutex();
    xSemaphoreTake(life, portMAX_DELAY);
    if (s_task != NULL) {
        xSemaphoreGive(life);
        return ESP_ERR_INVALID_STATE;
    }
    s_cfg = *config;
    s_cfg.debounce_ms = (s_cfg.debounce_ms != 0) ? s_cfg.debounce_ms : DEFAULT_DEBOUNCE_MS;
    s_cfg.long_ms = (s_cfg.long_ms != 0) ? s_cfg.long_ms : DEFAULT_LONG_MS;
    s_cfg.hold_ms = (s_cfg.hold_ms != 0) ? s_cfg.hold_ms : DEFAULT_HOLD_MS;
    s_tca = config->io_expander;

    const int64_t now = esp_timer_get_time();
    for (int i = 0; i < ESP_METALIO_KEY_NUM; ++i) {
        adopt((esp_metalio_key_t)i, false, now);
    }
    atomic_store(&s_vk_raw, 0);
    atomic_store(&s_tca_last, 0xFFFF);
    s_tca_synced = false;
    s_tca_paused = false;
    s_tca_applied = 0xFFFF;
    s_resync_until_us = now + (int64_t)RESYNC_MS * 1000;
    s_user_relearn_allowed = true;

    esp_err_t ret = ESP_OK;
    s_queue = xQueueCreate(QUEUE_LEN, sizeof(key_msg_t));
    s_task_done = xSemaphoreCreateBinary();
    ESP_GOTO_ON_FALSE((s_queue != NULL) && (s_task_done != NULL), ESP_ERR_NO_MEM, err, TAG, "no memory");

    /* Own pins: inputs (pulled up on the board). The io_expander defaults already do it; this keeps the device
     * correct after a resume that failed half way. */
    ret = esp_metalio_io_expander_set_direction(s_tca, tca_mask(), tca_mask());
    ESP_GOTO_ON_ERROR(ret, err, TAG, "TCA key pins as inputs");

    if (s_cfg.user_gpio_num != GPIO_NUM_NC) {
        ret = setup_user_gpio(s_cfg.user_gpio_num);
        ESP_GOTO_ON_ERROR(ret, err, TAG, "USER key");
    }

    atomic_store(&s_active, true);
    ESP_GOTO_ON_FALSE(xTaskCreate(keys_task, "metalio_keys", TASK_STACK, NULL, TASK_PRIO, &s_task) == pdPASS,
                      ESP_ERR_NO_MEM, err, TAG, "task");
    /* The first callback (changed = 0xFFFF) syncs the TCA keys. */
    ret = esp_metalio_io_expander_add_int_callback(s_tca, on_tca_int, NULL);
    ESP_GOTO_ON_ERROR(ret, err, TAG, "INT subscribe");
    s_tca_subscribed = true;

    ESP_LOGI(TAG, "keys ready: POWER=P%d%d VOL+=P%d%d VOL-=P%d%d USER=GPIO%d debounce=%u long=%u hold=%u ms",
             s_cfg.power_pin >> 3, s_cfg.power_pin & 7, s_cfg.vol_up_pin >> 3, s_cfg.vol_up_pin & 7,
             s_cfg.vol_down_pin >> 3, s_cfg.vol_down_pin & 7, s_cfg.user_gpio_num, s_cfg.debounce_ms,
             s_cfg.long_ms, s_cfg.hold_ms);
    *device_handle = &s_cfg;
    xSemaphoreGive(life);
    return ESP_OK;

err:
    cleanup();
    xSemaphoreGive(life);
    return ret;
}

esp_err_t esp_metalio_keys_deinit(void *device_handle)
{
    ESP_RETURN_ON_FALSE(device_handle == &s_cfg, ESP_ERR_INVALID_ARG, TAG, "invalid handle");
    ESP_RETURN_ON_FALSE(xTaskGetCurrentTaskHandle() != s_task, ESP_ERR_INVALID_STATE, TAG, "called from keys task");
    SemaphoreHandle_t life = get_life_mutex();
    xSemaphoreTake(life, portMAX_DELAY);
    const bool initialized = (s_task != NULL);
    if (initialized) {
        cleanup();
    }
    xSemaphoreGive(life);
    return initialized ? ESP_OK : ESP_ERR_INVALID_STATE;
}

esp_err_t esp_metalio_keys_add_callback(esp_metalio_key_cb_t cb, void *user_ctx)
{
    ESP_RETURN_ON_FALSE(cb != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    SemaphoreHandle_t mutex = get_cb_mutex();
    xSemaphoreTakeRecursive(mutex, portMAX_DELAY);
    esp_err_t ret = ESP_ERR_NO_MEM;
    int free_slot = -1;
    for (int i = 0; i < MAX_CALLBACKS; ++i) {
        if ((s_callbacks[i].cb == cb) && (s_callbacks[i].ctx == user_ctx)) {
            free_slot = -2;
            ret = ESP_ERR_INVALID_STATE;
            break;
        }
        if ((s_callbacks[i].cb == NULL) && (free_slot == -1)) {
            free_slot = i;
        }
    }
    if (free_slot >= 0) {
        s_callbacks[free_slot] = (callback_t) {
            .cb = cb, .ctx = user_ctx
        };
        ret = ESP_OK;
    }
    xSemaphoreGiveRecursive(mutex);
    return ret;
}

esp_err_t esp_metalio_keys_remove_callback(esp_metalio_key_cb_t cb, void *user_ctx)
{
    ESP_RETURN_ON_FALSE(cb != NULL, ESP_ERR_INVALID_ARG, TAG, "invalid argument");
    SemaphoreHandle_t mutex = get_cb_mutex();
    xSemaphoreTakeRecursive(mutex, portMAX_DELAY); /* waits for a running dispatch */
    esp_err_t ret = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < MAX_CALLBACKS; ++i) {
        if ((s_callbacks[i].cb == cb) && (s_callbacks[i].ctx == user_ctx)) {
            s_callbacks[i] = (callback_t) {
                0
            };
            ret = ESP_OK;
            break;
        }
    }
    xSemaphoreGiveRecursive(mutex);
    return ret;
}

bool esp_metalio_keys_is_down(esp_metalio_key_t key)
{
    return (key < ESP_METALIO_KEY_NUM) && ((atomic_load(&s_down_mask) & (1U << key)) != 0);
}

void esp_metalio_keys_inject_virtual(esp_metalio_key_t key, bool down)
{
    if ((key < ESP_METALIO_KEY_VK_HOME) || (key >= ESP_METALIO_KEY_NUM)) {
        return;
    }
    if (down) {
        atomic_fetch_or(&s_vk_raw, 1U << key);
    } else {
        atomic_fetch_and(&s_vk_raw, ~(1U << key));
    }
    const key_msg_t msg = {.kind = MSG_VIRTUAL, .key = (uint8_t)key, .down = down ? 1 : 0};
    (void)post(&msg); /* full queue: level fallback in the task */
}

esp_err_t esp_metalio_keys_prepare_sleep(void)
{
    SemaphoreHandle_t life = get_life_mutex();
    xSemaphoreTake(life, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (s_task == NULL) {
        ret = ESP_ERR_INVALID_STATE;
    } else if (!s_sleeping) {
        const key_msg_t msg = {.kind = MSG_SLEEP};
        (void)xQueueSend(s_queue, &msg, pdMS_TO_TICKS(100));
        if (s_user_isr) {
            gpio_intr_disable(s_cfg.user_gpio_num);
        }
        /* Latch first, then direction: the pins never drive low. */
        ret = esp_metalio_io_expander_write_outputs(s_tca, sleep_mask(), sleep_mask());
        if (ret == ESP_OK) {
            ret = esp_metalio_io_expander_set_direction(s_tca, sleep_mask(), 0);
        }
        s_sleeping = true; /* even on error: resume restores the inputs */
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "mask P10/P11: %s", esp_err_to_name(ret));
        }
    }
    xSemaphoreGive(life);
    return ret;
}

esp_err_t esp_metalio_keys_resume(void)
{
    SemaphoreHandle_t life = get_life_mutex();
    xSemaphoreTake(life, portMAX_DELAY);
    esp_err_t ret = ESP_OK;
    if (s_task == NULL) {
        ret = ESP_ERR_INVALID_STATE;
    } else if (s_sleeping) {
        ret = esp_metalio_io_expander_set_direction(s_tca, tca_mask(), tca_mask());
        if (ret == ESP_OK) {
            s_sleeping = false;
            if (s_user_isr) {
                gpio_intr_enable(s_cfg.user_gpio_num);
            }
            const key_msg_t msg = {.kind = MSG_RESUME};
            if (xQueueSend(s_queue, &msg, pdMS_TO_TICKS(100)) != pdTRUE) {
                ESP_LOGW(TAG, "resume message dropped");
            }
        } else {
            ESP_LOGE(TAG, "unmask P10/P11: %s", esp_err_to_name(ret));
        }
    }
    xSemaphoreGive(life);
    return ret;
}

bool esp_metalio_keys_get_user_idle_level(void)
{
    return atomic_load(&s_user_idle_high);
}

const char *esp_metalio_keys_name(esp_metalio_key_t key)
{
    return (key < ESP_METALIO_KEY_NUM) ? k_key_names[key] : "?";
}

const char *esp_metalio_keys_event_name(esp_metalio_key_event_type_t type)
{
    return (type < ESP_METALIO_KEY_EVENT_NUM) ? k_event_names[type] : "?";
}
