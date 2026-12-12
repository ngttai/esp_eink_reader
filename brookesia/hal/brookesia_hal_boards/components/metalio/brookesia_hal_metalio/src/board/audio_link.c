/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * BH1098G AT link over UART. Rewritten from the esp_reader bt-audio spike (components/metalio_bt_audio/bt_link.c),
 * itself based on the Claw4 BSP (metalio_claw4_bt.c) and the stock protocol notes (docs/ble_chip-audio-protocol.md,
 * MIT). A request/reply waiter lets any command wait for its reply.
 */
#include <ctype.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_check.h"
#include "esp_private/esp_gpio_reserve.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "audio_private.h"

static const char *TAG = "metalio_bt_link";

#define LINE_MAX_LEN      256
#define EXPECT_MAX_LEN    64
#define PRE_MODE_MS       700   /* after AT+RX / AT+TX, before AT+MODE (stock and Claw4) */
#define MODE_ATTEMPT_MS   1500  /* one AT+MODE attempt: on the device the first one after AT+TX / AT+RX often gets
                                   no reply, the second is answered in ~170 ms (2026-12-04, chip V1.00) */
#define RX_TASK_STACK     4096
#define RX_TASK_PRIO      6
#define RX_READ_TIMEOUT   50
#define UART_RX_BUF_SIZE  2048

static bool s_started;                  /* under s_txn_mtx */
static int s_uart = -1;
static int s_tx_gpio = -1;
static int s_rx_gpio = -1;
static atomic_int s_mode;               /* esp_metalio_bt_mode_t confirmed by "SET MODE n" */
static atomic_bool s_connected;
static atomic_bool s_line_reset;        /* rx task drops its partial line (after a power cycle) */
static atomic_bool s_stop;
static int s_pre_sent;                  /* AT+RX/TX sent for this mode, AT+MODE not confirmed (under s_txn_mtx) */
static esp_metalio_bt_line_cb_t s_cb;   /* under s_wait_mtx */
static void *s_cb_ctx;

static SemaphoreHandle_t s_send_mtx;    /* one command on the wire at a time */
static SemaphoreHandle_t s_txn_mtx;     /* recursive: start/stop, one exchange / mode change / scan at a time */
static SemaphoreHandle_t s_wait_mtx;    /* waiter, scan list and callback, shared with the rx task */
static SemaphoreHandle_t s_wait_sem;
static SemaphoreHandle_t s_rx_done;     /* given by the rx task when it exits */

static char s_expect[EXPECT_MAX_LEN];
static char *s_wait_out;
static size_t s_wait_out_len;
static bool s_wait_hit;

static bool s_scanning;
static esp_metalio_bt_device_t s_dev[ESP_METALIO_BT_MAX_DEVICES];
static int s_dev_count;

static void create_sync(void)
{
    /* Static storage, created once from the first (single) init caller. */
    static StaticSemaphore_t st[5];
    if (s_txn_mtx == NULL) {
        s_send_mtx = xSemaphoreCreateMutexStatic(&st[0]);
        s_wait_mtx = xSemaphoreCreateMutexStatic(&st[1]);
        s_wait_sem = xSemaphoreCreateBinaryStatic(&st[2]);
        s_rx_done = xSemaphoreCreateBinaryStatic(&st[3]);
        s_txn_mtx = xSemaphoreCreateRecursiveMutexStatic(&st[4]);
    }
}

/* Input without pull: drives nothing into the chip, also while it is unpowered (gpio_reset_pin would pull up). */
static void release_pin(int gpio)
{
    if (gpio >= 0) {
        gpio_set_direction((gpio_num_t)gpio, GPIO_MODE_INPUT);
        gpio_set_pull_mode((gpio_num_t)gpio, GPIO_FLOATING);
    }
}

/*
 * Allowlist (stock docs/ble_chip-audio-protocol.md): read-only queries and non-persistent BT controls. Everything
 * else is refused, in particular the persistent writes (AT+WDATA / AT+FLUSHDATA: slot 470 holds the panel VCOM;
 * AT+SLBN) and the link settings (AT+SUARTBAUD, AT+SAMPLE). AT+RX / AT+TX / AT+MODE toggle when sent
 * twice, so only set_mode() sends them (`internal`); AT+SHORTCUT only from hid_key() with a key of its list. Only printable ASCII is accepted (no CR / LF: one command).
 * The command name (text before '=', upper case, white space removed) must match exactly.
 */
static bool command_allowed(const char *cmd, bool internal)
{
    static const char *const k_allowed[] = {
        "AT", "AT+GVER", "AT+RDATA", "AT+GLBN", "AT+INQUIRING", "AT+CONNECT", "AT+PP", "AT+BTSCO",
        "AT+PREV", "AT+NEXT", "AT+VOLUP", "AT+VOLDOWN",
    };
    static const char *const k_mode[] = {"AT+RX", "AT+TX", "AT+MODE", "AT+SHORTCUT"};
    char name[24];
    size_t n = 0;
    bool in_name = true;
    for (const char *p = cmd; *p != '\0'; p++) {
        if ((*p < 0x20) || (*p > 0x7E)) {
            return false;
        }
        if (!in_name || (*p == ' ')) {
            continue;
        }
        if (*p == '=') {
            in_name = false;
            continue;
        }
        if (n >= sizeof(name) - 1) {
            return false;
        }
        name[n++] = (char)toupper((unsigned char)*p);
    }
    name[n] = '\0';
    if (strncmp(name, "AT", 2) != 0) {
        return false;
    }
    for (size_t i = 0; i < sizeof(k_mode) / sizeof(k_mode[0]); i++) {
        if (strcmp(name, k_mode[i]) == 0) {
            return internal;
        }
    }
    for (size_t i = 0; i < sizeof(k_allowed) / sizeof(k_allowed[0]); i++) {
        if (strcmp(name, k_allowed[i]) == 0) {
            return true;
        }
    }
    return false;
}

/* pat occurs in line not glued to a preceding letter */
static bool has_word(const char *line, const char *pat)
{
    for (const char *p = strstr(line, pat); p != NULL; p = strstr(p + 1, pat)) {
        if ((p == line) || !isalpha((unsigned char)p[-1])) {
            return true;
        }
    }
    return false;
}

static bool match_any(const char *line, const char *patterns)
{
    char one[EXPECT_MAX_LEN];
    const char *p = patterns;
    while (*p != '\0') {
        const char *bar = strchr(p, '|');
        const size_t n = (bar != NULL) ? (size_t)(bar - p) : strlen(p);
        if ((n > 0) && (n < sizeof(one))) {
            memcpy(one, p, n);
            one[n] = '\0';
            /* "^TEXT": the whole line must be TEXT; otherwise TEXT at a word start */
            if ((one[0] == '^') ? (strcmp(line, one + 1) == 0) : has_word(line, one)) {
                return true;
            }
        }
        if (bar == NULL) {
            break;
        }
        p = bar + 1;
    }
    return false;
}

/* "AT+BT:<12 hex digits><name>", no separator (Claw4 parse_device) */
static bool parse_device(const char *line, esp_metalio_bt_device_t *d)
{
    static const char prefix[] = "AT+BT:";
    if (strncmp(line, prefix, sizeof(prefix) - 1) != 0) {
        return false;
    }
    const char *p = line + sizeof(prefix) - 1;
    for (int i = 0; i < ESP_METALIO_BT_ADDR_LEN; i++) {
        if (!isxdigit((unsigned char)p[i])) {
            return false;
        }
    }
    memcpy(d->addr, p, ESP_METALIO_BT_ADDR_LEN);
    d->addr[ESP_METALIO_BT_ADDR_LEN] = '\0';
    snprintf(d->name, sizeof(d->name), "%s", p + ESP_METALIO_BT_ADDR_LEN);
    return true;
}

static void track_state(const char *line)
{
    const char *m = strstr(line, "SET MODE ");
    if ((m != NULL) && (m[9] >= '1') && (m[9] <= '6') && ((m[10] == '\0') || (m[10] == ' '))) {
        const int mode = m[9] - '0';
        atomic_store(&s_mode, (mode <= ESP_METALIO_BT_MODE_SINK || mode == ESP_METALIO_BT_MODE_HID)
                     ? mode : ESP_METALIO_BT_MODE_UNKNOWN);
        if (mode != ESP_METALIO_BT_MODE_SOURCE) {
            atomic_store(&s_connected, false);
        }
    } else if (strstr(line, "RECONNECT") != NULL) {
        if (strstr(line, "SUCCESS") != NULL) {
            atomic_store(&s_connected, true);
        }
    } else if (strncmp(line, "SLC ", 4) == 0) {
        /* "SLC CONNECT TIMEOUT" right after "CONNECT SUCCESS": only the call (HFP) link failed, the music link is
           up (a Claw4 as the speaker, 2026-12-04) */
    } else if (has_word(line, "CONNECT SUCCESS")) {
        atomic_store(&s_connected, true);
    } else if (has_word(line, "CONNECT TIMEOUT") || (strstr(line, "REMOTE DISCON") != NULL)) {
        atomic_store(&s_connected, false);
    }
}

static void on_line(char *line)
{
    while ((*line != '\0') && isspace((unsigned char)*line)) {
        line++;
    }
    size_t len = strlen(line);
    while ((len > 0) && isspace((unsigned char)line[len - 1])) {
        line[--len] = '\0';
    }
    if (len == 0) {
        return;
    }
    ESP_LOGI(TAG, "RX %s", line);
    track_state(line);

    xSemaphoreTake(s_wait_mtx, portMAX_DELAY);
    esp_metalio_bt_device_t d;
    if (s_scanning && parse_device(line, &d)) {
        bool known = false;
        for (int i = 0; i < s_dev_count; i++) {
            known = known || (strcmp(s_dev[i].addr, d.addr) == 0);
        }
        if (!known && (s_dev_count < ESP_METALIO_BT_MAX_DEVICES)) {
            s_dev[s_dev_count++] = d;
        }
    }
    if ((s_expect[0] != '\0') && !s_wait_hit && match_any(line, s_expect)) {
        if ((s_wait_out != NULL) && (s_wait_out_len > 0)) {
            snprintf(s_wait_out, s_wait_out_len, "%s", line);
        }
        s_wait_hit = true;
        xSemaphoreGive(s_wait_sem);
    }
    const esp_metalio_bt_line_cb_t cb = s_cb;
    void *ctx = s_cb_ctx;
    xSemaphoreGive(s_wait_mtx);

    if (cb != NULL) {
        cb(line, ctx);
    }
}

static void rx_task(void *arg)
{
    (void)arg;
    static char line[LINE_MAX_LEN];
    uint8_t buf[64];
    size_t n = 0;
    bool overflow = false;
    while (!atomic_load(&s_stop)) {
        const int got = uart_read_bytes(s_uart, buf, sizeof(buf), pdMS_TO_TICKS(RX_READ_TIMEOUT));
        if (atomic_load(&s_line_reset)) {
            uart_flush_input(s_uart);   /* this task owns the reads: no RX mutex contention */
            atomic_store(&s_line_reset, false);   /* after the flush: attach waits for this */
            n = 0;
            overflow = false;
            continue;   /* bytes read across a power cycle are noise */
        }
        for (int i = 0; i < got; i++) {
            const uint8_t b = buf[i];
            if ((b == '\r') || (b == '\n')) {   /* the chip ends lines with CR, LF or CRLF */
                line[n] = '\0';
                if (overflow) {
                    ESP_LOGW(TAG, "RX line too long, dropped");
                } else {
                    on_line(line);
                }
                n = 0;
                overflow = false;
            } else if ((b < 0x20) && (b != '\t')) {
                /* control byte (binary GPIO-extension frames are not used): skip */
            } else if (n < sizeof(line) - 1) {
                line[n++] = (char)b;   /* names may carry UTF-8 bytes */
            } else {
                overflow = true;
            }
        }
    }
    xSemaphoreGive(s_rx_done);
    vTaskDelete(NULL);
}

esp_err_t bt_link_start(const esp_metalio_bt_audio_config_t *config)
{
    ESP_RETURN_ON_FALSE(config != NULL, ESP_ERR_INVALID_ARG, TAG, "config");
    create_sync();
    xSemaphoreTakeRecursive(s_txn_mtx, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s_started) {
        goto out;
    }
    const uart_config_t uc = {
        .baud_rate = config->baud_rate,
        .data_bits = UART_DATA_8_BITS,
        .parity = UART_PARITY_DISABLE,
        .stop_bits = UART_STOP_BITS_1,
        .flow_ctrl = UART_HW_FLOWCTRL_DISABLE,
        .source_clk = UART_SCLK_DEFAULT,
    };
    s_uart = config->uart_num;
    s_tx_gpio = config->uart_tx_gpio;
    s_rx_gpio = config->uart_rx_gpio;
    err = uart_driver_install(s_uart, UART_RX_BUF_SIZE, 0, 0, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "UART%d install: %s", s_uart, esp_err_to_name(err));
        goto out;
    }
    err = uart_param_config(s_uart, &uc);
    if (err == ESP_OK) {
        err = uart_set_pin(s_uart, s_tx_gpio, s_rx_gpio, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (err == ESP_OK) {
        atomic_store(&s_stop, false);
        atomic_store(&s_line_reset, false);
        xSemaphoreTake(s_rx_done, 0);
        if (xTaskCreate(rx_task, "bt_rx", RX_TASK_STACK, NULL, RX_TASK_PRIO, NULL) != pdPASS) {
            err = ESP_ERR_NO_MEM;
        }
    }
    if (err != ESP_OK) {
        uart_driver_delete(s_uart);
        ESP_LOGE(TAG, "start: %s", esp_err_to_name(err));
        goto out;
    }
    atomic_store(&s_mode, ESP_METALIO_BT_MODE_UNKNOWN);
    atomic_store(&s_connected, false);
    s_pre_sent = 0;
    s_started = true;
    ESP_LOGI(TAG, "UART%d TX=%d RX=%d %d baud", s_uart, s_tx_gpio, s_rx_gpio, config->baud_rate);
out:
    xSemaphoreGiveRecursive(s_txn_mtx);
    return err;
}

void bt_link_stop(void)
{
    if (s_txn_mtx == NULL) {
        return;
    }
    xSemaphoreTakeRecursive(s_txn_mtx, portMAX_DELAY);
    if (s_started) {
        atomic_store(&s_stop, true);
        /* the rx task leaves within one read timeout */
        xSemaphoreTake(s_rx_done, portMAX_DELAY);
        uart_driver_delete(s_uart);
        release_pin(s_tx_gpio);
        release_pin(s_rx_gpio);
        s_started = false;
        atomic_store(&s_mode, ESP_METALIO_BT_MODE_UNKNOWN);
        atomic_store(&s_connected, false);
    }
    xSemaphoreGiveRecursive(s_txn_mtx);
}

void bt_link_lock(void)
{
    create_sync();
    xSemaphoreTakeRecursive(s_txn_mtx, portMAX_DELAY);
}

void bt_link_unlock(void)
{
    xSemaphoreGiveRecursive(s_txn_mtx);
}

void bt_link_detach_pins(void)
{
    if (!s_started) {
        return;
    }
    /* TX idles high: left driven it would back-power the unpowered chip through its IO diodes. */
    uart_wait_tx_done(s_uart, pdMS_TO_TICKS(100));
    release_pin(s_tx_gpio);
    release_pin(s_rx_gpio);   /* no pull-up into the unpowered chip; noise is dropped after power-up */
}

void bt_link_attach_pins(bool chip_reset)
{
    if (chip_reset) {
        atomic_store(&s_mode, ESP_METALIO_BT_MODE_UNKNOWN);
        atomic_store(&s_connected, false);
        s_pre_sent = 0;
    }
    if (!s_started) {
        return;
    }
    /* IDF 6.2 uart_release_pin() keeps its released mask in a uint32_t, so GPIO >= 32 (TX 39, RX 38) is never
     * revoked and re-setting the pins logged "uart: GPIO 39 is not usable, maybe used by others": revoke them
     * first (they belong to this link only). */
    esp_gpio_revoke(((s_tx_gpio >= 0) ? (1ULL << s_tx_gpio) : 0) | ((s_rx_gpio >= 0) ? (1ULL << s_rx_gpio) : 0));
    uart_set_pin(s_uart, s_tx_gpio, s_rx_gpio, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    /* The rx task drops the power-up noise itself (uart_flush_input there). Calling it from this task starved on
     * the driver's RX mutex: rx_task re-takes it right after each uart_read_bytes() (HW 2026-11-28, `bt reset`). */
    atomic_store(&s_line_reset, true);
    /* Wait (bounded) for the rx task to flush, so the reply to the next command is not dropped with the noise. */
    const TickType_t start = xTaskGetTickCount();
    const TickType_t limit = pdMS_TO_TICKS(2 * RX_READ_TIMEOUT + 20) + 1;
    while (atomic_load(&s_line_reset) && ((xTaskGetTickCount() - start) < limit)) {
        vTaskDelay(1);
    }
}

static esp_err_t link_send(const char *cmd, bool internal)
{
    ESP_RETURN_ON_FALSE(cmd != NULL, ESP_ERR_INVALID_ARG, TAG, "cmd");
    if (!command_allowed(cmd, internal)) {
        ESP_LOGE(TAG, "refused (not in the allowlist): %s", cmd);
        return ESP_ERR_NOT_ALLOWED;
    }
    ESP_RETURN_ON_FALSE(s_txn_mtx != NULL, ESP_ERR_INVALID_STATE, TAG, "not started");
    /* the transaction mutex orders this against start / stop (s_started, s_uart) */
    xSemaphoreTakeRecursive(s_txn_mtx, portMAX_DELAY);
    if (!s_started) {
        xSemaphoreGiveRecursive(s_txn_mtx);
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_send_mtx, portMAX_DELAY);
    const size_t len = strlen(cmd);
    bool ok = (uart_write_bytes(s_uart, cmd, len) == (int)len);
    ok = ok && (uart_write_bytes(s_uart, "\r\n", 2) == 2);
    xSemaphoreGive(s_send_mtx);
    xSemaphoreGiveRecursive(s_txn_mtx);
    ESP_LOGI(TAG, "TX %s", cmd);
    return ok ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_metalio_bt_audio_send(const char *cmd)
{
    return link_send(cmd, false);
}

static esp_err_t link_exchange(const char *cmd, const char *expect, char *out, size_t out_len, uint32_t timeout_ms,
                               bool internal)
{
    ESP_RETURN_ON_FALSE((expect != NULL) && (expect[0] != '\0') && (strlen(expect) < EXPECT_MAX_LEN),
                        ESP_ERR_INVALID_ARG, TAG, "expect");
    ESP_RETURN_ON_FALSE(s_txn_mtx != NULL, ESP_ERR_INVALID_STATE, TAG, "not started");
    if ((out != NULL) && (out_len > 0)) {
        out[0] = '\0';
    }
    if ((cmd != NULL) && !command_allowed(cmd, internal)) {
        ESP_LOGE(TAG, "refused (not in the allowlist): %s", cmd);
        return ESP_ERR_NOT_ALLOWED;
    }
    xSemaphoreTakeRecursive(s_txn_mtx, portMAX_DELAY);
    if (!s_started) {
        xSemaphoreGiveRecursive(s_txn_mtx);
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_wait_mtx, portMAX_DELAY);
    snprintf(s_expect, sizeof(s_expect), "%s", expect);
    s_wait_out = out;
    s_wait_out_len = out_len;
    s_wait_hit = false;
    xSemaphoreTake(s_wait_sem, 0);   /* drop a give left over from an earlier exchange */
    xSemaphoreGive(s_wait_mtx);

    const esp_err_t err = (cmd != NULL) ? link_send(cmd, internal) : ESP_OK;
    if (err == ESP_OK) {
        xSemaphoreTake(s_wait_sem, pdMS_TO_TICKS(timeout_ms));
    }

    xSemaphoreTake(s_wait_mtx, portMAX_DELAY);
    const bool hit = s_wait_hit;
    s_expect[0] = '\0';
    s_wait_out = NULL;
    s_wait_out_len = 0;
    xSemaphoreGive(s_wait_mtx);

    xSemaphoreGiveRecursive(s_txn_mtx);
    if (err != ESP_OK) {
        return err;
    }
    return hit ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t esp_metalio_bt_audio_exchange(const char *cmd, const char *expect, char *out, size_t out_len,
                                        uint32_t timeout_ms)
{
    return link_exchange(cmd, expect, out, out_len, timeout_ms, false);
}

esp_err_t esp_metalio_bt_audio_set_mode(esp_metalio_bt_mode_t mode, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(((mode >= ESP_METALIO_BT_MODE_LOCAL) && (mode <= ESP_METALIO_BT_MODE_SINK)) ||
                        (mode == ESP_METALIO_BT_MODE_HID), ESP_ERR_INVALID_ARG, TAG, "mode");
    ESP_RETURN_ON_FALSE(s_txn_mtx != NULL, ESP_ERR_INVALID_STATE, TAG, "not started");
    static const char *const pre[] = {"AT+RX=2", "AT+TX=1", "AT+RX=1"};
    char set[16];
    char expect[16];
    char expect_any[40];
    snprintf(set, sizeof(set), "AT+MODE=%d", (int)mode);
    snprintf(expect, sizeof(expect), "SET MODE %d", (int)mode);
    snprintf(expect_any, sizeof(expect_any), "%s|SET MODE ERR|ERROR|FAIL", expect);

    xSemaphoreTakeRecursive(s_txn_mtx, portMAX_DELAY);
    esp_err_t err = s_started ? ESP_OK : ESP_ERR_INVALID_STATE;
    const int before = atomic_load(&s_mode);
    if ((err == ESP_OK) && (before != (int)mode)) {
        atomic_store(&s_mode, ESP_METALIO_BT_MODE_UNKNOWN);
        /* AT+RX/AT+TX toggles when sent twice: after a failed attempt for the same mode only AT+MODE is retried.
           Mode 5 has no AT+RX/AT+TX (stock Bluetooth_apply_mode_commands). */
        if ((mode != ESP_METALIO_BT_MODE_HID) && (s_pre_sent != (int)mode)) {
            /* the 700 ms wait doubles as the error window (stock metalio_audio.cc ApplyMode) */
            char reply[LINE_MAX_LEN];
            err = link_exchange(pre[mode - 1], "^ERROR|^FAIL", reply, sizeof(reply), PRE_MODE_MS, true);
            if (err == ESP_OK) {
                ESP_LOGW(TAG, "%s: '%s'", pre[mode - 1], reply);
                err = ESP_FAIL;   /* refused: not toggled, the next attempt sends it again */
            } else if (err == ESP_ERR_TIMEOUT) {
                s_pre_sent = (int)mode;
                err = ESP_OK;
            }
        }
        if (err == ESP_OK) {
            char reply[LINE_MAX_LEN];
            err = ESP_ERR_TIMEOUT;
            const uint32_t attempt_ms = (timeout_ms < MODE_ATTEMPT_MS) ? timeout_ms : MODE_ATTEMPT_MS;
            for (int attempt = 0; (attempt < 3) && (err != ESP_OK); attempt++) {
                err = link_exchange(set, expect_any, reply, sizeof(reply), attempt_ms, true);
                if ((err == ESP_OK) && (strstr(reply, expect) == NULL)) {
                    ESP_LOGW(TAG, "%s: '%s'", set, reply);
                    /* "SET MODE ERR": this chip firmware has no such mode (V1.00 has no mode 5) */
                    err = (strstr(reply, "SET MODE ERR") != NULL) ? ESP_ERR_NOT_SUPPORTED : ESP_FAIL;
                    break;   /* the chip refused: retrying the same command will not help */
                }
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "%s: no reply (attempt %d/3)", set, attempt + 1);
                }
            }
            if (err == ESP_OK) {
                s_pre_sent = 0;
            } else if ((err == ESP_ERR_NOT_SUPPORTED) && (mode == ESP_METALIO_BT_MODE_HID)) {
                atomic_store(&s_mode, before); /* nothing was sent but AT+MODE=5, refused: the chip kept its mode */
            }
        }
    }
    xSemaphoreGiveRecursive(s_txn_mtx);
    return err;
}

esp_err_t esp_metalio_bt_audio_hid_key(const char *key, uint32_t timeout_ms)
{
    static const char *const k_keys[] = {
        "A", "B", "1", "ENTER", "SPACE", "TAB", "ESC", "BACKSPACE", "DELETE", "LEFT", "RIGHT", "UP", "DOWN",
        "CTRL+A", "CTRL+C", "CTRL+V", "ALT+TAB", "WIN+D", "ALT,DOWN", "ALT,UP", "RELEASE",
    };
    ESP_RETURN_ON_FALSE(key != NULL, ESP_ERR_INVALID_ARG, TAG, "key");
    bool known = false;
    for (size_t i = 0; (i < sizeof(k_keys) / sizeof(k_keys[0])) && !known; i++) {
        known = strcmp(key, k_keys[i]) == 0;
    }
    if (!known) {
        ESP_LOGE(TAG, "HID key not in the list: %s", key);
        return ESP_ERR_NOT_ALLOWED;
    }
    char cmd[40];
    char reply[LINE_MAX_LEN];
    snprintf(cmd, sizeof(cmd), "AT+SHORTCUT=%s", key);
    esp_err_t err = link_exchange(cmd, "AT+SHORTCUT=OK|AT+SHORTCUT=ERR|AT+SHORTCUT=DISCONNECTED|^AT ERROR", reply,
                                  sizeof(reply), timeout_ms, true);
    if (err == ESP_OK) {
        err = (strstr(reply, "=OK") != NULL) ? ESP_OK
              : (strstr(reply, "=DISCONNECTED") != NULL) ? ESP_ERR_INVALID_STATE
              : (strcmp(reply, "AT ERROR") == 0) ? ESP_ERR_NOT_SUPPORTED : ESP_ERR_INVALID_RESPONSE;
    }
    return err;
}

esp_metalio_bt_mode_t esp_metalio_bt_audio_get_mode(void)
{
    return (esp_metalio_bt_mode_t)atomic_load(&s_mode);
}

bool esp_metalio_bt_audio_is_connected(void)
{
    return atomic_load(&s_connected);
}

esp_err_t esp_metalio_bt_audio_query_version(char *out, size_t len, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE((out != NULL) && (len > 0), ESP_ERR_INVALID_ARG, TAG, "out");
    char line[LINE_MAX_LEN];
    esp_err_t err = esp_metalio_bt_audio_exchange("AT+GVER=1", "AT+GVER=V|ERROR", line, sizeof(line), timeout_ms);
    if (err == ESP_OK) {
        const char *v = strstr(line, "AT+GVER=V");
        snprintf(out, len, "%s", (v != NULL) ? v + strlen("AT+GVER=") : line);
        if (v == NULL) {
            err = ESP_ERR_INVALID_RESPONSE;
        }
    }
    return err;
}

esp_err_t esp_metalio_bt_audio_read_slot(int slot, char *out, size_t len, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE((slot >= 0) && (slot <= 999) && (out != NULL) && (len > 0), ESP_ERR_INVALID_ARG, TAG,
                        "arg");
    char cmd[24];
    char prefix[24];
    char expect[40];
    char line[LINE_MAX_LEN];
    snprintf(cmd, sizeof(cmd), "AT+RDATA=%d", slot);
    snprintf(prefix, sizeof(prefix), "AT+RDATA=%d,", slot);
    /* as the stock reader: any "AT+RDATA=" line or a whole-line ERROR / FAIL, then the "<slot>," prefix */
    /* BH1098G V1.00 answers "AT ERROR" (no AT+RDATA before V1.08, HW 2026-11-28): fail fast, not on timeout */
    snprintf(expect, sizeof(expect), "AT+RDATA=|^ERROR|^FAIL|^AT ERROR");
    out[0] = '\0';
    const esp_err_t err = esp_metalio_bt_audio_exchange(cmd, expect, line, sizeof(line), timeout_ms);
    if (err != ESP_OK) {
        return err;
    }
    if (strncmp(line, prefix, strlen(prefix)) != 0) {
        snprintf(out, len, "%s", line);
        const bool refused = (strncmp(line, "AT ERROR", 8) == 0) || (strncmp(line, "ERROR", 5) == 0) ||
                             (strncmp(line, "FAIL", 4) == 0);
        return refused ? ESP_ERR_NOT_SUPPORTED : ESP_ERR_INVALID_RESPONSE;
    }
    snprintf(out, len, "%s", line + strlen(prefix));
    return ESP_OK;
}

int esp_metalio_bt_audio_scan(esp_metalio_bt_device_t *out, int max, uint32_t timeout_ms)
{
    if ((out == NULL) || (max <= 0) || (s_txn_mtx == NULL) ||
            (atomic_load(&s_mode) != ESP_METALIO_BT_MODE_SOURCE)) {
        ESP_LOGW(TAG, "scan: needs mode 2");
        return 0;
    }
    xSemaphoreTakeRecursive(s_txn_mtx, portMAX_DELAY);
    xSemaphoreTake(s_wait_mtx, portMAX_DELAY);
    s_dev_count = 0;
    s_scanning = true;
    xSemaphoreGive(s_wait_mtx);

    const esp_err_t err = esp_metalio_bt_audio_exchange("AT+INQUIRING", "INQ COMPLETE", NULL, 0, timeout_ms);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "scan: %s (no cancel command: the chip may still be inquiring)", esp_err_to_name(err));
    }

    xSemaphoreTake(s_wait_mtx, portMAX_DELAY);
    s_scanning = false;
    const int n = (s_dev_count < max) ? s_dev_count : max;
    memcpy(out, s_dev, sizeof(esp_metalio_bt_device_t) * (size_t)n);
    xSemaphoreGive(s_wait_mtx);
    xSemaphoreGiveRecursive(s_txn_mtx);
    return n;
}

esp_err_t esp_metalio_bt_audio_connect(const char *addr, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE((addr != NULL) && (strlen(addr) == ESP_METALIO_BT_ADDR_LEN), ESP_ERR_INVALID_ARG, TAG,
                        "addr");
    for (int i = 0; i < ESP_METALIO_BT_ADDR_LEN; i++) {
        ESP_RETURN_ON_FALSE(isxdigit((unsigned char)addr[i]), ESP_ERR_INVALID_ARG, TAG, "addr");
    }
    char cmd[32];
    char line[LINE_MAX_LEN];
    snprintf(cmd, sizeof(cmd), "AT+CONNECT=%s", addr);
    /* "^CONNECT TIMEOUT": not "SLC CONNECT TIMEOUT" (call link only) */
    static const char k_expect[] = "CONNECT SUCCESS|^CONNECT TIMEOUT|CONNECT FAIL|ERROR";
    const TickType_t start = xTaskGetTickCount();
    esp_err_t err = esp_metalio_bt_audio_exchange(cmd, k_expect, line, sizeof(line), timeout_ms);
    /* After "CONNECT TIMEOUT" the chip tries again by itself: with a Claw4 as the speaker, CONNECT TIMEOUT then
       CONNECT SUCCESS 4 s later (2026-12-04). Keep waiting until timeout_ms. */
    while ((err == ESP_OK) && (strcmp(line, "CONNECT TIMEOUT") == 0)) {
        const uint32_t spent = (uint32_t)pdTICKS_TO_MS(xTaskGetTickCount() - start);
        if (spent >= timeout_ms) {
            break;
        }
        err = esp_metalio_bt_audio_exchange(NULL, k_expect, line, sizeof(line), timeout_ms - spent);
        if (err == ESP_ERR_TIMEOUT) {
            /* it said TIMEOUT and never connected (a SUCCESS between the two waits is still seen here) */
            return atomic_load(&s_connected) ? ESP_OK : ESP_FAIL;
        }
    }
    if (err != ESP_OK) {
        return err;
    }
    return has_word(line, "CONNECT SUCCESS") ? ESP_OK : ESP_FAIL;
}

void esp_metalio_bt_audio_set_line_callback(esp_metalio_bt_line_cb_t cb, void *user_ctx)
{
    create_sync();
    xSemaphoreTake(s_wait_mtx, portMAX_DELAY);
    s_cb = cb;
    s_cb_ctx = user_ctx;
    xSemaphoreGive(s_wait_mtx);
}
