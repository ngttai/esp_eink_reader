// UI core: screen stack, keys, theme, fonts, strings and shared widgets. LVGL only; hardware through plat::.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "lvgl.h"
#include "platform/platform.hpp"

namespace ui {

// --- strings ----------------------------------------------------------------------------------------------------
#include "ui/strings.inc"
enum class Lang { En, Vi };
Lang language();
const char *tr(Str id);

// --- settings ---------------------------------------------------------------------------------------------------
enum class Theme { White, Gray, Border, Slash, Pixel, Count }; // the five stock home themes
struct Settings {
    Lang lang = Lang::Vi;
    Theme theme = Theme::Border;
    int light = 0;        // front light brightness 0..100 (kept while the light is switched off)
    int warmth = 50;      // 0..100
    bool light_on = true; // the front light switch
    int light_presets[3][2] = {{30, 20}, {20, 80}, {5, 100}}; // quick levels: bright room, evening, bedtime
    bool vibrate = true;
    int light_off_min = 1; // front light off after this long untouched; 0 = only at standby
    int standby_min = 5;  // 0 = never
    int off_min = 30;     // standby this long powers off (stock: 30, 60, 180 or 1440)
    int font_size = 34;   // reading text
    int line_space = 1;   // 0..2
    int margin = 1;       // 0..2
    int font_family = 0;  // 0 serif, 1 sans
    bool footer = true;   // reading page footer
    int black_depth = 0;  // 0..2, stock "black depth"
    int tap_zones = 0;    // 0 previous/menu/next, 1 next/menu/next, 2 next/menu/previous
    int background = 0;   // 0 none, 1 grid, 2 dots
    int underline = 0;    // 0 none, 1 solid, 2 dashed
    int auto_turn = 0;    // seconds per page, 0 = off
    int orient = 0;       // reader: 0 portrait, 1 landscape left, 2 landscape right, 3 auto (by gravity)
    bool shake_turn = false; // shake left/right to turn pages while reading
    int shake_level = 3;  // sensitivity 1..5 (stock default 3)
    bool weather = true;  // fetch the weather for Home
    int weather_hours = 3; // fetch it again after this many hours: 1, 3, 6 or 12
    bool net_time = true; // set the clock from the network once a day
    int haptic_level = 0; // 0 light, 1 medium, 2 strong (stock pulses 35 / 50 / 70 ms)
    bool log_to_card = false; // copy the device log to metalio/e-ink/logs on the card
    int volume = 60;      // sounds of the ESP (the Bluetooth page beep), 0..100 by 10
    bool mute = false;    // those sounds off; `volume` is kept for when it is switched on again
    std::string font_file; // a .ttf on the card for reading; empty = built in
};
Settings &settings();
uint32_t haptic_ms(); // the touch pulse for the chosen strength
void settings_load();
void settings_save();
void apply_light();
// Front light controls shared by the Light tab and the quick panel; each saves and applies.
void light_switch(bool on);              // on with brightness 0 starts at the first quick level
void light_level(int light, int warmth); // also switches the light on, or off at brightness 0
void light_preset(int index);            // apply quick level 0..2
void light_preset_store(int index);      // store the current light in quick level 0..2
int light_preset_active();               // the quick level in use, or -1
lv_obj_t *toggle(lv_obj_t *parent, int x, int y, bool on, std::function<void()> fn); // a 116 x 60 switch

// --- fonts ------------------------------------------------------------------------------------------------------
enum class Face { Sans, Bold, Serif, Italic };
const lv_font_t *font(int size, Face face = Face::Sans);
// A font from a .ttf file on the card (kept in memory once loaded); nullptr when it cannot be read.
const lv_font_t *card_font(const std::string &path, int size);
const lv_font_t *pixel_clock_font();
const lv_font_t *pixel_counter_font();

// --- screens ----------------------------------------------------------------------------------------------------
class Screen {
public:
    virtual ~Screen() = default;
    virtual void build(lv_obj_t *root) = 0;  // also called again to redraw the screen
    // Keys go to the top screen first; false leaves the stock default (Home and Prev: back, Home long: Home).
    virtual bool on_key(const plat::KeyEvent &) { return false; }
    // Prev/Next held (stock VkPageRepeat): called once a second from the press, dir -1 or +1. False stops it.
    virtual bool on_repeat(int) { return false; }
    virtual bool on_swipe_up() { return false; } // a swipe up on the page (the reader opens its menu)
    virtual void on_second() {}              // once a second while on top
    virtual void on_second_below() {}        // once a second while another screen is over this one
    virtual void on_storage_lost() {}
    virtual bool allow_standby() const { return true; } // asked of every screen in the stack
    // True while the screen must stay on top (an update being written): pop() and go_home() do nothing then.
    virtual bool holds_on() const { return false; }
    virtual void on_power_off() {}           // the device is about to power off: save what is not saved yet
    virtual void on_tick() {}                // about every 50 ms while on top (sensor polling)
    // Quarter turns of the drawing while on top (LVGL lv_display_rotation_t): 0 portrait. Only the reader turns.
    virtual int rotation() const { return 0; }
};

// Size of the drawing area in the current rotation (684 x 1216 in portrait).
int screen_w();
int screen_h();

void push(std::unique_ptr<Screen> screen);
void replace(std::unique_ptr<Screen> screen);
void pop();
void go_home();
void redraw();                     // rebuild the top screen
void redraw_screen();              // rebuild it as a page change (another view of the same screen)
void redraw_full();                // rebuild and flash the whole panel
void flush_display();              // draw pending changes now and wait for the panel
void defer(std::function<void()> fn); // run outside the current LVGL event
// The pages ui shows by itself. The screens layer provides them, so ui does not depend on screens.
struct Shell {
    void (*quick_panel)() = nullptr;                   // swipe down
    void (*home_first_page)(Screen &home) = nullptr;   // going home shows Home's first page
    void (*build_standby)(lv_obj_t *root) = nullptr;   // the standby page
    bool (*build_power_off)(lv_obj_t *root) = nullptr; // the power-off picture; false: none, the notice stays
};
void start(std::unique_ptr<Screen> home, const Shell &shell);
uint32_t loop_once();              // keys, timers, LVGL; call repeatedly. Returns ms until work is due
void enter_standby();
void shutdown();
uint32_t idle_ms();                // since the last touch or key (the front light goes off by this)
// Use without a touch or key (auto page turn, auto rotation, shake to turn), as the stock NotifyUserActivity:
// delays standby and the idle power off, not the front light.
void keep_awake();

// --- widgets ----------------------------------------------------------------------------------------------------
lv_obj_t *box(lv_obj_t *parent);   // unstyled, not scrollable, not clickable
// Show a gray picture; the pixels live as long as the object.
lv_obj_t *picture(lv_obj_t *parent, std::vector<uint8_t> pixels, int w, int h);
void on_long_press(lv_obj_t *obj, std::function<void()> fn); // a long press does not also click
lv_obj_t *label(lv_obj_t *parent, const std::string &text, const lv_font_t *font, bool white = false);
lv_obj_t *fill(lv_obj_t *parent, int x, int y, int w, int h, bool black = true);
void on_click(lv_obj_t *obj, std::function<void()> fn); // also adds the touch vibration
// Fit a label into `width`: keep its font when the text fits one line, otherwise use `small` and wrap to at most
// `lines` lines (dots after that). Returns the height used. Vietnamese texts are often long: use this for any
// text whose length is not fixed.
int fit(lv_obj_t *label, int width, const lv_font_t *small, int lines = 2);
lv_obj_t *button(lv_obj_t *parent, const std::string &text, std::function<void()> fn, bool selected = false);
int status_bar(lv_obj_t *root);    // returns its height
void status_bar_update();          // set the shown status bar's clock and battery (called every second)
// Title row with a back arrow below the status bar; returns the y where content starts.
// `arrow` false: no "<" (a page that cannot be left now).
int header(lv_obj_t *root, const std::string &title, std::function<void()> back = nullptr, bool arrow = true);
// Footer "< page/pages >" at the bottom.
void pager(lv_obj_t *root, int page, int pages, std::function<void(int)> turn);
void toast(const std::string &text);
void toast_close();
void dialog(const std::string &text, const std::string &ok, std::function<void()> on_ok,
            const std::string &cancel = std::string());
bool dialog_open();
void dialog_close();
lv_obj_t *overlay_layer();
lv_obj_t *icon(lv_obj_t *parent, const lv_image_dsc_t *src, bool white = false);
using Shortcut = std::pair<std::string, std::function<void()>>;
// Front light overlay; with shortcuts it is the quick panel (swipe down).
void frontlight_panel(const std::vector<Shortcut> &shortcuts = {});

constexpr int ROW_H = 92;

// The stock firmware draws into 680 x 1212, 2 px inside the panel, and scales from a 480 x 800 design.
constexpr int INSET = 2;
constexpr int CONTENT_W = 680;
constexpr int CONTENT_H = 1212;
constexpr int stock_x(int n) { return (n * CONTENT_W + 240) / 480; }
constexpr int stock_y(int n) { return (n * CONTENT_H + 400) / 800; }
constexpr int MARGIN = 28;

} // namespace ui
