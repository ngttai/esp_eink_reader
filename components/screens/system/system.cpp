// System pages: Wi-Fi setup, power, quick panel, and the pages for USB disk and logs (not built yet).
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

#include "screens/extra.hpp"
#include "ui/icons.h"

namespace screens {
namespace {

using ui::Str;
constexpr int W = plat::SCREEN_W;
constexpr int M = ui::MARGIN;

lv_obj_t *row(lv_obj_t *root, int y, const std::string &name, const std::string &value, std::function<void()> fn)
{
    lv_obj_t *r = ui::box(root);
    lv_obj_set_pos(r, 0, y);
    lv_obj_set_size(r, W, ui::ROW_H);
    // One size for every row of a list; long names take two lines.
    lv_obj_t *n = ui::label(r, name, ui::font(30));
    ui::fit(n, W - 2 * M - (value.size() > 1 ? 150 : 60), ui::font(30));
    lv_obj_align(n, LV_ALIGN_LEFT_MID, M, 0);
    if (!value.empty()) {
        lv_obj_align(ui::label(r, value, ui::font(30)), LV_ALIGN_RIGHT_MID, -M, 0);
    }
    ui::fill(r, M, ui::ROW_H - 2, W - 2 * M, 1);
    if (fn) {
        ui::on_click(r, std::move(fn));
    }
    return r;
}

class Wifi : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        int y = ui::header(root, "Wi-Fi");
        if (!asked_) {
            asked_ = true;
            scanning_ = true;
            started_ = plat::wifi_scan_start();
        }
        const auto saved = plat::wifi_saved();
        lv_obj_set_pos(ui::label(root, ui::tr(Str::SavedNetworks), ui::font(30, ui::Face::Bold)), M, y + 10);
        y += 56;
        if (saved.empty()) {
            lv_obj_set_pos(ui::label(root, ui::tr(Str::None), ui::font(25)), M, y);
            y += 44;
        }
        for (size_t i = 0; i < saved.size() && i < 3; ++i) {
            const std::string ssid = saved[i];
            row(root, y, ssid, ui::tr(Str::Forget), [ssid] {
                ui::dialog(std::string(ui::tr(Str::ForgetAsk)) + "\n" + ssid, ui::tr(Str::Forget), [ssid] {
                    plat::wifi_forget(ssid);
                    ui::redraw();
                }, ui::tr(Str::Cancel));
            });
            y += ui::ROW_H;
        }
        lv_obj_set_pos(ui::label(root, ui::tr(Str::NearbyNetworks), ui::font(30, ui::Face::Bold)), M, y + 16);
        y += 62;
        if (scanning_) {
            lv_obj_set_pos(ui::label(root, ui::tr(Str::Scanning), ui::font(25)), M, y);
        }
        for (size_t i = 0; i < found_.size() && y + ui::ROW_H < plat::SCREEN_H - 110; ++i) {
            const std::string ssid = found_[i].ssid;
            const bool open = found_[i].open;
            row(root, y, ssid, ">", [ssid, open] {
                if (open) { // no password to ask for
                    plat::wifi_save(ssid, "");
                    ui::toast(ui::tr(Str::Saved));
                    ui::redraw();
                    return;
                }
                ui::push(make_input(ssid, "", [ssid](const std::string &password) {
                    plat::wifi_save(ssid, password);
                    ui::toast(ui::tr(Str::Saved));
                    ui::redraw();
                }, false, 8)); // WPA passwords are 8 to 63 characters
            });
            y += ui::ROW_H;
        }
        lv_obj_t *again = ui::button(root, ui::tr(Str::Retry), [this] {
            asked_ = false;
            found_.clear();
            ui::redraw();
        });
        lv_obj_set_pos(again, (W - 200) / 2, plat::SCREEN_H - 100);
    }

    void on_second() override
    {
        if (scanning_ && !started_) {
            // A weather request holds the radio; ask again until it is free.
            started_ = plat::wifi_scan_start();
        } else if (scanning_ && plat::wifi_scan_take(found_)) {
            scanning_ = false;
            ui::redraw();
        }
    }

    bool allow_standby() const override { return !scanning_; }

private:
    std::vector<plat::WifiSeen> found_;
    bool asked_ = false;
    bool scanning_ = false;
    bool started_ = false;
};

class Power : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        int y = ui::header(root, ui::tr(Str::BatteryPower)) + 30;
        const plat::Battery b = plat::battery_get();
        const std::string percent = b.percent < 0 ? std::string("--") : std::to_string(b.percent) + "%";
        lv_obj_t *big = ui::label(root, percent, ui::font(120));
        lv_obj_align(big, LV_ALIGN_TOP_MID, 0, y);
        y += 170;
        lv_obj_t *frame = ui::box(root);
        lv_obj_set_pos(frame, 140, y);
        lv_obj_set_size(frame, 404, 60);
        lv_obj_set_style_border_width(frame, 4, 0);
        lv_obj_set_style_border_color(frame, lv_color_black(), 0);
        lv_obj_set_style_radius(frame, 10, 0);
        if (b.percent > 0) {
            ui::fill(root, 150, y + 10, 384 * b.percent / 100, 40);
        }
        y += 100;
        char volts[24] = "--", amps[24] = "--";
        if (b.voltage_mv > 0) {
            std::snprintf(volts, sizeof(volts), "%.2f V", b.voltage_mv / 1000.0);
            std::snprintf(amps, sizeof(amps), "%d mA", b.current_ma);
        }
        row(root, y, ui::tr(Str::Charging), ui::tr(b.charging ? Str::On : Str::Off), nullptr);
        row(root, y + ui::ROW_H, ui::tr(Str::Voltage), volts, nullptr);
        row(root, y + 2 * ui::ROW_H, ui::tr(Str::Current), amps, nullptr);
        y += 3 * ui::ROW_H + 30;

        // The stock choices: charge current (settings_charging_tab.cc) and auto power off
        // (settings_power_tab.cc kStandbyOffOptions).
        static const int CURRENTS[] = {500, 1000, 1500};
        choice(root, y, ui::tr(Str::ChargeCurrent), {"0.5A", "1A", "1.5A"}, CURRENTS,
               plat::charge_current_ma(), ui::tr(failed_ ? Str::ChargeFailed : Str::ChargeHint), [this](int ma) {
                   failed_ = !plat::set_charge_current_ma(ma);
               });
        static const int MINUTES[] = {30, 60, 180, 1440};
        choice(root, y, ui::tr(Str::AutoOff),
               {ui::tr(Str::Off30Min), ui::tr(Str::Off1Hour), ui::tr(Str::Off3Hours), ui::tr(Str::Off24Hours)},
               MINUTES, ui::settings().off_min, ui::tr(Str::AutoOffHint), [](int minutes) {
                   ui::settings().off_min = minutes;
                   ui::settings_save();
               });
    }

    void on_second() override
    {
        if (++seconds_ % 30 == 0) {
            ui::redraw();
        }
    }

private:
    // A title, a row of choices with the current one black, and a hint line under it.
    template <size_t N>
    static void choice(lv_obj_t *root, int &y, const char *title, const std::vector<std::string> &names,
                       const int (&values)[N], int current, const char *hint, std::function<void(int)> pick)
    {
        lv_obj_set_pos(ui::label(root, title, ui::font(30)), ui::MARGIN, y);
        y += 48;
        const int w = plat::SCREEN_W - 2 * ui::MARGIN, each = (w - 4) / static_cast<int>(N);
        lv_obj_t *box = ui::box(root);
        lv_obj_set_pos(box, ui::MARGIN, y);
        lv_obj_set_size(box, w, 72);
        lv_obj_set_style_border_width(box, 2, 0);
        lv_obj_set_style_border_color(box, lv_color_black(), 0);
        lv_obj_set_style_radius(box, 14, 0);
        for (size_t i = 0; i < N; ++i) {
            const bool on = values[i] == current;
            lv_obj_t *cell = ui::fill(box, static_cast<int>(i) * each, 0, each, 68, on);
            lv_obj_set_style_radius(cell, 11, 0);
            lv_obj_center(ui::label(cell, names[i], ui::font(25), on));
            const int value = values[i];
            ui::on_click(cell, [pick, value] {
                pick(value);
                ui::redraw();
            });
        }
        y += 82;
        lv_obj_t *l = ui::label(root, hint, ui::font(25));
        lv_obj_set_width(l, w);
        lv_obj_set_pos(l, ui::MARGIN, y);
        y += 56;
    }

    int seconds_ = 0;
    bool failed_ = false;
};

// The stock About tab: firmware, build, chip, cores, flash, PSRAM, MAC, model, then "Check for update".
class About : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        int y = ui::header(root, ui::tr(Str::About)) + 10;
        const plat::About a = plat::about();
        char cores[32];
        std::snprintf(cores, sizeof(cores), ui::tr(Str::CoresFmt), a.cores);
        const std::pair<std::string, std::string> lines[] = {
            {"Firmware", a.firmware},
            {ui::tr(Str::BuildTime), a.build},
            {"Chip", a.chip},
            {ui::tr(Str::CpuCores), cores},
            {"Flash", std::to_string(a.flash_mb) + " MB"},
            {"PSRAM", std::to_string(a.psram_mb) + " MB"},
            {"MAC", a.mac},
            {ui::tr(Str::DeviceModel), a.model},
        };
        for (const auto &line : lines) {
            row(root, y, line.first, line.second, nullptr);
            y += ui::ROW_H;
        }
        lv_obj_t *check = ui::button(root, ui::tr(Str::CheckForUpdate), [] { ui::push(make_update()); });
        lv_obj_set_size(check, plat::SCREEN_W - 2 * ui::MARGIN, 76);
        lv_obj_set_pos(check, ui::MARGIN, y + 30);
    }
};

// The stock log tab: save the device log on the card (off by default), and clear it.
class Log : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        int y = ui::header(root, ui::tr(Str::Logs)) + 30;
        const bool on = ui::settings().log_to_card;
        lv_obj_set_pos(ui::label(root, ui::tr(Str::LogToCard), ui::font(30)), ui::MARGIN, y + 12);
        // Switch: black with the knob on the right when on (as the settings switches).
        lv_obj_t *track = ui::fill(root, plat::SCREEN_W - ui::MARGIN - 116, y, 116, 60, on);
        lv_obj_set_style_radius(track, 30, 0);
        lv_obj_set_style_border_width(track, 3, 0);
        lv_obj_set_style_border_color(track, lv_color_black(), 0);
        lv_obj_t *knob = ui::fill(track, on ? 60 : 6, 5, 44, 44, false);
        lv_obj_set_style_radius(knob, 22, 0);
        lv_obj_set_style_border_width(knob, on ? 0 : 3, 0);
        lv_obj_set_style_border_color(knob, lv_color_black(), 0);
        ui::on_click(track, [] {
            ui::settings().log_to_card = !ui::settings().log_to_card;
            ui::settings_save();
            plat::log_to_card(ui::settings().log_to_card);
            ui::redraw();
        });
        y += 84;
        lv_obj_t *hint = ui::label(root, ui::tr(Str::LogHint), ui::font(25));
        lv_obj_set_width(hint, plat::SCREEN_W - 2 * ui::MARGIN);
        lv_obj_set_pos(hint, ui::MARGIN, y);
        y += 110;
        lv_obj_t *clear = ui::button(root, ui::tr(Str::ClearLogs), [this] {
            status_ = plat::log_clear() ? Str::LogsCleared : Str::ClearFailed;
            ui::redraw();
        });
        lv_obj_set_size(clear, plat::SCREEN_W - 2 * ui::MARGIN, 76);
        lv_obj_set_pos(clear, ui::MARGIN, y);
        if (status_ != Str::Count) {
            lv_obj_t *l = ui::label(root, ui::tr(status_), ui::font(25));
            lv_obj_set_width(l, plat::SCREEN_W - 2 * ui::MARGIN);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(l, ui::MARGIN, y + 96);
        }
    }

private:
    Str status_ = Str::Count; // nothing to report yet
};

} // namespace

std::unique_ptr<ui::Screen> make_wifi() { return std::make_unique<Wifi>(); }
std::unique_ptr<ui::Screen> make_power() { return std::make_unique<Power>(); }
std::unique_ptr<ui::Screen> make_log() { return std::make_unique<Log>(); }
std::unique_ptr<ui::Screen> make_about() { return std::make_unique<About>(); }

void quick_panel()
{
    ui::frontlight_panel({
        {ui::tr(Str::WifiShort), [] { ui::push(make_wifi()); }},
        {ui::tr(Str::CleanShort), [] { ui::redraw_full(); }},
        {ui::tr(Str::SettingsT), [] { ui::push(make_settings()); }},
    });
}

} // namespace screens
