/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Core: `epd` command through the standard PanelIface (brookesia_hal_epdiy).
 */
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_interface/interfaces/display/panel.hpp"
#include "brookesia/hal_metalio/board/io_expander.h"
#include "brookesia/hal_metalio/board/panel.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "bm_test.h"

using esp_brookesia::hal::display::PanelIface;
using RefreshMode = PanelIface::RefreshMode;

namespace {

esp_brookesia::hal::InterfaceHandle<PanelIface> s_panel;

PanelIface *get_panel()
{
    if (!s_panel) {
        s_panel = esp_brookesia::hal::acquire_first_interface<PanelIface>();
    }
    return s_panel ? s_panel.get().get() : nullptr;
}

// Fill the whole panel with `fill(x, y)` and run a full refresh.
template <typename Fill>
bool draw_full(PanelIface &panel, Fill fill)
{
    const auto &info = panel.get_info();
    const size_t size = static_cast<size_t>(info.h_res) * info.v_res;
    auto *buf = static_cast<uint8_t *>(heap_caps_malloc(size, MALLOC_CAP_SPIRAM));
    if (buf == nullptr) {
        bm_test_log("epd: no PSRAM for %u bytes", static_cast<unsigned>(size));
        return false;
    }
    for (uint32_t y = 0; y < info.v_res; ++y) {
        for (uint32_t x = 0; x < info.h_res; ++x) {
            buf[y * info.h_res + x] = fill(x, y, info.h_res, info.v_res);
        }
    }
    const int64_t start = esp_timer_get_time();
    bool ok = panel.draw_bitmap(0, 0, info.h_res, info.v_res, buf);
    ok = ok && panel.commit(RefreshMode::Full);
    bm_test_log("epd: full refresh %s in %lld ms", ok ? "ok" : "FAILED",
                static_cast<long long>((esp_timer_get_time() - start) / 1000));
    heap_caps_free(buf);
    return ok;
}

int cmd_epd(int argc, char **argv)
{
    const char *sub = (argc > 1) ? argv[1] : "info";
    PanelIface *panel = get_panel();
    if (panel == nullptr) {
        bm_test_log("epd: no PanelIface (check io_expander / TPS65185 logs)");
        return 1;
    }
    const auto &info = panel->get_info();
    if (std::strcmp(sub, "info") == 0) {
        bm_test_log("epd: %ux%u bits=%u persistent=%d vcom=%d mV", static_cast<unsigned>(info.h_res),
                    static_cast<unsigned>(info.v_res), static_cast<unsigned>(info.get_pixel_bits()), info.persistent,
                    esp_metalio_panel_get_vcom_mv(CONFIG_BROOKESIA_HAL_EPDIY_VCOM_MV));
        return 0;
    }
    if (std::strcmp(sub, "clear") == 0) {
        return draw_full(*panel, [](uint32_t, uint32_t, uint32_t, uint32_t) -> uint8_t {
            return 0xFF;
        }) ? 0 : 1;
    }
    if (std::strcmp(sub, "gray") == 0) {
        // 16 horizontal bands, black (top) to white (bottom), 0x11 steps.
        return draw_full(*panel, [](uint32_t, uint32_t y, uint32_t, uint32_t h) -> uint8_t {
            return static_cast<uint8_t>((y * 16 / h) * 0x11);
        }) ? 0 : 1;
    }
    if (std::strcmp(sub, "sleep") == 0) {
        // Parking cuts P05, which also drops the USB link about 2 s later (seen on the hardware; stock only cuts P05
        // right before sleeping). So by default report everything within the first second, then resume on our
        // own after <ms> so USB comes back without a replug. `epd sleep hold` parks and stays parked.
        const bool hold = (argc >= 3) && (std::strcmp(argv[2], "hold") == 0);
        int park_ms = (!hold && (argc >= 3)) ? atoi(argv[2]) : 10000;
        park_ms = (park_ms < 0) ? 0 : ((park_ms > 60000) ? 60000 : park_ms); // never a park USB cannot leave
        esp_err_t ret = esp_metalio_panel_prepare_sleep();
        bm_test_log("epd: prepare_sleep -> %s", esp_err_to_name(ret));
        if ((ret != ESP_OK) || hold) {
            if (hold) {
                bm_test_log("epd: parked (hold): USB drops in ~2 s and stays down until `epd resume` / reset");
            }
            return (ret == ESP_OK) ? 0 : 1;
        }
        // USB drops within a second of the P05 cut: record now, print after resume.
        void *tca = bm_test_get_device("io_expander");
        esp_metalio_io_expander_state_t st = {};
        const esp_err_t st_ret = (tca != nullptr) ? esp_metalio_io_expander_get_state(tca, &st) : ESP_ERR_INVALID_STATE;
        const bool drew = draw_full(*panel, [](uint32_t, uint32_t, uint32_t, uint32_t) -> uint8_t {
            return 0x00;
        });
        vTaskDelay(pdMS_TO_TICKS(park_ms));
        ret = esp_metalio_panel_resume();
        auto pin = [&](int bit, char *b, size_t n) {
            snprintf(b, n, "%s out=%d", (st.direction & (1u << bit)) ? "IN " : "OUT", (st.output >> bit) & 1);
        };
        char p05[12], p06[12], p07[12], p15[12];
        pin(5, p05, sizeof(p05));
        pin(6, p06, sizeof(p06));
        pin(7, p07, sizeof(p07));
        pin(13, p15, sizeof(p15));
        // USB needs a few seconds to come back: repeat the report for a while so the monitor catches it.
        for (int i = 0; i < 12; ++i) {
            bm_test_log("epd: [%d] while parked (%s): P00-P02 out=0x%x P05 %s P06 %s P07 %s P15 %s; refresh %s "
                        "(expected FAILED); parked %d ms; resume -> %s", i, esp_err_to_name(st_ret),
                        static_cast<unsigned>(st.output & 0x7), p05, p06, p07, p15, drew ? "ok" : "FAILED", park_ms,
                        esp_err_to_name(ret));
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        return (ret == ESP_OK) ? 0 : 1;
    }
    if (std::strcmp(sub, "resume") == 0) {
        const esp_err_t ret = esp_metalio_panel_resume();
        bm_test_log("epd: resume -> %s", esp_err_to_name(ret));
        return (ret == ESP_OK) ? 0 : 1;
    }
    if ((std::strcmp(sub, "vcom") == 0) && (argc == 3)) {
        const esp_err_t ret = esp_metalio_panel_set_vcom_mv(atoi(argv[2]));
        bm_test_log("epd: vcom %s mV -> %s (now %d mV)", argv[2], esp_err_to_name(ret),
                    esp_metalio_panel_get_vcom_mv(CONFIG_BROOKESIA_HAL_EPDIY_VCOM_MV));
        return (ret == ESP_OK) ? 0 : 1;
    }
    bm_test_log("epd: usage: epd [info] | clear | gray | sleep [ms|hold] | resume | vcom <mV>");
    return 1;
}

} // namespace

extern "C" esp_err_t bm_test_core_epd_selftest(void)
{
    // Acquire runs the panel init: TPS65185 power-up probe, no drawing.
    PanelIface *panel = get_panel();
    bm_test_log("core: PanelIface %s", panel ? "acquired (TPS65185 ready)" : "MISSING");
    return panel ? ESP_OK : ESP_ERR_NOT_FOUND;
}

extern "C" void bm_test_core_register_epd(void)
{
    const esp_console_cmd_t cmd = {
        .command = "epd",
        .help = "EPD via PanelIface: epd [info] | clear | gray (16 gray bands) | sleep [ms|hold] (auto resume, default 10000 ms) | resume | vcom <mV>",
        .hint = nullptr,
        .func = cmd_epd,
        .argtable = nullptr,
        .func_w_context = nullptr,
        .context = nullptr,
    };
    (void)bm_test_register_cmd(&cmd);
}
