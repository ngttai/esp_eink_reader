// Library, ported from the stock v2.0.83 book screens (MIT): the reading home (book_home.cc) and the bookshelf
// with its cover and list views (book_bookshelf.cc, book_shelf_list.cc, cover/book_cover_style.cc).
// EPUB cover pictures, folders and multi-delete (long press) included.
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <unistd.h>
#include <ctime>
#include <sys/stat.h>

#include "books.hpp"
#include "history.hpp"
#include "cover.hpp"
#include "ui/image.hpp"
#include "screens/screens.hpp"

namespace screens {
namespace {

using ui::Str;
constexpr int SX(int n) { return ui::stock_x(n); }
constexpr int SY(int n) { return ui::stock_y(n); }
constexpr int PAD = SX(16);
constexpr int W = ui::CONTENT_W - 2 * PAD;
constexpr int GAP = SX(16);
constexpr int FRAME = 4;  // cover outline
constexpr int SHELF_COLS = 3;
constexpr int SHELF_ROWS = 3;
constexpr int FOOTER_H = SY(36);

const lv_font_t *ui30() { return ui::font(30); }
const lv_font_t *bold30() { return ui::font(30, ui::Face::Bold); }
int line_h(const lv_font_t *f) { return lv_font_get_line_height(f); }

lv_obj_t *rounded(lv_obj_t *parent, int x, int y, int w, int h, bool black, int radius)
{
    lv_obj_t *o = ui::fill(parent, x, y, w, h, black);
    lv_obj_set_style_radius(o, radius, 0);
    return o;
}

// One line, cut with dots, centred in `width`.
lv_obj_t *line_label(lv_obj_t *parent, const std::string &text, const lv_font_t *f, int x, int y, int width,
                     lv_text_align_t align = LV_TEXT_ALIGN_CENTER, bool white = false)
{
    lv_obj_t *l = ui::label(parent, text, f, white);
    lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(l, width, line_h(f));
    lv_obj_set_pos(l, x, y);
    lv_obj_set_style_text_align(l, align, 0);
    return l;
}

const char *format_of(const std::string &path)
{
    const size_t n = path.size();
    return (n > 5 && (path[n - 1] == 'b' || path[n - 1] == 'B')) ? "EPUB" : "TXT";
}

// Book cover: square left corners, rounded right corners, a spine line, the format as the picture.
void cover_draw_cb(lv_event_t *e)
{
    lv_obj_t *obj = static_cast<lv_obj_t *>(lv_event_get_target(e));
    lv_layer_t *layer = lv_event_get_layer(e);
    lv_area_t box;
    lv_obj_get_coords(obj, &box);
    const int w = lv_area_get_width(&box), h = lv_area_get_height(&box);
    const int r = std::min(std::max(10, w / 6), std::min(w, h) / 2 - 2);
    lv_draw_rect_dsc_t ink;
    lv_draw_rect_dsc_init(&ink);
    ink.bg_color = lv_color_black();
    ink.bg_opa = LV_OPA_COVER;
    auto fill = [&](int x1, int y1, int x2, int y2) {
        const lv_area_t a = {x1, y1, x2, y2};
        lv_draw_rect(layer, &ink, &a);
    };
    const int cx = box.x2 - r;
    fill(box.x1, box.y1, box.x1 + FRAME - 1, box.y2);
    fill(box.x1, box.y1, cx, box.y1 + FRAME - 1);
    fill(box.x1, box.y2 - FRAME + 1, cx, box.y2);
    fill(box.x2 - FRAME + 1, box.y1 + r, box.x2, box.y2 - r);
    const int inner = std::max(0, r - FRAME);
    for (int dy = 0; dy <= r; ++dy) {
        const int outer_x = static_cast<int>(std::sqrt(static_cast<float>(r * r - dy * dy)));
        const int inner_x = dy < inner ? static_cast<int>(std::sqrt(static_cast<float>(inner * inner - dy * dy))) + 1 : 0;
        const int first = std::min(outer_x, inner_x);
        fill(cx + first, box.y1 + r - dy, cx + outer_x, box.y1 + r - dy);
        fill(cx + first, box.y2 - r + dy, cx + outer_x, box.y2 - r + dy);
    }
    fill(box.x1 + SX(6) + FRAME, box.y1 + FRAME, box.x1 + SX(6) + FRAME + 1, box.y2 - FRAME);
}

lv_obj_t *cover(lv_obj_t *parent, int x, int y, int w, int h, const std::string &label)
{
    lv_obj_t *c = ui::box(parent);
    lv_obj_set_pos(c, x, y);
    lv_obj_set_size(c, w, h);
    lv_obj_add_event_cb(c, cover_draw_cb, LV_EVENT_DRAW_MAIN, nullptr);
    lv_obj_t *l = ui::label(c, label, ui30());
    lv_obj_set_width(l, w - SX(30));
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(l, LV_ALIGN_CENTER, SX(4), 0);
    return c;
}

// Two lines of title on the front of the shelf.
int shelf_front() { return 2 * line_h(ui::font(25)) + 6; }

// EPUB cover pictures shrunk to the cell, kept while running (empty = no picture).
const images::Gray &thumbnail(const std::string &path, int w, int h)
{
    static std::map<std::string, images::Gray> cache;
    const std::string key = path + "@" + std::to_string(w);
    auto it = cache.find(key);
    if (it == cache.end()) {
        if (cache.size() > 60) {
            cache.clear();
        }
        std::string bytes;
        images::Gray gray;
        if (std::string(format_of(path)) == "EPUB" && books::epub_cover(path, bytes)) {
            gray = images::decode(bytes, w, h);
        }
        it = cache.emplace(key, std::move(gray)).first;
    }
    return it->second;
}

lv_obj_t *book_cover(lv_obj_t *parent, int x, int y, int w, int h, const std::string &path)
{
    // Inside the outline, clear of the rounded right corners.
    const int inset = FRAME + std::max(10, w / 6) * 3 / 10;
    const images::Gray &gray = thumbnail(path, w - 2 * inset, h - 2 * inset);
    lv_obj_t *c = cover(parent, x, y, w, h, gray.empty() ? format_of(path) : "");
    if (!gray.empty()) {
        lv_obj_center(ui::picture(c, gray.pixels, gray.w, gray.h));
    }
    return c;
}

// The gray shelf a row of covers stands on.
const lv_image_dsc_t *shelf_base()
{
    static std::vector<uint8_t> pixels;
    static lv_image_dsc_t image{};
    if (pixels.empty()) {
        const int depth = SX(12), top = SY(18), front = shelf_front(), height = top + front;
        pixels.assign(static_cast<size_t>(W) * height, 255);
        for (int y = 0; y < height; ++y) {
            const int shift = y < top ? depth * (top - 1 - y) / std::max(1, top - 1) : 0;
            const int bottom = height - top;
            const int end_shift = y >= bottom ? depth * (y - bottom) / std::max(1, top - 1) : 0;
            const int left = y < top ? shift : 0;
            const int face_right = W - depth - 1 + shift;
            for (int x = left; x < W - end_shift; ++x) {
                // Stock values are 85 / 119; the panel shows them washed out, so two and three gray levels darker.
                pixels[static_cast<size_t>(y) * W + x] = x > face_right ? 0 : (y < top ? 34 : 68);
            }
        }
        image.header.magic = LV_IMAGE_HEADER_MAGIC;
        image.header.cf = LV_COLOR_FORMAT_L8;
        image.header.w = W;
        image.header.h = height;
        image.header.stride = W;
        image.data_size = pixels.size();
        image.data = pixels.data();
    }
    return &image;
}

const lv_image_dsc_t *empty_day_texture()
{
    static const uint8_t pixels[] = {0, 255, 255, 255, 255, 255, 0, 255, 255, 255, 255, 255};
    static lv_image_dsc_t image{};
    if (image.data == nullptr) {
        image.header.magic = LV_IMAGE_HEADER_MAGIC;
        image.header.cf = LV_COLOR_FORMAT_L8;
        image.header.w = 4;
        image.header.h = 3;
        image.header.stride = 4;
        image.data_size = sizeof(pixels);
        image.data = pixels;
    }
    return &image;
}

int32_t today_number()
{
    std::tm now{};
    if (!plat::time_get(now)) {
        return 0;
    }
    std::tm day = now;
    day.tm_hour = 12;
    day.tm_min = 0;
    day.tm_sec = 0;
    return static_cast<int32_t>(std::mktime(&day) / 86400);
}

// One way to write a reading time everywhere on the page: "<1 min", "42 min", "1.5 h" ("phút", "giờ").
std::string duration_text(uint32_t seconds)
{
    char text[32];
    const unsigned minutes = (seconds + 30) / 60;
    if (minutes >= 60) { // 59.5 min and up: as hours, never "60 min"
        std::snprintf(text, sizeof(text), "%.1f %s", seconds / 3600.0, ui::tr(Str::HoursUnit));
    } else if (seconds > 0 && minutes == 0) {
        std::snprintf(text, sizeof(text), "<1 %s", ui::tr(Str::Minutes));
    } else {
        std::snprintf(text, sizeof(text), "%u %s", minutes, ui::tr(Str::Minutes));
    }
    return text;
}

class Library : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        const int status_h = ui::status_bar(root) - ui::INSET;
        lv_obj_t *body = ui::box(root);
        lv_obj_set_pos(body, ui::INSET + PAD, ui::INSET + status_h);
        lv_obj_set_size(body, W, ui::CONTENT_H - status_h);
        if (!plat::sd_mounted()) {
            message(body, ui::tr(Str::NoCard));
            lv_obj_t *retry = ui::button(body, ui::tr(Str::Retry), [this] {
                loaded_ = false;
                ui::redraw();
            });
            lv_obj_align(retry, LV_ALIGN_CENTER, 0, 100);
            loaded_ = false;
            return;
        }
        if (!loaded_) {
            books_ = books::scan(plat::sd_root());
            loaded_ = true;
        }
        if (view_ == View::Home) {
            reading_home(body);
        } else {
            bookshelf(body);
        }
    }

    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.type != plat::KeyType::Short) {
            return false;
        }
        const bool next = ev.key == plat::Key::Next || ev.key == plat::Key::VolDown;
        const bool prev = ev.key == plat::Key::Prev || ev.key == plat::Key::VolUp;
        if (view_ == View::Home || (!next && !prev)) {
            return false; // Prev: back (stock default)
        }
        if (next) {
            turn(1);
        } else if (prev) {
            if (page_ == 0 && selecting_) {
                stop_selecting();
            } else if (page_ == 0 && !folder_.empty()) {
                const std::string parent = folder_.substr(0, folder_.find_last_of('/'));
                const auto roots = books::roots(plat::sd_root());
                folder_ = std::find(roots.begin(), roots.end(), parent) != roots.end() ? std::string() : parent;
                ui::redraw_screen();
            } else if (page_ == 0) {
                view_ = View::Home;
                ui::redraw_screen();
            } else {
                turn(-1);
            }
        }
        return true;
    }

    // Prev/Next held: 10 shelf pages a second, as the stock bookshelf.
    bool on_repeat(int dir) override
    {
        if (view_ != View::Shelf) {
            return false;
        }
        turn(dir * 10);
        return dir < 0 ? page_ > 0 : page_ < pages() - 1;
    }

    void on_storage_lost() override
    {
        loaded_ = false;
        ui::redraw();
    }

private:
    enum class View { Home, Shelf };

    void open(const std::string &path) { ui::push(make_reader(path)); }

    void message(lv_obj_t *body, const char *text)
    {
        lv_obj_t *l = ui::label(body, text, ui30());
        lv_obj_set_width(l, W);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_align(l, LV_ALIGN_CENTER, 0, -40);
    }

    // --- reading home -------------------------------------------------------------------------------------------

    void reading_home(lv_obj_t *body)
    {
        std::vector<books::Recent> recent = books::recent_from(plat::pref_get("recent", ""));
        recent.erase(std::remove_if(recent.begin(), recent.end(), [this](const books::Recent &r) {
            return std::none_of(books_.begin(), books_.end(), [&r](const books::Entry &b) { return b.path == r.path; });
        }), recent.end());
        const books::ReadingTime time = books::time_from(plat::pref_get("reading", ""));
        const int dash_h = SY(164);
        const int card_w = W * 49 / 100, chart_w = W - GAP - card_w;
        const int pad = SX(20), inner = card_w - 2 * pad;
        const int y0 = PAD / 2;

        // Black "continue reading" card.
        lv_obj_t *card = rounded(body, 0, y0, card_w, dash_h, true, SX(14));
        char progress[64];
        if (recent.empty()) {
            std::snprintf(progress, sizeof(progress), "%s", ui::tr(Str::NoContinue));
        } else {
            std::snprintf(progress, sizeof(progress), "%s %d%%", ui::tr(Str::ReadPercent), recent[0].percent);
        }
        lv_obj_t *state = ui::label(card, progress, ui30(), true);
        lv_obj_set_width(state, inner);
        lv_obj_set_pos(state, pad, pad / 2);
        const int bar_h = SY(16), thumb = SX(30), bar_y = pad / 2 + line_h(ui30()) + SY(8);
        const int pct = recent.empty() ? 0 : LV_CLAMP(0, recent[0].percent, 100);
        lv_obj_t *track = rounded(card, pad, bar_y + (thumb - bar_h) / 2, inner, bar_h, false, bar_h / 2);
        if (pct > 0) {
            const int fg = LV_CLAMP(bar_h - 4, (inner - 4) * pct / 100, inner - 4);
            rounded(track, 2, 2, fg, bar_h - 4, true, (bar_h - 4) / 2);
        }
        lv_obj_t *knob = rounded(card, pad + (inner - thumb) * pct / 100, bar_y, thumb, thumb, false, thumb / 2);
        lv_obj_set_style_border_width(knob, 2, 0);
        lv_obj_set_style_border_color(knob, lv_color_black(), 0);
        const int btn_h = SY(52);
        lv_obj_t *go = rounded(card, pad, dash_h - btn_h - pad / 2, inner, btn_h, false, 8);
        lv_obj_t *go_text = ui::label(go, ui::tr(Str::ContinueReading), ui30());
        lv_obj_center(go_text);
        if (!recent.empty()) {
            const std::string path = recent[0].path;
            ui::on_click(go, [this, path] { open(path); });
        }

        // Week chart.
        lv_obj_t *week = ui::box(body);
        lv_obj_set_pos(week, card_w + GAP, y0);
        lv_obj_set_size(week, chart_w, dash_h);
        const bool this_week = time.week == books::monday_of(today_number());
        uint32_t week_total = 0;
        for (uint32_t s : time.days) {
            week_total += this_week ? s : 0;
        }
        line_label(week, std::string(ui::tr(Str::ThisWeek)) + "  " + duration_text(week_total), ui30(), 0, 0, chart_w);
        const int day_w = chart_w / 7, label_h = line_h(ui::font(25));
        // Bars against the week's longest day, so a few minutes still show; a read day is always taller
        // than the dotted mark of a day without reading.
        uint32_t longest = 0;
        for (uint32_t s : time.days) {
            longest = std::max(longest, this_week ? s : 0U);
        }
        for (int i = 0; i < 7; ++i) {
            const uint32_t seconds = this_week ? time.days[static_cast<size_t>(i)] : 0;
            const int h = seconds ? SY(24) + static_cast<int>(static_cast<uint64_t>(seconds) * (SY(66) - SY(24)) / longest)
                                  : SY(16);
            const int bw = SX(16);
            lv_obj_t *bar = ui::box(week);
            lv_obj_set_pos(bar, i * day_w + (day_w - bw) / 2, dash_h - label_h - 4 - h);
            lv_obj_set_size(bar, bw, h);
            if (seconds) {
                lv_obj_set_style_bg_color(bar, lv_color_black(), 0);
                lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
            } else {
                lv_obj_set_style_bg_image_src(bar, empty_day_texture(), 0);
                lv_obj_set_style_bg_image_tiled(bar, true, 0);
            }
            const Str day = static_cast<Str>(static_cast<int>(Str::WdaySun) + (i + 1) % 7);
            // English names are cut to two letters (Mo Tu We ...): three do not fit a seventh of the card.
            const std::string name = ui::settings().lang == ui::Lang::En ? std::string(ui::tr(day)).substr(0, 2)
                                                                         : std::string(ui::tr(day));
            line_label(week, name, ui::font(25), i * day_w, dash_h - label_h, day_w);
        }

        // Three figures.
        int y = y0 + dash_h + SY(34);
        const int col_w = W / 3, block_h = line_h(bold30()) + SY(8) + line_h(ui::font(25));
        const struct {
            std::string value;
            const char *name;
        } figures[] = {
            {duration_text(week_total), ui::tr(Str::ThisWeek)},
            {duration_text(time.total), ui::tr(Str::TotalTime)},
            {std::to_string(time.finished.size()), ui::tr(Str::Finished)},
        };
        for (int i = 0; i < 3; ++i) {
            line_label(body, figures[i].value, bold30(), i * col_w, y, col_w);
            // One size for all three captions: keep the texts short enough for a column.
            line_label(body, figures[i].name, ui::font(25), i * col_w + 4, y + line_h(bold30()) + SY(8), col_w - 8);
            if (i > 0) {
                ui::fill(body, i * col_w - 1, y, 2, block_h);
            }
        }
        y += block_h + SY(24);

        // Two recent covers.
        line_label(body, ui::tr(Str::Recent), ui30(), 0, y, W, LV_TEXT_ALIGN_LEFT);
        y += SY(34) + 8;
        const int cell_w = (W - GAP) / 2;
        const int button_h = SY(78), button_y = ui::CONTENT_H - (body_top() + button_h + PAD);
        const int cover_h = std::max(SY(100), std::min(cell_w * 7 / 5,
                                     button_y - y - SY(8) - 2 * line_h(ui::font(25)) - SY(8)));
        for (int k = 0; k < 2; ++k) {
            const int x = k * (cell_w + GAP);
            if (k < static_cast<int>(recent.size())) {
                const std::string path = recent[static_cast<size_t>(k)].path;
                lv_obj_t *c = book_cover(body, x, y, cell_w, cover_h, path);
                ui::on_click(c, [this, path] { open(path); });
                lv_obj_t *title = ui::label(body, file_title(path), ui::font(25));
                lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_set_pos(title, x, y + cover_h + SY(8));
                ui::fit(title, cell_w, ui::font(25));
            } else {
                cover(body, x, y, cell_w, cover_h, ui::tr(Str::NoRecent));
            }
        }

        lv_obj_t *shelf = rounded(body, 0, button_y, W, button_h, true, SX(8));
        lv_obj_t *l = ui::label(shelf, std::string(ui::tr(Str::MyShelf)) + "  >", ui30(), true);
        lv_obj_center(l);
        ui::on_click(shelf, [this] {
            view_ = View::Shelf;
            page_ = 0;
            ui::redraw_screen();
        });
    }

    int body_top() const { return 66; }

    // --- bookshelf ----------------------------------------------------------------------------------------------

    bool list_view() const { return plat::pref_get("shelf_view", "cover") == "list"; }

    int list_rows(int list_h) const { return std::max(1, list_h / SY(52)); }

    void bookshelf(lv_obj_t *body)
    {
        const int body_h = lv_obj_get_style_height(body, LV_PART_MAIN);
        // Title on the left, cover | list switch on the right.
        line_label(body, folder_.empty() ? std::string(ui::tr(Str::MyShelf)) : folder_.substr(folder_.find_last_of('/') + 1), bold30(), 0, PAD / 2 + 8, W - 2 * SX(94) - 12, LV_TEXT_ALIGN_LEFT);
        const int bw = SX(94), bh = SY(32), toggle_y = PAD / 2 + (SY(40) - SY(34)) / 2;
        lv_obj_t *toggle = ui::box(body);
        lv_obj_set_pos(toggle, W - 2 * bw - 4, toggle_y);
        lv_obj_set_size(toggle, 2 * bw + 4, SY(34) + 4);
        lv_obj_set_style_border_width(toggle, 2, 0);
        lv_obj_set_style_border_color(toggle, lv_color_black(), 0);
        lv_obj_set_style_radius(toggle, 4, 0);
        const bool list = list_view();
        for (int i = 0; i < 2; ++i) {
            lv_obj_t *b = ui::box(toggle);
            lv_obj_set_pos(b, i * bw, 0);
            lv_obj_set_size(b, bw, bh);
            const bool on = (i == 1) == list;
            lv_obj_t *l = ui::label(b, ui::tr(i ? Str::ViewList : Str::ViewCover), ui::font(25));
            lv_obj_center(l);
            if (on) {
                ui::fill(b, SX(12), bh - 4, bw - SX(24), 2);
            }
            ui::on_click(b, [this, i] {
                plat::pref_set("shelf_view", i ? "list" : "cover");
                page_ = 0;
                ui::redraw_screen();
            });
        }
        ui::fill(toggle, bw - 1, (bh - 20) / 2, 1, 20);

        const int top = PAD / 2 + SY(40) + SY(8) + 8;
        const int list_h = body_h - top - FOOTER_H - 8;
        per_page_ = list ? list_rows(list_h) : SHELF_COLS * SHELF_ROWS;
        shelf_ = shelf_entries();
        if (shelf_.empty()) {
            message(body, ui::tr(Str::NoBooks));
            return;
        }
        page_ = std::min(page_, pages() - 1);
        const int first = page_ * per_page_;
        const int count = std::min<int>(per_page_, static_cast<int>(shelf_.size()) - first);
        if (list) {
            for (int i = 0; i < count; ++i) {
                list_row(body, top + i * SY(52), shelf_[static_cast<size_t>(first + i)]);
            }
        } else {
            covers(body, top, list_h, first, count);
        }
        if (selecting_) {
            selection_bar(body, body_h);
            return;
        }
        // Page number; its halves turn the page.
        line_label(body, std::to_string(page_ + 1) + "/" + std::to_string(pages()), ui30(), 0,
                   body_h - FOOTER_H, W);
        for (const int dir : {-1, 1}) {
            lv_obj_t *zone = ui::box(body);
            lv_obj_set_pos(zone, dir < 0 ? 0 : W / 2, body_h - FOOTER_H - 8);
            lv_obj_set_size(zone, W / 2, FOOTER_H + 8);
            ui::on_click(zone, [this, dir] { turn(dir); });
        }
    }

    std::vector<books::Entry> shelf_entries() const
    {
        if (!folder_.empty()) {
            return books::list(folder_);
        }
        std::vector<books::Entry> all;
        for (const std::string &root : books::roots(plat::sd_root())) {
            for (books::Entry &entry : books::list(root)) {
                all.push_back(std::move(entry));
            }
        }
        return all;
    }

    void bind(lv_obj_t *obj, const books::Entry &entry)
    {
        const std::string path = entry.path;
        const bool folder = entry.folder;
        ui::on_click(obj, [this, path, folder] {
            if (selecting_) {
                if (!folder && !selected_.erase(path)) {
                    selected_.insert(path);
                }
                ui::redraw();
            } else if (folder) {
                folder_ = path;
                page_ = 0;
                ui::redraw_screen();
            } else {
                open(path);
            }
        });
        if (!folder) {
            ui::on_long_press(obj, [this, path] {
                selecting_ = true;
                selected_.insert(path);
                ui::redraw();
            });
        }
    }

    // Multi-delete bar: cancel, select all, delete.
    void selection_bar(lv_obj_t *body, int body_h)
    {
        const int w = (W - 2 * 12) / 3, y = body_h - 66;
        auto add = [&](int i, const std::string &text, std::function<void()> fn) {
            lv_obj_t *b = ui::button(body, text, std::move(fn));
            lv_obj_set_size(b, w, 60);
            lv_obj_set_pos(b, i * (w + 12), y);
        };
        add(0, ui::tr(Str::Cancel), [this] { stop_selecting(); });
        add(1, ui::tr(Str::SelectAll), [this] {
            for (const books::Entry &e : shelf_) {
                if (!e.folder) {
                    selected_.insert(e.path);
                }
            }
            ui::redraw();
        });
        add(2, std::string(ui::tr(Str::Delete)) + " (" + std::to_string(selected_.size()) + ")", [this] {
            if (selected_.empty()) {
                return;
            }
            ui::dialog(ui::tr(Str::DeleteAsk), ui::tr(Str::Delete), [this] {
                for (const std::string &path : selected_) {
                    unlink(path.c_str());
                }
                loaded_ = false;
                stop_selecting();
            }, ui::tr(Str::Cancel));
        });
    }

    void stop_selecting()
    {
        selecting_ = false;
        selected_.clear();
        ui::redraw();
    }

    void covers(lv_obj_t *body, int top, int list_h, int first, int count)
    {
        const int circle = SX(40) / 2;
        const int side = std::max(SX(12), circle);
        const int col_gap = std::max(SX(12), circle + SX(4));
        const int row_gap = SY(16);
        const int cell_w = (W - 2 * side - col_gap * (SHELF_COLS - 1)) / SHELF_COLS;
        const int front = shelf_front();
        const int fit = (list_h - (SHELF_ROWS - 1) * row_gap) / SHELF_ROWS - front - SY(6);
        const int cover_h = std::min(cell_w * 4 / 3, fit);
        const int row_h = cover_h + front + SY(6);
        for (int i = 0; i < count; ++i) {
            const int r = i / SHELF_COLS, c = i % SHELF_COLS;
            const int y = top + r * (row_h + row_gap);
            if (c == 0) {
                lv_obj_t *base = lv_image_create(body);
                lv_image_set_src(base, shelf_base());
                lv_obj_set_pos(base, 0, y + cover_h + SY(6) - SY(18));
            }
            const books::Entry &book = shelf_[static_cast<size_t>(first + i)];
            const int x = side + c * (cell_w + col_gap);
            lv_obj_t *cov = book.folder ? cover(body, x, y, cell_w, cover_h, ui::tr(Str::Folder))
                            : book_cover(body, x, y, cell_w, cover_h, book.path);
            // White title on the gray front of the shelf, as stock.
            if (selected_.count(book.path)) {
                // A black corner badge marks a selected cover.
                ui::fill(cov, cell_w - 52, 10, 38, 38);
                ui::fill(cov, cell_w - 44, 18, 22, 22, false);
                ui::fill(cov, cell_w - 39, 23, 12, 12);
            }
            lv_obj_t *title = ui::label(body, book.folder ? book.name : file_title(book.path), ui::font(25), true);
            lv_obj_set_style_text_align(title, LV_TEXT_ALIGN_CENTER, 0);
            const int title_h = ui::fit(title, cell_w, ui::font(25));
            lv_obj_set_pos(title, x, y + cover_h + SY(6) + (front - title_h) / 2);
            bind(cov, book); // the whole cell opens, as stock
            bind(title, book);
        }
    }

    void list_row(lv_obj_t *body, int y, const books::Entry &book)
    {
        const int h = SY(52);
        lv_obj_t *row = ui::box(body);
        lv_obj_set_pos(row, 0, y);
        lv_obj_set_size(row, W, h);
        // Small book outline.
        lv_obj_t *icon = ui::box(row);
        lv_obj_set_pos(icon, 0, (h - 34) / 2);
        lv_obj_set_size(icon, SX(22), 34);
        lv_obj_set_style_border_width(icon, 2, 0);
        lv_obj_set_style_border_color(icon, lv_color_black(), 0);
        ui::fill(icon, 3, 0, 2, 30);
        struct stat st {};
        char size[24] = "";
        if (stat(book.path.c_str(), &st) == 0) {
            if (st.st_size >= 1024 * 1024) {
                std::snprintf(size, sizeof(size), "%.1f MB", st.st_size / 1048576.0);
            } else {
                std::snprintf(size, sizeof(size), "%u KB", static_cast<unsigned>((st.st_size + 1023) / 1024));
            }
        }
        const int name_x = SX(22) + SX(10), tail_w = 170;
        lv_obj_t *name = ui::label(row, book.name, ui::font(25));
        ui::fit(name, W - name_x - tail_w, ui::font(25));
        lv_obj_align(name, LV_ALIGN_LEFT_MID, name_x, 0);
        line_label(row, selected_.count(book.path) ? std::string("[x]") : (book.folder ? std::string(">") : std::string(size) + "  >"), ui::font(25), W - tail_w, (h - line_h(ui::font(25))) / 2, tail_w,
                   LV_TEXT_ALIGN_RIGHT);
        ui::fill(row, 0, h - 1, W, 1);
        bind(row, book);
    }

    int pages() const { return std::max(1, static_cast<int>((shelf_.size() + per_page_ - 1) / per_page_)); }

    void turn(int delta)
    {
        const int next = LV_CLAMP(0, page_ + delta, pages() - 1);
        if (next != page_) {
            page_ = next;
            ui::redraw();
        }
    }

    std::vector<books::Entry> books_;
    std::vector<books::Entry> shelf_;
    std::string folder_;
    std::set<std::string> selected_;
    bool selecting_ = false;
    bool loaded_ = false;
    View view_ = View::Home;
    int page_ = 0;
    int per_page_ = 9;
};

} // namespace

std::unique_ptr<ui::Screen> make_library() { return std::make_unique<Library>(); }

} // namespace screens
