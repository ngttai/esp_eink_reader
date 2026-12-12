// Home, ported from the stock v2.0.83 sources (MIT): home_screen.cc, home_hero_build.cc, home_card_style.cc,
// home_apps_slash.cc and pixel/home_pixel.cc. Five card styles: White, Gray, Border, Slash, Pixel.
// Weather: Open-Meteo as an earlier vendor-based firmware, with the city name. Not ported: lunar date (Chinese only).
// The stock Pixel page has no weather.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "ui/image.hpp"
#include "screens/extra.hpp"
#include "ui/icons.h"
#include "weather.hpp"

LV_FONT_DECLARE(font_clock_160_2);

namespace screens {
namespace {

using ui::Str;
using ui::Theme;
constexpr int W = ui::CONTENT_W;
constexpr int H = ui::CONTENT_H;
constexpr int SX(int n) { return ui::stock_x(n); }
constexpr int SY(int n) { return ui::stock_y(n); }

struct App {
    const lv_image_dsc_t *icon;
    const lv_image_dsc_t *pixel_icon;
    Str name;
    Str pixel_name;
    std::unique_ptr<ui::Screen> (*open)(); // nullptr: not available yet
};

const App TASKS = {&icon_task, &icon_px_task, Str::Tasks, Str::Notes, make_tasks};
const App ASK_AI = {&icon_ai, &icon_px_ai, Str::AskAI, Str::AskAI, make_assistant};
const App BOOKS = {&icon_book, &icon_px_book, Str::Books, Str::Read, make_library};
const App WALLPAPERS = {&icon_wallpaper, &icon_px_wallpaper, Str::Wallpapers, Str::Wallpapers, make_wallpapers};
const App CLOUD = {&icon_cloud, &icon_px_cloud, Str::Transfer, Str::Transfer, make_transfer};
const App SETTINGS_APP = {&icon_setting, &icon_px_setting, Str::SettingsT, Str::SettingsT, make_settings};
const App STORE = {&icon_cloud, &icon_px_cloud, Str::AppStore, Str::AppStore, make_app_store};

// kBuiltinApps and kBuiltinSlashApps of the stock firmware (global variant), App Store appended.
const App *const CLASSIC_APPS[] = {&TASKS, &ASK_AI, &BOOKS, &WALLPAPERS, &CLOUD, &SETTINGS_APP, &STORE};
const App *const SLASH_APPS[] = {&BOOKS, &WALLPAPERS, &ASK_AI, &TASKS, &CLOUD, &SETTINGS_APP, &STORE};
constexpr int APP_COUNT = 7;
constexpr int PER_PAGE = 6;
constexpr int PAGES = (APP_COUNT + PER_PAGE - 1) / PER_PAGE;

void open_app(const App &app)
{
    if (app.open != nullptr) {
        ui::push(app.open());
    } else {
        ui::dialog(ui::tr(Str::NotAvailable), ui::tr(Str::Ok), nullptr);
    }
}

const char *weekday(int day)
{
    return ui::tr(static_cast<Str>(static_cast<int>(Str::WdaySun) + ((day >= 0 && day < 7) ? day : 0)));
}

lv_obj_t *group(lv_obj_t *parent, lv_flex_flow_t flow)
{
    lv_obj_t *o = ui::box(parent);
    lv_obj_set_size(o, LV_SIZE_CONTENT, LV_SIZE_CONTENT);
    lv_obj_set_flex_flow(o, flow);
    lv_obj_add_flag(o, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    return o;
}

// The stock app names are drawn twice, the second pass shifted 1 px at half opacity (a light bold).
void bold_overlay_cb(lv_event_t *e)
{
    lv_obj_t *name = static_cast<lv_obj_t *>(lv_event_get_target(e));
    lv_draw_label_dsc_t dsc;
    lv_draw_label_dsc_init(&dsc);
    lv_obj_init_draw_label_dsc(name, LV_PART_MAIN, &dsc);
    dsc.text = lv_label_get_text(name);
    dsc.opa = LV_OPA_50;
    dsc.ofs_x = 1;
    lv_area_t area;
    lv_obj_get_content_coords(name, &area);
    lv_draw_label(lv_event_get_layer(e), &dsc, &area);
}

void dots(lv_obj_t *area, int page)
{
    lv_obj_t *row = ui::box(area);
    lv_obj_set_size(row, PAGES * SX(20), SY(30));
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_align(row, LV_ALIGN_BOTTOM_MID, 0, -SY(8));
    for (int i = 0; i < PAGES; ++i) {
        lv_obj_t *slot = ui::box(row);
        lv_obj_set_size(slot, SX(20), SY(30));
        lv_obj_t *dot = ui::box(slot);
        const int size = SX(i == page ? 11 : 6);
        lv_obj_set_size(dot, size, size);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(dot, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(dot, LV_OPA_COVER, 0);
        lv_obj_center(dot);
    }
}

// --- weather -------------------------------------------------------------------------------------------------

std::string day_key(const std::tm &now)
{
    char key[40];
    std::snprintf(key, sizeof(key), "%04d%02d%02d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
    return key;
}

// Today's record, or the stock block with no data.
weather::Today weather_today(const std::tm &now, bool valid)
{
    weather::Today today;
    if (valid) {
        today = weather::from_record(plat::pref_get("weather", ""), day_key(now), ui::language() == ui::Lang::Vi);
    }
    if (!today.valid) {
        today.icon = "02";
        today.text = "--";
    }
    return today;
}

const lv_image_dsc_t *weather_icon(const std::string &code)
{
    static const struct {
        const char *code;
        const lv_image_dsc_t *image;
    } icons[] = {
        {"00", &icon_weather_00}, {"01", &icon_weather_01}, {"02", &icon_weather_02}, {"03", &icon_weather_03},
        {"04", &icon_weather_04}, {"05", &icon_weather_05}, {"07", &icon_weather_07}, {"08", &icon_weather_08},
        {"09", &icon_weather_09}, {"10", &icon_weather_10}, {"13", &icon_weather_13}, {"14", &icon_weather_14},
        {"15", &icon_weather_15}, {"16", &icon_weather_16}, {"18", &icon_weather_18}, {"19", &icon_weather_19},
    };
    for (const auto &entry : icons) {
        if (code == entry.code) {
            return entry.image;
        }
    }
    return &icon_weather_02;
}

// Long texts (city names) wrap to a second line in a smaller size instead of being cut.
lv_obj_t *limited(lv_obj_t *label_obj, int max_width, lv_text_align_t align = LV_TEXT_ALIGN_LEFT)
{
    lv_obj_update_layout(label_obj);
    if (lv_obj_get_width(label_obj) > max_width) {
        lv_obj_set_style_text_align(label_obj, align, 0);
        ui::fit(label_obj, max_width, ui::font(25));
    }
    return label_obj;
}

// --- classic hero and cards -------------------------------------------------------------------------------------

void hero_classic(lv_obj_t *area, int y_offset, const std::tm &now, bool valid)
{
    lv_obj_t *col = ui::box(area);
    lv_obj_set_width(col, W - 2 * SX(28));
    lv_obj_set_height(col, LV_SIZE_CONTENT);
    lv_obj_align(col, LV_ALIGN_TOP_MID, 0, y_offset + SY(20));
    lv_obj_set_style_pad_row(col, SY(24), 0);
    lv_obj_set_flex_flow(col, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);

    char text[16] = "00:00";
    if (valid) {
        std::snprintf(text, sizeof(text), "%02u:%02u", static_cast<unsigned>(now.tm_hour) % 24,
                      static_cast<unsigned>(now.tm_min) % 60);
    }
    ui::label(col, text, &font_clock_160_2);

    lv_obj_t *row = group(col, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(row, SX(12), 0);
    lv_obj_t *calendar = ui::icon(row, &icon_calendar);
    lv_obj_set_size(calendar, SX(62), SY(59));
    lv_image_set_inner_align(calendar, LV_IMAGE_ALIGN_CONTAIN);
    char date[16] = "--/--";
    if (valid) {
        std::snprintf(date, sizeof(date), "%02u/%02u", static_cast<unsigned>(now.tm_mon + 1) % 13,
                      static_cast<unsigned>(now.tm_mday) % 32);
    }
    const weather::Today today = weather_today(now, valid);
    // With weather (as stock): date over weekday | divider | icon, city, condition, temperature.
    lv_obj_t *date_col = group(row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(date_col, 4, 0);
    ui::label(date_col, date, ui::font(30));
    ui::label(date_col, valid ? weekday(now.tm_wday) : "", ui::font(30));

    lv_obj_set_style_pad_column(row, SX(16), 0);
    lv_obj_t *split = ui::box(row);
    lv_obj_set_size(split, SX(2), SX(70));
    lv_obj_set_style_bg_color(split, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(split, LV_OPA_COVER, 0);

    lv_obj_t *weather_row = group(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(weather_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(weather_row, SX(12), 0);
    lv_obj_t *img = ui::icon(weather_row, weather_icon(today.icon));
    lv_obj_set_size(img, SX(70), SX(70));
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_t *info = group(weather_row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(info, 4, 0);
    if (!today.city.empty()) {
        limited(ui::label(info, today.city, ui::font(30)), 250);
    }
    limited(ui::label(info, today.text, ui::font(30)), 230);
    ui::label(info, today.valid ? std::to_string(today.temp) + "°C" : std::string("--°C"), ui::font(30));
}

const lv_image_dsc_t *gray_dither()
{
    static uint8_t map[8 * 8];
    static lv_image_dsc_t img = {};
    if (img.data == nullptr) {
        static const uint8_t bayer[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};
        for (int y = 0; y < 8; ++y) {
            for (int x = 0; x < 8; ++x) {
                map[y * 8 + x] = (bayer[y & 3][x & 3] < 2) ? 0x00 : 0xFF;
            }
        }
        img.header.magic = LV_IMAGE_HEADER_MAGIC;
        img.header.cf = LV_COLOR_FORMAT_L8;
        img.header.w = 8;
        img.header.h = 8;
        img.header.stride = 8;
        img.data_size = sizeof(map);
        img.data = map;
    }
    return &img;
}

int text_width(const char *text, const lv_font_t *f);

void classic_cards(lv_obj_t *area, int page, Theme theme)
{
    const int margin = SX(38), gap_x = SX(28), gap_y = SY(41);
    const int cw = (W - 2 * margin - 2 * gap_x) / 3, ch = SY(136);
    const int apps_h = SY(16) + 2 * ch + gap_y + SY(16);
    const int top = H - (SY(48) + SY(36)) - apps_h + SY(16);
    for (int i = 0; i < PER_PAGE && page * PER_PAGE + i < APP_COUNT; ++i) {
        const App &app = *CLASSIC_APPS[page * PER_PAGE + i];
        lv_obj_t *card = ui::box(area);
        lv_obj_set_size(card, cw, ch);
        lv_obj_set_pos(card, margin + (i % 3) * (cw + gap_x), top + (i / 3) * (ch + gap_y));
        if (theme == Theme::Gray) {
            lv_obj_set_style_bg_image_src(card, gray_dither(), 0);
            lv_obj_set_style_bg_image_tiled(card, true, 0);
            lv_obj_set_style_clip_corner(card, true, 0);
        } else {
            lv_obj_set_style_bg_color(card, lv_color_white(), 0);
            lv_obj_set_style_bg_opa(card, LV_OPA_COVER, 0);
            if (theme == Theme::Border) {
                lv_obj_set_style_border_width(card, SX(4), 0);
                lv_obj_set_style_border_color(card, lv_color_black(), 0);
            }
        }
        lv_obj_set_style_radius(card, SX(20), 0);
        // Children are placed inside the border, as the stock cells.
        lv_obj_t *img = ui::icon(card, app.icon);
        lv_obj_align(img, LV_ALIGN_TOP_MID, 0, SY(10));
        // A name wider than the inside of the card (border and a small gap on each side) uses 25 px,
        // so "Wallpapers" does not touch the border.
        const int inside = cw - 2 * SX(4) - 2 * SX(6);
        const lv_font_t *name_font = text_width(ui::tr(app.name), ui::font(30)) <= inside ? ui::font(30) : ui::font(25);
        lv_obj_t *name = ui::label(card, ui::tr(app.name), name_font);
        lv_obj_set_width(name, cw);
        lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_height(name, lv_font_get_line_height(name_font));
        lv_obj_set_style_text_align(name, LV_TEXT_ALIGN_CENTER, 0);
        // The smaller name keeps the same baseline area as the others.
        lv_obj_align(name, LV_ALIGN_BOTTOM_MID, 0, -SY(10) - (lv_font_get_line_height(ui::font(30)) -
                                                             lv_font_get_line_height(name_font)) / 2);
        lv_obj_add_event_cb(name, bold_overlay_cb, LV_EVENT_DRAW_MAIN_END, nullptr);
        ui::on_click(card, [&app] { open_app(app); });
    }
}

// --- slash layout -----------------------------------------------------------------------------------------------

const lv_font_t *slash_time_font()
{
    static lv_font_t f = [] {
        lv_font_t copy = font_clock_160_2;
        copy.line_height = 134;
        copy.base_line = 10;
        return copy;
    }();
    return &f;
}

void slash_gap_cb(lv_event_t *e)
{
    lv_obj_t *obj = static_cast<lv_obj_t *>(lv_event_get_target(e));
    lv_area_t a;
    lv_obj_get_content_coords(obj, &a);
    const int mid = a.x1 + static_cast<int>(reinterpret_cast<intptr_t>(lv_event_get_user_data(e)));
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = lv_color_black();
    line.width = 2;
    line.p1.x = mid - SX(72);
    line.p1.y = a.y2 - SY(6);
    line.p2.x = mid + SX(72);
    line.p2.y = a.y1 + SY(6);
    lv_draw_line(lv_event_get_layer(e), &line);
}

lv_obj_t *slash_digits(lv_obj_t *parent, const char *text)
{
    lv_obj_t *l = ui::label(parent, text, slash_time_font());
    lv_obj_set_width(l, SX(212));
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_CLIP);
    return l;
}

void hero_slash(lv_obj_t *area, int y_offset, const std::tm &now, bool valid)
{
    lv_obj_t *row = ui::box(area);
    lv_obj_set_width(row, W - 2 * SX(28));
    lv_obj_set_height(row, LV_SIZE_CONTENT);
    lv_obj_align(row, LV_ALIGN_TOP_MID, 0, y_offset + SY(44));
    lv_obj_set_flex_flow(row, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(row, LV_FLEX_ALIGN_SPACE_BETWEEN, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_START);
    lv_obj_add_flag(row, LV_OBJ_FLAG_OVERFLOW_VISIBLE);

    char hour[4] = "00", minute[4] = "00", date[40] = "----.-.--";
    if (valid) {
        std::snprintf(hour, sizeof(hour), "%02u", static_cast<unsigned>(now.tm_hour) % 24);
        std::snprintf(minute, sizeof(minute), "%02u", static_cast<unsigned>(now.tm_min) % 60);
        std::snprintf(date, sizeof(date), "%d.%d.%d", now.tm_year + 1900, now.tm_mon + 1, now.tm_mday);
    }
    lv_obj_t *time_col = group(row, LV_FLEX_FLOW_COLUMN);
    slash_digits(time_col, hour);
    lv_obj_t *gap = ui::box(time_col);
    lv_obj_set_size(gap, SX(212), SY(44));
    lv_point_t hs, ms;
    lv_text_get_size(&hs, hour, slash_time_font(), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    lv_text_get_size(&ms, minute, slash_time_font(), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const intptr_t mid = (hs.x + ms.x) / 4 + SX(20) / 2;
    lv_obj_add_event_cb(gap, slash_gap_cb, LV_EVENT_DRAW_MAIN_END, reinterpret_cast<void *>(mid));
    lv_obj_set_style_translate_x(slash_digits(time_col, minute), SX(20), 0);

    lv_obj_t *date_col = group(row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(date_col, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
    lv_obj_set_style_pad_row(date_col, SY(10), 0);
    const weather::Today today = weather_today(now, valid);
    {
        // Weather above the rule, as stock: icon, then condition (semibold) and temperature.
        lv_obj_t *weather_row = group(date_col, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(weather_row, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(weather_row, SX(8), 0);
        lv_obj_t *img = ui::icon(weather_row, weather_icon(today.icon));
        lv_obj_set_size(img, SX(48), SX(48));
        lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CONTAIN);
        lv_obj_t *info = group(weather_row, LV_FLEX_FLOW_COLUMN);
        lv_obj_set_flex_align(info, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_END);
        lv_obj_set_style_pad_row(info, 2, 0);
        limited(ui::label(info, today.text, ui::font(30, ui::Face::Bold)), 220, LV_TEXT_ALIGN_RIGHT);
        ui::label(info, today.valid ? std::to_string(today.temp) + "°C" : std::string("--°C"), ui::font(30));
        if (!today.city.empty()) {
            limited(ui::label(date_col, today.city, ui::font(30)), 270, LV_TEXT_ALIGN_RIGHT);
        }
    }
    lv_obj_t *rule = ui::box(date_col);
    lv_obj_set_size(rule, SX(64), SY(3));
    lv_obj_set_style_bg_color(rule, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(rule, LV_OPA_COVER, 0);
    ui::label(date_col, date, ui::font(30));
    ui::label(date_col, valid ? weekday(now.tm_wday) : "", ui::font(30));
}

void slash_shape(lv_event_t *e, int slant, int border);

void slash_draw_cb(lv_event_t *e) { slash_shape(e, SX(22), SX(4)); }
void slash_mini_cb(lv_event_t *e) { slash_shape(e, 7, 2); } // the Settings preview

void slash_shape(lv_event_t *e, int slant, int border)
{
    lv_obj_t *obj = static_cast<lv_obj_t *>(lv_event_get_target(e));
    lv_layer_t *layer = lv_event_get_layer(e);
    const intptr_t flags = reinterpret_cast<intptr_t>(lv_event_get_user_data(e));
    const bool left = (flags & 1) != 0;
    const bool black = (flags & 2) != 0;
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    if (black) {
        // A rectangle plus one triangle: two triangles would leave an antialiased seam across the card.
        lv_area_t body = a;
        if (left) {
            body.x2 = a.x2 - slant;
        } else {
            body.x1 = a.x1 + slant;
        }
        lv_draw_rect_dsc_t rect;
        lv_draw_rect_dsc_init(&rect);
        rect.bg_color = lv_color_black();
        lv_draw_rect(layer, &rect, &body);
        lv_draw_triangle_dsc_t tri;
        lv_draw_triangle_dsc_init(&tri);
        tri.color = lv_color_black();
        tri.opa = LV_OPA_COVER;
        const int edge = left ? body.x2 : body.x1 + 1;
        tri.p[0] = {(lv_value_precise_t)edge, (lv_value_precise_t)a.y1};
        tri.p[1] = {(lv_value_precise_t)edge, (lv_value_precise_t)(a.y2 + 1)};
        tri.p[2] = {(lv_value_precise_t)(left ? a.x2 + 1 : a.x1), (lv_value_precise_t)(left ? a.y1 : a.y2 + 1)};
        lv_draw_triangle(layer, &tri);
        return;
    }
    const int inset = (border + 1) / 2;
    a.x1 += inset;
    a.x2 -= inset;
    a.y1 += inset;
    a.y2 -= inset;
    // Left card: the right edge leans like a backslash; right card: the left edge does.
    const lv_point_precise_t p[4] = {
        {(lv_value_precise_t)(left ? a.x1 : a.x1 + slant), (lv_value_precise_t)a.y1},
        {(lv_value_precise_t)a.x2, (lv_value_precise_t)a.y1},
        {(lv_value_precise_t)(left ? a.x2 - slant : a.x2), (lv_value_precise_t)a.y2},
        {(lv_value_precise_t)a.x1, (lv_value_precise_t)a.y2},
    };
    lv_draw_line_dsc_t line;
    lv_draw_line_dsc_init(&line);
    line.color = lv_color_black();
    line.width = border;
    for (int i = 0; i < 4; ++i) {
        line.p1 = p[i];
        line.p2 = p[(i + 1) % 4];
        lv_draw_line(layer, &line);
    }
}

int text_width(const char *text, const lv_font_t *f)
{
    lv_point_t size;
    lv_text_get_size(&size, text, f, 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    return size.x;
}

// One line at 30 px, else two lines when every word fits, else 25 px (Home_FitSlashName).
void fit_slash_name(lv_obj_t *name)
{
    lv_obj_update_layout(name);
    const int avail = lv_obj_get_content_width(name);
    const std::string text = lv_label_get_text(name);
    if (avail <= 0 || text_width(text.c_str(), ui::font(30)) <= avail) {
        return;
    }
    int widest = 0;
    for (size_t at = 0; at < text.size();) {
        const size_t end = std::min(text.find(' ', at), text.size());
        widest = std::max(widest, text_width(text.substr(at, end - at).c_str(), ui::font(30)));
        at = end + 1;
    }
    if (widest > avail) {
        lv_obj_set_style_text_font(name, ui::font(25), 0);
    }
    lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_WRAP);
}

void slash_cards(lv_obj_t *area, int page, int status_h)
{
    const int side = SX(16), gap = SY(10), slant = SX(22), rows = 3;
    const int apps_h = std::max((H - status_h) / 2, rows * SY(110));
    const int top = H - SY(38) - apps_h;
    const int row_h = (apps_h - gap * (rows - 1)) / rows;
    const int cell_w = (W - 2 * side + slant - gap) / 2;
    for (int i = 0; i < PER_PAGE && page * PER_PAGE + i < APP_COUNT; ++i) {
        const App &app = *SLASH_APPS[page * PER_PAGE + i];
        const int r = i / 2, col = i % 2;
        const bool left = col == 0;
        const bool black = ((r + col) % 2) == 0;
        lv_obj_t *cell = ui::box(area);
        lv_obj_set_size(cell, cell_w, row_h);
        lv_obj_set_pos(cell, left ? side : side + cell_w - slant + gap, top + r * (row_h + gap));
        lv_obj_add_event_cb(cell, slash_draw_cb, LV_EVENT_DRAW_MAIN,
                            reinterpret_cast<void *>(static_cast<intptr_t>((left ? 1 : 0) | (black ? 2 : 0))));
        // Icon and name side by side, grouped toward the outer edge.
        lv_obj_set_flex_flow(cell, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(cell, left ? LV_FLEX_ALIGN_START : LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER,
                              LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_left(cell, left ? SX(18) : slant + SX(10), 0);
        lv_obj_set_style_pad_right(cell, left ? slant + SX(10) : SX(18) - 6, 0);
        lv_obj_set_style_pad_column(cell, left ? SX(14) : SX(14) - SX(12) / 2, 0);
        lv_obj_set_style_pad_ver(cell, SY(8), 0);

        lv_obj_t *name = nullptr;
        auto make_icon = [&] { ui::icon(cell, app.icon, black); };
        auto make_name = [&] {
            name = ui::label(cell, ui::tr(app.name), ui::font(30), black);
            lv_label_set_long_mode(name, LV_LABEL_LONG_MODE_CLIP);
            lv_obj_set_flex_grow(name, 1);
            lv_obj_set_style_text_align(name, left ? LV_TEXT_ALIGN_LEFT : LV_TEXT_ALIGN_RIGHT, 0);
            lv_obj_add_event_cb(name, bold_overlay_cb, LV_EVENT_DRAW_MAIN_END, nullptr);
        };
        if (left) {
            make_icon();
            make_name();
        } else {
            make_name();
            make_icon();
        }
        fit_slash_name(name);
        ui::on_click(cell, [&app] { open_app(app); });
    }
}

// --- pixel (design 834 x 1357, below the status bar) ------------------------------------------------------------

struct Pixel {
    lv_obj_t *root;
    int height;
    int X(int v) const { return (v * W + 834 / 2) / 834; }
    int Y(int v) const { return (v * height + 1357 / 2) / 1357; }

    lv_obj_t *rect(lv_obj_t *parent, int x, int y, int w, int h, bool black) const
    {
        return ui::fill(parent, x, y, w, h, black);
    }
    lv_obj_t *text(lv_obj_t *parent, const std::string &value, int x, int y, const lv_font_t *f) const
    {
        lv_obj_t *l = ui::label(parent, value, f);
        lv_obj_set_pos(l, x, y);
        return l;
    }
    // White card with a hard shadow.
    lv_obj_t *card(int x, int y, int w, int h) const
    {
        rect(root, x + std::max(1, X(8)), y + std::max(1, X(8)), w, h, true);
        lv_obj_t *c = rect(root, x, y, w, h, false);
        lv_obj_set_style_border_width(c, 1, 0);
        lv_obj_set_style_border_color(c, lv_color_black(), 0);
        return c;
    }
    // Black title tag across the card border.
    lv_obj_t *tab(lv_obj_t *card_obj, const char *value, bool centered) const
    {
        lv_obj_t *t = ui::label(root, value, ui::font(25), true);
        lv_obj_set_style_bg_color(t, lv_color_black(), 0);
        lv_obj_set_style_bg_opa(t, LV_OPA_COVER, 0);
        lv_obj_set_style_pad_hor(t, X(centered ? 8 : 9), 0);
        lv_obj_set_style_pad_ver(t, Y(3), 0);
        if (centered) {
            lv_obj_set_style_max_width(t, X(180), 0);
            lv_label_set_long_mode(t, LV_LABEL_LONG_MODE_DOTS);
            lv_obj_align_to(t, card_obj, LV_ALIGN_BOTTOM_MID, 0, Y(19));
        } else {
            lv_obj_align_to(t, card_obj, LV_ALIGN_TOP_LEFT, 0, -Y(20));
        }
        return t;
    }
};

void pixel_home(lv_obj_t *area, int page, int status_h, const std::tm &now, bool valid)
{
    Pixel px{ui::fill(area, 0, status_h, W, H - status_h, false), H - status_h};
    char clock[16] = "00:00";
    char date[96] = "--/--/--";
    if (valid) {
        std::snprintf(clock, sizeof(clock), "%02u:%02u", static_cast<unsigned>(now.tm_hour) % 24,
                      static_cast<unsigned>(now.tm_min) % 60);
        std::snprintf(date, sizeof(date), "%04d/%02d/%02d  |  %s  |  %s", now.tm_year + 1900, now.tm_mon + 1,
                      now.tm_mday, weekday(now.tm_wday), ui::tr(Str::DayNote));
    }
    lv_obj_t *t = px.text(px.root, clock, 0, px.Y(45), ui::pixel_clock_font());
    lv_obj_set_width(t, W);
    lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_t *d = px.text(px.root, date, px.X(32), px.Y(322), ui::font(25));
    lv_obj_set_width(d, W - px.X(64));
    lv_obj_set_style_text_align(d, LV_TEXT_ALIGN_CENTER, 0);

    const int panel_w = px.X(700);
    const std::string recent = plat::pref_get("last_book", "");
    const std::string percent = plat::pref_get("last_percent", "");
    lv_obj_t *reading = px.card(px.X(64), px.Y(454), panel_w, px.Y(144));
    lv_obj_t *title = px.text(reading, recent.empty() ? std::string(ui::tr(Str::NoRecent)) : file_title(recent),
                              px.X(30), px.Y(48), ui::font(25));
    lv_label_set_long_mode(title, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(title, px.X(420), lv_font_get_line_height(ui::font(25)));
    lv_obj_t *p = px.text(reading, recent.empty() || percent.empty() ? std::string("--") : percent + "%",
                          panel_w - px.X(230), px.Y(42), ui::pixel_counter_font());
    lv_obj_set_width(p, px.X(205)); // "100%" must fit on one line
    lv_obj_set_style_text_align(p, LV_TEXT_ALIGN_RIGHT, 0);
    const int progress_w = panel_w - px.X(60), progress_h = std::max(3, px.Y(3));
    px.rect(reading, px.X(30), px.Y(110) + progress_h / 2, progress_w, 1, true);
    if (!recent.empty() && std::atoi(percent.c_str()) > 0) {
        px.rect(reading, px.X(30), px.Y(110), progress_w * LV_CLAMP(0, std::atoi(percent.c_str()), 100) / 100,
                progress_h, true);
    }
    auto open_recent = [recent] {
        if (recent.empty()) {
            ui::push(make_library());
        } else {
            ui::push(make_reader(recent));
        }
    };
    ui::on_click(reading, open_recent);
    ui::on_click(px.tab(reading, ui::tr(Str::Recent), false), open_recent);

    lv_obj_t *tasks = px.card(px.X(64), px.Y(658), panel_w, px.Y(144));
    const Str captions[] = {Str::Today, Str::Done, Str::Pending};
    const auto list = load_tasks();
    int done = 0;
    for (const auto &t : list) {
        done += t.done ? 1 : 0;
    }
    const int counts[] = {static_cast<int>(list.size()), done, static_cast<int>(list.size()) - done};
    for (int i = 0; i < 3; ++i) {
        lv_obj_t *g = ui::box(tasks);
        lv_obj_set_pos(g, px.X(30) + i * px.X(225), px.Y(48));
        lv_obj_set_size(g, px.X(210), px.Y(65));
        lv_obj_set_flex_flow(g, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(g, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(g, px.X(10), 0);
        ui::label(g, ui::tr(captions[i]), ui::font(25));
        lv_obj_t *count = ui::label(g, plat::sd_mounted() ? std::to_string(counts[i]) : std::string("--"),
                                     ui::pixel_counter_font());
        lv_obj_set_style_border_side(count, LV_BORDER_SIDE_BOTTOM, 0);
        lv_obj_set_style_border_width(count, 1, 0);
        lv_obj_set_style_border_color(count, lv_color_black(), 0);
    }
    ui::on_click(tasks, [] { open_app(TASKS); });
    ui::on_click(px.tab(tasks, ui::tr(Str::TodoTitle), false), [] { open_app(TASKS); });

    const int edge = px.X(160);
    const int columns[] = {64, 334, 605};
    const int row_step = edge + (px.Y(251) - edge) * 2 / 3;
    for (int i = 0; i < PER_PAGE && page * PER_PAGE + i < APP_COUNT; ++i) {
        const App &app = *SLASH_APPS[page * PER_PAGE + i];
        lv_obj_t *c = px.card(px.X(columns[i % 3]), px.Y(882) + (i / 3) * row_step, edge, edge);
        lv_obj_t *img = ui::icon(c, app.pixel_icon);
        const int icon_edge = px.X(100);
        lv_obj_set_size(img, icon_edge, icon_edge);
        lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CONTAIN);
        lv_image_set_antialias(img, false);
        lv_obj_align(img, LV_ALIGN_CENTER, 0, -px.Y(6));
        ui::on_click(c, [&app] { open_app(app); });
        ui::on_click(px.tab(c, ui::tr(app.pixel_name), true), [&app] { open_app(app); });
    }
}

// --- screen -----------------------------------------------------------------------------------------------------

constexpr int MAX_TRIES = 3;

// Tries of one kind of request within a day: a failed try waits 30, then 60 minutes; after the third the
// next try is on the next day (each try switches Wi-Fi on). These survive leaving Home.
struct Tries {
    uint32_t last_ms = 0;
    int count = 0;
    int day = -1;

    bool waiting(int today)
    {
        if (day != today) {
            day = today;
            count = 0;
        }
        if (count == 0) {
            return false;
        }
        // With the clock unset (today < 0) the day never changes: keep trying every 2 hours instead.
        if (count >= MAX_TRIES && today >= 0) {
            return true;
        }
        return plat::millis() - last_ms < (30U * 60 * 1000) << (std::min(count, MAX_TRIES) - 1);
    }
    void started()
    {
        last_ms = plat::millis();
        ++count;
    }
};

class Home : public ui::Screen {
public:
    int page = 0;

    void build(lv_obj_t *root) override
    {
        const int status_h = ui::status_bar(root) - ui::INSET;
        battery_known_ = plat::battery_get().percent >= 0;
        std::tm now{};
        const bool valid = plat::time_get(now);
        minute_ = valid ? now.tm_hour * 60 + now.tm_min : -1;
        request_weather(now, valid);

        lv_obj_t *area = ui::box(root);
        lv_obj_set_pos(area, ui::INSET, ui::INSET);
        lv_obj_set_size(area, W, H);
        lv_obj_move_to_index(area, 0); // below the status bar widgets

        const Theme theme = ui::settings().theme;
        if (theme == Theme::Pixel) {
            pixel_home(area, page, status_h, now, valid);
        } else if (theme == Theme::Slash) {
            hero_slash(area, status_h, now, valid);
            slash_cards(area, page, status_h);
        } else {
            hero_classic(area, status_h, now, valid);
            classic_cards(area, page, theme);
        }
        dots(area, page);
    }

    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.type != plat::KeyType::Short) {
            return false;
        }
        int delta = 0;
        if (ev.key == plat::Key::Next || ev.key == plat::Key::VolDown) {
            delta = 1;
        } else if (ev.key == plat::Key::Prev || ev.key == plat::Key::VolUp) {
            delta = -1;
        }
        if (delta != 0) {
            page = (page + delta + PAGES) % PAGES; // the stock pages wrap around
            ui::redraw();
        }
        return delta != 0; // Prev on Home turns the page, never "back"
    }

    void on_second() override
    {
        std::tm now{};
        std::string geo, meteo;
        if (plat::web_fetch_take(geo, meteo) && plat::time_get(now)) {
            const std::string record = weather::make_record(day_key(now), now.tm_hour * 60 + now.tm_min, geo, meteo);
            if (!record.empty()) {
                plat::pref_set("weather", record);
                weather_tries_.count = 0; // failures count again from here
                ui::redraw();
            }
        }
        const bool battery_arrived = !battery_known_ && plat::battery_get().percent >= 0;
        if (!ui::dialog_open() &&
                (battery_arrived || (plat::time_get(now) && now.tm_hour * 60 + now.tm_min != minute_))) {
            ui::redraw(); // once a minute; unchanged pixels cause no refresh
        }
    }

private:

    // When today's record is older than the chosen hours (or missing); after a failure again later (Tries).
    // Needs a saved Wi-Fi network. Records of older firmware have no time and are fetched again.
    void request_weather(const std::tm &now, bool valid)
    {
        const weather::Today today = weather_today(now, valid);
        const int minute = now.tm_hour * 60 + now.tm_min;
        const bool fresh = today.valid && today.minute >= 0 && today.minute <= minute &&
                           minute - today.minute < ui::settings().weather_hours * 60;
        if (!ui::settings().weather || !valid || fresh || weather_tries_.waiting(now.tm_yday)) {
            request_clock(now, valid);
            return;
        }
        if (plat::web_fetch_start(weather::GEO_URL, weather::forecast_url, ui::settings().net_time)) {
            weather_tries_.started();
            clock_day_ = ui::settings().net_time ? now.tm_yday : clock_day_; // the weather request sets the clock
        }
    }

    // Network time without the weather: once a day (and at boot, when the clock may be unset),
    // after a failure again later (Tries).
    void request_clock(const std::tm &now, bool valid)
    {
        if (plat::clock_sync_status() == plat::ClockSync::Failed) {
            clock_day_ = -1; // try again after the wait below
        }
        if (!ui::settings().net_time || (valid && clock_day_ == now.tm_yday) ||
                clock_tries_.waiting(valid ? now.tm_yday : -1)) {
            return;
        }
        if (plat::clock_sync_start()) {
            clock_tries_.started();
            clock_day_ = valid ? now.tm_yday : -1;
        }
    }

    static inline Tries weather_tries_;
    static inline Tries clock_tries_;
    static inline int clock_day_ = -1;
    int minute_ = -1;
    bool battery_known_ = false;
};

} // namespace

std::unique_ptr<ui::Screen> make_home() { return std::make_unique<Home>(); }

void home_first_page(ui::Screen &home) { static_cast<Home &>(home).page = 0; }

// A small drawing of Home in one style for the style choice in Settings: the clock, then the cards as each style
// draws them (icons as dots, no names). `p` is a w x h box; a frame of up to 4 px may lie over its edge.
void home_preview(lv_obj_t *p, Theme theme, int w, int h)
{
    const int pad = 9, iw = w - 2 * pad;
    const auto dot = [](lv_obj_t *parent, int size, bool white) {
        lv_obj_t *d = ui::fill(parent, 0, 0, size, size, !white);
        lv_obj_set_style_radius(d, 3, 0);
        return d;
    };
    const auto centered_text = [&](const char *value, int y) {
        lv_obj_t *t = ui::label(p, value, ui::font(25));
        lv_obj_set_width(t, w);
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_y(t, y);
        return t;
    };
    if (theme == Theme::Pixel) {
        // Clock, the two wide panels (recent book, tasks), then square cards; all with a hard shadow.
        centered_text("12:45", pad - 2);
        const auto shadow_card = [&](int x, int y, int cw, int ch) {
            ui::fill(p, x + 3, y + 3, cw, ch, true);
            lv_obj_t *c = ui::fill(p, x, y, cw, ch, false);
            lv_obj_set_style_border_width(c, 1, 0);
            lv_obj_set_style_border_color(c, lv_color_black(), 0);
            return c;
        };
        const int panel_h = 18;
        int y = pad + 32;
        for (int i = 0; i < 2; ++i) {
            lv_obj_t *panel = shadow_card(pad, y, iw - 3, panel_h);
            ui::fill(panel, 8, panel_h / 2 - 1, (iw - 3) / 2, 2, true);
            y += panel_h + 8;
        }
        const int gap = 7, edge = (iw - 3 - 2 * gap) / 3;
        for (int i = 0; i < 6; ++i) {
            lv_obj_t *c = shadow_card(pad + (i % 3) * (edge + gap), y + 2 + (i / 3) * (edge + gap), edge, edge);
            lv_obj_center(dot(c, edge / 2, false));
        }
        return;
    }
    if (theme == Theme::Slash) {
        // Hour over minute on the left with the stroke between; date and rule on the right.
        lv_obj_t *hour = ui::label(p, "12", ui::font(30, ui::Face::Bold));
        lv_obj_set_pos(hour, pad, pad - 4);
        lv_obj_t *minute = ui::label(p, "45", ui::font(30, ui::Face::Bold));
        lv_obj_set_pos(minute, pad + 14, pad + 32);
        ui::fill(p, w - pad - 26, pad + 32, 26, 3, true);
        ui::fill(p, w - pad - 34, pad + 42, 34, 2, true);
        const int top = pad + 76, gap = 4, slant = 7, rows = 3;
        const int row_h = (h - pad - top - gap * (rows - 1)) / rows;
        const int cell_w = (iw + slant - gap) / 2;
        for (int i = 0; i < 6; ++i) {
            const int r = i / 2, col = i % 2;
            const bool left = col == 0, black = ((r + col) % 2) == 0;
            lv_obj_t *cell = ui::box(p);
            lv_obj_set_size(cell, cell_w, row_h);
            lv_obj_set_pos(cell, left ? pad : pad + cell_w - slant + gap, top + r * (row_h + gap));
            lv_obj_add_event_cb(cell, slash_mini_cb, LV_EVENT_DRAW_MAIN,
                                reinterpret_cast<void *>(static_cast<intptr_t>((left ? 1 : 0) | (black ? 2 : 0))));
            lv_obj_t *d = dot(cell, 10, black);
            lv_obj_align(d, left ? LV_ALIGN_LEFT_MID : LV_ALIGN_RIGHT_MID, left ? 8 : -8, 0);
        }
        return;
    }
    // White, Gray, Border: the clock and date in the middle, then two rows of three cards.
    centered_text("12:45", pad + 6);
    ui::fill(p, w / 2 - 22, pad + 46, 44, 3, true);
    const int gap = 7, cw = (iw - 2 * gap) / 3, ch = 36;
    const int top = h - pad - 2 * ch - gap;
    for (int i = 0; i < 6; ++i) {
        lv_obj_t *card = ui::box(p);
        lv_obj_set_size(card, cw, ch);
        lv_obj_set_pos(card, pad + (i % 3) * (cw + gap), top + (i / 3) * (ch + gap));
        lv_obj_set_style_radius(card, 6, 0);
        if (theme == Theme::Gray) {
            lv_obj_set_style_bg_image_src(card, gray_dither(), 0);
            lv_obj_set_style_bg_image_tiled(card, true, 0);
            lv_obj_set_style_clip_corner(card, true, 0);
        } else if (theme == Theme::Border) {
            lv_obj_set_style_border_width(card, 2, 0);
            lv_obj_set_style_border_color(card, lv_color_black(), 0);
        }
        lv_obj_t *d = dot(card, 12, false);
        lv_obj_align(d, LV_ALIGN_TOP_MID, 0, 6);
        ui::fill(card, cw / 2 - 9, ch - 10, 18, 2, true); // the name
    }
}

// The stock classic standby (standby_classic.cc): date and weather, then the bubble and the cat at the bottom.
// Up to four unfinished tasks sit between them. A chosen wallpaper replaces the whole page.
void build_standby(lv_obj_t *root)
{
    const std::string wallpaper = standby_picture();
    if (!wallpaper.empty() && plat::sd_mounted()) {
        int gw = 0, gh = 0; // decoded when it was chosen; fitted to the screen, a small one enlarged
        std::vector<uint8_t> pixels = cached_picture(wallpaper, plat::SCREEN_W, plat::SCREEN_H, true, gw, gh);
        if (!pixels.empty()) {
            lv_obj_center(ui::picture(root, std::move(pixels), gw, gh));
            return;
        }
    }
    std::tm now{};
    const bool valid = plat::time_get(now);
    lv_obj_t *center = ui::box(root);
    lv_obj_set_size(center, W - 2 * SX(28), H - SY(12));
    lv_obj_set_pos(center, ui::INSET + SX(28), ui::INSET + SY(12));
    lv_obj_set_flex_flow(center, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(center, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_add_flag(center, LV_OBJ_FLAG_OVERFLOW_VISIBLE);
    lv_obj_t *spacer = ui::box(center);
    lv_obj_set_width(spacer, W - 2 * SX(28));
    lv_obj_set_flex_grow(spacer, 1);

    lv_obj_t *meta = group(center, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(meta, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(meta, SX(16), 0);
    lv_obj_set_style_margin_bottom(meta, SY(48), 0);
    lv_obj_t *date_row = group(meta, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(date_row, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(date_row, SX(12), 0);
    lv_obj_t *calendar = ui::icon(date_row, &icon_calendar);
    lv_obj_set_size(calendar, SX(62), SY(59));
    lv_image_set_inner_align(calendar, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_t *date_col = group(date_row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(date_col, 4, 0);
    char date[24] = "--/--";
    if (valid) {
        std::snprintf(date, sizeof(date), "%02u/%02u", static_cast<unsigned>(now.tm_mon + 1) % 13,
                      static_cast<unsigned>(now.tm_mday) % 32);
    }
    ui::label(date_col, date, ui::font(30));
    ui::label(date_col, valid ? weekday(now.tm_wday) : "", ui::font(30));
    lv_obj_t *split = ui::box(meta);
    lv_obj_set_size(split, SX(2), SX(70));
    lv_obj_set_style_bg_color(split, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(split, LV_OPA_COVER, 0);
    const weather::Today today = weather_today(now, valid);
    lv_obj_t *weather_row = group(meta, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(weather_row, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(weather_row, SX(12), 0);
    lv_obj_t *img = ui::icon(weather_row, weather_icon(today.icon));
    lv_obj_set_size(img, SX(70), SX(70));
    lv_image_set_inner_align(img, LV_IMAGE_ALIGN_CONTAIN);
    lv_obj_t *info = group(weather_row, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_style_pad_row(info, 4, 0);
    limited(ui::label(info, today.text, ui::font(30)), 230);
    ui::label(info, today.valid ? std::to_string(today.temp) + "°C" : std::string("--°C"), ui::font(30));

    int shown = 0;
    lv_obj_t *todo = nullptr;
    for (const Task &task : load_tasks()) {
        if (task.done || shown == 4) {
            continue;
        }
        if (todo == nullptr) {
            todo = group(center, LV_FLEX_FLOW_COLUMN);
            lv_obj_set_width(todo, W - 2 * SX(28));
            lv_obj_set_style_pad_row(todo, SY(10), 0);
            lv_obj_set_style_margin_bottom(todo, SY(32), 0);
        }
        lv_obj_t *line = group(todo, LV_FLEX_FLOW_ROW);
        lv_obj_set_flex_align(line, LV_FLEX_ALIGN_START, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
        lv_obj_set_style_pad_column(line, 16, 0);
        lv_obj_t *mark = ui::box(line);
        lv_obj_set_size(mark, 22, 22);
        lv_obj_set_style_border_width(mark, 3, 0);
        lv_obj_set_style_border_color(mark, lv_color_black(), 0);
        ui::fit(ui::label(line, task.text, ui::font(30)), W - 2 * SX(28) - 40, ui::font(30));
        ++shown;
    }

    lv_obj_t *hero = group(center, LV_FLEX_FLOW_COLUMN);
    lv_obj_set_flex_align(hero, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_row(hero, SY(4), 0);
    lv_obj_t *bubble = lv_image_create(hero);
    lv_image_set_src(bubble, &icon_standby_bubble);
    ui::icon(hero, &icon_standby_cat);
}

std::string file_title(const std::string &path)
{
    const size_t slash = path.find_last_of('/');
    std::string name = path.substr(slash == std::string::npos ? 0 : slash + 1);
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && dot > 0) {
        name.resize(dot);
    }
    return name;
}

} // namespace screens
