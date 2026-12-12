/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief BH1098G Bluetooth audio chip of the Metalio E-Ink 4 Plus (Board Manager device `bt_audio`).
 *
 * - AT commands over UART (115200 8N1): chip modes, version, read-only data slots (slot 470 holds the panel
 *   VCOM), BT scan / connect in mode 2.
 * - Audio over I2S: the ESP is the slave, the chip drives BCLK/WS (16 kHz, 32-bit stereo slots). In mode 1 the
 *   MCU output goes through the chip DAC to the NS4150 amplifier (TCA P04) and the speaker; the microphone comes
 *   back on DIN. The I2S clock only runs while the chip is in a mode.
 * - Supply: shared rail P14 through esp_metalio_power_rail_* (one reference while the device is initialized).
 *
 * Audio format is fixed by the chip: 16 kHz (YAML `sample_rate`), 32-bit slots; the I2S API and the
 * MetalioBtAudio CodecPlayer / CodecRecorder take 16-bit PCM at that rate only (no resampling).
 *
 * The device is a singleton. Functions may block (UART replies, delays): call them from a task, never while
 * holding the I2C bus lock, the panel block or a refresh guard. Lock order: audio -> panel -> rail -> bus.
 * Never writes persistent chip state: esp_metalio_bt_audio_send() / _exchange() refuse AT+WDATA, AT+FLUSHDATA,
 * AT+SLBN, AT+SUARTBAUD, AT+SAMPLE...: only an allowlist passes (AT, AT+GVER, AT+RDATA, AT+GLBN,
 * AT+INQUIRING, AT+CONNECT, AT+PP, AT+BTSCO, AT+PREV, AT+NEXT, AT+VOLUP, AT+VOLDOWN; printable ASCII only).
 * AT+RX / AT+TX / AT+MODE go through esp_metalio_bt_audio_set_mode() only, AT+SHORTCUT through
 * esp_metalio_bt_audio_hid_key() only (a fixed list of keys).
 */

/** @brief VCOM record slot of the stock firmware (`V1|<negative mV>|<panel id>`). */
#define ESP_METALIO_BT_AUDIO_VCOM_SLOT (470)
/** @brief Wait after the chip supply is switched on, before AT commands (Claw4 BSP). */
#define ESP_METALIO_BT_AUDIO_POWER_ON_MS (1500)
/** @brief Settle time after boot when the rail was already on (stock kBootSettleUs). */
#define ESP_METALIO_BT_AUDIO_BOOT_SETTLE_MS (700)

/** @brief Parameters of the `bt_audio` device, converted from the generated Board Manager config. */
typedef struct {
    void *io_expander;       /*!< `io_expander` device handle (P04) */
    int uart_num;            /*!< UART port (1) */
    int uart_tx_gpio;        /*!< MCU TX -> chip RX (GPIO39) */
    int uart_rx_gpio;        /*!< MCU RX <- chip TX (GPIO38) */
    int baud_rate;           /*!< 115200 */
    int i2s_num;             /*!< I2S port */
    int i2s_bclk_gpio;       /*!< 42 */
    int i2s_ws_gpio;         /*!< 43 */
    int i2s_dout_gpio;       /*!< 44: MCU -> chip */
    int i2s_din_gpio;        /*!< 45: chip -> MCU */
    uint32_t sample_rate;    /*!< 16000: set by the chip, the ESP follows */
    bool drop_boot_ref;      /*!< Drop the P14 boot reference once this device holds its own */
    bool set_mode_at_init;   /*!< Switch the chip to mode 1 (speaker + mic) at init */
    bool read_vcom_at_init;  /*!< Read slot 470 at init and pass it to esp_metalio_panel_set_vcom_mv() */
} esp_metalio_bt_audio_config_t;

/** @brief Chip modes. */
typedef enum {
    ESP_METALIO_BT_MODE_UNKNOWN = 0,
    ESP_METALIO_BT_MODE_LOCAL = 1,   /*!< AT+RX=2, AT+MODE=1: on-board speaker + microphone (stock default) */
    ESP_METALIO_BT_MODE_SOURCE = 2,  /*!< AT+TX=1, AT+MODE=2: MCU audio to a BT headset / speaker */
    ESP_METALIO_BT_MODE_SINK = 3,    /*!< AT+RX=1, AT+MODE=3: a phone plays on the board speaker */
    ESP_METALIO_BT_MODE_HID = 5,     /*!< AT+MODE=5 alone: BT keyboard and microphone for a computer (stock mode 5) */
} esp_metalio_bt_mode_t;

#define ESP_METALIO_BT_ADDR_LEN (12)
#define ESP_METALIO_BT_MAX_DEVICES (16)

/** @brief Device found by a scan. */
typedef struct {
    char addr[ESP_METALIO_BT_ADDR_LEN + 1];
    char name[64];
} esp_metalio_bt_device_t;

/** @brief Called from the UART receive task for every non-empty trimmed line. Keep it short, do not block. */
typedef void (*esp_metalio_bt_line_cb_t)(const char *line, void *user_ctx);

/* ------------------------------------------------------------------ device lifecycle */

/**
 * @brief Init: P04 latch 0 then output, acquire P14 (no power cycle), drop the boot reference (option), start the
 *        UART, wait for the chip, then (options) switch to mode 1 and read the VCOM.
 *
 * A failed mode switch or VCOM read is logged and does not fail the init (the UART stays usable).
 * @return ESP_OK, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE (already initialized), or a driver / rail error.
 */
esp_err_t esp_metalio_bt_audio_init(const esp_metalio_bt_audio_config_t *config, void **device_handle);

/** @brief Amplifier off, I2S and UART stopped, P14 reference released. */
esp_err_t esp_metalio_bt_audio_deinit(void *device_handle);

/** @brief true between init and deinit. */
bool esp_metalio_bt_audio_is_ready(void);

/**
 * @brief Before light/deep sleep: amplifier off (P04 latch 0, output), I2S stopped and its pins released (input,
 *        no pull). I2S start and amplifier on are refused until esp_metalio_bt_audio_resume(). The UART and P14
 *        stay as they are (power policy keeps P14 in sleep, as the stock firmware). Registered as a power sleep
 *        hook at init when the power feature (board/power.h) is present.
 */
esp_err_t esp_metalio_bt_audio_prepare_sleep(void);

/**
 * @brief Undo prepare_sleep: I2S restarted if its user still wants it (amplifier stays off). On a prepare_sleep
 *        error nothing is left suspended (the amplifier write failed before I2S was touched).
 */
esp_err_t esp_metalio_bt_audio_resume(void);

/**
 * @brief Power-cycle the chip (stock BT reset): amplifier off, I2S stopped, UART TX released, then
 *        esp_metalio_power_rail_cycle(P14, ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS, NULL, NULL) (default discharge
 *        registered by light), wait ESP_METALIO_BT_AUDIO_POWER_ON_MS, UART back, mode 1 again (if configured).
 *
 * Also switches the 4G modem off for about 3 s. After the cycle the real P14 level is read: still low -> the
 * reference is released and taken again; if that fails the device is down (not ready, UART stopped, no P14
 * reference). A refused cycle, or an error with P14 still high, keeps the chip mode (AT+RX is not resent). At the
 * end I2S is restarted if its user still wants it (started, not stopped with esp_metalio_bt_audio_i2s_stop()),
 * and the amplifier is switched on again if it was on.
 * @return ESP_OK, ESP_ERR_INVALID_STATE (not initialized, or another P14 holder / the boot reference: see
 *         esp_metalio_power_rail_cycle()), or the error of the cycle or the mode switch.
 */
esp_err_t esp_metalio_bt_audio_reset(void);

/* ------------------------------------------------------------------ AT link */

/** @brief Send one AT command; "\r\n" is appended. ESP_ERR_NOT_ALLOWED for a refused (write) command. */
esp_err_t esp_metalio_bt_audio_send(const char *cmd);

/**
 * @brief Send `cmd` (NULL: only wait) and wait for a line containing one of the '|'-separated patterns of
 *        `expect` (at a word start: "CONNECT SUCCESS" does not match "RECONNECT SUCCESS").
 *
 * A pattern starting with '^' must match the whole line ("^ERROR"). The matching line is copied to `out` (may
 * be NULL). One exchange at a time. `cmd` is checked as in esp_metalio_bt_audio_send().
 * @return ESP_OK, ESP_ERR_TIMEOUT, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_STATE or ESP_ERR_NOT_ALLOWED.
 */
esp_err_t esp_metalio_bt_audio_exchange(const char *cmd, const char *expect, char *out, size_t out_len,
                                        uint32_t timeout_ms);

/**
 * @brief Switch mode: AT+RX / AT+TX once (sent twice it toggles), 700 ms, then AT+MODE up to 3 times (each
 *        waiting at most 1.5 s, or timeout_ms if shorter) until "SET MODE n". Returns at once when this driver
 *        already saw that mode. ESP_ERR_NOT_SUPPORTED on "SET MODE ERR" (the chip firmware has no such mode:
 *        BH1098G V1.00 has no mode 5).
 */
esp_err_t esp_metalio_bt_audio_set_mode(esp_metalio_bt_mode_t mode, uint32_t timeout_ms);

/**
 * @brief Mode 5: one key of the stock HID test page, AT+SHORTCUT=<key>, waiting for "AT+SHORTCUT=OK" (ESP_OK),
 *        "=ERR" (ESP_ERR_INVALID_RESPONSE) or "=DISCONNECTED" (ESP_ERR_INVALID_STATE: no computer connected).
 * Keys: A B 1 ENTER SPACE TAB ESC BACKSPACE DELETE LEFT RIGHT UP DOWN CTRL+A CTRL+C CTRL+V ALT+TAB WIN+D,
 *       ALT,DOWN / ALT,UP (hold and let go of Alt) and RELEASE (let go of everything). Others: ESP_ERR_NOT_ALLOWED.
 * ESP_ERR_NOT_SUPPORTED when the chip answers "AT ERROR" (firmware without HID, e.g. V1.00).
 */
esp_err_t esp_metalio_bt_audio_hid_key(const char *key, uint32_t timeout_ms);

/** @brief Mode confirmed by the last "SET MODE n" (UNKNOWN after a reset). */
esp_metalio_bt_mode_t esp_metalio_bt_audio_get_mode(void);

/** @brief AT+GVER=1 -> "AT+GVER=V..."; copies the text after '='. */
esp_err_t esp_metalio_bt_audio_query_version(char *out, size_t len, uint32_t timeout_ms);

/** @brief AT+RDATA=slot -> "AT+RDATA=slot,value"; copies the value. Read only. Returns ESP_ERR_NOT_SUPPORTED when
 * the chip refuses ("AT ERROR" / "ERROR" / "FAIL": no AT+RDATA before BH1098G V1.08), ESP_ERR_INVALID_RESPONSE for
 * any other reply, ESP_ERR_TIMEOUT without reply. */
esp_err_t esp_metalio_bt_audio_read_slot(int slot, char *out, size_t len, uint32_t timeout_ms);

/**
 * @brief Read the panel VCOM from slot 470 (stock record `V1|-1230|<panel id>`).
 *
 * @param[out] vcom_mv Positive millivolts (1000..3000, multiple of 10).
 * @param[out] panel_id Panel id of the record (may be NULL).
 * @return ESP_OK, ESP_ERR_INVALID_RESPONSE (record missing or invalid), ESP_ERR_NOT_SUPPORTED (chip V1.00), or the
 *         exchange error.
 */
esp_err_t esp_metalio_bt_audio_read_vcom(int *vcom_mv, char *panel_id, size_t panel_id_len);

/**
 * @brief esp_metalio_bt_audio_read_vcom(), then esp_metalio_panel_set_vcom_mv() on success. On error the panel
 *        keeps its VCOM (default or the last one set) and the error is logged.
 */
esp_err_t esp_metalio_bt_audio_apply_vcom(int *vcom_mv);

/** @brief Mode 2: AT+INQUIRING until "INQ COMPLETE". @return number of devices copied to `out`. */
int esp_metalio_bt_audio_scan(esp_metalio_bt_device_t *out, int max, uint32_t timeout_ms);

/** @brief Mode 2: AT+CONNECT=<12 hex> until CONNECT SUCCESS (ESP_OK) or TIMEOUT / FAIL (ESP_FAIL). */
esp_err_t esp_metalio_bt_audio_connect(const char *addr, uint32_t timeout_ms);

/** @brief Mode 2: a link is up (CONNECT SUCCESS seen, no REMOTE DISCON / CONNECT TIMEOUT since). */
bool esp_metalio_bt_audio_is_connected(void);

/** @brief Set (or clear with NULL) the line observer; it runs in the receive task. */
void esp_metalio_bt_audio_set_line_callback(esp_metalio_bt_line_cb_t cb, void *user_ctx);

/* ------------------------------------------------------------------ amplifier (P04) */

/** @brief Amplifier (NS4150, TCA P04, active high). */
esp_err_t esp_metalio_bt_audio_set_pa(bool on);
bool esp_metalio_bt_audio_pa_is_on(void);

/* ------------------------------------------------------------------ audio (I2S) */

/** @brief Open the duplex I2S slave channels (idempotent). Fails while the device is not initialized. */
esp_err_t esp_metalio_bt_audio_i2s_start(void);
/** @brief Close the I2S channels (user stop: reset / resume do not restart it); waits for readers and writers. */
void esp_metalio_bt_audio_i2s_stop(void);
bool esp_metalio_bt_audio_i2s_running(void);

/** @brief Software output gain 0..100, applied as (v/100)^2. Does not change the chip or BT sink volume. */
void esp_metalio_bt_audio_set_volume(uint8_t volume);
uint8_t esp_metalio_bt_audio_get_volume(void);

/**
 * @brief Write int16 frames (`channels` 1: mono, copied to both slots; 2: interleaved L,R), scaled by the volume.
 * @return Frames written (fewer on timeout, for example without I2S clock).
 */
size_t esp_metalio_bt_audio_write(const int16_t *src, size_t frames, uint8_t channels, uint32_t timeout_ms);

/** @brief Read interleaved L,R int16 frames (32-bit slot >> 12, clamped). @return Frames read. */
size_t esp_metalio_bt_audio_read_stereo(int16_t *dst, size_t frames, uint32_t timeout_ms);

#ifdef __cplusplus
}
#endif
