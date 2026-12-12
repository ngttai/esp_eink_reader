// Settings: own design, not the stock one: five tabs at the bottom (Display, Reading, Light, Connections,
// Device); short choices are changed in place, longer ones open a page from a list row.
#include <cstdio>
#include <map>
#include <sys/stat.h>
#include <vector>

#include "ui/image.hpp"
#include "screens/extra.hpp"
#include "ui/icons.h"

LV_FONT_DECLARE(font_awesome_30_1);

namespace screens {
namespace {

using ui::Str;

constexpr int W = plat::SCREEN_W;
constexpr int M = ui::MARGIN;
constexpr int NAV_Y = 1078;

const lv_font_t *text_font() { return ui::font(30); }
const lv_font_t *small_font() { return ui::font(25); }
const lv_font_t *bold_font() { return ui::font(30, ui::Face::Bold); }

lv_obj_t *frame(lv_obj_t *parent, int x, int y, int w, int h, int radius, int border, bool black = false)
{
    lv_obj_t *o = ui::fill(parent, x, y, w, h, black);
    lv_obj_set_style_radius(o, radius, 0);
    if (border > 0) {
        lv_obj_set_style_border_width(o, border, 0);
        lv_obj_set_style_border_color(o, lv_color_black(), 0);
    }
    return o;
}

lv_obj_t *text(lv_obj_t *parent, const std::string &value, const lv_font_t *f, int x, int y)
{
    lv_obj_t *l = ui::label(parent, value, f);
    lv_obj_set_pos(l, x, y);
    return l;
}

void action(lv_obj_t *parent, int y, const std::string &value, std::function<void()> fn)
{
    lv_obj_t *b = frame(parent, M, y, W - 2 * M, 76, 16, 3);
    lv_obj_center(ui::label(b, value, text_font()));
    ui::on_click(b, std::move(fn));
}

// A row of choices, all visible; the chosen one is black. `hold`, if given, is a long press on a choice.
void segments(lv_obj_t *parent, int y, const std::vector<std::string> &items, int on,
              const std::function<void(int)> &choose, const std::function<void(int)> &hold = nullptr)
{
    lv_obj_t *box = frame(parent, M, y, W - 2 * M, 72, 14, 2);
    const int each = (W - 2 * M - 4) / static_cast<int>(items.size());
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        lv_obj_t *cell = frame(box, i * each, 0, each, 68, 11, 0, i == on);
        lv_obj_center(ui::label(cell, items[static_cast<size_t>(i)], small_font(), i == on));
        if (i > 0 && i != on && i - 1 != on) {
            ui::fill(box, i * each, 14, 1, 40);
        }
        ui::on_click(cell, [choose, i] { choose(i); });
        if (hold) {
            ui::on_long_press(cell, [hold, i] { hold(i); });
        }
    }
}

// Minus, ten blocks, plus. A block sets its level at once.
void level(lv_obj_t *parent, int y, int value, const std::function<void(int)> &set)
{
    const int width = W - 2 * M;
    for (const int dir : {-1, 1}) {
        lv_obj_t *b = frame(parent, dir < 0 ? M : W - M - 80, y, 80, 68, 14, 2);
        lv_obj_center(ui::label(b, dir < 0 ? "-" : "+", ui::font(40)));
        ui::on_click(b, [set, value, dir] { set(LV_CLAMP(0, value + dir * 10, 100)); });
    }
    const int step = (width - 192) / 10;
    for (int i = 0; i < 10; ++i) {
        lv_obj_t *area = ui::box(parent);
        lv_obj_set_pos(area, M + 96 + i * step, y);
        lv_obj_set_size(area, step, 68);
        frame(area, 3, 16, step - 6, 36, 4, 2, i < (value + 5) / 10);
        ui::on_click(area, [set, i] { set((i + 1) * 10); });
    }
}

// One list row: name on the left, value and ">" on the right; the whole row opens a page.
int list_row(lv_obj_t *parent, int y, const std::string &name, const std::string &value, std::function<void()> fn)
{
    constexpr int ROW = 70;
    lv_obj_t *r = ui::box(parent);
    lv_obj_set_pos(r, M, y + 2);
    lv_obj_set_size(r, W - 2 * M, ROW - 2);
    lv_obj_align(ui::label(r, name, text_font()), LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *chevron = ui::label(r, ">", text_font());
    lv_obj_align(chevron, LV_ALIGN_RIGHT_MID, 0, 0);
    if (!value.empty()) {
        lv_obj_t *v = ui::label(r, value, text_font());
        lv_label_set_long_mode(v, LV_LABEL_LONG_DOT);
        lv_obj_set_size(v, 300, lv_font_get_line_height(text_font())); // one line; long names end in dots
        lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_align_to(v, chevron, LV_ALIGN_OUT_LEFT_MID, -16, 0);
    }
    ui::on_click(r, std::move(fn));
    y += ROW;
    ui::fill(parent, M, y, W - 2 * M, 1);
    return y;
}

// A name with a switch on the right, and an optional small hint under the name. Returns the next y.
int switch_row(lv_obj_t *parent, int y, const std::string &name, bool on, std::function<void()> fn,
               const char *hint = nullptr)
{
    // The name is a touch target too (easier than the switch alone).
    lv_obj_t *area = ui::box(parent);
    lv_obj_set_pos(area, M, y);
    lv_obj_set_size(area, W - 2 * M - 130, 60);
    lv_obj_align(ui::label(area, name, text_font()), LV_ALIGN_LEFT_MID, 0, 0);
    ui::on_click(area, fn);
    ui::toggle(parent, W - M - 116, y, on, std::move(fn));
    if (hint == nullptr) {
        return y + 80;
    }
    lv_obj_t *h = text(parent, hint, small_font(), M, y + 62);
    lv_obj_set_width(h, W - 2 * M - 130);
    lv_obj_update_layout(h);
    return y + 62 + lv_obj_get_height(h) + 16;
}

std::string clock_text()
{
    std::tm now{};
    char value[48] = "--";
    if (plat::time_get(now)) {
        std::snprintf(value, sizeof(value), "%02d:%02d  %02d/%02d/%04d", now.tm_hour, now.tm_min, now.tm_mday,
                      now.tm_mon + 1, now.tm_year + 1900);
    }
    return value;
}

// "UTC+7", "UTC+5:45", "UTC-3:30", "UTC" for zero.
std::string zone_text(int seconds)
{
    const int minutes = std::abs(seconds) / 60;
    char text[16] = "UTC";
    if (minutes % 60 != 0) {
        std::snprintf(text, sizeof(text), "UTC%c%d:%02d", seconds < 0 ? '-' : '+', minutes / 60, minutes % 60);
    } else if (minutes != 0) {
        std::snprintf(text, sizeof(text), "UTC%c%d", seconds < 0 ? '-' : '+', minutes / 60);
    }
    return text;
}

// Date and time: network time (switch and "Sync now") on top, then the time zone and setting by hand. With network
// time on, the zone comes from the network and the time cannot be set by hand.
class DateTime : public ui::Screen {
public:
    DateTime() { load(); }

    void build(lv_obj_t *root) override
    {
        int y = ui::header(root, ui::tr(Str::DateTime)) + 20;
        y = switch_row(root, y, ui::tr(Str::NetTime), ui::settings().net_time, [] {
            ui::settings().net_time = !ui::settings().net_time;
            ui::settings_save();
            ui::redraw();
        }, ui::tr(Str::NetTimeHint));
        shown_ = plat::clock_sync_status();
        action(root, y, ui::tr(Str::SyncNow), [] {
            if (!plat::clock_sync_start()) {
                ui::toast(ui::tr(Str::ClockSyncFailed));
            }
            ui::redraw();
        });
        const Str status = shown_ == plat::ClockSync::Running ? Str::ClockSyncing
                           : shown_ == plat::ClockSync::Done  ? Str::ClockSynced
                           : Str::ClockSyncFailed;
        if (shown_ != plat::ClockSync::Idle) {
            text(root, ui::tr(status), small_font(), M, y + 88);
        }
        y += 140;
        ui::fill(root, M, y, W - 2 * M, 2);
        y += 20;
        text(root, ui::tr(Str::SetByHand), bold_font(), M, y);
        y += 40;
        if (ui::settings().net_time) {
            // The network would overwrite a time set by hand: the fields come back with the switch off.
            char zone[96];
            std::snprintf(zone, sizeof(zone), ui::tr(Str::TimeZoneAuto), zone_text(plat::utc_offset()).c_str());
            text(root, zone, text_font(), M, y + 12);
            lv_obj_t *h = text(root, ui::tr(Str::ByHandNeedsNetOff), text_font(), M, y + 60);
            lv_obj_set_width(h, W - 2 * M);
            return;
        }
        // Time zone in half hours (the network also gives quarter hours, e.g. UTC+5:45). Changing it keeps the
        // clock and shows the local time of the new zone in the fields below.
        text(root, ui::tr(Str::TimeZone), text_font(), M, y + 28);
        lv_obj_t *zone = text(root, zone_text(plat::utc_offset()), ui::font(34, ui::Face::Bold), 354, y + 28);
        lv_obj_set_width(zone, 166);
        lv_obj_set_style_text_align(zone, LV_TEXT_ALIGN_CENTER, 0);
        for (const int dir : {-1, 1}) {
            lv_obj_t *b = ui::button(root, dir < 0 ? "-" : "+", [this, dir] {
                const int step = 1800, now = plat::utc_offset();
                // Back onto the half-hour grid first when the network gave a quarter hour.
                int next = (now % step == 0) ? now + dir * step : (now / step + (dir > 0 && now > 0 ? 1 : 0) -
                                                                   (dir < 0 && now < 0 ? 1 : 0)) * step;
                next = LV_CLAMP(plat::UTC_OFFSET_MIN, next, plat::UTC_OFFSET_MAX);
                plat::utc_offset_set(next);
                load();
                ui::redraw();
            });
            lv_obj_set_size(b, 100, 76);
            lv_obj_set_pos(b, dir < 0 ? 254 : 520, y + 10);
        }
        y += 92;
        const struct {
            Str name;
            int value, lo, hi;
            int std::tm::*field;
            int offset;
        } fields[] = {
            {Str::Year, t_.tm_year + 1900, 2024, 2099, &std::tm::tm_year, -1900},
            {Str::Month, t_.tm_mon + 1, 1, 12, &std::tm::tm_mon, -1},
            {Str::Day, t_.tm_mday, 1, 31, &std::tm::tm_mday, 0},
            {Str::Hour, t_.tm_hour, 0, 23, &std::tm::tm_hour, 0},
            {Str::Minute, t_.tm_min, 0, 59, &std::tm::tm_min, 0},
        };
        for (const auto &f : fields) {
            text(root, ui::tr(f.name), text_font(), M, y + 28);
            lv_obj_t *value = text(root, std::to_string(f.value), ui::font(34, ui::Face::Bold), 354, y + 28);
            lv_obj_set_width(value, 166); // centred between the buttons, as the time zone
            lv_obj_set_style_text_align(value, LV_TEXT_ALIGN_CENTER, 0);
            for (const int dir : {-1, 1}) {
                const int lo = f.lo, hi = f.hi, value = f.value, offset = f.offset;
                auto field = f.field;
                lv_obj_t *b = ui::button(root, dir < 0 ? "-" : "+", [this, lo, hi, value, offset, field, dir] {
                    int next = value + dir;
                    next = next < lo ? hi : (next > hi ? lo : next);
                    t_.*field = next + offset;
                    ui::redraw();
                });
                lv_obj_set_size(b, 100, 76);
                lv_obj_set_pos(b, dir < 0 ? 254 : 520, y + 10);
            }
            y += 92;
        }
        lv_obj_t *save = ui::button(root, ui::tr(Str::Save), [this] {
            std::tm t = t_;
            t.tm_sec = 0;
            std::mktime(&t); // normalizes 31 February and fills the weekday
            plat::time_set(t);
            ui::pop();
            ui::defer([] { ui::toast(ui::tr(Str::Saved)); });
        });
        lv_obj_set_pos(save, (W - 200) / 2, y + 24);
    }

    // Show the result of "Sync now"; a new time also refills the fields.
    void on_second() override
    {
        const plat::ClockSync now = plat::clock_sync_status();
        if (now != shown_ && !ui::dialog_open()) {
            if (now == plat::ClockSync::Done) {
                load();
            }
            ui::redraw();
        }
    }

private:
    void load()
    {
        if (!plat::time_get(t_)) {
            t_ = {};
            t_.tm_year = 126;
            t_.tm_mon = 0;
            t_.tm_mday = 1;
        }
    }

    std::tm t_{};
    plat::ClockSync shown_ = plat::ClockSync::Idle;
};

// Language: one row per language, the chosen one marked. Opened from the Display tab.
class Language : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        int y = ui::header(root, ui::tr(Str::Language)) + 20;
        const struct {
            const char *name;
            ui::Lang lang;
        } langs[] = {{"Tiếng Việt", ui::Lang::Vi}, {"English", ui::Lang::En}};
        constexpr int ROW = 84;
        for (const auto &l : langs) {
            lv_obj_t *r = ui::box(root);
            lv_obj_set_pos(r, M, y + 2);
            lv_obj_set_size(r, W - 2 * M, ROW - 2);
            lv_obj_align(ui::label(r, l.name, text_font()), LV_ALIGN_LEFT_MID, 0, 0);
            if (ui::settings().lang == l.lang) {
                lv_obj_align(ui::label(r, "\xef\x80\x8c", &font_awesome_30_1), LV_ALIGN_RIGHT_MID, 0, 0); // check
            }
            const ui::Lang lang = l.lang;
            ui::on_click(r, [lang] {
                ui::settings().lang = lang;
                ui::settings_save();
                ui::redraw();
            });
            y += ROW;
            ui::fill(root, M, y, W - 2 * M, 1);
        }
    }
};

std::unique_ptr<ui::Screen> make_language() { return std::make_unique<Language>(); }

// Page turning: auto turn, tap zones, shake to turn and its sensitivity. Opened from the Reading tab.
class PageTurning : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        const ui::Settings &s = ui::settings();
        int y = ui::header(root, ui::tr(Str::PageTurnTitle)) + 20;
        static const int turns[] = {0, 15, 30, 60};
        int turn = 0;
        for (int i = 0; i < 4; ++i) {
            turn = turns[i] == s.auto_turn ? i : turn;
        }
        text(root, ui::tr(Str::AutoTurn), text_font(), M, y);
        segments(root, y + 42, {ui::tr(Str::ByHand), "15 s", "30 s", "60 s"}, turn, [](int i) {
            ui::settings().auto_turn = turns[i];
            saved();
        });
        y += 136;
        text(root, ui::tr(Str::TapZones), text_font(), M, y);
        segments(root, y + 42, {ui::tr(Str::Default), ui::tr(Str::ZonesNext), ui::tr(Str::ZonesSwapped)}, s.tap_zones,
                 [](int i) {
            ui::settings().tap_zones = i;
            saved();
        });
        y += 136;
        ui::fill(root, M, y, W - 2 * M, 2);
        y += 20;
        y = switch_row(root, y, ui::tr(Str::ShakeTurn), s.shake_turn, [] {
            ui::settings().shake_turn = !ui::settings().shake_turn;
            saved();
        }, ui::tr(Str::ShakeHint));
        if (s.shake_turn) {
            text(root, ui::tr(Str::ShakeLevel), text_font(), M, y);
            segments(root, y + 42, {"1", "2", "3", "4", "5"}, s.shake_level - 1, [](int i) {
                ui::settings().shake_level = i + 1;
                saved();
            });
        }
    }

private:
    static void saved()
    {
        ui::settings_save();
        ui::redraw();
    }
};

// Reader orientation: one row per choice, as the language page.
class Orientation : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        int y = ui::header(root, ui::tr(Str::Orientation)) + 20;
        const Str names[] = {Str::Portrait, Str::LandLeft, Str::LandRight, Str::OrientAuto};
        constexpr int ROW = 84;
        for (int i = 0; i < 4; ++i) {
            lv_obj_t *r = ui::box(root);
            lv_obj_set_pos(r, M, y + 2);
            lv_obj_set_size(r, W - 2 * M, ROW - 2);
            lv_obj_align(ui::label(r, ui::tr(names[i]), text_font()), LV_ALIGN_LEFT_MID, 0, 0);
            if (ui::settings().orient == i) {
                lv_obj_align(ui::label(r, "\xef\x80\x8c", &font_awesome_30_1), LV_ALIGN_RIGHT_MID, 0, 0); // check
            }
            ui::on_click(r, [i] {
                ui::settings().orient = i;
                ui::settings_save();
                ui::redraw();
            });
            y += ROW;
            ui::fill(root, M, y, W - 2 * M, 1);
        }
        lv_obj_t *hint = text(root, ui::tr(Str::OrientHint), small_font(), M, y + 20);
        lv_obj_set_width(hint, W - 2 * M);
    }
};
std::unique_ptr<ui::Screen> make_date_time() { return std::make_unique<DateTime>(); }

// Reading font: one row per font (built in, then the card's), each with its name and a sample line set in that
// font (in the language of the menus), the chosen one marked. Prev/Next and the arrows turn pages. Card fonts are loaded only for the page shown
// and freed when the page is left (the reader keeps its own copy of the chosen one).
class FontPicker : public ui::Screen {
public:
    ~FontPicker() override { free_samples(); }

    void build(lv_obj_t *root) override
    {
        const int top = ui::header(root, ui::tr(Str::Font)) + 8;
        if (fonts_.empty()) {
            fonts_ = font_choices();
        }
        const int bottom = ui::screen_h() - 104 - HINT_H; // above the pager and the hint
        const int per_page = std::max(1, (bottom - top) / ROW);
        pages_ = (static_cast<int>(fonts_.size()) + per_page - 1) / per_page;
        page_ = std::min(page_, pages_ - 1);
        if (loaded_page_ != page_) {
            free_samples();
            loaded_page_ = page_;
        }
        int y = top;
        for (int i = page_ * per_page; i < std::min<int>((page_ + 1) * per_page, fonts_.size()); ++i) {
            const FontChoice f = fonts_[static_cast<size_t>(i)];
            lv_obj_t *r = ui::box(root);
            lv_obj_set_pos(r, M, y);
            lv_obj_set_size(r, W - 2 * M, ROW - 1);
            lv_obj_t *name = ui::label(r, f.name, small_font());
            lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_set_size(name, W - 2 * M - 230, lv_font_get_line_height(small_font()));
            lv_obj_set_pos(name, 0, 10);
            lv_obj_t *kind = ui::label(r, ui::tr(f.file.empty() ? Str::BuiltIn : Str::CardFont), small_font());
            lv_obj_align(kind, LV_ALIGN_TOP_RIGHT, -60, 10);
            const lv_font_t *face = sample_font(f);
            const auto slot = loaded_.find(f.file);
            const bool big = slot != loaded_.end() && slot->second && slot->second->too_big;
            const Str line = face ? Str::FontSample : big ? Str::FontTooBig : Str::FontUnreadable;
            lv_obj_t *sample = ui::label(r, ui::tr(line), face ? face : small_font());
            lv_label_set_long_mode(sample, LV_LABEL_LONG_MODE_CLIP);
            lv_obj_set_size(sample, W - 2 * M - 60, ROW - 52);
            lv_obj_set_pos(sample, 0, 46);
            if (font_chosen(f)) {
                lv_obj_align(ui::label(r, "\xef\x80\x8c", &font_awesome_30_1), LV_ALIGN_RIGHT_MID, 0, 0); // check
            }
            ui::on_click(r, [f] {
                font_choose(f);
                ui::redraw();
            });
            y += ROW;
            ui::fill(root, M, y - 1, W - 2 * M, 1);
        }
        // Where card fonts come from: always on the last page; also when there are none.
        if (page_ == pages_ - 1) {
            std::string hint = ui::tr(Str::FontAddHint);
            if (fonts_.size() <= 2) {
                hint = std::string(ui::tr(Str::NoCardFont)) + " " + hint;
            }
            lv_obj_t *h = text(root, hint, small_font(), M, y + 16);
            lv_obj_set_width(h, W - 2 * M);
        }
        ui::pager(root, page_, pages_, [this](int delta) { turn(delta); });
    }

    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.type != plat::KeyType::Short || pages_ <= 1) {
            return false; // one page: Prev goes back as everywhere
        }
        const bool next = ev.key == plat::Key::Next || ev.key == plat::Key::VolDown;
        const bool prev = ev.key == plat::Key::Prev || ev.key == plat::Key::VolUp;
        if (!next && !prev) {
            return false;
        }
        turn(next ? 1 : -1);
        return true;
    }

private:
    static constexpr int ROW = 112;
    static constexpr int HINT_H = 80;
    static constexpr int SAMPLE_PX = 36;

    static constexpr size_t FILE_BYTES = 4 * 1024 * 1024; // as card_font(): a larger file is not read
    static constexpr size_t PAGE_BYTES = 8 * 1024 * 1024; // all the sample fonts of a page together

    struct Loaded {
        std::string data; // tiny_ttf reads the font from here while it lives
        lv_font_t *font = nullptr;
        bool too_big = false; // not loaded for its size: the sample line says so
    };

    void turn(int delta)
    {
        const int to = page_ + delta;
        if (to >= 0 && to < pages_) {
            page_ = to;
            ui::redraw_screen();
        }
    }

    const lv_font_t *sample_font(const FontChoice &f)
    {
        if (f.file.empty()) {
            return ui::font(SAMPLE_PX, f.family == 0 ? ui::Face::Serif : ui::Face::Sans);
        }
        auto &slot = loaded_[f.file];
        if (slot == nullptr) {
            slot = std::make_unique<Loaded>();
            // The whole file stays in memory while its sample is shown: at most PAGE_BYTES for the page.
            struct stat st {};
            const size_t size = stat(f.file.c_str(), &st) == 0 ? static_cast<size_t>(st.st_size) : 0;
            size_t used = 0;
            for (const auto &entry : loaded_) {
                used += entry.second ? entry.second->data.size() : 0;
            }
            slot->too_big = size > FILE_BYTES || used + size > PAGE_BYTES;
            if (!slot->too_big && images::read_file(f.file, slot->data, FILE_BYTES)) {
                slot->font = lv_tiny_ttf_create_data_ex(slot->data.data(), slot->data.size(), SAMPLE_PX,
                                                        LV_FONT_KERNING_NONE, 64);
            }
        }
        return slot->font;
    }

    void free_samples()
    {
        for (auto &entry : loaded_) {
            if (entry.second && entry.second->font != nullptr) {
                lv_tiny_ttf_destroy(entry.second->font);
            }
        }
        loaded_.clear();
    }

    std::vector<FontChoice> fonts_;
    std::map<std::string, std::unique_ptr<Loaded>> loaded_;
    int page_ = 0;
    int pages_ = 1;
    int loaded_page_ = -1;
};

std::unique_ptr<ui::Screen> make_font_picker() { return std::make_unique<FontPicker>(); }

// Five tabs: Display, Reading, Light, Connections, Device.
class SettingsScreen : public ui::Screen {
public:
    static constexpr int TABS = 5;

    void build(lv_obj_t *root) override
    {
        const Str titles[] = {Str::TabDisplay, Str::ReadingTitle, Str::FrontLight, Str::ConnectTitle, Str::TabDevice};
        const int top = ui::header(root, ui::tr(titles[tab_])) + 20;
        switch (tab_) {
        case 0:
            display(root, top);
            break;
        case 1:
            reading(root, top);
            break;
        case 2:
            light(root, top);
            break;
        case 3:
            connections(root, top);
            break;
        default:
            device(root, top);
            break;
        }
        navigation(root);
        shown_ = state();
    }

    // Next/Prev (and the volume keys) move through the tabs, wrapping around; Home goes back.
    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.type != plat::KeyType::Short) {
            return false;
        }
        if (ev.key == plat::Key::Next || ev.key == plat::Key::VolDown) {
            show((tab_ + 1) % TABS);
            return true;
        }
        if (ev.key == plat::Key::Prev || ev.key == plat::Key::VolUp) {
            show((tab_ + TABS - 1) % TABS);
            return true;
        }
        return false;
    }

    // The quick front light panel (swipe down) changes values shown here.
    void on_second() override
    {
        if (!ui::dialog_open() && state() != shown_) {
            ui::redraw();
        }
    }

private:
    int state() const
    {
        return (ui::settings().light_on ? 1000000 : 0) + ui::settings().light * 1000 + ui::settings().warmth;
    }

    void show(int tab)
    {
        if (tab != tab_) {
            tab_ = tab;
            ui::redraw_screen();
        }
    }

    static void changed()
    {
        ui::settings_save();
        ui::redraw();
    }

    static void divider(lv_obj_t *root, int y) { ui::fill(root, M, y, W - 2 * M, 2); }

    // Home style: a small drawing of each style with its name below; the chosen one has a thick frame and its
    // name in black. Returns the y below.
    static int home_styles(lv_obj_t *root, int y, ui::Theme on)
    {
        static const Str names[] = {Str::ShortWhite, Str::ShortGray, Str::ShortBorder, Str::ShortSlash,
                                    Str::ShortPixel
                                   };
        constexpr int n = static_cast<int>(ui::Theme::Count), gap = 10, pic_h = 172, name_h = 40;
        const int cw = (W - 2 * M - (n - 1) * gap) / n;
        for (int i = 0; i < n; ++i) {
            const auto theme = static_cast<ui::Theme>(i);
            const bool chosen = theme == on;
            lv_obj_t *cell = ui::box(root);
            lv_obj_set_pos(cell, M + i * (cw + gap), y);
            lv_obj_set_size(cell, cw, pic_h + 8 + name_h);
            lv_obj_t *pic = frame(cell, 0, 0, cw, pic_h, 10, chosen ? 4 : 2);
            lv_obj_set_style_clip_corner(pic, true, 0);
            home_preview(pic, theme, cw, pic_h);
            lv_obj_t *name = frame(cell, 0, pic_h + 8, cw, name_h, name_h / 2, 0, chosen);
            lv_obj_center(ui::label(name, ui::tr(names[i]), small_font(), chosen));
            ui::on_click(cell, [theme] {
                ui::settings().theme = theme;
                ui::settings_save();
                ui::redraw_full();
            });
        }
        return y + pic_h + 8 + name_h + 24;
    }

    // Display: Home style, language, black depth, clean screen, vibration on touch.
    void display(lv_obj_t *root, int y)
    {
        const ui::Settings &s = ui::settings();
        text(root, ui::tr(Str::HomeStyle), text_font(), M, y);
        y = home_styles(root, y + 46, s.theme);
        y = list_row(root, y, ui::tr(Str::Language), s.lang == ui::Lang::Vi ? "Tiếng Việt" : "English",
                     [] { ui::push(make_language()); });
        y += 20;
        text(root, ui::tr(Str::BlackDepth), text_font(), M, y);
        if (plat::black_depth_available()) {
            segments(root, y + 44, {ui::tr(Str::DepthDefault), ui::tr(Str::DepthMedium), ui::tr(Str::DepthStrong)},
                     s.black_depth, [](int i) {
                if (i == ui::settings().black_depth) {
                    return;
                }
                if (i < ui::settings().black_depth || i == 0) {
                    set_depth(i);
                    return;
                }
                // The stock warning, confirmed before the panel is driven harder.
                ui::dialog(ui::tr(Str::DepthWarning), ui::tr(Str::Ok), [i] { set_depth(i); }, ui::tr(Str::Cancel));
            });
            lv_obj_t *note = text(root, ui::tr(Str::DepthNote), small_font(), M, y + 124);
            lv_obj_set_width(note, W - 2 * M);
            y += 170;
        } else {
            text(root, ui::tr(Str::Calibrated), bold_font(), M, y + 44);
            y += 96;
        }
        action(root, y, ui::tr(Str::CleanScreen), [] { ui::redraw_full(); });
        y += 96;
        divider(root, y);
        y += 20;
        y = switch_row(root, y, ui::tr(Str::Vibration), s.vibrate, [] {
            ui::settings().vibrate = !ui::settings().vibrate;
            changed();
        });
        // Strength, as the stock haptic tab; choosing one gives a sample pulse.
        text(root, ui::tr(Str::HapticLevel), small_font(), M, y);
        segments(root, y + 38, {ui::tr(Str::HapticWeak), ui::tr(Str::HapticMedium), ui::tr(Str::HapticStrong)},
                 s.haptic_level, [](int i) {
            ui::settings().haptic_level = i;
            plat::vibrate(ui::haptic_ms());
            changed();
        });
    }

    static void set_depth(int level)
    {
        if (plat::black_depth_set(level)) {
            ui::settings().black_depth = level;
            ui::settings_save();
            ui::redraw_full(); // the new voltage is used from this refresh
        }
    }

    // Reading: the defaults the reader uses (the same values as its own settings sheet).
    void reading(lv_obj_t *root, int y)
    {
        const ui::Settings &s = ui::settings();
        // Text size: minus, value, plus (the reader's steps: 24..56 by 4).
        text(root, ui::tr(Str::TextSize), text_font(), M, y + 16);
        for (const int dir : {-1, 1}) {
            lv_obj_t *b = frame(root, dir < 0 ? W - M - 260 : W - M - 80, y, 80, 64, 14, 2);
            lv_obj_center(ui::label(b, dir < 0 ? "-" : "+", ui::font(40)));
            ui::on_click(b, [dir] {
                ui::settings().font_size = LV_CLAMP(24, ui::settings().font_size + dir * 4, 56);
                changed();
            });
        }
        lv_obj_t *size = ui::label(root, std::to_string(s.font_size), bold_font());
        lv_obj_set_width(size, 100);
        lv_obj_set_style_text_align(size, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(size, W - M - 180, y + 14);
        y += 84;
        // Font: its own page (the built-in ones and the card's, each with a sample).
        y = list_row(root, y, ui::tr(Str::Font),
                     s.font_file.empty() ? ui::tr(s.font_family == 0 ? Str::Serif : Str::Sans) : file_title(s.font_file),
                     [] { ui::push(make_font_picker()); });
        y += 16;
        const auto block = [&](Str title, const std::vector<std::string> &items, int on,
                               const std::function<void(int)> &choose) {
            text(root, ui::tr(title), text_font(), M, y);
            segments(root, y + 42, items, on, choose);
            y += 126;
        };
        const std::vector<std::string> sizes = {ui::tr(Str::Small), ui::tr(Str::Medium), ui::tr(Str::Large)};
        block(Str::LineSpacing, sizes, s.line_space, [](int i) {
            ui::settings().line_space = i;
            changed();
        });
        block(Str::Margins, sizes, s.margin, [](int i) {
            ui::settings().margin = i;
            changed();
        });
        // Page turning and orientation open their own pages (more choices than fit here).
        const std::string turning = s.auto_turn > 0 ? std::to_string(s.auto_turn) + " s"
                                    : s.shake_turn ? std::string(ui::tr(Str::ShakeTurn))
                                    : std::string(ui::tr(Str::ByHand));
        y = list_row(root, y - 12, ui::tr(Str::PageTurnTitle), turning,
                     [] { ui::push(std::make_unique<PageTurning>()); });
        const Str orients[] = {Str::Portrait, Str::LandLeft, Str::LandRight, Str::OrientAuto};
        y = list_row(root, y, ui::tr(Str::Orientation), ui::tr(orients[s.orient]),
                     [] { ui::push(std::make_unique<Orientation>()); });
        y += 16;
        switch_row(root, y, ui::tr(Str::FooterInfo), s.footer, [] {
            ui::settings().footer = !ui::settings().footer;
            changed();
        });
    }

    // Light: switch, quick levels, brightness and warmth.
    void light(lv_obj_t *root, int y)
    {
        const ui::Settings &s = ui::settings();
        // Switch: off keeps the brightness and warmth for the next time.
        y = switch_row(root, y, ui::tr(Str::FrontLightSwitch), s.light_on, [] {
            ui::light_switch(!ui::settings().light_on);
            ui::redraw();
        });
        y += 4;
        // Quick levels: a tap applies one (and switches the light on), a long press stores the current light.
        text(root, ui::tr(Str::LightPresets), text_font(), M, y);
        segments(root, y + 44, {ui::tr(Str::PresetRoom), ui::tr(Str::PresetEvening), ui::tr(Str::PresetBedtime)},
                 ui::light_preset_active(), [](int i) {
            ui::light_preset(i);
            ui::redraw();
        }, [](int i) {
            ui::light_preset_store(i);
            ui::redraw();
            ui::toast(ui::tr(Str::PresetSaved));
        });
        lv_obj_t *hint = text(root, ui::tr(Str::PresetHint), small_font(), M, y + 124);
        lv_obj_set_width(hint, W - 2 * M);
        y += 180;
        const struct {
            Str name;
            int ui::Settings::*field;
        } rows[] = {{Str::Brightness, &ui::Settings::light}, {Str::Warmth, &ui::Settings::warmth}};
        for (const auto &row : rows) {
            text(root, ui::tr(row.name), text_font(), M, y);
            lv_obj_t *v = ui::label(root, std::to_string(s.*row.field), bold_font());
            lv_obj_align(v, LV_ALIGN_TOP_RIGHT, -M, y);
            auto field = row.field;
            level(root, y + 44, s.*row.field, [field](int value) {
                const bool up = value > ui::settings().*field;
                ui::settings().*field = value;
                if (up || ui::settings().light == 0) {
                    // raising switches it on; brightness 0 switches it off
                    ui::light_level(ui::settings().light, ui::settings().warmth);
                } else {
                    ui::apply_light();
                }
                changed();
            });
            y += 130;
        }
        // Light off after: counted from the last touch or key; "Never" leaves it on until standby.
        text(root, ui::tr(Str::LightOffAfter), text_font(), M, y);
        static const int choices[] = {1, 3, 5, 10, 0};
        int on = 0;
        for (int i = 0; i < 5; ++i) {
            on = choices[i] == s.light_off_min ? i : on;
        }
        segments(root, y + 44, {"1", "3", "5", "10", ui::tr(Str::Never)}, on, [](int i) {
            ui::settings().light_off_min = choices[i];
            changed();
        });
        lv_obj_t *off_hint = text(root, ui::tr(Str::LightOffHint), small_font(), M, y + 124);
        lv_obj_set_width(off_hint, W - 2 * M);
    }

    // Connections: one row per page, then the weather switch. Transfer opens only from its Home card.
    void connections(lv_obj_t *root, int y)
    {
        const auto saved = plat::wifi_saved();
        y = list_row(root, y, "Wi-Fi", saved.empty() ? "" : saved.front(), [] { ui::push(make_wifi()); });
        y = list_row(root, y, "Bluetooth", "", [] { ui::push(make_bluetooth()); });
        y = list_row(root, y, ui::tr(Str::PageTurner), "", [] { ui::push(make_pager()); });
        y = list_row(root, y, ui::tr(Str::CloudSync), "", [] { ui::push(make_cloud()); });
        y += 20;
        y = switch_row(root, y, ui::tr(Str::Weather), ui::settings().weather, [] {
            ui::settings().weather = !ui::settings().weather;
            changed();
        }, ui::tr(Str::WeatherHint));
        if (!ui::settings().weather) {
            return;
        }
        // How often: more often is closer to the weather outside, and costs battery (Wi-Fi each time).
        text(root, ui::tr(Str::WeatherEvery), text_font(), M, y);
        static const int choices[] = {1, 3, 6, 12};
        int on = 1;
        for (int i = 0; i < 4; ++i) {
            on = choices[i] == ui::settings().weather_hours ? i : on;
        }
        segments(root, y + 44, {"1", "3", "6", "12"}, on, [](int i) {
            ui::settings().weather_hours = choices[i];
            changed();
        });
    }

    // Device: storage, then pages (battery, date and time, update, log, About), standby time, power off.
    void device(lv_obj_t *root, int y)
    {
        const ui::Settings &s = ui::settings();
        text(root, ui::tr(Str::Storage), text_font(), M, y);
        uint64_t total = 0, free_bytes = 0;
        if (plat::sd_mounted() && plat::sd_space(total, free_bytes) && total > 0) {
            char value[48];
            std::snprintf(value, sizeof(value), "%.1f / %.1f GB %s", free_bytes / 1e9, total / 1e9, ui::tr(Str::Free));
            lv_obj_t *v = ui::label(root, value, bold_font());
            lv_obj_align(v, LV_ALIGN_TOP_RIGHT, -M, y);
            lv_obj_t *bar = frame(root, M, y + 52, W - 2 * M, 20, 10, 2);
            const int used = static_cast<int>((W - 2 * M - 8) * (total - free_bytes) / total);
            frame(bar, 2, 2, LV_MAX(used, 8), 12, 6, 0, true);
        } else {
            lv_obj_t *v = ui::label(root, "--", bold_font());
            lv_obj_align(v, LV_ALIGN_TOP_RIGHT, -M, y);
        }
        y += 96;
        divider(root, y);
        const plat::Battery battery = plat::battery_get();
        y = list_row(root, y, ui::tr(Str::BatteryPower), battery.percent < 0 ? "--" : std::to_string(battery.percent) + "%",
                     [] { ui::push(make_power()); });
        y = list_row(root, y, ui::tr(Str::DateTime), clock_text(), [] { ui::push(make_date_time()); });
        y = list_row(root, y, ui::tr(Str::SoftwareUpdate), "", [] { ui::push(make_update()); });
        y = list_row(root, y, ui::tr(Str::Logs), s.log_to_card ? ui::tr(Str::On) : ui::tr(Str::Off),
                     [] { ui::push(make_log()); });
        y = list_row(root, y, ui::tr(Str::About), "", [] { ui::push(make_about()); });
        y += 24;
        text(root, ui::tr(Str::StandbyMinutes), text_font(), M, y);
        static const int choices[] = {1, 5, 10, 30, 0};
        int on = 4;
        for (int i = 0; i < 5; ++i) {
            on = choices[i] == s.standby_min ? i : on;
        }
        segments(root, y + 44, {"1", "5", "10", "30", ui::tr(Str::Never)}, on, [](int i) {
            ui::settings().standby_min = choices[i];
            changed();
        });
        action(root, NAV_Y - 110, ui::tr(Str::PowerOff), [] {
            ui::dialog(ui::tr(Str::PowerOffAsk), ui::tr(Str::Ok), [] { ui::shutdown(); }, ui::tr(Str::Cancel));
        });
    }

    void navigation(lv_obj_t *root)
    {
        ui::fill(root, 0, NAV_Y, W, 3);
        const Str names[] = {Str::TabDisplay, Str::TabReading, Str::Light, Str::TabConnect, Str::TabDevice};
        const lv_image_dsc_t *icons[] = {&icon_wallpaper, &icon_tab_reading, &icon_tab_light, &icon_tab_connect,
                                         &icon_tab_device};
        for (int i = 0; i < TABS; ++i) {
            const int x0 = i * W / TABS, x1 = (i + 1) * W / TABS;
            lv_obj_t *tab = ui::box(root);
            lv_obj_set_pos(tab, x0, NAV_Y + 6);
            lv_obj_set_size(tab, x1 - x0, plat::SCREEN_H - NAV_Y - 6);
            lv_obj_t *img = ui::icon(tab, icons[i]);
            lv_obj_set_size(img, 56, 56); // the 90 px Home icons, smaller
            lv_image_set_inner_align(img, LV_IMAGE_ALIGN_STRETCH);
            lv_obj_align(img, LV_ALIGN_TOP_MID, 0, 6);
            const bool on = i == tab_;
            lv_obj_align(ui::label(tab, ui::tr(names[i]), ui::font(25, on ? ui::Face::Bold : ui::Face::Sans)),
                         LV_ALIGN_TOP_MID, 0, 70);
            if (on) {
                ui::fill(tab, 24, 112, x1 - x0 - 48, 5);
            }
            ui::on_click(tab, [this, i] { show(i); });
        }
    }

    int tab_ = 0;
    int shown_ = 0;
};

} // namespace

std::unique_ptr<ui::Screen> make_settings() { return std::make_unique<SettingsScreen>(); }

} // namespace screens
