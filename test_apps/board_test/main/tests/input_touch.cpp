/*
 * SPDX-FileCopyrightText: 2026 esp_reader contributors
 *
 * SPDX-License-Identifier: CC0-1.0
 *
 * Feature `input`: `touch [seconds]` through the standard TouchIface (MetalioTouch plugin); cover virtual keys
 * through the keys board API.
 */
#include <cstdlib>
#include <cstring>
#include <vector>
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "brookesia/hal_interface.hpp"
#include "brookesia/hal_interface/interfaces/display/touch.hpp"
#include "brookesia/hal_metalio/board/input_keys.h"
#include "brookesia/hal_metalio/board/input_touch.h"
#include "bm_test.h"

using esp_brookesia::hal::display::TouchIface;

extern "C" int bm_test_input_parse_seconds(int argc, char **argv, int index);
extern "C" int bm_test_input_touch_probe(void);

namespace {

esp_brookesia::hal::InterfaceHandle<TouchIface> s_touch;
SemaphoreHandle_t s_irq_sem;
volatile uint32_t s_irq_count;

TouchIface *get_touch()
{
    if (!s_touch) {
        s_touch = esp_brookesia::hal::acquire_first_interface<TouchIface>();
    }
    return s_touch ? s_touch.get().get() : nullptr;
}

bool on_touch_irq(void *ctx)
{
    (void)ctx;
    s_irq_count = s_irq_count + 1;
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR(s_irq_sem, &woken);
    return woken == pdTRUE;
}

void on_key(const esp_metalio_key_event_t *event, void *user_ctx)
{
    (void)user_ctx;
    if (event->key >= ESP_METALIO_KEY_VK_HOME) {
        esp_metalio_touch_stats_t stats = {};
        (void)esp_metalio_touch_get_stats(&stats);
        bm_test_log("touch: virtual key %-7s %-5s hold=%lu ms raw=(%u,%u)", esp_metalio_keys_name(event->key),
                    esp_metalio_keys_event_name(event->type), static_cast<unsigned long>(event->hold_ms),
                    stats.raw_x, stats.raw_y);
    }
}

bool same_points(const std::vector<TouchIface::Point> &a, const std::vector<TouchIface::Point> &b)
{
    if (a.size() != b.size()) {
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if ((std::abs(a[i].x - b[i].x) >= 4) || (std::abs(a[i].y - b[i].y) >= 4) || (a[i].track_id != b[i].track_id)) {
            return false;
        }
    }
    return true;
}

int cmd_touch(int argc, char **argv)
{
    if ((argc > 1) && (std::strcmp(argv[1], "probe") == 0)) {
        return bm_test_input_touch_probe();
    }
    const int seconds = bm_test_input_parse_seconds(argc, argv, 1);
    TouchIface *touch = get_touch();
    if (touch == nullptr) {
        bm_test_log("touch: no TouchIface (check the `touch` device log: FT6336U @0x38)");
        return 1;
    }
    const auto &info = touch->get_info();
    bm_test_log("touch: TouchIface %ux%u points=%u mode=%s group='%s'", info.x_max, info.y_max, info.max_points,
                (info.operation_mode == TouchIface::OperationMode::Interrupt) ? "interrupt" : "polling",
                info.group_id.c_str());
    if (s_irq_sem == nullptr) {
        s_irq_sem = xSemaphoreCreateBinary();
    }
    s_irq_count = 0;
    const bool irq = (s_irq_sem != nullptr) && touch->register_interrupt_handler(on_touch_irq, nullptr);
    (void)esp_metalio_keys_add_callback(on_key, nullptr);
    bm_test_log("touch: printing for %d s (handler %s). Touch the screen and the 3 keys under it.", seconds,
                irq ? "on" : "FAILED, polling");

    std::vector<TouchIface::Point> last;
    std::vector<TouchIface::Point> points;
    const int64_t end = esp_timer_get_time() + static_cast<int64_t>(seconds) * 1000000;
    while (esp_timer_get_time() < end) {
        if (irq) {
            (void)xSemaphoreTake(s_irq_sem, pdMS_TO_TICKS(100));
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
        if (!touch->read_points(points)) {
            bm_test_log("touch: read_points failed");
            continue;
        }
        if (same_points(points, last)) {
            continue;
        }
        esp_metalio_touch_stats_t stats = {};
        (void)esp_metalio_touch_get_stats(&stats);
        if (points.empty()) {
            bm_test_log("touch: up");
        } else {
            for (size_t i = 0; i < points.size(); ++i) {
                /* The driver keeps the raw coordinates of the first point only. */
                if (i == 0) {
                    bm_test_log("touch: #%u (%d,%d) p=%u id=%u raw=(%u,%u)", static_cast<unsigned>(i), points[i].x,
                                points[i].y, points[i].pressure, points[i].track_id, stats.raw_x, stats.raw_y);
                } else {
                    bm_test_log("touch: #%u (%d,%d) p=%u id=%u", static_cast<unsigned>(i), points[i].x, points[i].y,
                                points[i].pressure, points[i].track_id);
                }
            }
        }
        last = points;
    }
    if (irq) {
        (void)touch->register_interrupt_handler(nullptr, nullptr);
    }
    (void)esp_metalio_keys_remove_callback(on_key, nullptr);
    esp_metalio_touch_stats_t stats = {};
    (void)esp_metalio_touch_get_stats(&stats);
    bm_test_log("touch: done, handler calls=%lu, INT edges=%lu, samples=%lu, errors=%lu, INT level=%d, "
                "last raw=(%u,%u), max TD_STATUS=%u (2 = chip saw two fingers)", static_cast<unsigned long>(s_irq_count),
                static_cast<unsigned long>(stats.irqs), static_cast<unsigned long>(stats.samples),
                static_cast<unsigned long>(stats.read_errors), stats.int_level, stats.raw_x, stats.raw_y,
                stats.max_td_status);
    return 0;
}

} // namespace

extern "C" void bm_test_input_register_touch(void)
{
    esp_console_cmd_t cmd = {};
    cmd.command = "touch";
    cmd.help = "touch [seconds]: print TouchIface points and cover virtual keys (default 10 s); "
               "touch probe: probe 0x38 and show P05 without init (run first after reset)";
    cmd.func = cmd_touch;
    (void)bm_test_register_cmd(&cmd);
}
