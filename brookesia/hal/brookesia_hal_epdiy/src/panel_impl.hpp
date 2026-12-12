/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <cstdint>
#include <mutex>
#include "esp_err.h"
#include "brookesia/hal_interface/interfaces/display/panel.hpp"

namespace esp_brookesia::hal {

/**
 * @brief `PanelIface` on top of epdiy's high-level API.
 *
 * Input: `PixelFormat::GRAY8` in logical (rotated) coordinates. `draw_bitmap()` quantizes to 4 bpp into the
 * epdiy front frame buffer and grows a dirty rectangle; `commit()` runs the waveform on that rectangle.
 *
 * Refresh policy (after the stock firmware's `epd_refresh.cc`):
 * - unknown optical state (first commit after init, or after a failed commit) -> clear + GC16 from white;
 * - `Full`, or any request after `CONFIG_BROOKESIA_HAL_EPDIY_FULL_REFRESH_INTERVAL` partials -> GC16 on the whole screen;
 * - `Partial` -> GL16; `Fast` -> DU, promoted to GL16 when a gray pixel changes (DU would leave it binary
 *   until the next GC16);
 * - no pixel differs from the panel (front == back in the dirty area) -> no waveform, not counted;
 * - `Auto` -> DU for black/white-only changes, otherwise GL16;
 * - scan underrun (`EPD_DRAW_EMPTY_LINE_QUEUE`) -> clear + GC16 from white once.
 *
 * `commit()` holds the panel mutex for the whole waveform (up to ~2 s) and calls the refresh guard hooks while
 * holding it: never call this panel from inside a guard callback or while holding the guard's lock.
 */
// Board operations registered with brookesia_hal_metalio (esp_metalio_panel_ops_t); file-level state.
esp_err_t epdiy_prepare_sleep();
esp_err_t epdiy_resume();
void epdiy_apply_vcom_mv(int vcom_mv);
void epdiy_lock_hw();
void epdiy_unlock_hw();

class EpdiyPanelImpl : public display::PanelIface {
public:
    enum class Rotation : uint8_t {
        Landscape,        ///< Native 1216x684.
        Portrait,         ///< 684x1216, stock firmware orientation.
        PortraitInverted, ///< 684x1216, rotated 180 degrees from `Portrait`.
    };

    struct Stats {
        uint32_t commits = 0;
        uint32_t partials_since_full = 0;
        uint32_t errors = 0;
        uint32_t last_commit_ms = 0;
    };

    EpdiyPanelImpl(Info info, Rotation rotation);
    ~EpdiyPanelImpl() override = default;

    bool init();
    void deinit();
    bool is_valid() const
    {
        return initialized_;
    }

    bool draw_bitmap(uint32_t x1, uint32_t y1, uint32_t x2, uint32_t y2, const uint8_t *data) override;
    bool set_refresh_mode(RefreshMode mode) override;
    bool commit(RefreshMode mode = RefreshMode::Auto) override;
    bool get_driver_specific(DriverSpecific &specific) override;

    Stats get_stats();

private:
    // run_waveform() result: underrun recovered by clear + GC16 (outside epdiy's EpdDrawError bits).
    static constexpr int RESULT_RECOVERED = 0x40000000;
    // run_waveform() result: TPS65185 power-good missing, nothing was driven.
    static constexpr int RESULT_TPS_NOT_READY = 0x20000000;

    struct Rect {
        int x1 = 0;
        int y1 = 0;
        int x2 = 0; // exclusive
        int y2 = 0; // exclusive
        bool empty() const
        {
            return (x2 <= x1) || (y2 <= y1);
        }
    };

    void to_physical(int x, int y, int &px, int &py) const;
    void add_dirty(int px1, int py1, int px2, int py2);
    bool shrink_dirty_to_change();
    bool dirty_has_gray_change() const;
    int run_screen_change();
    int run_waveform(RefreshMode mode, bool clean, const Rect &area, bool screen_change);

    std::mutex mutex_;
    Rotation rotation_;
    int phys_w_ = 0; // epdiy native size, cached at init
    int phys_h_ = 0;
    bool initialized_ = false;
    bool state_unknown_ = true;
    RefreshMode hint_ = RefreshMode::Auto;
    Rect dirty_{};
    Stats stats_{};
    static constexpr uint32_t CREDIT_ONE = 16; // partial_credit_ units per counted partial
    uint32_t partial_credit_ = 0;
    uint8_t gray_lut_[256] = {};
};

} // namespace esp_brookesia::hal
