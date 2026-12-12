// Shared widgets.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>

#include "ui/ui.hpp"
#include "ui/icons.h"
#include "src/misc/cache/instance/lv_image_cache.h"

LV_FONT_DECLARE(font_awesome_30_1);

namespace ui {
namespace {

// The status bar of the screen shown (only the top screen is built); cleared when it is deleted.
struct StatusBar {
    lv_obj_t *bar = nullptr;
    lv_obj_t *clock = nullptr;
    lv_obj_t *pct = nullptr;
    lv_obj_t *glyph = nullptr;
    lv_obj_t *mute = nullptr;
    lv_obj_t *wifi = nullptr;
};
StatusBar s_bar;

lv_obj_t *s_dialog = nullptr;
lv_obj_t *s_toast = nullptr;
lv_timer_t *s_toast_timer = nullptr;

void buzz()
{
    if (settings().vibrate) {
        plat::vibrate(haptic_ms());
    }
}

void long_cb(lv_event_t *e);

// An object that also takes a long press buzzes when the hold time is reached or, for a tap, on release:
// buzzing at the touch would not tell the user whether the hold counted.
bool has_long_press(lv_obj_t *obj)
{
    const uint32_t n = lv_obj_get_event_count(obj);
    for (uint32_t i = 0; i < n; ++i) {
        if (lv_event_dsc_get_cb(lv_obj_get_event_dsc(obj, i)) == long_cb) {
            return true;
        }
    }
    return false;
}

void click_cb(lv_event_t *e)
{
    if (has_long_press(lv_event_get_current_target_obj(e))) {
        buzz();
    }
    auto *fn = static_cast<std::function<void()> *>(lv_event_get_user_data(e));
    // Run after the event: the handler may delete the clicked object.
    defer(*fn);
}

void pressed_cb(lv_event_t *e)
{
    if (!has_long_press(lv_event_get_current_target_obj(e))) {
        buzz();
    }
}

struct Picture {
    std::vector<uint8_t> pixels;
    lv_image_dsc_t image{};
};

void picture_free_cb(lv_event_t *e)
{
    auto *p = static_cast<Picture *>(lv_event_get_user_data(e));
    lv_image_cache_drop(&p->image);
    delete p;
}

void long_cb(lv_event_t *e)
{
    lv_indev_wait_release(lv_indev_active()); // the release must not count as a click
    buzz();
    defer(*static_cast<std::function<void()> *>(lv_event_get_user_data(e)));
}

void free_cb(lv_event_t *e)
{
    delete static_cast<std::function<void()> *>(lv_event_get_user_data(e));
}

void hairline(lv_obj_t *parent, int y)
{
    fill(parent, MARGIN, y, screen_w() - 2 * MARGIN, 2);
}

} // namespace

lv_obj_t *box(lv_obj_t *parent)
{
    lv_obj_t *o = lv_obj_create(parent);
    lv_obj_remove_style_all(o);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_remove_flag(o, LV_OBJ_FLAG_CLICKABLE);
    return o;
}

lv_obj_t *label(lv_obj_t *parent, const std::string &text, const lv_font_t *f, bool white)
{
    lv_obj_t *l = lv_label_create(parent);
    lv_label_set_text(l, text.c_str());
    lv_obj_set_style_text_font(l, f, 0);
    lv_obj_set_style_text_color(l, white ? lv_color_white() : lv_color_black(), 0);
    return l;
}

int fit(lv_obj_t *label_obj, int width, const lv_font_t *small, int lines)
{
    const std::string text = lv_label_get_text(label_obj);
    const lv_font_t *f = lv_obj_get_style_text_font(label_obj, LV_PART_MAIN);
    lv_point_t size;
    lv_text_get_size(&size, text.c_str(), f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    if (size.x <= width) {
        lv_label_set_long_mode(label_obj, LV_LABEL_LONG_MODE_CLIP);
        lv_obj_set_size(label_obj, width, lv_font_get_line_height(f));
        return lv_font_get_line_height(f);
    }
    lv_obj_set_style_text_font(label_obj, small, 0);
    lv_text_get_size(&size, text.c_str(), small, 0, 0, width, LV_TEXT_FLAG_NONE);
    const int height = LV_MIN(size.y, lines * lv_font_get_line_height(small));
    lv_label_set_long_mode(label_obj, size.y > height ? LV_LABEL_LONG_MODE_DOTS : LV_LABEL_LONG_MODE_WRAP);
    lv_obj_set_size(label_obj, width, height);
    return height;
}

lv_obj_t *fill(lv_obj_t *parent, int x, int y, int w, int h, bool black)
{
    lv_obj_t *o = box(parent);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_bg_color(o, black ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_bg_opa(o, LV_OPA_COVER, 0);
    return o;
}

void on_click(lv_obj_t *obj, std::function<void()> fn)
{
    auto *heap = new std::function<void()>(std::move(fn));
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(obj, click_cb, LV_EVENT_CLICKED, heap);
    lv_obj_add_event_cb(obj, pressed_cb, LV_EVENT_PRESSED, nullptr);
    lv_obj_add_event_cb(obj, free_cb, LV_EVENT_DELETE, heap);
}

lv_obj_t *picture(lv_obj_t *parent, std::vector<uint8_t> pixels, int w, int h)
{
    auto *p = new Picture;
    p->pixels = std::move(pixels);
    p->image.header.magic = LV_IMAGE_HEADER_MAGIC;
    p->image.header.cf = LV_COLOR_FORMAT_L8;
    p->image.header.w = w;
    p->image.header.h = h;
    p->image.header.stride = w;
    p->image.data_size = p->pixels.size();
    p->image.data = p->pixels.data();
    lv_obj_t *img = lv_image_create(parent);
    lv_image_set_src(img, &p->image);
    lv_obj_add_event_cb(img, picture_free_cb, LV_EVENT_DELETE, p);
    return img;
}

void on_long_press(lv_obj_t *obj, std::function<void()> fn)
{
    auto *heap = new std::function<void()>(std::move(fn));
    lv_obj_add_flag(obj, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_add_event_cb(obj, long_cb, LV_EVENT_LONG_PRESSED, heap);
    lv_obj_add_event_cb(obj, free_cb, LV_EVENT_DELETE, heap);
}

lv_obj_t *button(lv_obj_t *parent, const std::string &text, std::function<void()> fn, bool selected)
{
    lv_obj_t *b = box(parent);
    lv_obj_set_size(b, 200, 76);
    lv_obj_set_style_border_width(b, 3, 0);
    lv_obj_set_style_border_color(b, lv_color_black(), 0);
    lv_obj_set_style_radius(b, 14, 0);
    lv_obj_set_style_bg_color(b, selected ? lv_color_black() : lv_color_white(), 0);
    lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
    lv_obj_t *l = label(b, text, font(30), selected);
    lv_obj_center(l);
    on_click(b, std::move(fn));
    return b;
}

lv_obj_t *icon(lv_obj_t *parent, const lv_image_dsc_t *src, bool white)
{
    lv_obj_t *img = lv_image_create(parent);
    lv_image_set_src(img, src);
    lv_obj_set_style_image_recolor(img, white ? lv_color_white() : lv_color_black(), 0);
    lv_obj_set_style_image_recolor_opa(img, LV_OPA_COVER, 0);
    return img;
}

// The stock status bar (screen_common.cc ScreenCreateStatusBar), in its 680 x 1212 drawable area inset by 2 px.
int status_bar(lv_obj_t *root)
{
    const lv_font_t *f = font(30);
    const int pad_h = stock_x(8), pad_v = stock_y(8);
    const int h = lv_font_get_line_height(f) + 2 * pad_v;
    lv_obj_t *bar = box(root);
    lv_obj_set_pos(bar, INSET, INSET);
    lv_obj_set_size(bar, screen_w() - 2 * INSET, h);
    lv_obj_set_style_pad_hor(bar, pad_h, 0);
    lv_obj_set_style_pad_ver(bar, pad_v, 0);

    // Wi-Fi as the stock: the hotspot, the signal of the joined network, or a slash (set in status_bar_update).
    lv_obj_t *net = box(bar);
    lv_obj_set_size(net, stock_x(56), h - 2 * pad_v);
    lv_obj_align(net, LV_ALIGN_LEFT_MID, 0, 0);
    s_bar.wifi = label(net, "\xef\x9a\xac", &font_awesome_30_1); // FONT_AWESOME_WIFI_SLASH
    lv_obj_center(s_bar.wifi);

    lv_obj_t *right = box(bar);
    lv_obj_set_size(right, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(right, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(right, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    s_bar.mute = label(right, "", &font_awesome_30_1); // a speaker with a cross while muted, as the stock
    s_bar.pct = label(right, "", f);
    lv_obj_set_style_margin_left(s_bar.pct, stock_x(6), 0);
    lv_obj_set_style_translate_y(s_bar.pct, stock_y(2), 0);
    s_bar.glyph = label(right, "", &font_awesome_30_1);
    lv_obj_set_style_margin_left(s_bar.glyph, stock_x(6), 0);
    lv_obj_align(right, LV_ALIGN_RIGHT_MID, 0, 0);

    s_bar.clock = label(bar, "", f);
    lv_obj_align(s_bar.clock, LV_ALIGN_CENTER, 0, stock_y(4));
    s_bar.bar = bar;
    lv_obj_add_event_cb(bar, [](lv_event_t *) { s_bar = StatusBar(); }, LV_EVENT_DELETE, nullptr);
    status_bar_update();
    fill(root, INSET + pad_h, INSET + h - 2, screen_w() - 2 * INSET - 2 * pad_h, 2);
    return INSET + h;
}

// The stock refreshes the clock and the battery of the status bar on every screen (UpdateStatusBar on the clock
// tick), not only where the screen is built again: set the texts that changed, nothing else is redrawn.
void status_bar_update()
{
    if (s_bar.bar == nullptr) {
        return;
    }
    const plat::Battery bat = plat::battery_get();
    const char *icon = "\xef\x89\x84"; // empty
    if (bat.charging) {
        icon = "\xef\x8d\xb6";
    } else if (bat.percent >= 85) {
        icon = "\xef\x89\x80";
    } else if (bat.percent >= 60) {
        icon = "\xef\x89\x81";
    } else if (bat.percent >= 35) {
        icon = "\xef\x89\x82";
    } else if (bat.percent >= 10) {
        icon = "\xef\x89\x83";
    }
    char clock[8] = "";
    std::tm now{};
    if (plat::time_get(now)) {
        std::snprintf(clock, sizeof(clock), "%02u:%02u", static_cast<unsigned>(now.tm_hour) % 24,
                      static_cast<unsigned>(now.tm_min) % 60);
    }
    const std::string pct = bat.percent >= 0 ? std::to_string(bat.percent) + "%" : std::string();
    const auto set = [](lv_obj_t *l, const char *text) {
        if (std::strcmp(lv_label_get_text(l), text) != 0) {
            lv_label_set_text(l, text);
        }
    };
    set(s_bar.pct, pct.c_str());
    set(s_bar.glyph, bat.percent >= 0 ? icon : "");
    set(s_bar.clock, clock);
    set(s_bar.mute, settings().mute ? "\xef\x9a\xa9" : ""); // FONT_AWESOME_VOLUME_XMARK
    const char *wifi = "\xef\x9a\xac"; // FONT_AWESOME_WIFI_SLASH
    switch (plat::wifi_link()) {
    case plat::WifiLink::Hotspot:
    case plat::WifiLink::Good:
        wifi = "\xef\x87\xab"; // FONT_AWESOME_WIFI
        break;
    case plat::WifiLink::Fair:
        wifi = "\xef\x9a\xab"; // FONT_AWESOME_WIFI_FAIR
        break;
    case plat::WifiLink::Weak:
        wifi = "\xef\x9a\xaa"; // FONT_AWESOME_WIFI_WEAK
        break;
    case plat::WifiLink::Off:
        break;
    }
    set(s_bar.wifi, wifi);
}

int header(lv_obj_t *root, const std::string &title, std::function<void()> back, bool with_arrow)
{
    const int top = status_bar(root);
    lv_obj_t *bar = box(root);
    lv_obj_set_pos(bar, 0, top);
    lv_obj_set_size(bar, screen_w(), 90);
    if (with_arrow) {
        lv_obj_t *arrow = box(bar);
        lv_obj_set_size(arrow, 110, 90);
        lv_obj_t *a = label(arrow, "<", font(48));
        lv_obj_center(a);
        on_click(arrow, back ? std::move(back) : std::function<void()>([] { pop(); }));
    }
    lv_obj_t *t = label(bar, title, font(36, Face::Bold));
    lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(t, screen_w() - 240, lv_font_get_line_height(font(36, Face::Bold)));
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(t, LV_ALIGN_CENTER, 0, 0);
    hairline(root, top + 90);
    return top + 104;
}

void pager(lv_obj_t *root, int page, int pages, std::function<void(int)> turn)
{
    if (pages <= 1) {
        return;
    }
    const int y = screen_h() - 96;
    hairline(root, y - 8);
    for (const int delta : {-1, 1}) {
        if (page + delta < 0 || page + delta >= pages) {
            continue;
        }
        lv_obj_t *b = button(root, delta < 0 ? "<" : ">", [turn, delta] { turn(delta); });
        lv_obj_set_pos(b, delta < 0 ? MARGIN : screen_w() - MARGIN - 200, y + 6);
    }
    lv_obj_t *l = label(root, std::to_string(page + 1) + " / " + std::to_string(pages), font(30));
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, y + 24);
}

lv_obj_t *overlay_layer() { return lv_layer_top(); }

bool dialog_open() { return s_dialog != nullptr; }

void dialog_close()
{
    if (s_dialog != nullptr) {
        lv_obj_delete(s_dialog);
        s_dialog = nullptr;
    }
}

void toast_close()
{
    if (s_toast_timer != nullptr) {
        lv_timer_delete(s_toast_timer);
        s_toast_timer = nullptr;
    }
    if (s_toast != nullptr) {
        lv_obj_delete(s_toast);
        s_toast = nullptr;
    }
}

void toast(const std::string &text)
{
    toast_close();
    s_toast = box(overlay_layer());
    lv_obj_set_width(s_toast, std::min(screen_w(), plat::SCREEN_W) - 120);
    lv_obj_set_height(s_toast, LV_SIZE_CONTENT);
    lv_obj_set_style_pad_all(s_toast, 24, 0);
    lv_obj_set_style_bg_color(s_toast, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(s_toast, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_toast, 3, 0);
    lv_obj_set_style_border_color(s_toast, lv_color_black(), 0);
    lv_obj_set_style_radius(s_toast, 14, 0);
    lv_obj_t *l = label(s_toast, text, font(30));
    lv_obj_set_width(l, std::min(screen_w(), plat::SCREEN_W) - 174);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(s_toast, LV_ALIGN_BOTTOM_MID, 0, -130);
    s_toast_timer = lv_timer_create([](lv_timer_t *) { toast_close(); }, 2500, nullptr);
}

namespace {

int dialog_w() { return std::min(screen_w(), plat::SCREEN_W) - 80; } // portrait width also when turned

lv_obj_t *dialog_card(int height)
{
    dialog_close();
    // Full-screen catcher so taps outside the card do nothing to the screen below.
    s_dialog = box(overlay_layer());
    lv_obj_set_size(s_dialog, screen_w(), screen_h());
    lv_obj_add_flag(s_dialog, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *card = box(s_dialog);
    lv_obj_set_size(card, dialog_w(), height);
    lv_obj_center(card);
    lv_obj_set_style_bg_color(card, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(card, 4, 0);
    lv_obj_set_style_border_color(card, lv_color_black(), 0);
    lv_obj_set_style_radius(card, 20, 0);
    lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
    return card;
}

} // namespace

void dialog(const std::string &text, const std::string &ok, std::function<void()> on_ok, const std::string &cancel)
{
    lv_obj_t *card = dialog_card(360);
    const int w = dialog_w();
    lv_obj_t *l = label(card, text, font(32));
    lv_obj_set_width(l, w - 60);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_TOP_MID, 0, 50);
    lv_obj_t *yes = button(card, ok, [on_ok] {
        dialog_close();
        if (on_ok) {
            on_ok();
        }
    });
    // A long label ("Cập nhật ngay") widens its button, as far as the other one and a gap leave room.
    const auto fit_width = [w](lv_obj_t *b, const std::string &text, int others) {
        lv_point_t size;
        lv_text_get_size(&size, text.c_str(), font(30), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
        lv_obj_set_width(b, std::clamp<int>(size.x + 44, 200, std::max(200, w - 120 - others)));
    };
    if (cancel.empty()) {
        fit_width(yes, ok, 0);
        lv_obj_align(yes, LV_ALIGN_BOTTOM_MID, 0, -36);
    } else {
        lv_obj_t *no = button(card, cancel, [] { dialog_close(); });
        fit_width(no, cancel, 200 + 20);
        lv_obj_update_layout(no);
        fit_width(yes, ok, lv_obj_get_width(no) + 20);
        lv_obj_align(yes, LV_ALIGN_BOTTOM_RIGHT, -60, -36);
        lv_obj_align(no, LV_ALIGN_BOTTOM_LEFT, 60, -36);
    }
}

lv_obj_t *toggle(lv_obj_t *parent, int x, int y, bool on, std::function<void()> fn)
{
    lv_obj_t *track = fill(parent, x, y, 116, 60, on);
    lv_obj_set_style_radius(track, 30, 0);
    lv_obj_set_style_border_width(track, 3, 0);
    lv_obj_set_style_border_color(track, lv_color_black(), 0);
    // Child positions start inside the 3 px border (content area 110 x 54): 6 px from the ends, centred.
    lv_obj_t *knob = fill(track, on ? 60 : 6, 5, 44, 44, false);
    lv_obj_set_style_radius(knob, 22, 0);
    lv_obj_set_style_border_width(knob, on ? 0 : 3, 0);
    lv_obj_set_style_border_color(knob, lv_color_black(), 0);
    lv_obj_remove_flag(knob, LV_OBJ_FLAG_CLICKABLE);
    on_click(track, std::move(fn));
    return track;
}

void frontlight_panel(const std::vector<Shortcut> &shortcuts)
{
    const int cols = shortcuts.size() % 3 == 0 ? 3 : 2; // three fit on one row
    const int extra = static_cast<int>((shortcuts.size() + cols - 1) / cols) * 96;
    lv_obj_t *card = dialog_card(430 + 96 + extra);
    const int w = dialog_w();
    lv_obj_t *t = label(card, tr(Str::FrontLight), font(36, Face::Bold));
    lv_obj_set_pos(t, 40, 30);
    toggle(card, w - 156, 24, settings().light_on, [shortcuts] {
        light_switch(!settings().light_on);
        frontlight_panel(shortcuts);
    });
    // Quick levels: tap applies, as in the Light tab (saving one is done there).
    const Str names[] = {Str::PresetRoom, Str::PresetEvening, Str::PresetBedtime};
    const int active = light_preset_active();
    const int each = (w - 48 - 2 * 12) / 3;
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *b = button(card, tr(names[i]), [i, shortcuts] {
            light_preset(i);
            frontlight_panel(shortcuts);
        }, i == active);
        lv_obj_set_size(b, each, 76);
        lv_obj_set_pos(b, 24 + i * (each + 12), 100);
        lv_obj_set_style_text_font(lv_obj_get_child(b, 0), font(25), 0);
    }
    const struct {
        Str name;
        int Settings::*field;
        int step;
    } rows[] = {{Str::Brightness, &Settings::light, 10}, {Str::Warmth, &Settings::warmth, 10}};
    int y = 196;
    for (const auto &row : rows) {
        lv_obj_t *name = label(card, tr(row.name), font(30));
        lv_obj_set_pos(name, 40, y + 20);
        lv_obj_t *v = label(card, std::to_string(settings().*row.field), font(32));
        lv_obj_set_pos(v, w - 196, y + 20);
        for (const int dir : {-1, 1}) {
            auto field = row.field;
            const int step = row.step * dir;
            lv_obj_t *b = button(card, dir < 0 ? "-" : "+", [field, step, shortcuts] {
                int &value_ref = settings().*field;
                value_ref = LV_CLAMP(0, value_ref + step, 100);
                if (step > 0 || settings().light == 0) {
                    // "+" also switches the light on; brightness 0 switches it off
                    light_level(settings().light, settings().warmth);
                } else {
                    settings_save();
                    apply_light();
                }
                frontlight_panel(shortcuts);
            });
            lv_obj_set_size(b, 100, 76);
            lv_obj_set_pos(b, dir < 0 ? w - 320 : w - 136, y);
        }
        y += 106;
    }
    const int cell = (w - 8 - (cols + 1) * 16) / cols;
    for (size_t i = 0; i < shortcuts.size(); ++i) {
        const auto fn = shortcuts[i].second;
        lv_obj_t *b = button(card, shortcuts[i].first, [fn] {
            dialog_close();
            fn();
        });
        lv_obj_set_size(b, cell, 80);
        lv_obj_set_style_text_font(lv_obj_get_child(b, 0), font(cols == 3 ? 25 : 30), 0); // "Clean screen" fits
        lv_obj_set_pos(b, 16 + static_cast<int>(i % cols) * (cell + 16), y + static_cast<int>(i / cols) * 96);
    }
    lv_obj_t *close = button(card, tr(Str::Close), [] { dialog_close(); });
    lv_obj_align(close, LV_ALIGN_BOTTOM_MID, 0, -30);
}

} // namespace ui
