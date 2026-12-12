/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Feature `audio`: Board Manager custom device `bt_audio` (BH1098G over UART1 + I2S slave, amplifier P04, rail
 * P14) and the Brookesia device plugin `MetalioBtAudio`, which publishes the standard CodecPlayerIface and
 * CodecRecorderIface on top of it. The BT link itself (mode 2, scan, connect) has no matching standard interface
 * (A2dpSinkIface models the ESP Bluetooth stack): use brookesia/hal_metalio/board/audio.h.
 */
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>
#include "esp_board_manager.h"
#include "esp_err.h"
#include "esp_log.h"
#include "gen_board_device_custom.h"
#include "brookesia/hal_adaptor/board_manager.h"
#include "brookesia/hal_interface/device.hpp"
#include "brookesia/hal_interface/interfaces/audio/codec_player.hpp"
#include "brookesia/hal_interface/interfaces/audio/codec_recorder.hpp"
#include "brookesia/hal_metalio/board/audio.h"
#include "brookesia/hal_metalio/board/io_expander.h"

namespace {

constexpr const char *TAG = "metalio_audio_dev";
constexpr const char *BM_DEVICE_NAME = "bt_audio";
constexpr const char *BM_IO_EXPANDER_NAME = "io_expander";
constexpr uint32_t MODE_TIMEOUT_MS = 1000;
constexpr uint32_t IO_TIMEOUT_MS = 200;
constexpr size_t READ_CHUNK_FRAMES = 160;

static int bt_audio_init(void *config, int cfg_size, void **device_handle);

} // namespace

CUSTOM_DEVICE_IMPLEMENT(bt_audio, bt_audio_init, esp_metalio_bt_audio_deinit);

namespace {

static int bt_audio_init(void *config, int cfg_size, void **device_handle)
{
    if ((config == nullptr) || (cfg_size != static_cast<int>(sizeof(dev_custom_bt_audio_config_t)))) {
        return ESP_ERR_INVALID_ARG;
    }
    const auto *source = static_cast<const dev_custom_bt_audio_config_t *>(config);
    void *tca = nullptr;
    esp_err_t ret = esp_board_manager_get_device_handle(BM_IO_EXPANDER_NAME, &tca);
    if ((ret != ESP_OK) || (tca == nullptr)) {
        ESP_LOGE(TAG, "io_expander not initialized (depends_on): %s", esp_err_to_name(ret));
        return (ret != ESP_OK) ? ret : ESP_ERR_INVALID_STATE;
    }
    const esp_metalio_bt_audio_config_t parameters = {
        .io_expander = tca,
        .uart_num = static_cast<int>(source->uart_num),
        .uart_tx_gpio = static_cast<int>(source->uart_tx_gpio),
        .uart_rx_gpio = static_cast<int>(source->uart_rx_gpio),
        .baud_rate = static_cast<int>(source->baud_rate),
        .i2s_num = static_cast<int>(source->i2s_num),
        .i2s_bclk_gpio = static_cast<int>(source->i2s_bclk_gpio),
        .i2s_ws_gpio = static_cast<int>(source->i2s_ws_gpio),
        .i2s_dout_gpio = static_cast<int>(source->i2s_dout_gpio),
        .i2s_din_gpio = static_cast<int>(source->i2s_din_gpio),
        // Generated as int16_t for 16000: read it unsigned so rates up to 65535 survive.
        .sample_rate = static_cast<uint32_t>(static_cast<uint16_t>(source->sample_rate)),
        .drop_boot_ref = (source->drop_boot_ref != 0),
        .set_mode_at_init = (source->set_mode_at_init != 0),
        .read_vcom_at_init = (source->read_vcom_at_init != 0),
    };
    return esp_metalio_bt_audio_init(&parameters, device_handle);
}

// After a BT reset or a sleep the C layer may have stopped I2S: an open player / recorder restarts it (refused
// between prepare_sleep and resume).
bool ensure_i2s()
{
    return esp_metalio_bt_audio_i2s_running() || (esp_metalio_bt_audio_i2s_start() == ESP_OK);
}

// Player and recorder share the duplex I2S pair: I2S stops when both are closed.
std::mutex g_io_mutex;
int g_open_count = 0;

bool io_open()
{
    std::lock_guard<std::mutex> lock(g_io_mutex);
    if (!esp_metalio_bt_audio_is_ready()) {
        return false;
    }
    // A chip already in mode 2/3 keeps it (BT headset); otherwise mode 1 (speaker + mic) gives the I2S clock.
    if (esp_metalio_bt_audio_get_mode() == ESP_METALIO_BT_MODE_UNKNOWN) {
        const esp_err_t ret = esp_metalio_bt_audio_set_mode(ESP_METALIO_BT_MODE_LOCAL, MODE_TIMEOUT_MS);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "mode 1: %s", esp_err_to_name(ret));
            return false;
        }
    }
    if (esp_metalio_bt_audio_i2s_start() != ESP_OK) {
        return false;
    }
    ++g_open_count;
    return true;
}

void io_close()
{
    std::lock_guard<std::mutex> lock(g_io_mutex);
    if ((g_open_count > 0) && (--g_open_count == 0)) {
        esp_metalio_bt_audio_i2s_stop();
    }
}

uint32_t configured_sample_rate()
{
    void *handle = nullptr;
    if ((brookesia_hal_board_manager_get_device_handle(BM_DEVICE_NAME, &handle) == ESP_OK) && (handle != nullptr)) {
        return static_cast<const esp_metalio_bt_audio_config_t *>(handle)->sample_rate;
    }
    return 16000;
}

class BtCodecPlayer : public esp_brookesia::hal::audio::CodecPlayerIface {
public:
    bool open(const Config &config) override
    {
        if ((config.bits != 16) || ((config.channels != 1) && (config.channels != 2)) ||
                (config.sample_rate != configured_sample_rate())) {
            ESP_LOGE(TAG, "player: only 16 bit, 1-2 channels at %lu Hz (the chip is the clock master)",
                     static_cast<unsigned long>(configured_sample_rate()));
            return false;
        }
        if (opened_.load()) {
            channels_ = config.channels;
            return true;
        }
        if (!io_open()) {
            return false;
        }
        channels_ = config.channels;
        opened_.store(true);
        return true;
    }

    void close() override
    {
        if (opened_.exchange(false)) {
            (void)esp_metalio_bt_audio_set_pa(false);
            io_close();
        }
    }

    bool set_volume(uint8_t volume) override
    {
        esp_metalio_bt_audio_set_volume(volume);
        return true;
    }

    bool write_data(const uint8_t *data, size_t size) override
    {
        const size_t frame_bytes = sizeof(int16_t) * channels_;
        if (!opened_.load() || (data == nullptr) || ((size % frame_bytes) != 0)) {
            return false;
        }
        if (!ensure_i2s()) {
            return false;
        }
        const size_t frames = size / frame_bytes;
        return esp_metalio_bt_audio_write(reinterpret_cast<const int16_t *>(data), frames, channels_,
                                          IO_TIMEOUT_MS) == frames;
    }

    bool is_pa_on_off_supported() override
    {
        return true;
    }

    bool set_pa_on_off(bool on) override
    {
        return esp_metalio_bt_audio_set_pa(on) == ESP_OK;
    }

    bool is_pa_on() const override
    {
        return esp_metalio_bt_audio_pa_is_on();
    }

private:
    std::atomic<bool> opened_{false};
    uint8_t channels_ = 1;
};

class BtCodecRecorder : public esp_brookesia::hal::audio::CodecRecorderIface {
public:
    explicit BtCodecRecorder(Info info)
        : CodecRecorderIface(std::move(info))
    {
    }

    bool open() override
    {
        if (opened_.load()) {
            return true;
        }
        if (!io_open()) {
            return false;
        }
        opened_.store(true);
        return true;
    }

    void close() override
    {
        if (opened_.exchange(false)) {
            io_close();
        }
    }

    // Interleaved L,R int16 (stock layout: microphone + loopback reference; which slot is the microphone is
    // not verified on hardware).
    bool read_data(uint8_t *data, size_t size) override
    {
        constexpr size_t frame_bytes = 2 * sizeof(int16_t);
        if (!opened_.load() || (data == nullptr) || ((size % frame_bytes) != 0)) {
            return false;
        }
        if (!ensure_i2s()) {
            return false;
        }
        auto *dst = reinterpret_cast<int16_t *>(data);
        const size_t frames = size / frame_bytes;
        if (esp_metalio_bt_audio_read_stereo(dst, frames, IO_TIMEOUT_MS) != frames) {
            return false;
        }
        std::lock_guard<std::mutex> lock(gain_mutex_);
        if ((gains_[0] != 1.0f) || (gains_[1] != 1.0f)) {
            for (size_t i = 0; i < frames * 2; ++i) {
                const float v = static_cast<float>(dst[i]) * gains_[i & 1];
                dst[i] = (v > 32767.0f) ? 32767 : ((v < -32767.0f) ? -32767 : static_cast<int16_t>(v));
            }
        }
        return true;
    }

    bool set_general_gain(float gain) override
    {
        if (gain < 0.0f) {
            return false;
        }
        std::lock_guard<std::mutex> lock(gain_mutex_);
        general_ = gain;
        update_locked();
        return true;
    }

    bool set_channel_gains(const std::map<uint8_t, float> &gains) override
    {
        std::lock_guard<std::mutex> lock(gain_mutex_);
        for (const auto &[channel, gain] : gains) {
            if ((channel > 1) || (gain < 0.0f)) {
                return false;
            }
        }
        for (const auto &[channel, gain] : gains) {
            channel_[channel] = gain;
        }
        update_locked();
        return true;
    }

private:
    void update_locked()
    {
        gains_[0] = general_ * channel_[0];
        gains_[1] = general_ * channel_[1];
    }

    std::atomic<bool> opened_{false};
    std::mutex gain_mutex_;
    float general_ = 1.0f;
    float channel_[2] = {1.0f, 1.0f};
    float gains_[2] = {1.0f, 1.0f};
};

} // namespace

namespace esp_brookesia::hal {

class MetalioBtAudioDevice : public Device {
public:
    static constexpr const char *DEVICE_NAME = "MetalioBtAudio";
    static constexpr const char *PLAYER_IMPL_NAME = "MetalioBtAudio:CodecPlayer";
    static constexpr const char *RECORDER_IMPL_NAME = "MetalioBtAudio:CodecRecorder";

    MetalioBtAudioDevice(const MetalioBtAudioDevice &) = delete;
    MetalioBtAudioDevice &operator=(const MetalioBtAudioDevice &) = delete;
    MetalioBtAudioDevice(MetalioBtAudioDevice &&) = delete;
    MetalioBtAudioDevice &operator=(MetalioBtAudioDevice &&) = delete;

    static MetalioBtAudioDevice &get_instance()
    {
        static MetalioBtAudioDevice instance;
        return instance;
    }

private:
    MetalioBtAudioDevice()
        : Device(std::string(DEVICE_NAME))
    {
    }
    ~MetalioBtAudioDevice() = default;

    bool probe() override
    {
        return true;
    }

    std::vector<InterfaceSpec> get_interface_specs() const override
    {
        return {
            {audio::CodecPlayerIface::NAME, PLAYER_IMPL_NAME},
            {audio::CodecRecorderIface::NAME, RECORDER_IMPL_NAME},
        };
    }

    // The Board Manager device keeps the VCOM and the BT link: it is not deinitialized with the interfaces.
    bool deinit_on_zero_references() const override
    {
        return false;
    }

    bool on_init() override
    {
        // One Board Manager reference for the whole run (on_init may run again after a forced deinit).
        if (!bm_ref_taken_) {
            const esp_err_t ret = brookesia_hal_board_manager_init_device_by_name(BM_DEVICE_NAME);
            if (ret != ESP_OK) {
                ESP_LOGE(TAG, "bt_audio init: %s", esp_err_to_name(ret));
                return false;
            }
            bm_ref_taken_ = true;
        }
        const audio::CodecRecorderIface::Info info{
            .bits = 16,
            .channels = 2,
            .sample_rate = configured_sample_rate(),
            .mic_layout = "MR",
            .general_gain = 1.0f,
            .channel_gains = {},
        };
        try {
            interfaces_.emplace(PLAYER_IMPL_NAME, std::make_shared<BtCodecPlayer>());
            interfaces_.emplace(RECORDER_IMPL_NAME, std::make_shared<BtCodecRecorder>(info));
        } catch (...) {
            interfaces_.clear();
            ESP_LOGE(TAG, "no memory for the codec interfaces");
            return false;
        }
        return true;
    }

    void on_deinit() override
    {
        auto player = interfaces_.find(PLAYER_IMPL_NAME);
        if (player != interfaces_.end()) {
            std::static_pointer_cast<BtCodecPlayer>(player->second)->close();
        }
        auto recorder = interfaces_.find(RECORDER_IMPL_NAME);
        if (recorder != interfaces_.end()) {
            std::static_pointer_cast<BtCodecRecorder>(recorder->second)->close();
        }
        interfaces_.clear();
    }

    bool bm_ref_taken_ = false;
};

BROOKESIA_PLUGIN_REGISTER_SINGLETON_WITH_SYMBOL(
    Device, MetalioBtAudioDevice, MetalioBtAudioDevice::DEVICE_NAME, MetalioBtAudioDevice::get_instance(),
    metalio_bt_audio_device_plugin_symbol
);

} // namespace esp_brookesia::hal
