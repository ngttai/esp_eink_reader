/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 * SPDX-License-Identifier: Apache-2.0
 *
 * Refresh policy follows the stock Metalio firmware v2.0.83 (main/display/epd_refresh.cc, MIT),
 * rewritten for the Brookesia PanelIface. Logical -> physical mapping follows epd_logical_to_physical()
 * of the same firmware.
 */
#include <algorithm>
#include <cstring>
#include <atomic>
#include "esp_timer.h"
#include "private/utils.hpp"
#include "private/epd_prepare.h"
#include "brookesia/hal_epdiy/refresh.h"
#include "panel_impl.hpp"
#include "brookesia/hal_metalio/board/panel.h"

extern "C" {
#include "epdiy.h"
#include "epd_highlevel.h"
#include "epd_display.h"
#include "my_waveform.h"
#include "epd_board_metalio_eink4_plus.h"
}

namespace esp_brookesia::hal {

namespace {

// Hardware state shared by every panel object and the board sleep/VCOM operations (registered with
// brookesia_hal_metalio). File-level so it outlives a destroyed panel object.
std::mutex s_hw_mutex;          // Serializes waveforms (commit), init and sleep parking
bool s_sleeping = false;        // Protected by s_hw_mutex
bool s_parked_p07_only = false; // Protected by s_hw_mutex: parked before epdiy was initialized
bool s_force_full = false;      // Protected by s_hw_mutex: next commit is a full refresh (after resume)
std::atomic<bool> s_vcom_dirty{false};
std::atomic<int> s_vcom_applied{0};  // Value last passed to epd_set_vcom()
std::atomic<bool> s_screen_change{false};
int64_t s_last_full_us = 0;           // Protected by s_hw_mutex
// Stock policy: promote to GC16 only after N partials AND this much time since the last full refresh.
constexpr int64_t FULL_REFRESH_MIN_AGE_US = 60 * 1000000LL;

} // namespace

namespace {

using RefreshMode = display::PanelIface::RefreshMode;

// epdiy keeps global state and its high-level init asserts on a second call: initialize it once per boot.
EpdiyHighlevelState s_hl = {};
bool s_epdiy_initialized = false;
// VCOM for the next power-up: Kconfig default, or the value pushed by esp_metalio_panel_set_vcom_mv().
std::atomic<int> s_vcom_mv{CONFIG_BROOKESIA_HAL_EPDIY_VCOM_MV};

constexpr int TEMPERATURE_C = CONFIG_BROOKESIA_HAL_EPDIY_TEMPERATURE_C;
constexpr uint32_t FULL_REFRESH_INTERVAL = CONFIG_BROOKESIA_HAL_EPDIY_FULL_REFRESH_INTERVAL;

uint32_t elapsed_ms(int64_t start_us)
{
    return static_cast<uint32_t>((esp_timer_get_time() - start_us) / 1000);
}

const char *mode_name(RefreshMode mode)
{
    switch (mode) {
    case RefreshMode::Auto:
        return "Auto";
    case RefreshMode::Full:
        return "Full(GC16)";
    case RefreshMode::Partial:
        return "Partial(GL16)";
    case RefreshMode::Fast:
        return "Fast(DU)";
    default:
        return "?";
    }
}

inline bool is_bw(uint8_t nibble)
{
    return (nibble == 0x0) || (nibble == 0xF);
}

} // namespace

} // namespace esp_brookesia::hal

namespace esp_brookesia::hal {

void epdiy_apply_vcom_mv(int vcom_mv)
{
    // No lock: brookesia_hal_metalio calls it under its s_vcom_mutex (never under its state mutex or with the
    // hardware lock held); the next commit (or init) applies it.
    s_vcom_mv.store(vcom_mv);
    // Same value as in use (for example the audio feature setting it again): no extra full refresh.
    s_vcom_dirty.store(vcom_mv != s_vcom_applied.load());
}

void epdiy_lock_hw()
{
    // Held across the board's P14 power cycle: no waveform, no TPS65185 probe/power-up meanwhile.
    s_hw_mutex.lock();
}

void epdiy_unlock_hw()
{
    s_hw_mutex.unlock();
}

esp_err_t epdiy_prepare_sleep()
{
    std::lock_guard<std::mutex> hw(s_hw_mutex);
    if (s_sleeping) {
        return ESP_OK;
    }
    if (!s_epdiy_initialized) {
        // Never initialized: TPS controls are low (io_expander defaults) and the bus is not configured; only
        // mask P07. Parked state still blocks init and commits until resume.
        const esp_err_t ret = epd_board_metalio_eink4_plus_pwrgood_mask(true);
        BROOKESIA_CHECK_FALSE_RETURN(ret == ESP_OK, ret, "Mask P07 failed: %1%", esp_err_to_name(ret));
        s_parked_p07_only = true;
        s_sleeping = true;
        return ESP_OK;
    }
    // Stock order (power_policy/power_hw.cc): TPS SLEEP -> bus low -> mask P07 -> cut P05 -> hold bus pins.
    esp_err_t ret = epd_board_metalio_eink4_plus_tps_enter_sleep();
    BROOKESIA_CHECK_FALSE_RETURN(ret == ESP_OK, ret, "TPS sleep failed: %1%", esp_err_to_name(ret));
    epd_board_metalio_eink4_plus_bus_hold_low();
    ret = epd_board_metalio_eink4_plus_pwrgood_mask(true);
    if (ret == ESP_OK) {
        ret = epd_board_metalio_eink4_plus_sleep_cut_rails();
    }
    if (ret != ESP_OK) {
        // Some outputs may have changed: restore before reporting.
        (void)epd_board_metalio_eink4_plus_sleep_restore_rails();
        (void)epd_board_metalio_eink4_plus_pwrgood_mask(false);
        epd_board_metalio_eink4_plus_bus_restore();
        BROOKESIA_LOGE("Sleep parking failed: %1%", esp_err_to_name(ret));
        return ret;
    }
    epd_board_metalio_eink4_plus_bus_latch_for_sleep();
    s_sleeping = true;
    return ESP_OK;
}

esp_err_t epdiy_resume()
{
    std::lock_guard<std::mutex> hw(s_hw_mutex);
    if (!s_sleeping) {
        return ESP_OK;
    }
    if (s_parked_p07_only) {
        const esp_err_t ret = epd_board_metalio_eink4_plus_pwrgood_mask(false);
        BROOKESIA_CHECK_FALSE_RETURN(ret == ESP_OK, ret, "Restore P07 failed: %1%", esp_err_to_name(ret));
        s_parked_p07_only = false;
        s_sleeping = false;
        return ESP_OK;
    }
    esp_err_t ret = epd_board_metalio_eink4_plus_sleep_restore_rails();
    BROOKESIA_CHECK_FALSE_RETURN(ret == ESP_OK, ret, "Restore P05 failed: %1%", esp_err_to_name(ret));
    ret = epd_board_metalio_eink4_plus_pwrgood_mask(false);
    BROOKESIA_CHECK_FALSE_RETURN(ret == ESP_OK, ret, "Restore P07 failed: %1%", esp_err_to_name(ret));
    epd_board_metalio_eink4_plus_bus_restore();
    s_sleeping = false;
    // PSRAM and the epdiy buffers survive light sleep and the panel keeps its image: no clear, but drive the
    // next refresh as a full one after the rails were cut.
    s_force_full = true;
    return ESP_OK;
}

EpdiyPanelImpl::EpdiyPanelImpl(Info info, Rotation rotation)
    : display::PanelIface(std::move(info))
    , rotation_(rotation)
{
    for (int i = 0; i < 256; ++i) {
        gray_lut_[i] = static_cast<uint8_t>((i * 15 + 127) / 255);
    }
}

bool EpdiyPanelImpl::init()
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (initialized_) {
        return true;
    }

    std::lock_guard<std::mutex> hw(s_hw_mutex);
    // Parked (esp_metalio_panel_prepare_sleep()): fail instead of waiting; acquire the panel again after
    // esp_metalio_panel_resume().
    BROOKESIA_CHECK_FALSE_RETURN(!s_sleeping, false, "Panel hardware is parked for sleep: resume first");
    int64_t t0 = esp_timer_get_time();
    if (!s_epdiy_initialized) {
        epd_init(&epd_board_metalio_eink4_plus, &E0470A14_AF, EPD_LUT_1K);
        s_vcom_dirty.store(false);
        s_vcom_applied.store(s_vcom_mv.load());
        epd_set_vcom(s_vcom_applied.load());
        // Native landscape; this class maps logical coordinates itself.
        epd_set_rotation(EPD_ROT_LANDSCAPE);
        my_waveform_init();
        s_hl = epd_hl_init(&MY_WAVEFORM);
        s_epdiy_initialized = true;
        BROOKESIA_LOGI(
            "epdiy init: %1%x%2% VCOM=%3% mV, %4% ms", epd_width(), epd_height(),
            s_vcom_mv.load(), elapsed_ms(t0)
        );
    }
    BROOKESIA_CHECK_NULL_RETURN(s_hl.front_fb, false, "epdiy front frame buffer is null");

    // The TPS65185 ready flag is only valid after a power-up sequence.
    t0 = esp_timer_get_time();
    epd_poweron();
    const bool tps_ok = epd_board_metalio_eink4_plus_tps_ok();
    epd_poweroff();
    BROOKESIA_CHECK_FALSE_RETURN(tps_ok, false, "TPS65185 not ready");
    BROOKESIA_LOGI("TPS65185 ready, power probe %1% ms", elapsed_ms(t0));

    phys_w_ = epd_width();
    phys_h_ = epd_height();
    state_unknown_ = true;
    dirty_ = {};
    hint_ = RefreshMode::Auto;
    initialized_ = true;
    return true;
}

void EpdiyPanelImpl::deinit()
{
    std::lock_guard<std::mutex> lock(mutex_);
    // epdiy cannot be torn down and re-initialized; only drop the logical state.
    initialized_ = false;
}

void EpdiyPanelImpl::to_physical(int x, int y, int &px, int &py) const
{
    switch (rotation_) {
    case Rotation::Portrait:
        px = y;
        py = phys_h_ - 1 - x;
        break;
    case Rotation::PortraitInverted:
        px = phys_w_ - 1 - y;
        py = x;
        break;
    case Rotation::Landscape:
    default:
        px = x;
        py = y;
        break;
    }
}

void EpdiyPanelImpl::add_dirty(int px1, int py1, int px2, int py2)
{
    if (dirty_.empty()) {
        dirty_ = {px1, py1, px2, py2};
        return;
    }
    dirty_.x1 = std::min(dirty_.x1, px1);
    dirty_.y1 = std::min(dirty_.y1, py1);
    dirty_.x2 = std::max(dirty_.x2, px2);
    dirty_.y2 = std::max(dirty_.y2, py2);
}

bool EpdiyPanelImpl::draw_bitmap(uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2, const uint8_t *data)
{
    const auto &info = get_info();
    BROOKESIA_CHECK_NULL_RETURN(data, false, "Invalid data");
    BROOKESIA_CHECK_FALSE_RETURN(
        (x1 < x2) && (y1 < y2) && (x2 <= info.h_res) && (y2 <= info.v_res), false,
        "Invalid area [%1%, %2%) x [%3%, %4%)", x1, x2, y1, y2
    );

    std::lock_guard<std::mutex> lock(mutex_);
    BROOKESIA_CHECK_FALSE_RETURN(initialized_, false, "Panel not initialized");

    uint8_t *fb = s_hl.front_fb;
    const int stride = phys_w_ / 2;
    const uint32_t w = x2 - x1;
    for (uint32_t y = y1; y < y2; ++y) {
        const uint8_t *src = data + static_cast<size_t>(y - y1) * w;
        for (uint32_t x = x1; x < x2; ++x) {
            int px = 0;
            int py = 0;
            to_physical(static_cast<int>(x), static_cast<int>(y), px, py);
            uint8_t *dst = &fb[py * stride + (px >> 1)];
            const uint8_t g = gray_lut_[src[x - x1]];
            // epdiy 4 bpp layout: even x in the low nibble, odd x in the high nibble.
            *dst = (px & 1) ? static_cast<uint8_t>((*dst & 0x0F) | (g << 4)) : static_cast<uint8_t>((*dst & 0xF0) | g);
        }
    }

    int ax = 0, ay = 0, bx = 0, by = 0;
    to_physical(static_cast<int>(x1), static_cast<int>(y1), ax, ay);
    to_physical(static_cast<int>(x2 - 1), static_cast<int>(y2 - 1), bx, by);
    add_dirty(std::min(ax, bx), std::min(ay, by), std::max(ax, bx) + 1, std::max(ay, by) + 1);
    return true;
}

bool EpdiyPanelImpl::set_refresh_mode(RefreshMode mode)
{
    BROOKESIA_CHECK_FALSE_RETURN(mode < RefreshMode::Max, false, "Invalid refresh mode");
    std::lock_guard<std::mutex> lock(mutex_);
    hint_ = mode;
    return true;
}

// Shrink dirty_ to the rows and byte columns whose pixels really differ from the panel (back buffer). LVGL often
// invalidates far more than it changes (a whole-screen redraw for a new minute): the smaller box then counts less
// towards the next GC16 and keeps the logs honest. Returns false when nothing differs.
bool EpdiyPanelImpl::shrink_dirty_to_change()
{
    const int stride = epd_width() / 2;
    const int bx1 = dirty_.x1 >> 1;
    const int bx2 = (dirty_.x2 + 1) >> 1;
    int y_lo = -1, y_hi = -1, b_lo = bx2, b_hi = bx1 - 1;
    for (int y = dirty_.y1; y < dirty_.y2; ++y) {
        const uint8_t *front = s_hl.front_fb + y * stride;
        const uint8_t *back = s_hl.back_fb + y * stride;
        if (std::memcmp(front + bx1, back + bx1, bx2 - bx1) == 0) {
            continue;
        }
        if (y_lo < 0) {
            y_lo = y;
        }
        y_hi = y;
        int b = bx1;
        while (b < b_lo && front[b] == back[b]) {
            ++b;
        }
        b_lo = std::min(b_lo, b);
        b = bx2 - 1;
        while (b > b_hi && front[b] == back[b]) {
            --b;
        }
        b_hi = std::max(b_hi, b);
    }
    if (y_lo < 0) {
        return false;
    }
    dirty_ = {b_lo * 2, y_lo, std::min((b_hi + 1) * 2, epd_width()), y_hi + 1};
    return true;
}

bool EpdiyPanelImpl::dirty_has_gray_change() const
{
    const int stride = epd_width() / 2;
    const int bx1 = dirty_.x1 >> 1;
    const int bx2 = (dirty_.x2 + 1) >> 1;
    for (int y = dirty_.y1; y < dirty_.y2; ++y) {
        const uint8_t *front = s_hl.front_fb + y * stride;
        const uint8_t *back = s_hl.back_fb + y * stride;
        for (int b = bx1; b < bx2; ++b) {
            if (front[b] == back[b]) {
                continue;
            }
            const uint8_t f_lo = front[b] & 0x0F, b_lo = back[b] & 0x0F;
            const uint8_t f_hi = front[b] >> 4, b_hi = back[b] >> 4;
            if ((f_lo != b_lo) && (!is_bw(f_lo) || !is_bw(b_lo))) {
                return true;
            }
            if ((f_hi != b_hi) && (!is_bw(f_hi) || !is_bw(b_hi))) {
                return true;
            }
        }
    }
    return false;
}

// Stock push-white page change (epd_refresh.cc Draw(), PageDraw::Binary / PageDraw::Gray): every pixel is packed
// and driven, so nothing of the previous screen is left behind.
int EpdiyPanelImpl::run_screen_change()
{
    const size_t bytes = static_cast<size_t>(phys_w_ / 2) * phys_h_;
    const bool binary = EpdAnalyzeChanges(s_hl.back_fb, s_hl.front_fb, bytes).binary;
    const EpdWaveform *wave = binary ? my_waveform_wipe_reveal() : my_waveform_wipe_gl(0);
    if (wave == nullptr) {
        return epd_hl_update_screen_full(&s_hl, MODE_GC16, TEMPERATURE_C);
    }
    int mode = 0;
    if (binary) {
        EpdPackBinaryReveal(s_hl.difference_fb, s_hl.back_fb, s_hl.front_fb, phys_w_, phys_h_, 0);
        mode = MODE_DU;
    } else {
        EpdPackDifference(s_hl.difference_fb, s_hl.back_fb, s_hl.front_fb, bytes);
        mode = MODE_GL16 | MODE_SPATIAL_WIPE_GL;
    }
    const int result = epd_draw_base(
                           epd_full_screen(), s_hl.difference_fb, epd_full_screen(),
                           static_cast<EpdDrawMode>(mode | MODE_PACKING_1PPB_DIFFERENCE), TEMPERATURE_C,
                           nullptr, nullptr, wave
                       );
    if (result == EPD_DRAW_SUCCESS) {
        std::memcpy(s_hl.back_fb, s_hl.front_fb, bytes);
    }
    return result;
}

int EpdiyPanelImpl::run_waveform(RefreshMode mode, bool clean, const Rect &area, bool screen_change)
{
    epd_hl_waveform(&s_hl, &MY_WAVEFORM);
    esp_metalio_panel_run_refresh_guards(true);
    epd_poweron();

    int result = EPD_DRAW_SUCCESS;
    if (!epd_board_metalio_eink4_plus_tps_ok()) {
        BROOKESIA_LOGE("TPS65185 not ready, skip waveform");
        result = RESULT_TPS_NOT_READY;
    } else if (clean) {
        // Reset the old-frame baseline only after physically clearing the panel.
        result = epd_clear_checked();
        if (result == EPD_DRAW_SUCCESS) {
            result = epd_hl_update_screen_from_white(&s_hl, MODE_GC16, TEMPERATURE_C);
        }
    } else if (mode == RefreshMode::Full) {
        result = epd_hl_update_screen_full(&s_hl, MODE_GC16, TEMPERATURE_C);
    } else if (screen_change) {
        result = run_screen_change();
    } else {
        const EpdRect rect = {
            .x = area.x1, .y = area.y1, .width = area.x2 - area.x1, .height = area.y2 - area.y1,
        };
        result = epd_hl_update_area(
                     &s_hl, (mode == RefreshMode::Fast) ? MODE_DU : MODE_GL16, TEMPERATURE_C, rect
                 );
    }

    // An interrupted waveform leaves the optical state unknown: recover once with clear + GC16 from white.
    if ((result & EPD_DRAW_EMPTY_LINE_QUEUE) && epd_board_metalio_eink4_plus_tps_ok()) {
        BROOKESIA_LOGW("Scan underrun (err %1%), recover with clear + GC16", result);
        result = epd_clear_checked();
        if (result != EPD_DRAW_SUCCESS) {
            epd_poweroff();
            vTaskDelay(pdMS_TO_TICKS(20));
            epd_poweron();
            result = epd_clear_checked();
        }
        if (result == EPD_DRAW_SUCCESS) {
            result = epd_hl_update_screen_from_white(&s_hl, MODE_GC16, TEMPERATURE_C);
        }
        if (result == EPD_DRAW_SUCCESS) {
            result = RESULT_RECOVERED;
        }
    }

    epd_poweroff();
    esp_metalio_panel_run_refresh_guards(false);
    return result;
}

bool EpdiyPanelImpl::commit(RefreshMode mode)
{
    BROOKESIA_CHECK_FALSE_RETURN(mode < RefreshMode::Max, false, "Invalid refresh mode");
    std::lock_guard<std::mutex> lock(mutex_);
    BROOKESIA_CHECK_FALSE_RETURN(initialized_, false, "Panel not initialized");
    std::lock_guard<std::mutex> hw(s_hw_mutex); // Lock order: panel mutex_, then s_hw_mutex
    BROOKESIA_CHECK_FALSE_RETURN(!s_sleeping, false, "Panel is parked: call esp_metalio_panel_resume() first");

    RefreshMode requested = mode;
    if (mode == RefreshMode::Auto) {
        // The hint applies to the next Auto commit only.
        requested = hint_;
        hint_ = RefreshMode::Auto;
    }
    if (s_force_full) {
        s_force_full = false;
        requested = RefreshMode::Full;
    }
    if (s_vcom_dirty.exchange(false) && (s_vcom_mv.load() != s_vcom_applied.load())) {
        // New VCOM: written to the TPS65185 at the next power-up; refresh the whole panel with it.
        s_vcom_applied.store(s_vcom_mv.load());
        epd_set_vcom(s_vcom_applied.load());
        requested = RefreshMode::Full;
        BROOKESIA_LOGI("VCOM %1% mV, full refresh", s_vcom_applied.load());
    }

    const bool screen_change = s_screen_change.exchange(false);
    if (dirty_.empty() && !state_unknown_ && (requested != RefreshMode::Full)) {
        return true;
    }
    if (!state_unknown_ && (requested != RefreshMode::Full) && !dirty_.empty() && !shrink_dirty_to_change()) {
        // Redrawn with identical pixels (e.g. a pressed style that looks the same): no waveform, not counted.
        dirty_ = {};
        return true;
    }

    const bool clean = state_unknown_;
    RefreshMode effective = requested;
    if (clean) {
        effective = RefreshMode::Full;
    } else if ((requested != RefreshMode::Full) && (FULL_REFRESH_INTERVAL > 0) &&
               (stats_.partials_since_full >= FULL_REFRESH_INTERVAL) &&
               (esp_timer_get_time() - s_last_full_us >= FULL_REFRESH_MIN_AGE_US)) {
        // Partial refreshes (DU and GL16 alike) leave a haze that adds up: clear it with GC16 every N of them.
        effective = RefreshMode::Full;
    } else if (requested == RefreshMode::Auto) {
        effective = dirty_has_gray_change() ? RefreshMode::Partial : RefreshMode::Fast;
    } else if ((requested == RefreshMode::Fast) && dirty_has_gray_change()) {
        // DU drives every pixel of the (bounding-box) area to black or white and the back buffer then holds the
        // gray target, so later GL16 runs skip those pixels: anti-aliasing stays lost until the next GC16
        // (measured 2026-11-28). Use DU only for black/white-only changes, as the stock firmware does.
        effective = RefreshMode::Partial;
    }

    const Rect area = (effective == RefreshMode::Full) ? Rect{0, 0, epd_width(), epd_height()} : dirty_;
    const int64_t t0 = esp_timer_get_time();
    const int result = run_waveform(effective, clean, area, screen_change && !clean);
    const uint32_t ms = elapsed_ms(t0);

    stats_.commits++;
    stats_.last_commit_ms = ms;
    dirty_ = {};
    bool ok = true;
    if (result == RESULT_RECOVERED) {
        state_unknown_ = false;
        stats_.partials_since_full = 0;
        partial_credit_ = 0;
        stats_.errors++;
        BROOKESIA_LOGW("Commit recovered with full GC16 in %1% ms", ms);
    } else if (result != EPD_DRAW_SUCCESS) {
        state_unknown_ = true;
        stats_.errors++;
        ok = false;
        BROOKESIA_LOGE("Commit %1% failed: err %2% (%3% ms)", mode_name(effective), result, ms);
    } else {
        state_unknown_ = false;
        if (effective == RefreshMode::Full) {
            s_last_full_us = esp_timer_get_time();
            stats_.partials_since_full = 0;
            partial_credit_ = 0;
        } else {
            // A partial counts by the share of the panel it changed, at least 1/8: a minute digit on the home
            // page no longer forces a GC16 flash every 24 minutes, a page turn still counts as one.
            const int64_t full_area = static_cast<int64_t>(epd_width()) * epd_height();
            const int64_t changed = static_cast<int64_t>(area.x2 - area.x1) * (area.y2 - area.y1);
            partial_credit_ += static_cast<uint32_t>(std::clamp<int64_t>(changed * CREDIT_ONE / full_area,
                                                                         CREDIT_ONE / 8, CREDIT_ONE));
            stats_.partials_since_full = partial_credit_ / CREDIT_ONE;
        }
        BROOKESIA_LOGI(
            "Commit %1%%2% area=(%3%,%4%) %5%x%6% in %7% ms (partials since full: %8%)", mode_name(effective),
            clean ? " +clear" : (screen_change && (effective != RefreshMode::Full) ? " +wipe" : ""), area.x1, area.y1, area.x2 - area.x1, area.y2 - area.y1, ms,
            stats_.partials_since_full
        );
    }
    return ok;
}

bool EpdiyPanelImpl::get_driver_specific(DriverSpecific &specific)
{
    specific = {};
    specific.io_handle = nullptr;
    // No esp_lcd handles: LCD consumers cast panel_handle to esp_lcd_panel_handle_t.
    specific.panel_handle = nullptr;
    specific.bus_type = BusType::EPD;
    specific.frame_buffer_count = 1;
    specific.draw_x_align_bytes = 1;
    specific.draw_y_align_bytes = 1;
    return true;
}

EpdiyPanelImpl::Stats EpdiyPanelImpl::get_stats()
{
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

} // namespace esp_brookesia::hal

extern "C" void brookesia_hal_epdiy_request_screen_change(void)
{
    esp_brookesia::hal::s_screen_change.store(true);
}
