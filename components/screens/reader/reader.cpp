// Reader. Layout by reader_core, drawing by LVGL labels. The reading menu is ported from the stock v2.0.83 bottom
// sheet (book_settings_sheet.cc): header, body and the tabs Contents | Font | Bookmarks | Settings.
#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "books.hpp"
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "book_sheet_icons.h"
#pragma GCC diagnostic pop
#include "history.hpp"
#include "cover.hpp"
#include "ui/image.hpp"
#include <dirent.h>
#include "reader_core/util.hpp"
#include "screens/screens.hpp"

namespace screens {
namespace {

using ui::Str;

constexpr int TOP = 30;
constexpr int FOOTER = 66;
constexpr int MARGINS[] = {24, 40, 64};
constexpr int SPACING_PCT[] = {110, 130, 155};

class Measurer : public rc::TextMeasurer {
public:
    const lv_font_t *face(uint8_t style) const
    {
        const ui::Settings &s = ui::settings();
        if (style & rc::kStyleBold) {
            return ui::font(s.font_size, ui::Face::Bold);
        }
        if (style & rc::kStyleItalic) {
            return ui::font(s.font_size, ui::Face::Italic);
        }
        if (!s.font_file.empty()) {
            if (const lv_font_t *own = ui::card_font(s.font_file, s.font_size)) {
                return own;
            }
        }
        return ui::font(s.font_size, s.font_family == 0 ? ui::Face::Serif : ui::Face::Sans);
    }
    int measure(const char *text, size_t len, uint8_t style) override
    {
        const lv_font_t *font = face(style);
        int width = 0;
        size_t i = 0;
        while (i < len) {
            uint32_t cp = 0;
            i += rc::utf8Decode(text + i, len - i, cp);
            width += lv_font_get_glyph_width(font, cp, 0);
        }
        return width;
    }
    int lineHeight(rc::ParaKind, uint8_t) override
    {
        return ui::settings().font_size * SPACING_PCT[ui::settings().line_space] / 100;
    }
    uint32_t signature() const override
    {
        const ui::Settings &s = ui::settings();
        uint32_t file = 0;
        for (const char c : s.font_file) {
            file = file * 31 + static_cast<uint8_t>(c);
        }
        return (static_cast<uint32_t>(s.font_size * 1000 + s.line_space * 100 + s.margin * 10 + s.font_family) ^
                (file << 16)) + (static_cast<uint32_t>(ui::screen_w()) << 20);
    }
};

class Reader : public ui::Screen {
public:
    explicit Reader(std::string path) : path_(std::move(path)) {}

    void build(lv_obj_t *root) override
    {
        if (!opened_) {
            open();
            if (rotation() != 0) {
                ui::redraw_screen(); // the book is open now: draw it again turned
                return;
            }
        }
        if (book_ == nullptr) {
            const int top = ui::header(root, file_title(path_));
            lv_obj_t *l = ui::label(root, plat::sd_mounted() ? ui::tr(Str::OpenFailed) : ui::tr(Str::NoCard),
                                    ui::font(32));
            lv_obj_set_width(l, ui::screen_w() - 100);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(l, 50, top + 200);
            return;
        }
        draw_page(root);
        if (mode_ != Mode::Read) {
            draw_sheet(root);
        }
    }

    // As the stock reader (book_vk.cc OnVkKey): Home closes an open sheet, else goes back; with the menu or
    // the font sheet open Prev closes it and Next does nothing; lists turn their pages.
    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.type != plat::KeyType::Short || book_ == nullptr) {
            return false;
        }
        if (ev.key == plat::Key::Home) {
            if (mode_ == Mode::Read) {
                return false;
            }
            set_mode(Mode::Read);
            return true;
        }
        const bool next = ev.key == plat::Key::Next || ev.key == plat::Key::VolDown;
        const bool prev = ev.key == plat::Key::Prev || ev.key == plat::Key::VolUp;
        if (!next && !prev) {
            return false;
        }
        if (mode_ == Mode::Read) {
            turn(next ? 1 : -1);
        } else if (mode_ == Mode::Contents || mode_ == Mode::Marks) {
            list_turn(next ? 1 : -1);
        } else if (prev) {
            set_mode(Mode::Read);
        }
        return true;
    }

    // Prev/Next held: 10 pages (or list pages) a second, as the stock BookPageRepeatStep.
    bool on_repeat(int dir) override
    {
        if (book_ == nullptr) {
            return false;
        }
        if (mode_ == Mode::Contents || mode_ == Mode::Marks) {
            list_turn(dir * 10);
            return dir < 0 ? list_page_ > 0 : list_page_ < list_pages() - 1;
        }
        if (mode_ != Mode::Read) {
            return false; // the stock: no repeat while the settings sheet is open
        }
        shown_seconds_ = 0;
        bool moved = false;
        for (int i = 0; i < 10 && step(dir); ++i) {
            moved = true;
        }
        if (moved) {
            save();
            ui::redraw();
        }
        return moved;
    }

    // A swipe up on the page opens the reading menu.
    bool on_swipe_up() override
    {
        if (book_ == nullptr || mode_ != Mode::Read) {
            return false;
        }
        set_mode(Mode::Menu);
        return true;
    }

    void on_power_off() override { store_time(); }

    ~Reader() override
    {
        store_time();
        plat::motion_stop();
    }

    int rotation() const override { return book_ == nullptr ? 0 : quarter(orient_now()); }

    // Every 50 ms (as the stock orientation timer): the motion sensor drives auto rotation and shake to turn. Only
    // while reading: with the menu or a panel open the sensor is off.
    void on_tick() override
    {
        const ui::Settings &s = ui::settings();
        const bool want = book_ != nullptr && mode_ == Mode::Read && (s.orient == ORIENT_AUTO || s.shake_turn);
        if (want != sensing_) {
            if (want) {
                sensing_ = plat::motion_start();
            } else {
                plat::motion_stop();
                sensing_ = false;
            }
            samples_ = 0;
            candidate_ = -1;
        }
        int x = 0, y = 0, z = 0;
        if (!sensing_ || !plat::motion_read(x, y, z)) {
            samples_ = 0;
            return;
        }
        const uint32_t now = plat::millis();
        if (s.orient == ORIENT_AUTO) {
            // A new orientation must hold for 0.8 s; while it changes, no shake is counted.
            const int o = orient_from(x, y);
            if (o < 0 || o != candidate_) {
                candidate_ = o;
                candidate_ms_ = now;
            }
            if (o >= 0 && o != auto_orient_) {
                samples_ = 0;
                if (now - candidate_ms_ >= 800 && !plat::display_busy() && !ui::dialog_open()) {
                    auto_orient_ = o;
                    ui::keep_awake(); // turning the device is use, as the stock
                    ui::redraw_screen();
                }
                return;
            }
        }
        if (s.shake_turn) {
            shake(x, y, z, now);
        }
    }

    // Count a second as reading while a page is open and the reader was used in the last minute.
    void on_second() override
    {
        if (book_ == nullptr) {
            return;
        }
        const int every = ui::settings().auto_turn;
        if (every > 0 && mode_ == Mode::Read && ++shown_seconds_ >= every) {
            turn(1);
        }
        if (every == 0 && ui::idle_ms() > 60000) {
            return;
        }
        if (++unsaved_seconds_ >= 60) {
            store_time();
        }
    }

    void on_storage_lost() override
    {
        book_.reset();
        ui::redraw();
    }

private:
    static constexpr int ORIENT_AUTO = 3;
    // LVGL quarter turns for landscape left and right. Left is the panel's own landscape, as the stock
    // display_orient.cc: the top of the text faces the right edge of the upright device (+Y up).
    static constexpr int TURN_LEFT = 3;
    static constexpr int TURN_RIGHT = 1;

    static int quarter(int orient) { return orient == 1 ? TURN_LEFT : orient == 2 ? TURN_RIGHT : 0; }
    int orient_now() const
    {
        const int o = ui::settings().orient;
        return o == ORIENT_AUTO ? auto_orient_ : o;
    }

    // Orientation from gravity, as the stock reader (book_reader_orient.cc): 550 mg, 150 mg dominance; -1 unclear.
    static int orient_from(int x, int y)
    {
        const int ax = std::abs(x), ay = std::abs(y);
        if (ay >= 550 && ay >= ax + 150) {
            return y > 0 ? 1 : 2;
        }
        if (ax >= 550 && ax >= ay + 150) {
            return 0;
        }
        return -1;
    }

    // Shake to turn, as the stock ObserveShake: within 250 ms the left/right swing must pass the threshold of the
    // sensitivity and dominate the other axes; then 0.6 s without another turn.
    void shake(int x, int y, int z, uint32_t now)
    {
        const int orient = orient_now();
        if (mode_ != Mode::Read || ui::dialog_open() || plat::display_busy() || orient != shake_orient_ ||
                static_cast<int32_t>(now - shake_block_) < 0) {
            shake_orient_ = orient;
            samples_ = 0;
            next_ = 0;
            return;
        }
        hist_[next_] = {x, y, z, now};
        next_ = (next_ + 1) % 6;
        samples_ = std::min(samples_ + 1, 6);
        const Sample *oldest = &hist_[(next_ + 6 - samples_) % 6];
        int lo[3] = {x, y, z}, hi[3] = {x, y, z};
        for (int i = 0; i < samples_; ++i) {
            const Sample &a = hist_[i];
            if (now - a.ms > 250) {
                continue;
            }
            if (a.ms < oldest->ms || now - oldest->ms > 250) {
                oldest = &a;
            }
            const int v[3] = {a.x, a.y, a.z};
            for (int k = 0; k < 3; ++k) {
                lo[k] = std::min(lo[k], v[k]);
                hi[k] = std::max(hi[k], v[k]);
            }
        }
        const bool landscape = orient == 1 || orient == 2;
        const int horizontal = landscape ? hi[0] - lo[0] : hi[1] - lo[1];
        const int vertical = landscape ? hi[1] - lo[1] : hi[0] - lo[0];
        const int depth = hi[2] - lo[2];
        const int level = ui::settings().shake_level;
        const int threshold = level <= 3 ? 460 - level * 80 : 400 - level * 60;
        if (horizontal < threshold || horizontal * 10 < vertical * 11 || horizontal * 2 < depth) {
            return;
        }
        const int moved = landscape ? x - oldest->x : y - oldest->y;
        const int toward_right = orient == 0 || orient == 2 ? -moved : moved;
        if (std::abs(toward_right) < threshold) {
            return;
        }
        shake_block_ = now + 600;
        samples_ = 0;
        turn(toward_right > 0 ? 1 : -1);
    }

    struct Sample {
        int x, y, z;
        uint32_t ms;
    };

    // Sheet tabs in the order of the stock navigation bar.
    enum class Mode { Read, Contents, Font, Marks, Menu };

    void open()
    {
        opened_ = true;
        if (!plat::sd_mounted()) {
            return;
        }
        std::string error;
        book_ = rc::openBook(path_, error);
        if (book_ == nullptr || book_->chapterCount() == 0) {
            book_.reset();
            return;
        }
        rc::Position pos;
        if (!books::load_position(plat::sd_root(), book_->bookId(), pos) || pos.chapter >= book_->chapterCount()) {
            pos = {};
        }
        plat::pref_set("last_book", path_);
        show(pos);
    }

    rc::LayoutParams params() const
    {
        rc::LayoutParams p;
        p.width = ui::screen_w() - 2 * MARGINS[ui::settings().margin];
        p.height = ui::screen_h() - TOP - FOOTER;
        p.paraSpacing = ui::settings().font_size / 3;
        p.indent = ui::settings().font_size;
        p.imageHeight = 440;
        return p;
    }

    void load_chapter(uint32_t index)
    {
        book_->loadChapter(index, chapter_);
        // Headings are drawn (and measured) bold.
        for (rc::Paragraph &para : chapter_.paras) {
            if (para.kind == rc::ParaKind::Heading) {
                for (rc::Span &span : para.spans) {
                    span.style |= rc::kStyleBold;
                }
            }
        }
        rc::Paginator paginator(measurer_, params());
        pages_ = paginator.paginate(chapter_, index);
        if (pages_.empty()) {
            pages_.push_back({index, 0, 0});
        }
        chapter_index_ = index;
        signature_ = measurer_.signature();
        loaded_ = true;
    }

    // Show the page that contains `pos`.
    void show(const rc::Position &pos)
    {
        if (!loaded_ || pos.chapter != chapter_index_ || signature_ != measurer_.signature()) {
            load_chapter(pos.chapter);
        }
        page_ = rc::pageIndexFor(pages_, pos);
        save();
    }

    int percent() const
    {
        return static_cast<int>(rc::progressPercentX100(chapter_index_,
                                static_cast<uint32_t>(book_->chapterCount()), page_, pages_.size()) / 100);
    }

    void save()
    {
        const int pct = percent();
        books::save_position(plat::sd_root(), book_->bookId(), pages_[page_],
                             static_cast<uint32_t>(book_->chapterCount()), pct);
        const std::string text = std::to_string(pct);
        if (plat::pref_get("last_percent", "") != text) {
            plat::pref_set("last_percent", text);
        }
        // pref_set writes only when the value changes.
        plat::pref_set("recent", books::recent_with(plat::pref_get("recent", ""), path_, pct));
        if (chapter_index_ + 1 == book_->chapterCount() && page_ + 1 == pages_.size()) {
            books::ReadingTime time = books::time_from(plat::pref_get("reading", ""));
            books::add_finished(time, book_->bookId());
            plat::pref_set("reading", books::time_record(time));
        }
    }

    void store_time()
    {
        std::tm now{};
        if (unsaved_seconds_ == 0 || !plat::time_get(now)) {
            return;
        }
        now.tm_hour = 12;
        now.tm_min = 0;
        now.tm_sec = 0;
        books::ReadingTime time = books::time_from(plat::pref_get("reading", ""));
        books::add_seconds(time, static_cast<int32_t>(std::mktime(&now) / 86400), unsaved_seconds_);
        plat::pref_set("reading", books::time_record(time));
        unsaved_seconds_ = 0;
    }

    void draw_picture(lv_obj_t *root, const rc::Paragraph &para, int margin, int y, int height)
    {
        const int width = ui::screen_w() - 2 * margin;
        std::string bytes;
        images::Gray gray;
        if (books::epub_entry(path_, para.src, bytes)) {
            gray = images::decode(bytes, width, std::max(20, height));
        }
        if (!gray.empty()) {
            const int w = gray.w, h = gray.h;
            // The layout reserves a fixed block; centre a smaller picture in it.
            lv_obj_set_pos(ui::picture(root, std::move(gray.pixels), w, h), margin + (width - w) / 2,
                           y + std::max(0, height - h) / 2);
            return;
        }
        lv_obj_t *box = ui::box(root);
        lv_obj_set_pos(box, margin, y);
        lv_obj_set_size(box, width, std::max(20, height));
        lv_obj_set_style_border_width(box, 2, 0);
        lv_obj_set_style_border_color(box, lv_color_black(), 0);
        lv_obj_center(ui::label(box, para.text.empty() ? "[image]" : para.text, ui::font(25)));
    }

    static void underline(lv_obj_t *root, int x, int y, int width)
    {
        if (ui::settings().underline == 1) {
            ui::fill(root, x, y, width, 1);
        } else if (ui::settings().underline == 2) {
            for (int at = 0; at < width; at += 16) {
                ui::fill(root, x + at, y, std::min(9, width - at), 1);
            }
        }
    }

    // Faint grid or dots behind the text (stock "background").
    static void draw_background(lv_obj_t *root)
    {
        const int kind = ui::settings().background;
        if (kind == 0) {
            return;
        }
        constexpr int SIDE = 48;
        static std::vector<uint8_t> tiles[2];
        static lv_image_dsc_t images_[2];
        const int k = kind - 1;
        if (tiles[k].empty()) {
            tiles[k].assign(SIDE * SIDE, 255);
            for (int i = 0; k == 0 && i < SIDE; ++i) {
                tiles[k][i] = tiles[k][i * SIDE] = 187;
            }
            if (k == 1) {
                tiles[k][0] = tiles[k][1] = tiles[k][SIDE] = tiles[k][SIDE + 1] = 119;
            }
            images_[k].header.magic = LV_IMAGE_HEADER_MAGIC;
            images_[k].header.cf = LV_COLOR_FORMAT_L8;
            images_[k].header.w = SIDE;
            images_[k].header.h = SIDE;
            images_[k].header.stride = SIDE;
            images_[k].data_size = tiles[k].size();
            images_[k].data = tiles[k].data();
        }
        lv_obj_t *page = ui::box(root);
        lv_obj_set_size(page, ui::screen_w(), ui::screen_h() - FOOTER);
        lv_obj_set_style_bg_image_src(page, &images_[k], 0);
        lv_obj_set_style_bg_image_tiled(page, true, 0);
    }

    void turn(int delta)
    {
        shown_seconds_ = 0;
        if (step(delta > 0 ? 1 : -1)) {
            ui::keep_awake(); // auto turn and shake turn come without a touch; at the end of the book none
            save();
            ui::redraw();
        }
    }

    // One page forward (+1) or back (-1), across chapters; false at the start or end of the book.
    bool step(int dir)
    {
        if (dir > 0) {
            if (page_ + 1 < pages_.size()) {
                ++page_;
            } else if (chapter_index_ + 1 < book_->chapterCount()) {
                load_chapter(chapter_index_ + 1);
                page_ = 0;
            } else {
                return false;
            }
        } else {
            if (page_ > 0) {
                --page_;
            } else if (chapter_index_ > 0) {
                load_chapter(chapter_index_ - 1);
                page_ = pages_.size() - 1;
            } else {
                return false;
            }
        }
        return true;
    }

    void draw_page(lv_obj_t *root)
    {
        if (signature_ != measurer_.signature()) {
            show(pages_[page_]);
        }
        rc::Paginator paginator(measurer_, params());
        const rc::Page page = paginator.layoutPage(chapter_, chapter_index_, pages_[page_]);
        const int margin = MARGINS[ui::settings().margin];
        draw_background(root);
        for (const rc::Line &line : page.lines) {
            if (line.para >= chapter_.paras.size()) {
                continue;
            }
            const rc::Paragraph &para = chapter_.paras[line.para];
            if (line.image) {
                draw_picture(root, para, margin, TOP + line.y, line.height - 8);
                continue;
            }
            // One label per run of equal style.
            int x = margin + line.x;
            uint32_t at = line.start;
            const uint32_t end = std::min<uint32_t>(line.end, para.text.size());
            while (at < end) {
                const uint8_t style = para.styleAt(at) & (rc::kStyleBold | rc::kStyleItalic);
                uint32_t stop = at + 1;
                while (stop < end && ((para.styleAt(stop) & (rc::kStyleBold | rc::kStyleItalic)) == style ||
                                      (static_cast<uint8_t>(para.text[stop]) & 0xC0) == 0x80)) {
                    ++stop;
                }
                const std::string run = para.text.substr(at, stop - at);
                lv_obj_t *l = ui::label(root, run, measurer_.face(style));
                lv_obj_set_pos(l, x, TOP + line.y);
                x += measurer_.measure(run.data(), run.size(), style);
                at = stop;
            }
            underline(root, margin, TOP + line.y + line.height - 3, ui::screen_w() - 2 * margin);
        }
        // Footer as stock: progress, battery and time, centred.
        if (ui::settings().footer) {
            std::string text = std::to_string(percent()) + "%  " + std::to_string(page_ + 1) + "/" +
                               std::to_string(pages_.size());
            const plat::Battery bat = plat::battery_get();
            if (bat.percent >= 0) {
                text += " · " + std::to_string(bat.percent) + "%";
            }
            std::tm now{};
            if (plat::time_get(now)) {
                char clock[24];
                std::snprintf(clock, sizeof(clock), " · %02u:%02u", static_cast<unsigned>(now.tm_hour) % 24,
                              static_cast<unsigned>(now.tm_min) % 60);
                text += clock;
            }
            lv_obj_t *footer = ui::label(root, text, ui::font(30));
            lv_obj_align(footer, LV_ALIGN_BOTTOM_MID, 0, -14);
        }

        if (mode_ != Mode::Read) {
            return;
        }
        // Touch zones as the stock reader: left previous, middle menu, right next.
        const int third = ui::screen_w() / 3;
        for (int i = 0; i < 3; ++i) {
            lv_obj_t *zone = ui::box(root);
            lv_obj_set_pos(zone, i * third, 0);
            lv_obj_set_size(zone, third, ui::screen_h());
            ui::on_click(zone, [this, i] {
                if (i == 1) {
                    set_mode(Mode::Menu);
                    return;
                }
                const int zones = ui::settings().tap_zones;
                turn(zones == 1 ? 1 : ((i == 0) == (zones == 0) ? -1 : 1));
            });
        }
    }

    void set_mode(Mode mode)
    {
        mode_ = mode;
        list_page_ = 0;
        if (mode == Mode::Marks) {
            marks_ = books::bookmarks(plat::sd_root(), book_->bookId());
        }
        if (mode == Mode::Contents) {
            list_page_ = static_cast<int>(chapter_index_) / per_page();
        }
        if (mode == Mode::Font) {
            fonts_ = font_choices(); // read once per opening, not on every redraw
            font_page_ = 0;          // opens on the page of the chosen font
            for (size_t i = 0; i < fonts_.size(); ++i) {
                font_page_ = font_chosen(fonts_[i]) ? static_cast<int>(i) / FONTS_PER_PAGE : font_page_;
            }
        }
        ui::redraw();
    }

    // Change a reading setting and reflow, keeping the position.
    void apply(int ui::Settings::*field, int value)
    {
        const rc::Position at = pages_[page_];
        ui::settings().*field = value;
        ui::settings_save();
        show(at);
        ui::redraw();
    }

    static constexpr int SX(int n) { return ui::stock_x(n); }
    static constexpr int SY(int n) { return ui::stock_y(n); }
    static constexpr int HEADER_H = ui::stock_y(56);
    static constexpr int NAV_H = ui::stock_y(74) + 4;
    static constexpr int ROW = ui::stock_y(56);
    static constexpr int GAP = 16; // between the two landscape columns, as the stock (width - 16) / 2

    // Turned to landscape the sheet spans the whole width, as the stock (LV_HOR_RES - 2 * inset), and the
    // Contents, Font and Bookmarks tabs split into two columns with a line between them.
    static bool land() { return ui::screen_w() > ui::screen_h(); }
    static int sheet_w() { return ui::screen_w() - 2 * ui::INSET; }
    static int body_w() { return sheet_w() - 2 * SX(16); }
    static int half() { return (body_w() - GAP) / 2; }

    static void divider(lv_obj_t *body, int height) { ui::fill(body, body_w() / 2 - 1, 0, 2, height); }

    int sheet_height() const
    {
        const int status_h = 66;
        switch (mode_) {
        case Mode::Contents:
        case Mode::Marks:
            return ui::screen_h() - 2 * ui::INSET - status_h;
        case Mode::Font:
            return std::min(HEADER_H + font_body_h(fonts_.size()) + NAV_H, most());
        default:
            return std::min(HEADER_H + 3 * SY(82) + 2 * SY(9) + SY(8) + NAV_H, most());
        }
    }

    // At most the screen minus the status bar high.
    static int most() { return ui::screen_h() - 2 * ui::INSET - 68; }

    void draw_sheet(lv_obj_t *root)
    {
        ui::fill(root, 0, 0, ui::screen_w(), 68, false);
        ui::status_bar(root); // the stock shows it while the menu is open
        const int h = sheet_height();
        const int top = ui::screen_h() - ui::INSET - h;
        lv_obj_t *catcher = ui::box(root);
        lv_obj_set_size(catcher, ui::screen_w(), std::max(0, top));
        ui::on_click(catcher, [this] { set_mode(Mode::Read); });
        lv_obj_t *sheet = ui::fill(root, 0, top, ui::screen_w(), ui::screen_h() - top, false);
        lv_obj_add_flag(sheet, LV_OBJ_FLAG_CLICKABLE);
        ui::fill(sheet, 0, 0, ui::screen_w(), 2);

        // Header: chevron down closes, title in bold.
        lv_obj_t *close = ui::box(sheet);
        lv_obj_set_pos(close, SX(8), 4);
        lv_obj_set_size(close, SX(44), HEADER_H - 8);
        static const lv_point_precise_t chevron[] = {{0, 0}, {12, 10}, {24, 0}};
        lv_obj_t *line = lv_line_create(close);
        lv_line_set_points(line, chevron, 3);
        lv_obj_set_style_line_width(line, 4, 0);
        lv_obj_set_style_line_color(line, lv_color_black(), 0);
        lv_obj_set_style_line_rounded(line, true, 0);
        lv_obj_center(line);
        ui::on_click(close, [this] { set_mode(Mode::Read); });
        const Str titles[] = {Str::Contents, Str::TabFont, Str::Bookmarks, Str::ReadingSettings};
        lv_obj_t *title = ui::label(sheet, ui::tr(titles[tab()]), ui::font(30, ui::Face::Bold));
        lv_obj_set_pos(title, SX(56), (HEADER_H - lv_font_get_line_height(ui::font(30))) / 2);

        lv_obj_t *body = ui::box(sheet);
        lv_obj_set_pos(body, ui::INSET + SX(16), HEADER_H);
        lv_obj_set_size(body, body_w(), h - HEADER_H - NAV_H);
        if (mode_ == Mode::Font && h < HEADER_H + font_body_h(fonts_.size()) + NAV_H) { // many fonts: scroll
            lv_obj_add_flag(body, LV_OBJ_FLAG_SCROLLABLE);
            lv_obj_set_scroll_dir(body, LV_DIR_VER);
        }
        switch (mode_) {
        case Mode::Contents:
            contents_body(body);
            break;
        case Mode::Font:
            font_body(body);
            break;
        case Mode::Marks:
            marks_body(body);
            break;
        default:
            settings_body(body);
            break;
        }
        navigation(sheet, h - NAV_H);
    }

    int tab() const { return static_cast<int>(mode_) - static_cast<int>(Mode::Contents); }

    void navigation(lv_obj_t *sheet, int y)
    {
        const Str names[] = {Str::Contents, Str::TabFont, Str::Bookmarks, Str::SettingsT};
        // The stock icon functions are named the other way round: the first tab shows the "font" drawing.
        const lv_image_dsc_t *icons[] = {SheetFontIcon(), SheetTocIcon(), SheetBookmarkNavIcon(), SheetSettingsIcon()};
        const int w = sheet_w() / 4;
        for (int i = 0; i < 4; ++i) {
            lv_obj_t *b = ui::box(sheet);
            lv_obj_set_pos(b, ui::INSET + i * w, y);
            lv_obj_set_size(b, w, NAV_H - SY(10) - 2);
            lv_obj_t *img = lv_image_create(b);
            lv_image_set_src(img, icons[i]);
            if (i >= 2) {
                lv_obj_set_style_image_recolor(img, lv_color_black(), 0);
            }
            lv_obj_align(img, LV_ALIGN_TOP_MID, 0, SY(5) + 4);
            const bool on = i == tab();
            lv_obj_t *l = ui::label(b, ui::tr(names[i]), ui::font(25, on ? ui::Face::Bold : ui::Face::Sans));
            lv_obj_align(l, LV_ALIGN_BOTTOM_MID, 0, -SY(4));
            if (on) {
                lv_obj_t *mark = ui::fill(b, (w - SX(44)) / 2, NAV_H - SY(10) - 2 - SY(2), SX(44), SY(2));
                (void)mark;
            }
            const Mode target = static_cast<Mode>(static_cast<int>(Mode::Contents) + i);
            ui::on_click(b, [this, target] { set_mode(target); });
        }
    }

    // Nine cards, as the stock settings page. Cards without a function here say so.
    void settings_body(lv_obj_t *body)
    {
        const ui::Settings &s = ui::settings();
        const Str sizes[] = {Str::Small, Str::Medium, Str::Large};
        const Str orients[] = {Str::Portrait, Str::LandLeft, Str::LandRight, Str::OrientAuto};
        const Str zones[] = {Str::Default, Str::ZonesNext, Str::ZonesSwapped};
        const Str grounds[] = {Str::Off, Str::Grid, Str::Dots};
        const Str lines[] = {Str::None, Str::Solid, Str::Dashed};
        const auto cycle = [this](int ui::Settings::*field, int count) {
            return [this, field, count] { apply(field, (ui::settings().*field + 1) % count); };
        };
        const struct {
            Str title;
            std::string value;
            std::function<void()> fn;
        } cards[] = {
            {Str::Orientation, ui::tr(orients[s.orient]), [] {
                ui::settings().orient = (ui::settings().orient + 1) % 4;
                ui::settings_save();
                ui::redraw_screen();
            }},
            {Str::FooterInfo, ui::tr(s.footer ? Str::FooterBottom : Str::Off), [this] {
                ui::settings().footer = !ui::settings().footer;
                ui::settings_save();
                ui::redraw();
            }},
            {Str::TapZones, ui::tr(zones[s.tap_zones]), cycle(&ui::Settings::tap_zones, 3)},
            {Str::Background, ui::tr(grounds[s.background]), cycle(&ui::Settings::background, 3)},
            {Str::Underline, ui::tr(lines[s.underline]), cycle(&ui::Settings::underline, 3)},
            {Str::PageTurn, s.auto_turn == 0 ? std::string(ui::tr(Str::ByHand)) : std::to_string(s.auto_turn) + " s",
             [this] {
                 const int now = ui::settings().auto_turn;
                 apply(&ui::Settings::auto_turn, now == 0 ? 15 : now == 15 ? 30 : now == 30 ? 60 : 0);
             }},
            {Str::LineSpacing, ui::tr(sizes[s.line_space]), cycle(&ui::Settings::line_space, 3)},
            {Str::Margins, ui::tr(sizes[s.margin]), cycle(&ui::Settings::margin, 3)},
            {Str::FrontLight, std::to_string(s.light), [] { ui::frontlight_panel(); }},
        };
        const int width = body_w(), gap = SX(10);
        const int cw = (width - 2 * gap) / 3, ch = SY(82);
        for (int i = 0; i < 9; ++i) {
            lv_obj_t *card = ui::box(body);
            lv_obj_set_pos(card, (i % 3) * (cw + gap), SY(4) + (i / 3) * (ch + SY(9)));
            lv_obj_set_size(card, cw, ch);
            lv_obj_set_style_border_width(card, 2, 0);
            lv_obj_set_style_border_color(card, lv_color_black(), 0);
            lv_obj_set_style_radius(card, SX(10), 0);
            lv_obj_t *title = ui::label(card, ui::tr(cards[i].title), ui::font(25));
            ui::fit(title, cw - SX(12), ui::font(25), 1);
            lv_obj_align(title, LV_ALIGN_TOP_LEFT, SX(8), SY(5));
            lv_obj_t *value = ui::label(card, cards[i].value, ui::font(25, ui::Face::Bold));
            ui::fit(value, cw - SX(32), ui::font(25, ui::Face::Bold), 1);
            lv_obj_align(value, LV_ALIGN_BOTTOM_LEFT, SX(8), -SY(8));
            lv_obj_align(ui::label(card, ">", ui::font(25)), LV_ALIGN_BOTTOM_RIGHT, -SX(8), -SY(8));
            ui::on_click(card, cards[i].fn);
        }
    }

    // The Font tab, unlike Settings > Reading > Font: names only, as the page behind shows the chosen font at once.
    // At most four fonts (two rows) are shown, so the sheet keeps its height and the page above stays in view;
    // more turn in pages with the arrows under them (Prev keeps closing the sheet, as the stock).
    static constexpr int FONT_GAP = ui::stock_y(10);
    static constexpr int FONTS_PER_PAGE = 4;
    static int font_pages(size_t fonts) { return static_cast<int>((fonts + FONTS_PER_PAGE - 1) / FONTS_PER_PAGE); }
    static int font_rows(size_t fonts)
    {
        return static_cast<int>((std::min<size_t>(fonts, FONTS_PER_PAGE) + 1) / 2) + (font_pages(fonts) > 1 ? 1 : 0);
    }

    // Height of the Font tab body: portrait one column, landscape size and bookmark left, the fonts right.
    static int font_body_h(size_t fonts)
    {
        const int size_part = SY(12) + SY(36) + ROW + SY(20);
        const int font_part = SY(36) + font_rows(fonts) * (ROW + FONT_GAP);
        if (land()) {
            return std::max(size_part + ROW, SY(12) + font_part) + SY(12);
        }
        return size_part + font_part + SY(2) + ROW + SY(12);
    }

    void font_body(lv_obj_t *body)
    {
        const ui::Settings &s = ui::settings();
        const int width = land() ? half() : body_w();
        auto option = [&](int x, int y, int w, const std::string &text, bool on, std::function<void()> fn) {
            lv_obj_t *b = ui::button(body, text, std::move(fn), on);
            lv_obj_set_size(b, w, ROW);
            lv_obj_set_pos(b, x, y);
            lv_obj_t *l = lv_obj_get_child(b, 0);
            lv_label_set_long_mode(l, LV_LABEL_LONG_MODE_DOTS); // a long file name ends in dots
            lv_obj_set_width(l, w - SX(16));
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_center(l);
        };
        int y = SY(12);
        const int top = y;
        lv_obj_set_pos(ui::label(body, ui::tr(Str::TextSize), ui::font(30)), 0, y);
        y += SY(36);
        const int w3 = (width - 2 * SX(10)) / 3;
        option(0, y, w3, "A-", false, [this] {
            apply(&ui::Settings::font_size, std::max(24, ui::settings().font_size - 4));
        });
        option(w3 + SX(10), y, w3, std::to_string(s.font_size), false, [] {});
        option(2 * (w3 + SX(10)), y, w3, "A+", false, [this] {
            apply(&ui::Settings::font_size, std::min(56, ui::settings().font_size + 4));
        });
        y += ROW + SY(20);
        int x = 0;
        if (land()) {
            option(0, y, width, ui::tr(Str::AddBookmark), false, [this] { add_mark(); });
            divider(body, font_body_h(fonts_.size()));
            x = half() + GAP;
            y = top;
        }
        // The fonts as buttons, two a row: built in, then the card's. A tap reflows the page; the menu stays.
        lv_obj_set_pos(ui::label(body, ui::tr(Str::Font), ui::font(30)), x, y);
        y += SY(36);
        const int w2 = (width - SX(10)) / 2;
        const int pages = font_pages(fonts_.size());
        font_page_ = std::clamp(font_page_, 0, std::max(0, pages - 1));
        const size_t first = static_cast<size_t>(font_page_) * FONTS_PER_PAGE;
        for (size_t i = first; i < std::min(fonts_.size(), first + FONTS_PER_PAGE); ++i) {
            const FontChoice f = fonts_[i];
            const int at = static_cast<int>(i - first);
            option(x + (at % 2) * (w2 + SX(10)), y + (at / 2) * (ROW + FONT_GAP), w2, f.name, font_chosen(f),
                   [this, f] {
                const rc::Position keep = pages_[page_];
                font_choose(f);
                show(keep);
                ui::redraw();
            });
        }
        y += static_cast<int>((std::min<size_t>(fonts_.size(), FONTS_PER_PAGE) + 1) / 2) * (ROW + FONT_GAP);
        if (pages > 1) {
            // "<  2 / 4  >": an arrow at an end does nothing.
            const int w3f = (width - 2 * SX(10)) / 3;
            option(x, y, w3f, "<", false, [this] { font_turn(-1); });
            option(x + w3f + SX(10), y, w3f, std::to_string(font_page_ + 1) + " / " + std::to_string(pages), false,
                   [] {});
            option(x + 2 * (w3f + SX(10)), y, w3f, ">", false, [this] { font_turn(1); });
            y += ROW + FONT_GAP;
        }
        if (!land()) {
            option(0, y + SY(2), width, ui::tr(Str::AddBookmark), false, [this] { add_mark(); });
        }
    }

    void font_turn(int delta)
    {
        const int to = font_page_ + delta;
        if (to >= 0 && to < font_pages(fonts_.size())) {
            font_page_ = to;
            ui::redraw();
        }
    }

    void add_mark()
    {
        const rc::Position at = pages_[page_];
        std::string text = std::to_string(percent()) + "% ";
        if (at.para < chapter_.paras.size()) {
            const std::string &para = chapter_.paras[at.para].text;
            if (at.offset < para.size()) {
                // From the start of the sentence the page begins in (a page often starts mid-sentence), if near.
                size_t from = at.offset;
                for (size_t i = at.offset; i > 0 && at.offset - i < 200; --i) {
                    if (i == 1) {
                        from = 0;
                    } else if (para[i - 1] == ' ' && (para[i - 2] == '.' || para[i - 2] == '!' || para[i - 2] == '?')) {
                        from = i;
                        break;
                    }
                }
                text += para.substr(from, rc::utf8SafePrefix(para.data() + from, para.size() - from, 100));
            }
        }
        const bool ok = books::add_bookmark(plat::sd_root(), book_->bookId(), {at, text});
        set_mode(Mode::Read);
        if (ok) {
            ui::toast(ui::tr(Str::Bookmarked));
        }
    }

    int rows() const { return (ui::screen_h() - 2 * ui::INSET - 66 - HEADER_H - NAV_H - SY(40)) / ROW; }

    size_t list_size() const { return mode_ == Mode::Contents ? book_->chapterCount() : marks_.size(); }

    // Landscape bookmarks fill two columns, as the stock (three a side there).
    int columns() const { return land() && mode_ == Mode::Marks ? 2 : 1; }
    int per_page() const { return rows() * columns(); }

    int list_pages() const { return std::max(1, static_cast<int>((list_size() + per_page() - 1) / per_page())); }

    void list_turn(int delta)
    {
        const int next = LV_CLAMP(0, list_page_ + delta, list_pages() - 1);
        if (next != list_page_) {
            list_page_ = next;
            ui::redraw();
        }
    }

    // The paged list starts at x0 and is width wide; with two columns each takes half of it.
    void list(lv_obj_t *body, int x0, int full, const std::function<std::string(size_t)> &text,
              const std::function<rc::Position(size_t)> &target, size_t selected)
    {
        const int cols = columns();
        const int width = cols == 2 ? (full - GAP) / 2 : full;
        if (cols == 2) {
            divider(body, rows() * ROW);
        }
        for (int i = 0; i < per_page(); ++i) {
            const size_t index = static_cast<size_t>(list_page_ * per_page() + i);
            if (index >= list_size()) {
                break;
            }
            const bool on = index == selected;
            // One size for every row; long chapter titles take two lines.
            const lv_font_t *f = ui::font(25, on ? ui::Face::Bold : ui::Face::Sans);
            lv_obj_t *row = ui::box(body);
            lv_obj_set_pos(row, x0 + (i / rows()) * (width + GAP), (i % rows()) * ROW);
            lv_obj_set_size(row, width, ROW);
            lv_obj_t *l = ui::label(row, text(index), f);
            ui::fit(l, width - SX(30), f);
            lv_obj_align(l, LV_ALIGN_LEFT_MID, 0, 0);
            if (on) {
                lv_obj_align(ui::label(row, "<", f), LV_ALIGN_RIGHT_MID, 0, 0);
            }
            ui::fill(row, 0, ROW - 1, width, 1);
            const rc::Position pos = target(index);
            ui::on_click(row, [this, pos] {
                mode_ = Mode::Read;
                show(pos);
                ui::redraw();
            });
        }
        const std::string page = std::to_string(list_page_ + 1) + "/" + std::to_string(list_pages());
        lv_obj_t *l = ui::label(body, page, ui::font(30));
        lv_obj_set_width(l, full);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(l, x0, rows() * ROW + SY(4));
        for (const int dir : {-1, 1}) {
            lv_obj_t *zone = ui::box(body);
            lv_obj_set_pos(zone, x0 + (dir < 0 ? 0 : full / 2), rows() * ROW);
            lv_obj_set_size(zone, full / 2, SY(40));
            ui::on_click(zone, [this, dir] { list_turn(dir); });
        }
    }

    // Landscape contents, as the stock BuildSheetToc: the book (cover, title, author) on the left half, a
    // line, the chapter list on the right half.
    void book_head(lv_obj_t *body, int height)
    {
        const int ch = height * 3 / 5, cw = ch * 140 / 172, top = (height - ch) / 2;
        lv_obj_t *frame = ui::box(body);
        lv_obj_set_pos(frame, 0, top);
        lv_obj_set_size(frame, cw, ch);
        lv_obj_set_style_border_width(frame, 2, 0);
        lv_obj_set_style_border_color(frame, lv_color_black(), 0);
        if (!cover_tried_) {
            cover_tried_ = true;
            std::string bytes;
            if (books::epub_cover(path_, bytes)) {
                cover_ = images::decode(bytes, cw - 8, ch - 8);
            }
        }
        if (!cover_.empty()) {
            lv_obj_center(ui::picture(frame, cover_.pixels, cover_.w, cover_.h));
        } else {
            lv_obj_center(ui::label(frame, book_->meta().format == "epub" ? "EPUB" : "TXT", ui::font(25)));
        }
        const int x = cw + SX(20), w = std::max(40, half() - x);
        const std::string &name = book_->meta().title;
        lv_obj_t *title = ui::label(body, name.empty() ? file_title(path_) : name, ui::font(30, ui::Face::Bold));
        ui::fit(title, w, ui::font(30, ui::Face::Bold), 2);
        lv_obj_set_pos(title, x, top + ch * 20 / 172);
        const std::string &who = book_->meta().author;
        if (!who.empty()) {
            lv_obj_t *author = ui::label(body, who, ui::font(25));
            ui::fit(author, w, ui::font(25), 1);
            lv_obj_set_pos(author, x, top + ch - lv_font_get_line_height(ui::font(25)) - 6);
        }
        divider(body, height);
    }

    void contents_body(lv_obj_t *body)
    {
        int x0 = 0, full = body_w();
        if (land()) {
            book_head(body, sheet_height() - HEADER_H - NAV_H);
            x0 = half() + GAP;
            full = half();
        }
        list(body, x0, full, [this](size_t i) {
            const std::string &t = book_->chapterTitle(i);
            return t.empty() ? std::to_string(i + 1) : t;
        }, [](size_t i) { return rc::Position{static_cast<uint32_t>(i), 0, 0}; }, chapter_index_);
    }

    void marks_body(lv_obj_t *body)
    {
        if (marks_.empty()) {
            lv_obj_center(ui::label(body, ui::tr(Str::NoBookmarks), ui::font(30)));
            return;
        }
        // Chapter, then the place: "Chương 3 · 42% · Sentence…" (the saved text starts with the percent).
        list(body, 0, body_w(), [this](size_t i) {
            const books::Bookmark &m = marks_[i];
            std::string place = m.text;
            const size_t pct = place.find("% ");
            if (pct != std::string::npos && pct > 0 && pct <= 3) {
                place = place.substr(0, pct + 1) + " · " + place.substr(pct + 2);
            }
            const std::string title = m.pos.chapter < book_->chapterCount() ? book_->chapterTitle(m.pos.chapter) : "";
            return (title.empty() ? std::to_string(m.pos.chapter + 1) : title) + " · " + place;
        },
             [this](size_t i) { return marks_[i].pos; }, static_cast<size_t>(-1));
    }

    std::string path_;
    std::unique_ptr<rc::Book> book_;
    rc::Chapter chapter_;
    Measurer measurer_;
    std::vector<rc::Position> pages_;
    std::vector<books::Bookmark> marks_;
    std::vector<FontChoice> fonts_;
    int font_page_ = 0;
    images::Gray cover_;
    bool cover_tried_ = false;
    uint32_t chapter_index_ = 0;
    uint32_t signature_ = 0;
    size_t page_ = 0;
    int list_page_ = 0;
    Mode mode_ = Mode::Read;
    bool opened_ = false;
    uint32_t unsaved_seconds_ = 0;
    int shown_seconds_ = 0;
    bool loaded_ = false;
    bool sensing_ = false;
    int auto_orient_ = 0;
    int candidate_ = -1;
    uint32_t candidate_ms_ = 0;
    Sample hist_[6] = {};
    int samples_ = 0;
    int next_ = 0;
    int shake_orient_ = 0;
    uint32_t shake_block_ = 0;
};

} // namespace

std::unique_ptr<ui::Screen> make_reader(const std::string &path) { return std::make_unique<Reader>(path); }

std::vector<FontChoice> font_choices()
{
    std::vector<FontChoice> out = {{ui::tr(Str::Serif), 0, ""}, {ui::tr(Str::Sans), 1, ""}};
    std::vector<std::string> files;
    const std::string dir = plat::sd_root() + "/fonts";
    if (DIR *d = plat::sd_mounted() ? opendir(dir.c_str()) : nullptr) {
        while (dirent *e = readdir(d)) {
            const std::string name = e->d_name;
            if (name.size() > 4 && rc::toLowerAscii(name.substr(name.size() - 4)) == ".ttf" && name[0] != '.') {
                files.push_back(dir + "/" + name);
            }
        }
        closedir(d);
    }
    std::sort(files.begin(), files.end());
    for (const std::string &f : files) {
        out.push_back({file_title(f), 0, f});
    }
    return out;
}

bool font_chosen(const FontChoice &f)
{
    const ui::Settings &s = ui::settings();
    return f.file.empty() ? s.font_file.empty() && s.font_family == f.family : s.font_file == f.file;
}

void font_choose(const FontChoice &f)
{
    if (!f.file.empty()) {
        ui::settings().font_file = f.file;
    } else {
        ui::settings().font_family = f.family;
        ui::settings().font_file.clear();
    }
    ui::settings_save();
}

} // namespace screens
