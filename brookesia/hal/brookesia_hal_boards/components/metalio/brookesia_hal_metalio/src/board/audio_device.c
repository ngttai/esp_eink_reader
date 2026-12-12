/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * `bt_audio` device: lifecycle, amplifier P04, BT reset through the shared P14 rail, panel VCOM from slot 470.
 * Power and reset policy from the stock firmware v2.0.83 (periph/metalio_audio.cc: no P14 reset at boot, 700 ms
 * settle; epd_board_metalio_eink4_plus.c: BT reset), VCOM record from periph/panel_vcom.cc (MIT). Read only:
 * this driver never sends AT+WDATA / AT+FLUSHDATA.
 */
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_check.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/panel.h"
#include "brookesia/hal_metalio/board/shared_pins.h"
#include "audio_private.h"

#if __has_include("brookesia/hal_metalio/board/power.h")
/* power feature (task/bm-power): sleep hooks; without it the app calls prepare_sleep / resume itself. */
#include "brookesia/hal_metalio/board/power.h"
#define BT_AUDIO_HAS_POWER_HOOKS 1
#else
#define BT_AUDIO_HAS_POWER_HOOKS 0
#endif

static const char *TAG = "metalio_bt_audio";

#define PA_PIN          ESP_METALIO_IO_EXPANDER_P04
#define PA_MASK         ESP_METALIO_IO_EXPANDER_BIT(PA_PIN)
#define MODE_TIMEOUT_MS 1000    /* stock kAckTimeoutMs */
#define VCOM_TIMEOUT_MS 1800    /* stock panel_vcom.cc Exchange() */
#define PANEL_ID_MAX    80

static esp_metalio_bt_audio_config_t s_cfg;
static atomic_bool s_ready;
static atomic_bool s_pa_on;
static SemaphoreHandle_t s_dev_mtx;     /* init / deinit / reset / sleep / PA / I2S start */
static bool s_suspended;                /* between prepare_sleep and resume (under s_dev_mtx) */

static void create_sync(void)
{
    static StaticSemaphore_t st;
    if (s_dev_mtx == NULL) {
        s_dev_mtx = xSemaphoreCreateRecursiveMutexStatic(&st);
    }
}

static void dev_lock(void)
{
    create_sync();
    xSemaphoreTakeRecursive(s_dev_mtx, portMAX_DELAY);
}

static void dev_unlock(void)
{
    xSemaphoreGiveRecursive(s_dev_mtx);
}

void bt_audio_dev_lock(void)
{
    dev_lock();
}

void bt_audio_dev_unlock(void)
{
    dev_unlock();
}

bool bt_audio_i2s_allowed(void)
{
    return atomic_load(&s_ready) && !s_suspended;
}

const esp_metalio_bt_audio_config_t *bt_audio_config(void)
{
    return &s_cfg;
}

bool bt_audio_ready(void)
{
    return atomic_load(&s_ready);
}

bool esp_metalio_bt_audio_is_ready(void)
{
    return atomic_load(&s_ready);
}

/* P04 latch first, then output (a pin switched to output drives its latch at once). */
static esp_err_t pa_write(void *tca, bool on)
{
    esp_err_t err = esp_metalio_io_expander_write_outputs(tca, PA_MASK, on ? PA_MASK : 0);
    if (err == ESP_OK) {
        err = esp_metalio_io_expander_set_direction(tca, PA_MASK, 0);
    }
    if (err == ESP_OK) {
        atomic_store(&s_pa_on, on);
    } else {
        ESP_LOGW(TAG, "PA %s: %s", on ? "on" : "off", esp_err_to_name(err));
    }
    return err;
}

/* Wait for the chip: 1500 ms after this init switched the rail on, else until 700 ms after boot. */
static void wait_chip_ready(bool rail_was_off)
{
    if (rail_was_off) {
        vTaskDelay(pdMS_TO_TICKS(ESP_METALIO_BT_AUDIO_POWER_ON_MS));
        return;
    }
    const int64_t since_boot_ms = esp_timer_get_time() / 1000;
    if (since_boot_ms < ESP_METALIO_BT_AUDIO_BOOT_SETTLE_MS) {
        vTaskDelay(pdMS_TO_TICKS((uint32_t)(ESP_METALIO_BT_AUDIO_BOOT_SETTLE_MS - since_boot_ms)));
    }
}

static bool config_valid(const esp_metalio_bt_audio_config_t *c)
{
    return (c->io_expander != NULL) && (c->uart_num >= 0) && (c->uart_tx_gpio >= 0) && (c->uart_rx_gpio >= 0) &&
           (c->baud_rate > 0) && (c->i2s_num >= 0) && (c->i2s_bclk_gpio >= 0) && (c->i2s_ws_gpio >= 0) &&
           (c->i2s_dout_gpio >= 0) && (c->i2s_din_gpio >= 0) && (c->sample_rate > 0);
}

#if BT_AUDIO_HAS_POWER_HOOKS
/*
 * Light and deep sleep: amplifier off, I2S stopped and its pins released. P14 follows the power policy (stock
 * power_hw.cc keeps the BT chip powered, so it keeps its mode and the VCOM record): this device keeps its reference.
 */
static esp_err_t sleep_prepare_hook(bool deep, void *user_ctx)
{
    (void)deep;
    (void)user_ctx;
    return esp_metalio_bt_audio_prepare_sleep();
}

static void sleep_resume_hook(void *user_ctx)
{
    (void)user_ctx;
    (void)esp_metalio_bt_audio_resume();
}
#endif

esp_err_t esp_metalio_bt_audio_init(const esp_metalio_bt_audio_config_t *config, void **device_handle)
{
    ESP_RETURN_ON_FALSE((config != NULL) && (device_handle != NULL) && config_valid(config), ESP_ERR_INVALID_ARG,
                        TAG, "config");
    *device_handle = NULL;
    dev_lock();
    esp_err_t err = ESP_OK;
    if (atomic_load(&s_ready)) {
        err = ESP_ERR_INVALID_STATE;
        goto out;
    }
    s_cfg = *config;
    s_suspended = false;

    /* Amplifier off before anything touches the chip supply. */
    err = pa_write(s_cfg.io_expander, false);
    if (err != ESP_OK) {
        goto out;
    }

    bool rail_on = false;
    (void)esp_metalio_power_rail_is_on(ESP_METALIO_POWER_RAIL_P14, &rail_on);
    const bool rail_was_off = !rail_on;
    /* No power cycle at boot (stock "do not reset P14 at boot"): the boot reference keeps it on. */
    err = esp_metalio_power_rail_acquire(ESP_METALIO_POWER_RAIL_P14);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "P14 acquire: %s", esp_err_to_name(err));
        goto out;
    }
    wait_chip_ready(rail_was_off);

    err = bt_link_start(&s_cfg);
    if (err != ESP_OK) {
        /* the boot reference (if any) still keeps the rail on for 4G */
        (void)esp_metalio_power_rail_release(ESP_METALIO_POWER_RAIL_P14);
        goto out;
    }
    if (s_cfg.drop_boot_ref) {
        /* From here P14 follows the real holders (this device, power/4G); needed by esp_metalio_bt_audio_reset(). */
        const esp_err_t drop = esp_metalio_power_rail_drop_boot_ref(ESP_METALIO_POWER_RAIL_P14);
        ESP_LOGI(TAG, "P14 boot reference %s", (drop == ESP_OK) ? "dropped" : "already gone");
    }
    atomic_store(&s_ready, true);
    ESP_LOGI(TAG, "BH1098G link up (P14 was %s)", rail_was_off ? "off" : "on");

    if (s_cfg.set_mode_at_init) {
        const esp_err_t mode = esp_metalio_bt_audio_set_mode(ESP_METALIO_BT_MODE_LOCAL, MODE_TIMEOUT_MS);
        if (mode != ESP_OK) {
            ESP_LOGW(TAG, "mode 1: %s (I2S has no clock until a mode is set)", esp_err_to_name(mode));
        }
    }
    if (s_cfg.read_vcom_at_init) {
        (void)esp_metalio_bt_audio_apply_vcom(NULL);
    }
    *device_handle = &s_cfg;
out:
    dev_unlock();
#if BT_AUDIO_HAS_POWER_HOOKS
    /* Outside the device mutex: power holds its own mutex while it runs the hooks (no ABBA). The hooks do
     * nothing while the device is not ready. */
    if (err == ESP_OK) {
        const esp_err_t hook = esp_metalio_power_add_sleep_hook(sleep_prepare_hook, sleep_resume_hook, NULL);
        if (hook != ESP_OK) {
            ESP_LOGW(TAG, "sleep hook: %s (call esp_metalio_bt_audio_prepare_sleep / resume)", esp_err_to_name(hook));
        }
    }
#endif
    return err;
}

esp_err_t esp_metalio_bt_audio_deinit(void *device_handle)
{
    ESP_RETURN_ON_FALSE(device_handle == &s_cfg, ESP_ERR_INVALID_ARG, TAG, "handle");
#if BT_AUDIO_HAS_POWER_HOOKS
    /* before the device mutex (see init); waits for a running sleep */
    (void)esp_metalio_power_remove_sleep_hook(sleep_prepare_hook, sleep_resume_hook, NULL);
#endif
    dev_lock();
    esp_err_t err = ESP_OK;
    if (atomic_load(&s_ready)) {
        /* not ready first: a concurrent esp_metalio_bt_audio_i2s_start() is refused from here */
        atomic_store(&s_ready, false);
        (void)pa_write(s_cfg.io_expander, false);
        esp_metalio_bt_audio_i2s_stop();
        bt_link_stop();
        err = esp_metalio_power_rail_release(ESP_METALIO_POWER_RAIL_P14);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "P14 release: %s", esp_err_to_name(err));
        }
    }
    dev_unlock();
    return err;
}

esp_err_t esp_metalio_bt_audio_set_pa(bool on)
{
    dev_lock();
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (atomic_load(&s_ready) && (!on || !s_suspended)) {
        err = pa_write(s_cfg.io_expander, on);
    } else if (!on) {
        err = ESP_OK;   /* not initialized: P04 keeps the io_expander default (low) */
    }
    dev_unlock();
    return err;
}

bool esp_metalio_bt_audio_pa_is_on(void)
{
    return atomic_load(&s_pa_on);
}

esp_err_t esp_metalio_bt_audio_prepare_sleep(void)
{
    dev_lock();
    esp_err_t err = ESP_OK;
    if (atomic_load(&s_ready) && !s_suspended) {
        s_suspended = true;   /* I2S start and PA on are refused until resume */
        err = pa_write(s_cfg.io_expander, false);
        if (err == ESP_OK) {
            bt_i2s_suspend();   /* keeps bt_i2s_wanted() for resume */
        } else {
            s_suspended = false;   /* nothing changed yet: undo, the caller aborts the sleep */
        }
    }
    dev_unlock();
    return err;
}

esp_err_t esp_metalio_bt_audio_resume(void)
{
    dev_lock();
    esp_err_t err = ESP_OK;
    if (atomic_load(&s_ready) && s_suspended) {
        s_suspended = false;
        if (bt_i2s_wanted()) {
            err = esp_metalio_bt_audio_i2s_start();
        }
    }
    dev_unlock();
    return err;
}

/* Cycle errors returned before P14 was touched (argument, refs / boot reference, nested refresh block). Every
 * other error (including ESP_ERR_TIMEOUT, also returned by a failed switch-on) is resolved by reading P14. */
static bool cycle_refused(esp_err_t err)
{
    return (err == ESP_ERR_INVALID_STATE) || (err == ESP_ERR_INVALID_ARG);
}

esp_err_t esp_metalio_bt_audio_reset(void)
{
    dev_lock();
    if (!atomic_load(&s_ready)) {
        dev_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    bt_link_lock();
    const bool pa_was_on = atomic_load(&s_pa_on);
    /* Stock order: amplifier off first, then the rail. I2S DOUT and UART TX would back-power the chip. */
    (void)pa_write(s_cfg.io_expander, false);
    bt_i2s_suspend();
    bt_link_detach_pins();
    const int64_t t0 = esp_timer_get_time();
    esp_err_t err = esp_metalio_power_rail_cycle(ESP_METALIO_POWER_RAIL_P14, ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS,
                                                 NULL, NULL);
    bool chip_reset = false;
    if (cycle_refused(err)) {
        uint32_t refs = 0;
        (void)esp_metalio_power_rail_get_refs(ESP_METALIO_POWER_RAIL_P14, &refs);
        ESP_LOGW(TAG, "reset refused (%s): P14 refs=%lu (another holder or the boot reference)",
                 esp_err_to_name(err), (unsigned long)refs);
    } else {
        /* Check the real P14 level (input register). */
        bool p14_high = true;
        const esp_err_t lvl = esp_metalio_io_expander_get_level(s_cfg.io_expander, ESP_METALIO_IO_EXPANDER_P14,
                                                                &p14_high);
        if ((lvl == ESP_OK) && !p14_high) {
            /* Switch-on failed: pins stay released; retry through the refcount (min-off wait included). */
            ESP_LOGW(TAG, "P14 still low after the cycle (%s): retrying", esp_err_to_name(err));
            (void)esp_metalio_power_rail_release(ESP_METALIO_POWER_RAIL_P14);
            err = esp_metalio_power_rail_acquire(ESP_METALIO_POWER_RAIL_P14);
            if (err != ESP_OK) {
                ESP_LOGE(TAG, "P14 back on: %s; bt_audio is down (no P14 reference held)", esp_err_to_name(err));
                atomic_store(&s_ready, false);
                bt_link_unlock();
                bt_link_stop();
                dev_unlock();
                return err;
            }
            chip_reset = true;
        } else if (err == ESP_OK) {
            chip_reset = true;
            ESP_LOGI(TAG, "P14 cycled in %lld ms", (long long)((esp_timer_get_time() - t0) / 1000));
        } else {
            /* Error with P14 high (or unreadable): treated as not cycled, the chip keeps its mode. */
            ESP_LOGW(TAG, "P14 cycle: %s with P14 high: chip kept, mode not resent", esp_err_to_name(err));
        }
        if (chip_reset) {
            vTaskDelay(pdMS_TO_TICKS(ESP_METALIO_BT_AUDIO_POWER_ON_MS));
        }
    }
    /* Only a chip known to be power-cycled forgets its mode; never send AT+RX=2 twice to a chip that kept it. */
    bt_link_attach_pins(chip_reset);
    if (chip_reset) {
        err = ESP_OK;
        if (s_cfg.set_mode_at_init) {
            err = esp_metalio_bt_audio_set_mode(ESP_METALIO_BT_MODE_LOCAL, MODE_TIMEOUT_MS);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "mode 1 after reset: %s", esp_err_to_name(err));
            }
        }
    }
    bt_link_unlock();
    /* Restore what users still want now: I2S if not stopped by its user meanwhile, then the amplifier. */
    if (bt_i2s_wanted()) {
        (void)esp_metalio_bt_audio_i2s_start();
    }
    if (pa_was_on && !s_suspended) {
        (void)pa_write(s_cfg.io_expander, true);
    }
    dev_unlock();
    return err;
}

static bool valid_panel_id(const char *text, size_t len)
{
    if ((len == 0) || (len >= PANEL_ID_MAX)) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        const char c = text[i];
        const bool ok = ((c >= 'A') && (c <= 'Z')) || ((c >= 'a') && (c <= 'z')) || ((c >= '0') && (c <= '9')) ||
                        (c == '-') || (c == '_');
        if (!ok) {
            return false;
        }
    }
    return true;
}

/* Stock record "V1|<mv>|<panel>", mv negative (-3000..-1000, step 10); canonical form only. */
static esp_err_t parse_vcom_record(const char *payload, int *vcom_mv, char *panel_id, size_t panel_id_len)
{
    if (strncmp(payload, "V1|", 3) != 0) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const char *num = payload + 3;
    const char *sep = strchr(num, '|');
    if (sep == NULL) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    char *end = NULL;
    const long mv = strtol(num, &end, 10);
    if ((end != sep) || !valid_panel_id(sep + 1, strlen(sep + 1))) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    /* re-serialize to reject "+", leading zeros or spaces, as the stock reader does */
    char canon[24];
    snprintf(canon, sizeof(canon), "%ld", mv);
    if ((strlen(canon) != (size_t)(sep - num)) || (strncmp(canon, num, (size_t)(sep - num)) != 0)) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    const long abs_mv = -mv;
    if ((abs_mv < ESP_METALIO_PANEL_VCOM_MIN_MV) || (abs_mv > ESP_METALIO_PANEL_VCOM_MAX_MV) ||
            ((abs_mv % ESP_METALIO_PANEL_VCOM_STEP_MV) != 0)) {
        ESP_LOGW(TAG, "VCOM %ld mV out of range", mv);
        return ESP_ERR_INVALID_RESPONSE;
    }
    *vcom_mv = (int)abs_mv;
    if ((panel_id != NULL) && (panel_id_len > 0)) {
        snprintf(panel_id, panel_id_len, "%s", sep + 1);
    }
    return ESP_OK;
}

esp_err_t esp_metalio_bt_audio_read_vcom(int *vcom_mv, char *panel_id, size_t panel_id_len)
{
    ESP_RETURN_ON_FALSE(vcom_mv != NULL, ESP_ERR_INVALID_ARG, TAG, "vcom_mv");
    char payload[200];
    esp_err_t err = esp_metalio_bt_audio_read_slot(ESP_METALIO_BT_AUDIO_VCOM_SLOT, payload, sizeof(payload),
                                                   VCOM_TIMEOUT_MS);
    if (err == ESP_OK) {
        err = parse_vcom_record(payload, vcom_mv, panel_id, panel_id_len);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "slot %d: invalid record '%s'", ESP_METALIO_BT_AUDIO_VCOM_SLOT, payload);
        }
    } else {
        ESP_LOGW(TAG, "slot %d: %s%s%s", ESP_METALIO_BT_AUDIO_VCOM_SLOT, esp_err_to_name(err),
                 payload[0] ? " reply " : "", payload);
    }
    return err;
}

esp_err_t esp_metalio_bt_audio_apply_vcom(int *vcom_mv)
{
    int mv = 0;
    char panel[PANEL_ID_MAX];
    esp_err_t err = esp_metalio_bt_audio_read_vcom(&mv, panel, sizeof(panel));
    if (err == ESP_OK) {
        err = esp_metalio_panel_set_vcom_mv(mv);
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "VCOM %d mV (panel %s) from slot %d", mv, panel, ESP_METALIO_BT_AUDIO_VCOM_SLOT);
        if (vcom_mv != NULL) {
            *vcom_mv = mv;
        }
    } else {
        ESP_LOGW(TAG, "VCOM not applied (%s): panel keeps its VCOM (set %d mV, 0 = driver default)",
                 esp_err_to_name(err), esp_metalio_panel_get_vcom_mv(0));
    }
    return err;
}
