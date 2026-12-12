/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Feature `audio` (branch task/bm-audio): BH1098G BT audio chip (`bt_audio`), amplifier P04, I2S.
 * Commands: bt at|reset|vcom|mode|ver|status, amp on|off, tone <hz> <ms> [vol], mic <ms>.
 * Selftest: init bt_audio (acquires P14), "AT+GVER=1" -> version, read the VCOM record (slot 470, read only).
 */
#include <ctype.h>
#include <math.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "brookesia/hal_metalio/board/audio.h"
#include "brookesia/hal_metalio/board/panel.h"
#include "brookesia/hal_metalio/board/shared_pins.h"
#include "bm_test.h"

#define BT_DEVICE "bt_audio"
#define AT_WAIT_MS 1000
#define TONE_CHUNK 160
#define TONE_AMPLITUDE 16000.0f
#define TONE_MAX_MS 10000

static atomic_int s_lines;

static void print_line(const char *line, void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&s_lines, 1);
    bm_test_log("bt: < %s", line);
}

static bool device_ready(const char *who)
{
    if (bm_test_get_device(BT_DEVICE) == NULL) {
        bm_test_log("%s: bt_audio unavailable (init failed, see log)", who);
        return false;
    }
    return true;
}

static int bt_at(int argc, char **argv)
{
    char cmd[128] = {0};
    size_t len = 0;
    for (int i = 2; i < argc; ++i) {
        const int n = snprintf(cmd + len, sizeof(cmd) - len, "%s%s", (i > 2) ? " " : "", argv[i]);
        if ((n < 0) || ((size_t)n >= sizeof(cmd) - len)) {
            bm_test_log("bt: command too long");
            return 1;
        }
        len += (size_t)n;
    }
    if ((len == 0) || (toupper((unsigned char)cmd[0]) != 'A') || (toupper((unsigned char)cmd[1]) != 'T')) {
        bm_test_log("bt: usage: bt at AT... (for example bt at AT+GVER=1)");
        return 1;
    }
    /* Mode commands go through set_mode (AT+RX/AT+TX toggle when sent twice). Persistent writes are refused by
     * esp_metalio_bt_audio_send() itself (ESP_ERR_NOT_ALLOWED). */
    char upper[sizeof(cmd)];
    size_t un = 0;
    for (size_t i = 0; i < len; ++i) {
        if (cmd[i] != ' ') {
            upper[un++] = (char)toupper((unsigned char)cmd[i]);
        }
    }
    upper[un] = '\0';
    if ((strncmp(upper, "AT+RX", 5) == 0) || (strncmp(upper, "AT+TX", 5) == 0) ||
            (strncmp(upper, "AT+MODE", 7) == 0)) {
        bm_test_log("bt: use 'bt mode <1|2|3>' for AT+RX / AT+TX / AT+MODE");
        return 1;
    }
    atomic_store(&s_lines, 0);
    esp_metalio_bt_audio_set_line_callback(print_line, NULL);
    const esp_err_t ret = esp_metalio_bt_audio_send(cmd);
    if (ret == ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(AT_WAIT_MS));
    }
    esp_metalio_bt_audio_set_line_callback(NULL, NULL);
    bm_test_log("bt: > %s -> %s, %d line(s) in %d ms", cmd, esp_err_to_name(ret), atomic_load(&s_lines),
                AT_WAIT_MS);
    return (ret == ESP_OK) ? 0 : 1;
}

static int bt_status(void)
{
    uint32_t refs = 0;
    (void)esp_metalio_power_rail_get_refs(ESP_METALIO_POWER_RAIL_P14, &refs);
    bm_test_log("bt: ready=%d mode=%d connected=%d pa=%d i2s=%d volume=%u P14 refs=%lu panel VCOM=%d (0 = default)",
                esp_metalio_bt_audio_is_ready(), (int)esp_metalio_bt_audio_get_mode(),
                esp_metalio_bt_audio_is_connected(), esp_metalio_bt_audio_pa_is_on(),
                esp_metalio_bt_audio_i2s_running(), esp_metalio_bt_audio_get_volume(), (unsigned long)refs,
                esp_metalio_panel_get_vcom_mv(0));
    return 0;
}

static int cmd_bt(int argc, char **argv)
{
    if (argc < 2) {
        bm_test_log("bt: usage: bt at <AT...> | reset | vcom | mode <1|2|3> | ver | status");
        return 1;
    }
    if (!device_ready("bt")) {
        return 1;
    }
    const char *sub = argv[1];
    if (strcmp(sub, "at") == 0) {
        return bt_at(argc, argv);
    }
    if (strcmp(sub, "status") == 0) {
        return bt_status();
    }
    if (strcmp(sub, "reset") == 0) {
        bm_test_log("bt: reset (P04 off, P14 low %d ms; BT chip and amplifier lose power)",
                    ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS);
        const int64_t t0 = esp_timer_get_time();
        const esp_err_t ret = esp_metalio_bt_audio_reset();
        bm_test_log("bt: reset -> %s in %lld ms, mode=%d", esp_err_to_name(ret),
                    (long long)((esp_timer_get_time() - t0) / 1000), (int)esp_metalio_bt_audio_get_mode());
        return (ret == ESP_OK) ? 0 : 1;
    }
    if (strcmp(sub, "vcom") == 0) {
        int mv = 0;
        const esp_err_t ret = esp_metalio_bt_audio_apply_vcom(&mv);
        if (ret == ESP_OK) {
            bm_test_log("bt: vcom %d mV applied (next refresh is full)", mv);
        } else {
            bm_test_log("bt: vcom -> %s, panel keeps %d mV (0 = default)", esp_err_to_name(ret),
                        esp_metalio_panel_get_vcom_mv(0));
        }
        return (ret == ESP_OK) ? 0 : 1;
    }
    if (strcmp(sub, "mode") == 0) {
        const int mode = (argc >= 3) ? atoi(argv[2]) : 0;
        if ((mode < ESP_METALIO_BT_MODE_LOCAL) || (mode > ESP_METALIO_BT_MODE_SINK)) {
            bm_test_log("bt: usage: bt mode <1|2|3>");
            return 1;
        }
        const esp_err_t ret = esp_metalio_bt_audio_set_mode((esp_metalio_bt_mode_t)mode, 1000);
        bm_test_log("bt: mode %d -> %s", mode, esp_err_to_name(ret));
        return (ret == ESP_OK) ? 0 : 1;
    }
    if (strcmp(sub, "ver") == 0) {
        char version[64];
        const esp_err_t ret = esp_metalio_bt_audio_query_version(version, sizeof(version), 1000);
        bm_test_log("bt: version %s (%s)", (ret == ESP_OK) ? version : "?", esp_err_to_name(ret));
        return (ret == ESP_OK) ? 0 : 1;
    }
    bm_test_log("bt: unknown subcommand %s", sub);
    return 1;
}

static int cmd_amp(int argc, char **argv)
{
    if ((argc != 2) || ((strcmp(argv[1], "on") != 0) && (strcmp(argv[1], "off") != 0))) {
        bm_test_log("amp: usage: amp on|off");
        return 1;
    }
    if (!device_ready("amp")) {
        return 1;
    }
    const esp_err_t ret = esp_metalio_bt_audio_set_pa(strcmp(argv[1], "on") == 0);
    bm_test_log("amp: P04 %s -> %s", argv[1], esp_err_to_name(ret));
    return (ret == ESP_OK) ? 0 : 1;
}

/* Mode 1 (or the current BT mode) gives the I2S clock; I2S stays open after the command. */
static bool audio_path_ready(const char *who)
{
    if (!device_ready(who)) {
        return false;
    }
    if (esp_metalio_bt_audio_get_mode() == ESP_METALIO_BT_MODE_UNKNOWN) {
        const esp_err_t ret = esp_metalio_bt_audio_set_mode(ESP_METALIO_BT_MODE_LOCAL, 1000);
        if (ret != ESP_OK) {
            bm_test_log("%s: mode 1 -> %s (no I2S clock)", who, esp_err_to_name(ret));
            return false;
        }
    }
    const esp_err_t ret = esp_metalio_bt_audio_i2s_start();
    if (ret != ESP_OK) {
        bm_test_log("%s: I2S start -> %s", who, esp_err_to_name(ret));
        return false;
    }
    return true;
}

static int cmd_tone(int argc, char **argv)
{
    const int hz = (argc >= 2) ? atoi(argv[1]) : 0;
    const int ms = (argc >= 3) ? atoi(argv[2]) : 0;
    const int vol = (argc >= 4) ? atoi(argv[3]) : 50;
    if ((hz < 20) || (hz > 7900) || (ms <= 0) || (ms > TONE_MAX_MS) || (vol < 0) || (vol > 100)) {
        bm_test_log("tone: usage: tone <hz 20..7900> <ms 1..%d> [vol 0..100, default 50]", TONE_MAX_MS);
        return 1;
    }
    if (!audio_path_ready("tone")) {
        return 1;
    }
    const uint32_t rate = 16000;
    const bool pa_was_on = esp_metalio_bt_audio_pa_is_on();
    if (!pa_was_on && (esp_metalio_bt_audio_set_pa(true) != ESP_OK)) {
        bm_test_log("tone: amp on failed");
        return 1;
    }
    esp_metalio_bt_audio_set_volume((uint8_t)vol);
    int16_t buf[TONE_CHUNK];
    const size_t total = (size_t)rate * (size_t)ms / 1000;
    const float step = 2.0f * (float)M_PI * (float)hz / (float)rate;
    float phase = 0.0f;
    size_t done = 0;
    const int64_t t0 = esp_timer_get_time();
    while (done < total) {
        const size_t n = ((total - done) < TONE_CHUNK) ? (total - done) : TONE_CHUNK;
        for (size_t i = 0; i < n; ++i) {
            buf[i] = (int16_t)(TONE_AMPLITUDE * sinf(phase));
            phase += step;
            if (phase > 2.0f * (float)M_PI) {
                phase -= 2.0f * (float)M_PI;
            }
        }
        const size_t w = esp_metalio_bt_audio_write(buf, n, 1, 500);
        done += w;
        if (w < n) {
            break;
        }
    }
    const long long took = (long long)((esp_timer_get_time() - t0) / 1000);
    if (!pa_was_on) {
        (void)esp_metalio_bt_audio_set_pa(false);
    }
    const bool ok = (done == total);
    bm_test_log("tone: %d Hz vol %d: %u/%u frames in %lld ms%s", hz, vol, (unsigned)done, (unsigned)total, took,
                ok ? "" : " (no BCLK/WS from the chip?)");
    return ok ? 0 : 1;
}

static float dbfs(double sum_sq, size_t n)
{
    if ((n == 0) || (sum_sq <= 0.0)) {
        return -120.0f;
    }
    return 20.0f * log10f(sqrtf((float)(sum_sq / (double)n)) / 32767.0f);
}

static int cmd_mic(int argc, char **argv)
{
    const int ms = (argc >= 2) ? atoi(argv[1]) : 0;
    if ((ms < 100) || (ms > TONE_MAX_MS)) {
        bm_test_log("mic: usage: mic <ms 100..%d> (prints L/R level every 100 ms)", TONE_MAX_MS);
        return 1;
    }
    if (!audio_path_ready("mic")) {
        return 1;
    }
    static int16_t buf[1600 * 2];   /* 100 ms stereo at 16 kHz */
    const size_t window = 1600;
    (void)esp_metalio_bt_audio_read_stereo(buf, window, 200);   /* drop what the DMA collected before now */
    size_t total = 0;
    const int64_t t0 = esp_timer_get_time();
    for (int t = 0; t < ms; t += 100) {
        const size_t got = esp_metalio_bt_audio_read_stereo(buf, window, 300);
        if (got == 0) {
            bm_test_log("mic: no data (no BCLK/WS from the chip?)");
            return 1;
        }
        double sq[2] = {0.0, 0.0};
        for (size_t i = 0; i < got; ++i) {
            sq[0] += (double)buf[i * 2] * buf[i * 2];
            sq[1] += (double)buf[i * 2 + 1] * buf[i * 2 + 1];
        }
        total += got;
        bm_test_log("mic: t=%d L %.1f dBFS | R %.1f dBFS", t, (double)dbfs(sq[0], got), (double)dbfs(sq[1], got));
    }
    const int64_t us = esp_timer_get_time() - t0;
    bm_test_log("mic: %u frames in %lld ms -> ~%lld Hz", (unsigned)total, (long long)(us / 1000),
                (us > 0) ? (long long)((int64_t)total * 1000000 / us) : 0LL);
    return 0;
}

static esp_err_t audio_selftest(void)
{
    if (bm_test_get_device(BT_DEVICE) == NULL) {
        bm_test_log("audio: bt_audio init failed (P14 acquire or UART)");
        return ESP_ERR_NOT_FOUND;
    }
    uint32_t refs = 0;
    (void)esp_metalio_power_rail_get_refs(ESP_METALIO_POWER_RAIL_P14, &refs);
    bm_test_log("audio: P14 refs=%lu, mode=%d", (unsigned long)refs, (int)esp_metalio_bt_audio_get_mode());
    if (refs == 0) {
        return ESP_ERR_INVALID_STATE;
    }
    char reply[64];
    /* BH1098G V1.00 does not answer a bare "AT" (seen on the hardware); the version query works on every firmware. */
    esp_err_t ret = esp_metalio_bt_audio_exchange("AT+GVER=1", "GVER=|ERROR", reply, sizeof(reply), AT_WAIT_MS);
    bm_test_log("audio: AT+GVER=1 -> %s '%s'", esp_err_to_name(ret), reply);
    if ((ret == ESP_OK) && (strstr(reply, "GVER=") == NULL)) {
        ret = ESP_ERR_INVALID_RESPONSE;
    }
    if (ret != ESP_OK) {
        return ret;
    }
    int mv = 0;
    char panel[80] = {0};
    const esp_err_t vcom = esp_metalio_bt_audio_read_vcom(&mv, panel, sizeof(panel));
    if (vcom == ESP_OK) {
        bm_test_log("audio: VCOM %d mV panel %s (panel uses %d mV)", mv, panel, esp_metalio_panel_get_vcom_mv(0));
    } else {
        bm_test_log("audio: VCOM read -> %s (panel keeps its default)", esp_err_to_name(vcom));
    }
    /* No reply at all is a link fault; a missing or invalid record only keeps the default VCOM. */
    return (vcom == ESP_ERR_TIMEOUT) ? vcom : ESP_OK;
}

void bm_test_register_audio(void)
{
    const esp_console_cmd_t bt = {
        .command = "bt",
        .help = "BH1098G: bt at <AT...> | reset | vcom | mode <1|2|3> | ver | status",
        .hint = NULL,
        .func = cmd_bt,
    };
    const esp_console_cmd_t amp = {
        .command = "amp",
        .help = "Speaker amplifier NS4150 (TCA P04): amp on|off",
        .hint = NULL,
        .func = cmd_amp,
    };
    const esp_console_cmd_t tone = {
        .command = "tone",
        .help = "Sine through I2S -> chip DAC -> amplifier: tone <hz> <ms> [vol 0..100]",
        .hint = NULL,
        .func = cmd_tone,
    };
    const esp_console_cmd_t mic = {
        .command = "mic",
        .help = "Microphone level per 100 ms, both I2S slots: mic <ms>",
        .hint = NULL,
        .func = cmd_mic,
    };
    (void)bm_test_register_cmd(&bt);
    (void)bm_test_register_cmd(&amp);
    (void)bm_test_register_cmd(&tone);
    (void)bm_test_register_cmd(&mic);
    (void)bm_test_add_selftest("audio", audio_selftest);
}
