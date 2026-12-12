// Ask AI: Xiaozhi voice chat, ported from the Claw4 phone firmware (its assistant chat and activation task).
// The Claw4 and this board share the audio path (BH1098G, ESP as I2S slave,
// 16 kHz, 32-bit slots >> 12, mode 1 = on-board speaker and microphone); here it is the HAL board/audio.h.
//
// Three tasks:
//   - the owner task (internal RAM stack: esp_xiaozhi reads and writes NVS, and a flash access from a task whose
//     stack is in PSRAM asserts on this chip): radio on, join a saved Wi-Fi network, ask the server
//     for its configuration until the device is activated; then it owns the esp_xiaozhi chat handle and runs the
//     commands (button, server events) until the stop, and turns everything off again;
//   - the microphone task (stack in PSRAM, never touches the flash) reads the microphone in 60 ms frames while a
//     conversation is open, encodes them with Opus and sends them while the assistant listens;
//   - the play task (stack in PSRAM) decodes the Opus packets of the answer and writes them to the speaker.
//
// The conversation is half duplex: nothing is sent while the answer plays, so no echo cancellation is needed (the
// Claw4 wake word and barge-in are left out). After the answer the assistant listens again by itself ("auto" mode of
// the protocol) until the button ends the conversation or the server says goodbye. No MCP tools: the engine is empty.
// Wi-Fi passwords are never logged.
#include "platform/platform.hpp"

#include <atomic>
#include <cstring>
#include <deque>
#include <mutex>

#include "decoder/impl/esp_opus_dec.h"
#include "encoder/impl/esp_opus_enc.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_mcp_engine.h"
#include "esp_xiaozhi_chat.h"
#include "esp_xiaozhi_info.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "brookesia/hal_metalio/board/audio.h"
#include "diag.hpp"
#include "radio.hpp"
#include "saved_wifi.h"
#include "wifi_net.h"

namespace {

const char *TAG = "assistant";

constexpr int RATE = 16000;
constexpr int FRAME_MS = 60;
constexpr int FRAME_SAMPLES = RATE * FRAME_MS / 1000;
constexpr int OPUS_BITRATE = 24000;
constexpr uint32_t IO_TIMEOUT_MS = 500;
constexpr int AUDIO_QUEUE_LEN = 80;         // about 5 s of answer waiting to be played
constexpr size_t PCM_BYTES = 8192;          // one decoded packet (up to 120 ms at 16 kHz, with room)
constexpr int MAX_SEEN = 20;
constexpr int INFO_FAILURES = 3;            // the server unreachable this many times in a row: give up
constexpr uint32_t INFO_RETRY_MS = 5000;
constexpr uint32_t ACTIVATION_POLL_MS = 10000;
constexpr size_t MAX_MSGS = 32;

enum Cmd {
    CMD_BUTTON, CMD_CONNECTED, CMD_DISCONNECTED, CMD_CHANNEL_OPENED, CMD_CHANNEL_CLOSED, CMD_GOODBYE,
    CMD_TTS_START, CMD_TTS_STOP, CMD_STOP,
};

struct Packet {
    uint8_t *data;
    int len;
};

using plat::AiState;

// shared with the UI task
std::mutex s_mu;                            // s_info and s_msgs
plat::AiInfo s_info;
std::deque<plat::AiMessage> s_msgs;
std::atomic<int> s_state{static_cast<int>(AiState::Off)};
std::atomic<int> s_mic_level;
std::atomic<bool> s_stop;                   // the UI asked to stop
std::atomic<int> s_volume{60};
// True from ai_start() until the owner task has ended (cleared by that task as its last step): a session that did
// not stop within ai_stop()'s wait still counts, and no second one starts beside it.
std::atomic<bool> s_owner_alive;
SemaphoreHandle_t s_owner_done;
esp_mcp_t *s_mcp;                           // owned here, not by esp_xiaozhi (its init failure may or may not free it)
bool s_stuck;                               // owner task: a session's audio tasks did not stop; no new chat beside it

// owner, session and play tasks
QueueHandle_t s_cmds;
QueueHandle_t s_audio;
SemaphoreHandle_t s_spk_lock;
std::atomic<int> s_queued;                  // packets waiting in s_audio or being played
std::atomic<bool> s_player_run;
std::atomic<bool> s_player_done;
bool s_has_mqtt, s_has_websocket;

std::atomic<bool> s_mic_on;                 // the audio path is open: the microphone task reads and sends

// owner task only (s_chat also read by the microphone task)
esp_xiaozhi_chat_handle_t s_chat;
bool s_spk_open;                            // also read by the play task, under s_spk_lock
bool s_talking;                             // a conversation is open: I2S on, the microphone is read
bool s_answer_done;                         // the server finished the answer; listen again once it has been played
bool s_goodbye;                             // the server ended the conversation; stop once the answer has been played
bool s_connected;                           // link to the server, as last reported
void *s_enc;
int s_enc_in, s_enc_out;
uint8_t *s_enc_buf;
int16_t *s_mic_buf;                         // mono frame
int16_t *s_stereo_buf;                      // the I2S frame, L (microphone), R

void set_state(AiState state)
{
    s_state = static_cast<int>(state);
}

AiState state()
{
    return static_cast<AiState>(s_state.load());
}

void set_error(plat::AiError error)
{
    std::lock_guard<std::mutex> lock(s_mu);
    s_info.error = error;
}

void push_msg(plat::AiRole role, const char *text, plat::AiNotice notice = plat::AiNotice::None)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_msgs.size() >= MAX_MSGS) {
        s_msgs.pop_front();
    }
    plat::AiMessage msg;
    msg.role = role;
    msg.text = text != nullptr ? text : "";
    msg.notice = notice;
    s_msgs.push_back(std::move(msg));
}

void notice(plat::AiNotice n)
{
    push_msg(plat::AiRole::Notice, "", n);
}

void post(Cmd cmd)
{
    if (s_cmds != nullptr) {
        const int c = cmd;
        xQueueSend(s_cmds, &c, 0);
    }
}

constexpr int PCM_RING = 32768;             // samples (~2 s at 16 kHz), a power of two
constexpr int PCM_MASK = PCM_RING - 1;
constexpr int OUT_CHUNK = 240;              // samples per I2S write (15 ms), the HAL DMA frame
int16_t *s_ring;                            // PSRAM
std::atomic<uint32_t> s_ring_head;          // written by the play task
std::atomic<uint32_t> s_ring_tail;          // advanced by the writer
std::atomic<bool> s_ring_flush;             // the writer drops what is in the ring
std::atomic<bool> s_out_run;
std::atomic<bool> s_out_done;
int s_stalls, s_longest_ms;                 // writer only: gaps longer than the I2S buffer while samples waited

void flush_audio()
{
    Packet p;
    while (s_audio != nullptr && xQueueReceive(s_audio, &p, 0) == pdPASS) {
        free(p.data);
        s_queued--;
    }
    s_ring_flush = true;
}

// Sleep in small steps; false when a stop was asked meanwhile.
bool wait_ms(uint32_t ms)
{
    for (uint32_t waited = 0; waited < ms; waited += 100) {
        if (s_stop) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return !s_stop;
}

// ---- callbacks of esp_xiaozhi (its own tasks) ----

void on_audio(const uint8_t *data, int len, void *)
{
    if (len <= 0 || state() != AiState::Speaking) {
        return;
    }
    Packet p = {static_cast<uint8_t *>(heap_caps_malloc(len, MALLOC_CAP_SPIRAM)), len};
    if (p.data == nullptr) {
        return;
    }
    memcpy(p.data, data, len);
    s_queued++;
    if (xQueueSend(s_audio, &p, 0) != pdPASS) {
        free(p.data);
        s_queued--;
    }
}

void on_chat_event(esp_xiaozhi_chat_event_t event, void *event_data, void *)
{
    switch (event) {
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_TEXT: {
        auto *text = static_cast<esp_xiaozhi_chat_text_data_t *>(event_data);
        if (text != nullptr && text->text != nullptr) {
            const bool user = text->role == ESP_XIAOZHI_CHAT_TEXT_ROLE_USER;
            push_msg(user ? plat::AiRole::User : plat::AiRole::Assistant, text->text);
            int listening = static_cast<int>(AiState::Listening);
            if (user) {
                s_state.compare_exchange_strong(listening, static_cast<int>(AiState::Thinking));
            }
        }
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_TTS_STATE: {
        auto *tts = static_cast<esp_xiaozhi_chat_tts_state_t *>(event_data);
        if (tts != nullptr && tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_START) {
            post(CMD_TTS_START);
        } else if (tts != nullptr && tts->state == ESP_XIAOZHI_CHAT_TTS_STATE_STOP) {
            post(CMD_TTS_STOP);
        }
        break;
    }
    case ESP_XIAOZHI_CHAT_EVENT_CHAT_ERROR: {
        auto *err = static_cast<esp_xiaozhi_chat_error_info_t *>(event_data);
        ESP_LOGW(TAG, "server error: %s (%s)", err != nullptr ? esp_err_to_name(err->code) : "?",
                 err != nullptr && err->source != nullptr ? err->source : "?");
        notice(plat::AiNotice::ServerError);
        break;
    }
    default:
        break;
    }
}

void on_link_event(void *, esp_event_base_t, int32_t id, void *)
{
    switch (id) {
    case ESP_XIAOZHI_CHAT_EVENT_CONNECTED:
        post(CMD_CONNECTED);
        break;
    case ESP_XIAOZHI_CHAT_EVENT_DISCONNECTED:
        post(CMD_DISCONNECTED);
        break;
    case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_OPENED:
        post(CMD_CHANNEL_OPENED);
        break;
    case ESP_XIAOZHI_CHAT_EVENT_AUDIO_CHANNEL_CLOSED:
        post(CMD_CHANNEL_CLOSED);
        break;
    case ESP_XIAOZHI_CHAT_EVENT_SERVER_GOODBYE:
        post(CMD_GOODBYE);
        break;
    default:
        break;
    }
}

// ---- playback ----
// The panel refresh runs its two line feeders at the highest priority on both cores for ~0.7 s; a play task at a
// normal priority then starved and the speaker stuttered at every page change. So the answer is decoded
// ahead into a PCM ring in PSRAM (play task, normal priority), and a small writer at the highest priority copies the
// ring to I2S: it needs little CPU and keeps the speaker fed while the panel refreshes.


uint32_t ring_count()
{
    return s_ring_head.load() - s_ring_tail.load();
}

void out_task(void *)
{
    int64_t last_us = 0;
    while (s_out_run) {
        if (s_ring_flush.exchange(false)) {
            s_ring_tail.store(s_ring_head.load());
        }
        const uint32_t n = ring_count();
        if (n == 0) {
            if (last_us != 0 && (s_stalls > 0)) {
                ESP_LOGW(TAG, "playback: %d stalls, longest %d ms", s_stalls, s_longest_ms);
            }
            s_stalls = 0;
            s_longest_ms = 0;
            last_us = 0;
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        const uint32_t tail = s_ring_tail.load();
        uint32_t len = n < OUT_CHUNK ? n : OUT_CHUNK;
        const uint32_t to_end = PCM_RING - (tail & PCM_MASK);
        len = len < to_end ? len : to_end;
        size_t w = 0;
        xSemaphoreTake(s_spk_lock, portMAX_DELAY);
        if (s_spk_open) {
            w = esp_metalio_bt_audio_write(s_ring + (tail & PCM_MASK), len, 1, 100);
        } else {
            w = len; // nobody listens: drop
        }
        xSemaphoreGive(s_spk_lock);
        const int64_t now = esp_timer_get_time();
        if (last_us != 0 && now - last_us > 100000) { // longer than the I2S DMA buffer (6 x 15 ms)
            ++s_stalls;
            const int ms = static_cast<int>((now - last_us) / 1000);
            s_longest_ms = ms > s_longest_ms ? ms : s_longest_ms;
        }
        last_us = now;
        if (w == 0) {
            vTaskDelay(pdMS_TO_TICKS(5));
            continue;
        }
        s_ring_tail.fetch_add(static_cast<uint32_t>(w));
    }
    s_out_done = true;
    vTaskDeleteWithCaps(nullptr);
}

// Decoded samples into the ring; waits while it is full. False when the player stops meanwhile.
bool ring_put(const int16_t *pcm, int n)
{
    while (s_player_run && PCM_RING - static_cast<int>(ring_count()) < n) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_player_run) {
        return false;
    }
    const uint32_t head = s_ring_head.load();
    for (int k = 0; k < n; k++) {
        s_ring[(head + k) & PCM_MASK] = pcm[k];
    }
    s_ring_head.store(head + static_cast<uint32_t>(n));
    return true;
}

void play_task(void *)
{
    esp_opus_dec_cfg_t cfg = {};
    cfg.sample_rate = RATE;
    cfg.channel = 1;
    cfg.frame_duration = ESP_OPUS_DEC_FRAME_DURATION_INVALID;
    cfg.self_delimited = false;
    void *dec = nullptr;
    auto *pcm = static_cast<uint8_t *>(heap_caps_malloc(PCM_BYTES, MALLOC_CAP_SPIRAM));
    if (esp_opus_dec_open(&cfg, sizeof(cfg), &dec) != ESP_AUDIO_ERR_OK || pcm == nullptr) {
        ESP_LOGE(TAG, "no Opus decoder");
        dec = nullptr;
    }
    while (s_player_run) {
        Packet p;
        if (xQueueReceive(s_audio, &p, pdMS_TO_TICKS(100)) != pdPASS) {
            continue;
        }
        if (dec != nullptr) {
            esp_audio_dec_in_raw_t raw = {};
            raw.buffer = p.data;
            raw.len = p.len;
            esp_audio_dec_out_frame_t out = {};
            out.buffer = pcm;
            out.len = PCM_BYTES;
            esp_audio_dec_info_t info = {};
            if (esp_opus_dec_decode(dec, &raw, &out, &info) == ESP_AUDIO_ERR_OK && out.decoded_size > 0) {
                (void)ring_put(reinterpret_cast<const int16_t *>(pcm),
                               static_cast<int>(out.decoded_size / sizeof(int16_t)));
            }
        }
        free(p.data);
        s_queued--;
    }
    if (dec != nullptr) {
        esp_opus_dec_close(dec);
    }
    heap_caps_free(pcm);
    ESP_LOGD(TAG, "play task: %u bytes of stack left", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    s_player_done = true;
    vTaskDeleteWithCaps(nullptr);
}

// ---- session task ----

void close_codecs()
{
    s_mic_on = false;
    xSemaphoreTake(s_spk_lock, portMAX_DELAY);
    s_spk_open = false;
    xSemaphoreGive(s_spk_lock);
    (void)esp_metalio_bt_audio_set_pa(false);
    esp_metalio_bt_audio_i2s_stop();
}

// Speaker and microphone of mode 1; false when the chip is in another mode or I2S does not start.
bool open_codecs()
{
    if (esp_metalio_bt_audio_get_mode() != ESP_METALIO_BT_MODE_LOCAL) {
        notice(plat::AiNotice::NotLocalMode);
        return false;
    }
    if (esp_metalio_bt_audio_i2s_start() != ESP_OK) {
        notice(plat::AiNotice::NoAudio);
        return false;
    }
    esp_metalio_bt_audio_set_volume(static_cast<uint8_t>(s_volume.load()));
    (void)esp_metalio_bt_audio_set_pa(true);
    xSemaphoreTake(s_spk_lock, portMAX_DELAY);
    s_spk_open = true;
    xSemaphoreGive(s_spk_lock);
    s_mic_on = true;
    return true;
}

// Leave the conversation: back to `next`
void end_talk(AiState next)
{
    if (s_talking) {
        s_talking = false;
        flush_audio();
        close_codecs();
    }
    s_answer_done = false;
    s_goodbye = false;
    s_mic_level = 0;
    set_state(next);
}

void listen()
{
    s_answer_done = false;
    if (esp_xiaozhi_chat_send_start_listening(s_chat, ESP_XIAOZHI_CHAT_LISTENING_MODE_AUTO) == ESP_OK) {
        set_state(AiState::Listening);
    } else {
        // the server closed the conversation on its side (after a goodbye, or a long silence): a normal end
        ESP_LOGI(TAG, "the server ended the conversation");
        esp_xiaozhi_chat_close_audio_channel(s_chat);
        end_talk(AiState::Idle);
    }
}

void on_button()
{
    switch (state()) {
    case AiState::Idle: {
        if (!open_codecs()) {
            return;
        }
        s_talking = true;
        set_state(AiState::Opening);
        esp_xiaozhi_chat_audio_t audio = {};
        audio.format = "opus";
        audio.sample_rate = RATE;
        audio.channels = 1;
        audio.frame_duration = FRAME_MS;
        const esp_err_t err = esp_xiaozhi_chat_open_audio_channel(s_chat, &audio, nullptr, 0);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "open_audio_channel: %s", esp_err_to_name(err));
            notice(plat::AiNotice::NoChannel);
            end_talk(AiState::Idle);
        }
        break;
    }
    case AiState::Opening:
    case AiState::Listening:
    case AiState::Thinking:
        esp_xiaozhi_chat_close_audio_channel(s_chat);
        end_talk(AiState::Idle);
        break;
    case AiState::Speaking:
        // cut the answer and listen again
        esp_xiaozhi_chat_send_abort_speaking(s_chat, ESP_XIAOZHI_CHAT_ABORT_SPEAKING_REASON_WAKE_WORD_DETECTED);
        flush_audio();
        listen();
        break;
    default:
        break;
    }
}

// ---- microphone task (stack in PSRAM: Opus encoding is deep; it never touches the flash) ----

std::atomic<bool> s_mic_run;
SemaphoreHandle_t s_mic_done;

// One microphone frame: sent while listening, dropped otherwise (the I2S clock keeps running)
void pump_microphone()
{
    if (esp_metalio_bt_audio_read_stereo(s_stereo_buf, FRAME_SAMPLES, IO_TIMEOUT_MS) != FRAME_SAMPLES) {
        vTaskDelay(pdMS_TO_TICKS(20));
        return;
    }
    if (state() != AiState::Listening || s_enc == nullptr) {
        s_mic_level = 0;
        return;
    }
    int peak = 0;
    for (int i = 0; i < FRAME_SAMPLES; i++) {
        const int16_t v = s_stereo_buf[i * 2]; // left slot: the microphone (stock "MR")
        s_mic_buf[i] = v;
        const int a = v < 0 ? -v : v;
        peak = a > peak ? a : peak;
    }
    s_mic_level = peak * 100 / 32768;
    esp_audio_enc_in_frame_t in = {};
    in.buffer = reinterpret_cast<uint8_t *>(s_mic_buf);
    in.len = s_enc_in;
    esp_audio_enc_out_frame_t out = {};
    out.buffer = s_enc_buf;
    out.len = s_enc_out;
    if (esp_opus_enc_process(s_enc, &in, &out) == ESP_AUDIO_ERR_OK && out.encoded_bytes > 0) {
        esp_xiaozhi_chat_send_audio_data(s_chat, reinterpret_cast<const char *>(s_enc_buf), out.encoded_bytes);
    }
}

bool open_encoder()
{
    esp_opus_enc_config_t cfg = ESP_OPUS_ENC_CONFIG_DEFAULT();
    cfg.sample_rate = RATE;
    cfg.channel = 1;
    cfg.bits_per_sample = 16;
    cfg.bitrate = OPUS_BITRATE;
    cfg.frame_duration = ESP_OPUS_ENC_FRAME_DURATION_60_MS;
    cfg.application_mode = ESP_OPUS_ENC_APPLICATION_VOIP;
    cfg.complexity = 3;
    cfg.enable_fec = false;
    cfg.enable_dtx = true;
    cfg.enable_vbr = true;
    if (esp_opus_enc_open(&cfg, sizeof(cfg), &s_enc) != ESP_AUDIO_ERR_OK ||
            esp_opus_enc_get_frame_size(s_enc, &s_enc_in, &s_enc_out) != ESP_AUDIO_ERR_OK) {
        s_enc = nullptr;
        return false;
    }
    s_enc_buf = static_cast<uint8_t *>(heap_caps_malloc(s_enc_out, MALLOC_CAP_SPIRAM));
    s_mic_buf = static_cast<int16_t *>(heap_caps_malloc(FRAME_SAMPLES * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    s_stereo_buf = static_cast<int16_t *>(heap_caps_malloc(FRAME_SAMPLES * 2 * sizeof(int16_t), MALLOC_CAP_SPIRAM));
    ESP_LOGI(TAG, "Opus encoder: %d bytes in, up to %d bytes out per frame", s_enc_in, s_enc_out);
    return s_enc_buf != nullptr && s_mic_buf != nullptr && s_stereo_buf != nullptr &&
           s_enc_in == static_cast<int>(FRAME_SAMPLES * sizeof(int16_t));
}

void close_encoder()
{
    if (s_enc != nullptr) {
        esp_opus_enc_close(s_enc);
        s_enc = nullptr;
    }
    heap_caps_free(s_enc_buf);
    heap_caps_free(s_mic_buf);
    heap_caps_free(s_stereo_buf);
    s_enc_buf = nullptr;
    s_mic_buf = nullptr;
    s_stereo_buf = nullptr;
}

void mic_task(void *)
{
    while (s_mic_run) {
        if (s_mic_on) {
            pump_microphone();
        } else {
            s_mic_level = 0;
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }
    ESP_LOGI(TAG, "mic task: %u bytes of stack left", (unsigned)uxTaskGetStackHighWaterMark(nullptr));
    xSemaphoreGive(s_mic_done);
    vTaskDeleteWithCaps(nullptr);
}

// ---- chat loop (owner task: internal stack, as esp_xiaozhi reads and writes NVS) ----

void chat_loop()
{
    esp_event_handler_register(ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID, on_link_event, nullptr);
    esp_xiaozhi_chat_config_t config = ESP_XIAOZHI_CHAT_DEFAULT_CONFIG();
    config.audio_callback = on_audio;
    config.event_callback = on_chat_event;
    // esp_xiaozhi prefers MQTT + UDP when it is offered both. On the Claw4 the MQTT broker closes the connection
    // right after the TLS handshake, so WebSocket is used whenever the server offers it.
    config.has_websocket_config = s_has_websocket;
    config.has_mqtt_config = s_has_mqtt && !s_has_websocket;
    ESP_LOGI(TAG, "transport: %s", config.has_mqtt_config ? "MQTT + UDP" : "WebSocket");
    // esp_xiaozhi needs an MCP engine to start; this device offers no tools
    bool ok = esp_mcp_create(&s_mcp) == ESP_OK;
    if (!ok) {
        s_mcp = nullptr;
    }
    config.mcp_engine = s_mcp;
    config.owns_mcp_engine = false;
    if (ok && esp_xiaozhi_chat_init(&config, &s_chat) != ESP_OK) {
        s_chat = 0;
        ok = false;
    }
    if (ok && esp_xiaozhi_chat_start(s_chat) != ESP_OK) {
        ESP_LOGE(TAG, "chat start failed");
        ok = false;
    }
    s_connected = false;
    if (ok) {
        set_state(AiState::Connecting);
    } else {
        set_error(plat::AiError::NoLink);
        set_state(AiState::Failed);
    }
    ESP_LOGI(TAG, "chat %s, internal free %u", ok ? "started" : "failed",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));

    while (!s_stop) {
        int cmd;
        while (xQueueReceive(s_cmds, &cmd, pdMS_TO_TICKS(50)) == pdPASS) {
            switch (cmd) {
            case CMD_CONNECTED:
                s_connected = true;
                if (state() == AiState::Connecting) {
                    set_state(AiState::Idle);
                }
                break;
            case CMD_DISCONNECTED:
                s_connected = false;
                if (s_chat != 0 && state() != AiState::Failed) {
                    // a link lost in the middle of a sentence is worth telling; the server hanging up after its
                    // last answer is not
                    const AiState st = state();
                    if (s_talking && st == AiState::Speaking) {
                        // the server hung up while its last sentence is still playing: let it finish
                        s_goodbye = true;
                        s_answer_done = true;
                        break;
                    }
                    if (s_talking && !s_goodbye && (st == AiState::Opening || st == AiState::Thinking)) {
                        notice(plat::AiNotice::LinkLost);
                    }
                    end_talk(AiState::Connecting); // esp_xiaozhi connects again by itself
                }
                break;
            case CMD_BUTTON:
                if (s_chat != 0) {
                    on_button();
                }
                break;
            case CMD_CHANNEL_OPENED:
                if (state() == AiState::Opening) {
                    listen();
                }
                break;
            case CMD_GOODBYE:
                // let the goodbye sentence play to its end
                if (s_talking && state() == AiState::Speaking) {
                    s_goodbye = true;
                    break;
                }
                [[fallthrough]];
            case CMD_CHANNEL_CLOSED:
                if (s_talking && !(s_goodbye && state() == AiState::Speaking)) {
                    end_talk(AiState::Idle);
                }
                break;
            case CMD_TTS_START:
                if (s_talking) {
                    s_answer_done = false;
                    set_state(AiState::Speaking);
                }
                break;
            case CMD_TTS_STOP:
                if (state() == AiState::Speaking) {
                    s_answer_done = true;
                }
                break;
            default:
                break;
            }
        }
        // the whole answer has been played: listen again
        if (s_talking && s_answer_done && s_queued <= 0 && ring_count() == 0 && state() == AiState::Speaking) {
            if (s_goodbye) {
                if (s_connected) {
                    esp_xiaozhi_chat_close_audio_channel(s_chat);
                }
                end_talk(s_connected ? AiState::Idle : AiState::Connecting);
            } else {
                listen();
            }
        }
    }

    if (s_chat != 0 && s_talking) {
        esp_xiaozhi_chat_close_audio_channel(s_chat);
    }
    end_talk(AiState::Off);
}

// After the microphone and play tasks have stopped
void chat_close()
{
    if (s_chat != 0) {
        esp_xiaozhi_chat_stop(s_chat);
        esp_xiaozhi_chat_deinit(s_chat);
        s_chat = 0;
    }
    if (s_mcp != nullptr) {
        esp_mcp_destroy(s_mcp);
        s_mcp = nullptr;
    }
    esp_event_handler_unregister(ESP_XIAOZHI_CHAT_EVENTS, ESP_EVENT_ANY_ID, on_link_event);
}
// ---- owner task ----

// Join the first saved network on the air (saved order: /sdcard/wifi.txt, then the stock list). True once joined.
bool join_saved()
{
    auto *saved = static_cast<saved_wifi_t *>(calloc(SAVED_WIFI_MAX, sizeof(saved_wifi_t)));
    auto *seen = static_cast<wifi_net_seen_t *>(calloc(MAX_SEEN, sizeof(wifi_net_seen_t)));
    bool joined = false;
    if (saved != nullptr && seen != nullptr) {
        const size_t saved_count = saved_wifi_load(saved);
        for (int pass = 0; pass < 3 && !joined && saved_count > 0 && !s_stop; ++pass) {
            const int count = wifi_net_sta_scan(seen, MAX_SEEN);
            for (size_t s = 0; s < saved_count && !joined && !s_stop; ++s) {
                for (int i = 0; i < count; ++i) {
                    if (std::strcmp(seen[i].ssid, saved[s].ssid) != 0) {
                        continue;
                    }
                    ESP_LOGI(TAG, "joining \"%s\"", saved[s].ssid);
                    bool cancel = false;
                    if (wifi_net_sta_join(saved[s].ssid, saved[s].password, &cancel) == 0) {
                        std::lock_guard<std::mutex> lock(s_mu);
                        s_info.ssid = saved[s].ssid;
                        joined = true;
                    }
                    break;
                }
            }
        }
        ESP_LOGI(TAG, "Wi-Fi: %s (%u saved)", joined ? "joined" : "no saved network joined", (unsigned)saved_count);
    }
    if (saved != nullptr) {
        std::memset(saved, 0, SAVED_WIFI_MAX * sizeof(saved_wifi_t));
    }
    free(saved);
    free(seen);
    return joined;
}

// Ask the server until the device is activated. True when the chat can start.
bool fetch_info()
{
    int failures = 0;
    bool have_code = false;
    while (!s_stop) {
        if (!have_code) {
            set_state(AiState::Fetching);
        }
        esp_xiaozhi_chat_info_t info = {};
        const esp_err_t err = esp_xiaozhi_chat_get_info(&info);
        if (err != ESP_OK) {
            // a dropped connection is common on Wi-Fi: try again, and never drop a code already shown
            ESP_LOGW(TAG, "get_info: %s (%d in a row)", esp_err_to_name(err), failures + 1);
            esp_xiaozhi_chat_free_info(&info);
            if (!have_code && ++failures >= INFO_FAILURES) {
                set_error(plat::AiError::NoServer);
                return false;
            }
            if (!wait_ms(INFO_RETRY_MS)) {
                return false;
            }
            continue;
        }
        failures = 0;
        if (info.has_activation_code || info.has_activation_challenge) {
            {
                std::lock_guard<std::mutex> lock(s_mu);
                s_info.code = info.activation_code != nullptr ? info.activation_code : "";
            }
            ESP_LOGI(TAG, "not activated yet, code received");
            have_code = true;
            set_state(AiState::Activate);
            esp_xiaozhi_chat_free_info(&info);
            if (!wait_ms(ACTIVATION_POLL_MS)) {
                return false;
            }
            continue;
        }
        s_has_mqtt = info.has_mqtt_config;
        s_has_websocket = info.has_websocket_config;
        ESP_LOGI(TAG, "activated: mqtt %d, websocket %d", info.has_mqtt_config, info.has_websocket_config);
        esp_xiaozhi_chat_free_info(&info);
        {
            std::lock_guard<std::mutex> lock(s_mu);
            s_info.code.clear();
        }
        return true;
    }
    return false;
}

bool stop_tasks();

bool start_tasks()
{
    if (s_cmds == nullptr) {
        s_cmds = xQueueCreate(16, sizeof(int));
        s_audio = xQueueCreate(AUDIO_QUEUE_LEN, sizeof(Packet));
        s_spk_lock = xSemaphoreCreateMutex();
        s_mic_done = xSemaphoreCreateBinary();
    }
    if (s_cmds == nullptr || s_audio == nullptr || s_spk_lock == nullptr || s_mic_done == nullptr) {
        return false;
    }
    xQueueReset(s_cmds);
    s_queued = 0;
    if (!open_encoder()) {
        ESP_LOGE(TAG, "no Opus encoder");
        close_encoder();
        return false;
    }
    if (s_ring == nullptr) {
        s_ring = static_cast<int16_t *>(heap_caps_calloc(PCM_RING, sizeof(int16_t), MALLOC_CAP_SPIRAM));
    }
    if (s_ring == nullptr) {
        close_encoder();
        return false;
    }
    s_ring_head = 0;
    s_ring_tail = 0;
    s_ring_flush = false;
    s_out_run = true;
    s_out_done = false;
    // highest priority, as the panel line feeders: it mostly waits on the I2S DMA and copies 15 ms at a time
    TaskHandle_t out = nullptr;
    if (xTaskCreatePinnedToCoreWithCaps(out_task, "ai_out", 4096, nullptr, configMAX_PRIORITIES - 1, &out,
                                        tskNO_AFFINITY, MALLOC_CAP_SPIRAM) != pdPASS) {
        s_out_done = true;
        close_encoder();
        return false;
    }
    s_player_run = true;
    s_player_done = false;
    // both stacks in PSRAM, as the Claw4 (48 KB of internal RAM otherwise); neither task touches the flash
    TaskHandle_t player = nullptr;
    if (xTaskCreatePinnedToCoreWithCaps(play_task, "ai_play", 16384, nullptr, 6, &player, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s_player_done = true;
        s_out_run = false; // the output task started above ends too
        for (int i = 0; i < 200 && !s_out_done; i++) {
            vTaskDelay(pdMS_TO_TICKS(10));
        }
        close_encoder();
        return false;
    }
    s_mic_on = false;
    s_mic_run = true;
    TaskHandle_t mic = nullptr;
    if (xTaskCreatePinnedToCoreWithCaps(mic_task, "ai_mic", 32768, nullptr, 5, &mic, tskNO_AFFINITY,
                                        MALLOC_CAP_SPIRAM) != pdPASS) {
        s_mic_run = false;
        xSemaphoreGive(s_mic_done);
        (void)stop_tasks(); // the output and play tasks started above
        return false;
    }
    return true;
}

// False when the microphone task did not end: it may still be inside a send (up to 3.5 s), so the encoder and the
// chat handle it uses are left as they are (a leak, not a use after free).
bool stop_tasks()
{
    s_mic_on = false;
    s_mic_run = false;
    const bool mic_done = xSemaphoreTake(s_mic_done, pdMS_TO_TICKS(10000)) == pdTRUE;
    if (!mic_done) {
        ESP_LOGE(TAG, "mic task did not stop");
    }
    s_player_run = false;
    for (int i = 0; i < 200 && !s_player_done; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    s_out_run = false;
    for (int i = 0; i < 200 && !s_out_done; i++) {
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    if (!s_player_done || !s_out_done) {
        ESP_LOGE(TAG, "play / output task did not stop");
        return false;
    }
    flush_audio();
    if (mic_done) {
        close_encoder();
    }
    return mic_done;
}

void owner_task(void *)
{
    // A weather / clock request, or the hotspot / a transfer still stopping, may hold the radio for a while: wait.
    bool reserved = false;
    for (int i = 0; !s_stop && !(reserved = plat::radio_take(plat::RadioUser::Ai)) && i < 300; ++i) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (reserved) {
        plat::diag_mark("ask_ai");
    }
    bool radio_on = false;
    if (!reserved) {
        if (!s_stop) {
            set_error(plat::AiError::RadioBusy);
            set_state(AiState::Failed);
        }
    } else if (s_stuck) {
        set_error(plat::AiError::NoLink);
        set_state(AiState::Failed);
    } else {
        radio_on = wifi_net_sta_start();
        if (!radio_on || !join_saved()) {
            if (!s_stop) {
                set_error(radio_on ? plat::AiError::NoNetwork : plat::AiError::RadioBusy);
                set_state(AiState::Failed);
            }
        } else if (fetch_info()) {
            set_state(AiState::Connecting);
            if (start_tasks()) {
                chat_loop();    // until the stop
                if (stop_tasks()) {
                    chat_close();
                } else {
                    // Left open: a task still uses it. Ask AI stays failed until a restart rather than run a second
                    // chat beside the first.
                    s_stuck = true;
                    ESP_LOGE(TAG, "chat left open: a task still uses it");
                }
            } else {
                set_error(plat::AiError::NoLink);
                set_state(AiState::Failed);
            }
        } else if (!s_stop) {
            set_state(AiState::Failed);
        }
    }
    while (!s_stop) {
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    if (radio_on) {
        wifi_net_stop();
    }
    if (reserved) {
        plat::radio_give(plat::RadioUser::Ai);
    }
    set_state(AiState::Off);
    ESP_LOGI(TAG, "session off: %u bytes of stack left, internal free %u",
             (unsigned)uxTaskGetStackHighWaterMark(nullptr), (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    if (reserved) {
        plat::diag_check("ask_ai"); // marked from this task too: its stack counts in both
    }
    xSemaphoreGive(s_owner_done);
    s_owner_alive = false; // after the give: a new ai_start() drains the semaphore only once it is given
    vTaskDelete(nullptr);
}
} // namespace

namespace plat {

bool ai_start(int volume)
{
    if (s_owner_alive) { // running, or an earlier session still stopping
        return false;
    }
    if (s_owner_done == nullptr) {
        s_owner_done = xSemaphoreCreateBinary();
        if (s_owner_done == nullptr) {
            return false;
        }
    }
    (void)xSemaphoreTake(s_owner_done, 0); // given late by a session ai_stop() stopped waiting for
    ai_volume(volume);
    // The MCP engine logs part of the account's vision token at INFO (as on the Claw4, where esp_mcp_mgr is set
    // to WARN for the same reason)
    esp_log_level_set("esp_mcp_engine", ESP_LOG_WARN);
    esp_log_level_set("esp_mcp_mgr", ESP_LOG_WARN);
    {
        std::lock_guard<std::mutex> lock(s_mu);
        s_info = AiInfo();
        s_msgs.clear();
    }
    s_stop = false;
    s_mic_level = 0;
    set_state(AiState::Starting);
    // internal stack: get_info writes NVS (client id, server token)
    s_owner_alive = true;
    if (xTaskCreate(owner_task, "ai_owner", 12288, nullptr, 4, nullptr) != pdPASS) {
        s_owner_alive = false;
        set_state(AiState::Off);
        return false;
    }
    return true;
}

void ai_stop()
{
    if (!s_owner_alive || s_stop) {
        return;
    }
    s_stop = true;
    // a join (15 s) or a server request (30 s) may be running: they end on their own
    if (xSemaphoreTake(s_owner_done, pdMS_TO_TICKS(45000)) != pdTRUE) {
        // still counted (s_owner_alive): no new session until it ends, and it frees what it holds then
        ESP_LOGE(TAG, "owner task did not stop");
    }
    std::lock_guard<std::mutex> lock(s_mu);
    s_msgs.clear();
}

void ai_button() { post(CMD_BUTTON); }

void ai_volume(int volume)
{
    s_volume = volume < 0 ? 0 : volume > 100 ? 100 : volume;
    esp_metalio_bt_audio_set_volume(static_cast<uint8_t>(s_volume.load()));
}

AiInfo ai_poll()
{
    std::lock_guard<std::mutex> lock(s_mu);
    AiInfo info = s_info;
    info.state = state();
    info.mic_level = info.state == AiState::Listening ? s_mic_level.load() : 0;
    return info;
}

bool ai_take(AiMessage &msg)
{
    std::lock_guard<std::mutex> lock(s_mu);
    if (s_msgs.empty()) {
        return false;
    }
    msg = std::move(s_msgs.front());
    s_msgs.pop_front();
    return true;
}

} // namespace plat
