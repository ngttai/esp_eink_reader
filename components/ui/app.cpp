// Screen stack, refresh gating, keys, idle/standby, settings and fonts.
#include <algorithm>
#include <cstdlib>
#include <iterator>
#include <map>

#include "ui/ui.hpp"
#include "home_pixel_font.h"
#include "ui/image.hpp"

namespace ui {
namespace {

std::vector<std::unique_ptr<Screen>> s_stack;
Shell s_shell; // pages provided by the screens layer
std::vector<std::function<void()>> s_deferred;
Settings s_settings;
lv_display_t *s_disp = nullptr;
lv_obj_t *s_root = nullptr;
bool s_screen_change = false;
bool s_full = false;
bool s_light_off = false;
bool s_sd_was_mounted = false;
uint32_t s_last_second = 0;
uint32_t s_woke_ms = 0;
bool s_ignore_power = false;
bool s_notice = false; // the root holds a notice (low battery, powering off), not the top screen
// Standby only when no screen in the stack holds it off (a transfer under a password keyboard, say).
bool standby_allowed()
{
    // Bluetooth receive (mode 3): a phone may play on the speaker at any time, as the stock (PowerNeed::BtAudio).
    if (plat::bt_poll().mode == plat::BtMode::Receive) {
        return false;
    }
    for (const auto &screen : s_stack) {
        if (!screen->allow_standby()) {
            return false;
        }
    }
    return true;
}
uint32_t s_awake_ms = 0;      // the last keep_awake()
bool s_idle_off_done = false; // the idle power off (standby Never) ran in this idle stretch
bool s_bt_revert_tried = false; // Bluetooth receive -> mode 1 asked in this idle stretch
bool s_bt_revert_wait = false;  // and its answer not seen yet
uint8_t *s_draw_buf = nullptr;
uint8_t *s_turn_buf = nullptr; // rotated copy of a flushed area (only while a screen is turned)
uint32_t s_last_tick = 0;

constexpr uint32_t KEY_LONG_MS = 500; // the key driver's long press (metalio_keys: long=500)
constexpr int SWIPE_PX = 60;          // stock UiSy(60)
int s_repeat_dir = 0;                 // Prev/Next held: -1 or +1, 0 none
uint32_t s_repeat_from = 0;           // when the held key went down
uint32_t s_repeat_steps = 0;
struct Swipe {
    bool tracking = false;
    int dir = 0; // +1 down, -1 up once counted
    lv_point_t origin{};
};
Swipe s_swipe;

void swipe_track(lv_indev_t *indev, const plat::TouchState &t);

void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px)
{
    const lv_display_rotation_t rotation = lv_display_get_rotation(disp);
    if (rotation != LV_DISPLAY_ROTATION_0 && s_turn_buf != nullptr) {
        // LVGL draws in the turned coordinates; the panel wants its own (portrait) ones.
        const int32_t w = lv_area_get_width(area), h = lv_area_get_height(area);
        const bool half = rotation == LV_DISPLAY_ROTATION_180;
        lv_draw_sw_rotate(px, s_turn_buf, w, h, w, half ? w : h, rotation, LV_COLOR_FORMAT_L8);
        lv_area_t panel = *area;
        lv_display_rotate_area(disp, &panel);
        plat::display_flush(panel.x1, panel.y1, panel.x2 + 1, panel.y2 + 1, s_turn_buf);
    } else {
        plat::display_flush(area->x1, area->y1, area->x2 + 1, area->y2 + 1, px);
    }
    if (lv_display_flush_is_last(disp)) {
        plat::display_commit(s_full ? plat::Refresh::Full : plat::Refresh::Auto, s_screen_change);
        s_full = false;
        s_screen_change = false;
    }
    lv_display_flush_ready(disp);
}

// As the stock firmware: only drawing waits for the panel; input and timers keep running.
void refresh_timer_cb(lv_timer_t *timer)
{
    if (!plat::display_busy()) {
        lv_display_refr_timer(timer);
    }
}

void touch_cb(lv_indev_t *indev, lv_indev_data_t *data)
{
    const plat::TouchState t = plat::touch_read();
    swipe_track(indev, t);
    data->point.x = t.x;
    data->point.y = t.y;
    data->state = t.pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
    data->continue_reading = t.more;
}

// Turn the drawing; a change repaints the whole panel.
void set_rotation(int quarter)
{
    const auto rotation = static_cast<lv_display_rotation_t>(quarter & 3);
    if (lv_display_get_rotation(s_disp) == rotation) {
        return;
    }
    if (rotation != LV_DISPLAY_ROTATION_0 && s_turn_buf == nullptr) {
        s_turn_buf = static_cast<uint8_t *>(std::malloc(static_cast<size_t>(plat::SCREEN_W) * plat::SCREEN_H));
        if (s_turn_buf == nullptr) {
            return; // stay upright rather than draw garbage
        }
    }
    lv_display_set_rotation(s_disp, rotation);
    lv_obj_set_size(s_root, screen_w(), screen_h());
    s_full = true;
}

void rebuild(bool screen_change)
{
    s_notice = false;
    dialog_close();
    set_rotation(s_stack.empty() ? 0 : s_stack.back()->rotation());
    lv_obj_clean(s_root);
    if (screen_change) {
        toast_close();
        s_screen_change = true;
        s_repeat_dir = 0; // a held Prev/Next does not carry over to another screen (stock: stop on unload)
    }
    if (!s_stack.empty()) {
        s_stack.back()->build(s_root);
    }
}

void wake_light()
{
    if (s_light_off) {
        s_light_off = false;
        apply_light();
    }
}

void handle_key(const plat::KeyEvent &ev)
{
    lv_display_trigger_activity(s_disp);
    wake_light();
    // The glass keys all take a long press (Home: go Home; Prev/Next: fast turning), so they buzz when the
    // hold time is reached, or on release for a tap; the power key buzzes when its hold starts the power-off.
    const bool glass = (ev.key == plat::Key::Home) || (ev.key == plat::Key::Prev) || (ev.key == plat::Key::Next);
    if (glass && (ev.type == plat::KeyType::Short || ev.type == plat::KeyType::Long) && s_settings.vibrate) {
        plat::vibrate(haptic_ms());
    }
    if (ev.key == plat::Key::Power) {
        // Events of the press that woke the device must not send it back to standby.
        if (s_ignore_power && plat::millis() - s_woke_ms < 800) {
            return;
        }
        s_ignore_power = false;
        if (ev.type == plat::KeyType::Short) {
            if (!standby_allowed()) {
                // Something holds standby off: say what, rather than ignore the key.
                toast(tr(plat::bt_poll().mode == plat::BtMode::Receive ? Str::StandbyHeldReceive : Str::StandbyHeld));
                return;
            }
            enter_standby();
        } else if (ev.type == plat::KeyType::Hold) {
            if (s_settings.vibrate) {
                plat::vibrate(haptic_ms());
            }
            shutdown();
        }
        return;
    }
    const bool page_key = (ev.key == plat::Key::Prev) || (ev.key == plat::Key::Next);
    if (page_key && ev.type == plat::KeyType::Up) {
        s_repeat_dir = 0; // a held Prev/Next let go
        return;
    }
    // Stock vk_key_handler: with a dialog (the quick panel too) open, Home and Prev close it.
    if (dialog_open()) {
        if ((ev.key == plat::Key::Home || ev.key == plat::Key::Prev) && ev.type == plat::KeyType::Short) {
            dialog_close();
        }
        return;
    }
    if (s_stack.empty()) {
        return;
    }
    if (ev.key == plat::Key::Home && ev.type == plat::KeyType::Long) {
        go_home(); // stock: a long press on Home goes Home in one step
        return;
    }
    if (page_key && ev.type == plat::KeyType::Long) {
        // Stock VkPageRepeat: the first step a full second after the press (the long press comes at 0.5 s).
        s_repeat_dir = ev.key == plat::Key::Next ? 1 : -1;
        s_repeat_from = plat::millis() - KEY_LONG_MS;
        s_repeat_steps = 0;
        return;
    }
    if (s_stack.back()->on_key(ev) || ev.type != plat::KeyType::Short) {
        return;
    }
    // Stock defaults: Home and Prev go back (Home on the Home screen shows its first page); Next does nothing.
    if (ev.key == plat::Key::Home) {
        if (s_stack.size() > 1) {
            pop();
        } else {
            go_home();
        }
    } else if (ev.key == plat::Key::Prev) {
        pop();
    }
}

// Prev/Next held: one step a second from the press until it is let go or the screen has no more.
void repeat_poll()
{
    if (s_repeat_dir == 0 || s_stack.empty()) {
        return;
    }
    const uint32_t due = (plat::millis() - s_repeat_from) / 1000U;
    while (s_repeat_steps < due && s_repeat_dir != 0) {
        ++s_repeat_steps;
        if (!s_stack.back()->on_repeat(s_repeat_dir)) {
            s_repeat_dir = 0;
        }
    }
}

// Vertical swipes, as the stock touch adapter (lv_adapter_epdiy_touch.cc): at least 60 px and more than twice
// as far as sideways. Down opens the quick panel, up closes it or goes to the screen (the reader opens its menu).
// A counted swipe is not a tap: LVGL waits for the release.
void swipe_track(lv_indev_t *indev, const plat::TouchState &t)
{
    lv_point_t p{t.x, t.y};
    lv_display_rotate_point(s_disp, &p); // the drawing's own directions when the reader is turned
    if (t.pressed && !s_swipe.tracking) {
        s_swipe = {true, 0, p};
        return;
    }
    if (t.pressed && s_swipe.tracking && s_swipe.dir == 0) {
        const int dy = p.y - s_swipe.origin.y, dx = p.x - s_swipe.origin.x;
        if (std::abs(dy) >= SWIPE_PX && std::abs(dy) > 2 * std::abs(dx)) {
            s_swipe.dir = dy > 0 ? 1 : -1;
            lv_indev_wait_release(indev);
        }
        return;
    }
    if (!t.pressed && s_swipe.tracking) {
        const int dir = s_swipe.dir;
        s_swipe = {};
        if (dir > 0) {
            defer([] {
                if (!dialog_open()) {
                    if (s_shell.quick_panel) {
                        s_shell.quick_panel();
                    }
                }
            });
        } else if (dir < 0) {
            defer([] {
                if (dialog_open()) {
                    dialog_close();
                } else if (!s_stack.empty()) {
                    (void)s_stack.back()->on_swipe_up();
                }
            });
        }
    }
}

void run_deferred()
{
    while (!s_deferred.empty()) {
        auto list = std::move(s_deferred);
        s_deferred.clear();
        for (auto &fn : list) {
            fn();
        }
    }
}

void notice_screen(const std::string &text)
{
    s_notice = true; // the screen's objects are gone: no on_tick / on_second until it is built again
    dialog_close();
    set_rotation(0);
    lv_obj_clean(s_root);
    lv_obj_t *msg = label(s_root, text, font(36));
    lv_obj_set_width(msg, plat::SCREEN_W - 80);
    lv_obj_set_style_text_align(msg, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_center(msg);
}

// Draw now and wait until the panel shows it (standby, power off).
void present(bool full)
{
    plat::display_wait_idle();
    s_full = full;
    s_screen_change = !full;
    lv_obj_invalidate(lv_screen_active());
    lv_refr_now(s_disp);
    plat::display_wait_idle();
}

} // namespace

Settings &settings() { return s_settings; }

int screen_w() { return s_disp != nullptr ? lv_display_get_horizontal_resolution(s_disp) : plat::SCREEN_W; }
int screen_h() { return s_disp != nullptr ? lv_display_get_vertical_resolution(s_disp) : plat::SCREEN_H; }

void settings_load()
{
    auto num = [](const char *key, int fallback, int lo, int hi) {
        const std::string v = plat::pref_get(key, std::to_string(fallback));
        const int n = std::atoi(v.c_str());
        return (n < lo || n > hi) ? fallback : n;
    };
    Settings &s = s_settings;
    s.lang = static_cast<Lang>(num("lang", 1, 0, 1));
    s.theme = static_cast<Theme>(num("theme", 2, 0, static_cast<int>(Theme::Count) - 1));
    s.light = num("light", 0, 0, 100);
    s.warmth = num("warmth", 50, 0, 100);
    s.light_on = num("light_on", 1, 0, 1) != 0;
    for (int i = 0; i < 3; ++i) {
        const std::string key = "light_p" + std::to_string(i);
        s.light_presets[i][0] = num((key + "b").c_str(), s.light_presets[i][0], 0, 100);
        s.light_presets[i][1] = num((key + "w").c_str(), s.light_presets[i][1], 0, 100);
    }
    s.vibrate = num("vibrate", 1, 0, 1) != 0;
    s.light_off_min = num("light_off", 1, 0, 30);
    s.standby_min = num("standby", 5, 0, 60);
    s.off_min = num("standby_off", 30, 30, 1440);
    s.font_size = num("font_size", 34, 24, 56);
    s.line_space = num("line_space", 1, 0, 2);
    s.margin = num("margin", 1, 0, 2);
    s.font_family = num("font_family", 0, 0, 1);
    s.footer = num("footer", 1, 0, 1) != 0;
    s.black_depth = num("black_depth", 0, 0, 2);
    s.tap_zones = num("tap_zones", 0, 0, 2);
    s.background = num("background", 0, 0, 2);
    s.underline = num("underline", 0, 0, 2);
    s.auto_turn = num("auto_turn", 0, 0, 120);
    s.orient = num("orient", 0, 0, 3);
    s.shake_turn = num("shake", 0, 0, 1) != 0;
    s.shake_level = num("shake_lvl", 3, 1, 5);
    s.weather = num("weather_on", 1, 0, 1) != 0;
    s.weather_hours = num("weather_h", 3, 1, 12);
    s.net_time = num("net_time", 1, 0, 1) != 0;
    s.haptic_level = num("haptic_lvl", 0, 0, 2);
    s.log_to_card = num("log_card", 0, 0, 1) != 0;
    s.volume = num("bt_volume", 60, 0, 100);
    s.mute = num("bt_mute", 0, 0, 1) != 0;
    s.font_file = plat::pref_get("font_file", "");
}

uint32_t haptic_ms()
{
    static const uint32_t MS[] = {35, 50, 70}; // stock kPulseMsWeak / Medium / Strong
    return MS[s_settings.haptic_level];
}

void settings_save()
{
    const Settings &s = s_settings;
    auto put = [](const char *key, int value) { plat::pref_set(key, std::to_string(value)); };
    put("lang", static_cast<int>(s.lang));
    put("theme", static_cast<int>(s.theme));
    put("light", s.light);
    put("warmth", s.warmth);
    put("light_on", s.light_on ? 1 : 0);
    for (int i = 0; i < 3; ++i) {
        const std::string key = "light_p" + std::to_string(i);
        put((key + "b").c_str(), s.light_presets[i][0]);
        put((key + "w").c_str(), s.light_presets[i][1]);
    }
    put("vibrate", s.vibrate ? 1 : 0);
    put("light_off", s.light_off_min);
    put("standby", s.standby_min);
    put("standby_off", s.off_min);
    put("haptic_lvl", s.haptic_level);
    put("log_card", s.log_to_card ? 1 : 0);
    put("bt_volume", s.volume);
    put("bt_mute", s.mute ? 1 : 0);
    put("font_size", s.font_size);
    put("line_space", s.line_space);
    put("margin", s.margin);
    put("font_family", s.font_family);
    put("footer", s.footer ? 1 : 0);
    put("black_depth", s.black_depth);
    put("tap_zones", s.tap_zones);
    put("background", s.background);
    put("underline", s.underline);
    put("auto_turn", s.auto_turn);
    put("orient", s.orient);
    put("shake", s.shake_turn ? 1 : 0);
    put("shake_lvl", s.shake_level);
    put("weather_on", s.weather ? 1 : 0);
    put("weather_h", s.weather_hours);
    put("net_time", s.net_time ? 1 : 0);
    plat::pref_set("font_file", s.font_file);
}

void apply_light() { plat::light_set(s_settings.light_on ? s_settings.light : 0, s_settings.warmth); }

void light_switch(bool on)
{
    s_settings.light_on = on;
    if (on && s_settings.light == 0) {
        s_settings.light = s_settings.light_presets[0][0];
        s_settings.warmth = s_settings.light_presets[0][1];
    }
    settings_save();
    apply_light();
}

void light_level(int light, int warmth)
{
    s_settings.light = LV_CLAMP(0, light, 100);
    s_settings.warmth = LV_CLAMP(0, warmth, 100);
    s_settings.light_on = s_settings.light > 0; // brightness 0 is "off", never "on but dark"
    settings_save();
    apply_light();
}

void light_preset(int index)
{
    light_level(s_settings.light_presets[index][0], s_settings.light_presets[index][1]);
}

void light_preset_store(int index)
{
    s_settings.light_presets[index][0] = s_settings.light;
    s_settings.light_presets[index][1] = s_settings.warmth;
    settings_save();
}

int light_preset_active()
{
    for (int i = 0; i < 3; ++i) {
        if (s_settings.light_on && s_settings.light == s_settings.light_presets[i][0] &&
                s_settings.warmth == s_settings.light_presets[i][1]) {
            return i;
        }
    }
    return -1;
}

const lv_font_t *font(int size, Face face)
{
    static std::map<std::pair<int, int>, lv_font_t *> cache;
    auto &slot = cache[{size, static_cast<int>(face)}];
    if (slot == nullptr) {
        size_t len = 0;
        const plat::Asset id = (face == Face::Bold) ? plat::Asset::FontSansBold
                               : (face == Face::Serif) ? plat::Asset::FontSerif
                               : (face == Face::Italic) ? plat::Asset::FontSerifItalic : plat::Asset::FontSans;
        const uint8_t *data = plat::asset(id, len);
        slot = lv_tiny_ttf_create_data_ex(data, len, size, LV_FONT_KERNING_NONE, 256);
    }
    return (slot != nullptr) ? slot : LV_FONT_DEFAULT;
}

// A .ttf of the card (up to 4 MB, read whole). Only the font asked for and the one before it stay in memory: the
// labels on screen may still use the previous one until the screen is drawn again, older ones are freed (trying many
// fonts in the reader used to keep every file).
const lv_font_t *card_font(const std::string &path, int size)
{
    static std::map<std::string, std::string> files;
    static std::map<std::pair<std::string, int>, lv_font_t *> cache;
    static std::string recent[2]; // [0] the last asked, [1] the one before
    if (path != recent[0]) {
        const auto keep = [&](const std::string &p) { return p == path || p == recent[0]; };
        for (auto it = cache.begin(); it != cache.end();) {
            if (keep(it->first.first)) {
                ++it;
                continue;
            }
            if (it->second != nullptr) {
                lv_tiny_ttf_destroy(it->second);
            }
            it = cache.erase(it);
        }
        for (auto it = files.begin(); it != files.end();) {
            it = keep(it->first) ? std::next(it) : files.erase(it);
        }
        recent[1] = recent[0];
        recent[0] = path;
    }
    std::string &data = files[path];
    if (data.empty() && !images::read_file(path, data, 4 * 1024 * 1024)) {
        return nullptr;
    }
    lv_font_t *&slot = cache[ {path, size}];
    if (slot == nullptr) {
        slot = lv_tiny_ttf_create_data_ex(data.data(), data.size(), size, LV_FONT_KERNING_NONE, 256);
    }
    return slot;
}

const lv_font_t *pixel_clock_font() { return &kPixelClockFont; }
const lv_font_t *pixel_counter_font() { return &kPixelCounterFont; }

void defer(std::function<void()> fn) { s_deferred.push_back(std::move(fn)); }

void push(std::unique_ptr<Screen> screen)
{
    auto *raw = screen.release();
    defer([raw] {
        s_stack.emplace_back(raw);
        rebuild(true);
    });
}

void replace(std::unique_ptr<Screen> screen)
{
    auto *raw = screen.release();
    defer([raw] {
        if (!s_stack.empty()) {
            s_stack.pop_back();
        }
        s_stack.emplace_back(raw);
        rebuild(true);
    });
}

void pop()
{
    defer([] {
        if (s_stack.size() > 1 && !s_stack.back()->holds_on()) {
            s_stack.pop_back();
            rebuild(true);
        }
    });
}

void go_home()
{
    defer([] {
        if (!s_stack.empty() && s_stack.back()->holds_on()) {
            return; // e.g. an update being written: Home held does not leave it
        }
        const bool change = s_stack.size() > 1;
        while (s_stack.size() > 1) {
            s_stack.pop_back();
        }
        if (!s_stack.empty() && s_shell.home_first_page) {
            s_shell.home_first_page(*s_stack.front());
        }
        rebuild(change);
    });
}

void redraw()
{
    defer([] { rebuild(false); });
}

void redraw_screen()
{
    defer([] { rebuild(true); });
}

void redraw_full()
{
    defer([] {
        rebuild(false);
        s_full = true;
        lv_obj_invalidate(lv_screen_active());
    });
}

uint32_t idle_ms() { return lv_display_get_inactive_time(s_disp); }

void keep_awake() { s_awake_ms = plat::millis(); }

void flush_display()
{
    plat::display_wait_idle();
    lv_refr_now(s_disp);
    plat::display_wait_idle();
}

void start(std::unique_ptr<Screen> home, const Shell &shell)
{
    s_shell = shell;
    lv_init();
    lv_tick_set_cb(plat::millis);
    settings_load();
    if (s_settings.black_depth != 0) {
        (void)plat::black_depth_set(s_settings.black_depth);
    }
    s_disp = lv_display_create(plat::SCREEN_W, plat::SCREEN_H);
    lv_display_set_color_format(s_disp, LV_COLOR_FORMAT_L8);
    const size_t bytes = static_cast<size_t>(plat::SCREEN_W) * plat::SCREEN_H;
    s_draw_buf = static_cast<uint8_t *>(std::malloc(bytes + LV_DRAW_BUF_ALIGN));
    lv_display_set_buffers(s_disp, lv_draw_buf_align(s_draw_buf, LV_COLOR_FORMAT_L8), nullptr, bytes,
                           LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(s_disp, flush_cb);
    lv_timer_set_cb(lv_display_get_refr_timer(s_disp), refresh_timer_cb);
    lv_indev_t *touch = lv_indev_create();
    lv_indev_set_type(touch, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(touch, touch_cb);

    lv_obj_t *screen = lv_screen_active();
    lv_obj_remove_style_all(screen);
    lv_obj_set_style_bg_color(screen, lv_color_white(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    s_root = box(screen);
    lv_obj_set_size(s_root, plat::SCREEN_W, plat::SCREEN_H);
    s_sd_was_mounted = plat::sd_mounted();
    apply_light();
    s_stack.push_back(std::move(home));
    rebuild(false);
}

uint32_t loop_once()
{
    plat::KeyEvent ev{};
    while (plat::poll_key(ev)) {
        handle_key(ev);
        run_deferred();
    }
    run_deferred();
    const uint32_t light_off_ms = static_cast<uint32_t>(s_settings.light_off_min) * 60000U;
    if (s_light_off && (light_off_ms == 0 || idle_ms() < light_off_ms)) {
        wake_light();
    }

    const uint32_t now = plat::millis();
    if (now - s_last_second >= 1000) {
        s_last_second = now;
        if (plat::battery_empty()) {
            notice_screen(tr(Str::LowBattery));
            present(true);
        }
        // The USB drive holds the card on purpose: not a lost card.
        const bool mounted = plat::sd_mounted() || plat::usb_drive_state() != plat::UsbDrive::Off;
        if (s_sd_was_mounted && !mounted && !s_stack.empty()) {
            s_stack.back()->on_storage_lost();
            toast(tr(Str::CardLost));
        }
        s_sd_was_mounted = mounted;
        if (!s_stack.empty()) {
            if (!s_notice) { // under a notice the screen's objects are gone
                s_stack.back()->on_second();
                // Screens below may need their clock too (a transfer under a password keyboard); the top one may
                // have changed the stack, so count again.
                for (size_t i = 0; i + 1 < s_stack.size(); ++i) {
                    s_stack[i]->on_second_below();
                }
                status_bar_update(); // the clock and battery on every screen, as the stock; only changed texts
            }

            const uint32_t idle = idle_ms();
            if (!s_light_off && light_off_ms > 0 && idle >= light_off_ms && s_settings.light_on &&
                    s_settings.light > 0) {
                s_light_off = true;
                plat::light_set(0, s_settings.warmth);
            }
            // Standby and power off count from the last use, which includes keep_awake().
            const uint32_t unused = s_awake_ms == 0 ? idle : std::min(idle, plat::millis() - s_awake_ms);
            // Bluetooth receive holds standby off: after 10 minutes untouched and 30 minutes without a line from the
            // chip, back to mode 1 (as Transfer turns off), so a forgotten mode does
            // not drain it. While a phone plays, the chip sends the song and lyrics (it reports no connection).
            // Tried once per idle stretch, and said only once the chip confirms (a chip that does not answer would
            // otherwise be asked again, with the notice, every few seconds).
            const plat::BtInfo bt = plat::bt_poll();
            if (s_bt_revert_wait && !bt.busy) {
                s_bt_revert_wait = false;
                if (bt.mode == plat::BtMode::Local) {
                    toast(tr(Str::BtReceiveOff));
                }
            }
            // The chip sends its lines only when a track starts or changes: allow 30 minutes since the last one, so a
            // long track or podcast is not cut (a forgotten mode then still ends within 30 minutes).
            const bool heard = bt.heard_ms != 0 && plat::millis() - bt.heard_ms < 30U * 60000U;
            if (unused < 10U * 60000U) {
                s_bt_revert_tried = false;
            } else if (bt.mode == plat::BtMode::Receive && !bt.busy && !bt.connected && !heard &&
                       !s_bt_revert_tried) {
                s_bt_revert_tried = true;
                s_bt_revert_wait = true;
                plat::bt_set_mode(plat::BtMode::Local);
            }
            if (s_settings.standby_min > 0 && standby_allowed() &&
                    unused >= static_cast<uint32_t>(s_settings.standby_min) * 60000U) {
                enter_standby();
            }
            // Standby "Never": no standby, but still the auto power off, counted from the last use as above.
            // Once per idle stretch: on USB power power_off() returns and the screen stays.
            const uint32_t off_ms = static_cast<uint32_t>(s_settings.off_min) * 60000U;
            if (unused < off_ms) {
                s_idle_off_done = false;
            } else if (s_settings.standby_min == 0 && !s_idle_off_done && standby_allowed()) {
                s_idle_off_done = true;
                shutdown();
                return 0;
            }
        }
    }
    if (now - s_last_tick >= 50 && !s_stack.empty() && !s_notice) {
        s_last_tick = now;
        s_stack.back()->on_tick();
        repeat_poll();
    }
    run_deferred();
    const uint32_t lv_next = lv_timer_handler();
    run_deferred();
    const uint32_t since_tick = plat::millis() - s_last_tick;
    return std::min(lv_next, since_tick >= 50 ? 0U : 50U - since_tick);
}

void enter_standby()
{
    if (!standby_allowed()) {
        return;
    }
    dialog_close();
    set_rotation(0); // the standby page is portrait
    lv_obj_clean(s_root);
    if (s_shell.build_standby) {
        s_shell.build_standby(s_root);
    }
    present(false);
    plat::light_set(0, s_settings.warmth);
    const plat::Wake wake = plat::sleep(static_cast<uint32_t>(s_settings.off_min) * 60U);
    if (wake == plat::Wake::Timer) {
        shutdown();
        return;
    }
    s_woke_ms = plat::millis();
    s_ignore_power = true;
    s_light_off = false;
    apply_light();
    lv_display_trigger_activity(s_disp);
    rebuild(false);
    s_full = true;
    lv_obj_invalidate(lv_screen_active());
}

void shutdown()
{
    for (const auto &screen : s_stack) {
        screen->on_power_off(); // the reader may be under a menu screen
    }
    notice_screen(tr(Str::PoweringOff));
    lv_obj_clean(s_root);
    if (!s_shell.build_power_off || !s_shell.build_power_off(s_root)) { // the chosen power-off picture, else the notice
        notice_screen(tr(Str::PoweringOff));
    }
    present(true);
    plat::light_set(0, s_settings.warmth);
    plat::power_off();
    // Still running (USB powered): go back to the current screen.
    rebuild(true);
}

} // namespace ui
