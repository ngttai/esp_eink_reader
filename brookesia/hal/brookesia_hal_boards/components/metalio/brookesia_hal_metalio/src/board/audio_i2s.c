/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Duplex I2S slave for the BH1098G. Rewritten from the esp_reader bt-audio spike (bt_i2s.c). Format as in the
 * Claw4 BSP (metalio_claw4_audio.c) and the stock BTAudioCodec (bt_audio_codec.cc, MIT): Philips, 32-bit stereo
 * slots, ws_width 32, left aligned; the chip drives BCLK and WS.
 */
#include <stdatomic.h>
#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "audio_private.h"

static const char *TAG = "metalio_bt_i2s";

#define CHUNK_FRAMES 240
#define DMA_DESC_NUM 6

static i2s_chan_handle_t s_tx;
static i2s_chan_handle_t s_rx;
static SemaphoreHandle_t s_tx_mtx;
static SemaphoreHandle_t s_rx_mtx;
static SemaphoreHandle_t s_ctl_mtx;     /* serializes start / stop */
static atomic_uint s_volume = 70;
static atomic_bool s_running;
static atomic_bool s_wanted;            /* started by a user and not stopped by one (internal stops keep it) */
static int32_t s_tx_buf[CHUNK_FRAMES * 2];
static int32_t s_rx_buf[CHUNK_FRAMES * 2];

static void create_sync(void)
{
    /* Static storage, created once (first caller is the device init or the test task). */
    static StaticSemaphore_t st[3];
    if (s_ctl_mtx == NULL) {
        s_tx_mtx = xSemaphoreCreateMutexStatic(&st[0]);
        s_rx_mtx = xSemaphoreCreateMutexStatic(&st[1]);
        s_ctl_mtx = xSemaphoreCreateMutexStatic(&st[2]);
    }
}

static void delete_channels(void)
{
    if (s_tx != NULL) {
        i2s_del_channel(s_tx);
        s_tx = NULL;
    }
    if (s_rx != NULL) {
        i2s_del_channel(s_rx);
        s_rx = NULL;
    }
}

/* After the channels are deleted the pins keep their last function: DOUT would still drive the chip. */
static void release_pins(const esp_metalio_bt_audio_config_t *c)
{
    const int pins[] = {c->i2s_dout_gpio, c->i2s_bclk_gpio, c->i2s_ws_gpio, c->i2s_din_gpio};
    for (size_t i = 0; i < sizeof(pins) / sizeof(pins[0]); i++) {
        if (pins[i] >= 0) {
            gpio_set_direction((gpio_num_t)pins[i], GPIO_MODE_INPUT);
            gpio_set_pull_mode((gpio_num_t)pins[i], GPIO_FLOATING);
        }
    }
}

static esp_err_t start_locked(const esp_metalio_bt_audio_config_t *c)
{
    i2s_chan_config_t cc = I2S_CHANNEL_DEFAULT_CONFIG(c->i2s_num, I2S_ROLE_SLAVE);
    cc.dma_desc_num = DMA_DESC_NUM;
    cc.dma_frame_num = CHUNK_FRAMES;
    cc.auto_clear_after_cb = true;   /* underrun plays silence, not the last buffer */
    ESP_RETURN_ON_ERROR(i2s_new_channel(&cc, &s_tx, &s_rx), TAG, "new channel");

    i2s_std_config_t sc = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(c->sample_rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = (gpio_num_t)c->i2s_bclk_gpio,
            .ws = (gpio_num_t)c->i2s_ws_gpio,
            .dout = (gpio_num_t)c->i2s_dout_gpio,
            .din = (gpio_num_t)c->i2s_din_gpio,
        },
    };
    sc.slot_cfg.ws_width = 32;
    sc.slot_cfg.left_align = true;

    esp_err_t err = i2s_channel_init_std_mode(s_tx, &sc);
    if (err == ESP_OK) {
        err = i2s_channel_init_std_mode(s_rx, &sc);
    }
    bool tx_on = false;
    if (err == ESP_OK) {
        err = i2s_channel_enable(s_tx);
        tx_on = (err == ESP_OK);
    }
    if (err == ESP_OK) {
        err = i2s_channel_enable(s_rx);
    }
    if (err != ESP_OK) {
        if (tx_on) {
            i2s_channel_disable(s_tx);
        }
        delete_channels();
        release_pins(c);
        ESP_LOGE(TAG, "start: %s", esp_err_to_name(err));
        return err;
    }
    atomic_store(&s_running, true);
    ESP_LOGI(TAG, "I2S%d slave %lu Hz BCLK=%d WS=%d DOUT=%d DIN=%d", c->i2s_num, (unsigned long)c->sample_rate,
             c->i2s_bclk_gpio, c->i2s_ws_gpio, c->i2s_dout_gpio, c->i2s_din_gpio);
    return ESP_OK;
}

esp_err_t esp_metalio_bt_audio_i2s_start(void)
{
    create_sync();
    /* the device mutex orders this against init / deinit / reset / sleep (device -> control) */
    bt_audio_dev_lock();
    xSemaphoreTake(s_ctl_mtx, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (!bt_audio_i2s_allowed()) {
        err = ESP_ERR_INVALID_STATE;
    } else if (!atomic_load(&s_running)) {
        err = start_locked(bt_audio_config());
    }
    if (err == ESP_OK) {
        atomic_store(&s_wanted, true);
    }
    xSemaphoreGive(s_ctl_mtx);
    bt_audio_dev_unlock();
    return err;
}

void bt_i2s_suspend(void)
{
    if (s_ctl_mtx == NULL) {
        return;
    }
    xSemaphoreTake(s_ctl_mtx, portMAX_DELAY);
    if (atomic_load(&s_running)) {
        /* new calls see !running at once; wait for the running ones (bounded by their timeout) */
        atomic_store(&s_running, false);
        xSemaphoreTake(s_tx_mtx, portMAX_DELAY);
        xSemaphoreTake(s_rx_mtx, portMAX_DELAY);
        i2s_channel_disable(s_tx);
        i2s_channel_disable(s_rx);
        delete_channels();
        release_pins(bt_audio_config());
        xSemaphoreGive(s_rx_mtx);
        xSemaphoreGive(s_tx_mtx);
        ESP_LOGI(TAG, "I2S stopped, pins released");
    }
    xSemaphoreGive(s_ctl_mtx);
}

void esp_metalio_bt_audio_i2s_stop(void)
{
    atomic_store(&s_wanted, false);
    bt_i2s_suspend();
}

bool bt_i2s_wanted(void)
{
    return atomic_load(&s_wanted);
}

bool esp_metalio_bt_audio_i2s_running(void)
{
    return atomic_load(&s_running);
}

void esp_metalio_bt_audio_set_volume(uint8_t volume)
{
    atomic_store(&s_volume, (volume > 100) ? 100U : (unsigned)volume);
}

uint8_t esp_metalio_bt_audio_get_volume(void)
{
    return (uint8_t)atomic_load(&s_volume);
}

static inline int32_t scale(int16_t sample, int64_t gain)
{
    const int64_t t = (int64_t)sample * gain;
    return (t > INT32_MAX) ? INT32_MAX : ((t < INT32_MIN) ? INT32_MIN : (int32_t)t);
}

size_t esp_metalio_bt_audio_write(const int16_t *src, size_t frames, uint8_t channels, uint32_t timeout_ms)
{
    if ((src == NULL) || (frames == 0) || ((channels != 1) && (channels != 2)) || (s_tx_mtx == NULL)) {
        return 0;
    }
    size_t done = 0;
    xSemaphoreTake(s_tx_mtx, portMAX_DELAY);
    if (atomic_load(&s_running)) {
        const unsigned v = atomic_load(&s_volume);
        const int64_t gain = (int64_t)v * v * 65536 / 10000;   /* (v/100)^2 in 16.16, int16 -> 32-bit slot */
        while ((done < frames) && atomic_load(&s_running)) {
            const size_t n = ((frames - done) < CHUNK_FRAMES) ? (frames - done) : CHUNK_FRAMES;
            for (size_t i = 0; i < n; i++) {
                const int16_t *f = &src[(done + i) * channels];
                s_tx_buf[i * 2] = scale(f[0], gain);
                s_tx_buf[i * 2 + 1] = scale(f[channels - 1], gain);
            }
            size_t bytes = 0;
            const esp_err_t err = i2s_channel_write(s_tx, s_tx_buf, n * 2 * sizeof(int32_t), &bytes, timeout_ms);
            done += bytes / (2 * sizeof(int32_t));
            if ((err != ESP_OK) || (bytes < n * 2 * sizeof(int32_t))) {
                if (err != ESP_ERR_TIMEOUT) {
                    ESP_LOGW(TAG, "write: %s", esp_err_to_name(err));
                }
                break;
            }
        }
    }
    xSemaphoreGive(s_tx_mtx);
    return done;
}

size_t esp_metalio_bt_audio_read_stereo(int16_t *dst, size_t frames, uint32_t timeout_ms)
{
    if ((dst == NULL) || (frames == 0) || (s_rx_mtx == NULL)) {
        return 0;
    }
    size_t done = 0;
    xSemaphoreTake(s_rx_mtx, portMAX_DELAY);
    if (atomic_load(&s_running)) {
        while ((done < frames) && atomic_load(&s_running)) {
            const size_t n = ((frames - done) < CHUNK_FRAMES) ? (frames - done) : CHUNK_FRAMES;
            size_t bytes = 0;
            const esp_err_t err = i2s_channel_read(s_rx, s_rx_buf, n * 2 * sizeof(int32_t), &bytes, timeout_ms);
            const size_t got = bytes / (2 * sizeof(int32_t));
            for (size_t i = 0; i < got * 2; i++) {
                const int32_t v = s_rx_buf[i] >> 12;
                dst[done * 2 + i] = (v > INT16_MAX) ? INT16_MAX : ((v < -INT16_MAX) ? -INT16_MAX : (int16_t)v);
            }
            done += got;
            if ((err != ESP_OK) || (got < n)) {
                if ((err != ESP_OK) && (err != ESP_ERR_TIMEOUT)) {
                    ESP_LOGW(TAG, "read: %s", esp_err_to_name(err));
                }
                break;
            }
        }
    }
    xSemaphoreGive(s_rx_mtx);
    return done;
}
