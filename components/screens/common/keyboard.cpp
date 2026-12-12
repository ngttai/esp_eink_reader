// On-screen keyboard in the iPhone layout; the globe key switches Vietnamese Telex on and off.
#include <algorithm>
#include <vector>

#include "screens/extra.hpp"
#include "input/unicode.hpp"
#include "input/telex.hpp"

LV_FONT_DECLARE(font_awesome_30_1);

namespace screens {
namespace {

using ui::Str;

class Input : public ui::Screen {
public:
    Input(std::string title, const std::string &initial, std::function<void(const std::string &)> done, bool telex,
          int min_chars)
        : title_(std::move(title)), done_(std::move(done)),
          vietnamese_(telex && ui::language() == ui::Lang::Vi), min_chars_(min_chars)
    {
        telex_.set(initial);
    }

    void build(lv_obj_t *root) override
    {
        root_ = root;
        const int top = ui::header(root, title_);
        lv_obj_t *field = ui::box(root);
        lv_obj_set_pos(field, ui::MARGIN, top + 20);
        lv_obj_set_size(field, plat::SCREEN_W - 2 * ui::MARGIN, 160);
        lv_obj_set_style_border_width(field, 3, 0);
        lv_obj_set_style_border_color(field, lv_color_black(), 0);
        lv_obj_set_style_radius(field, 14, 0);
        lv_obj_t *text = ui::label(field, value() + "_", ui::font(36));
        lv_obj_set_width(text, plat::SCREEN_W - 2 * ui::MARGIN - 40);
        lv_obj_set_pos(text, 20, 16);

        // The iPhone layout (Vietnamese region: đ in place of $) in plain black and white.
        static const std::vector<std::string> ROWS[3][3] = {
            {split("qwertyuiop"), split("asdfghjkl"), split("zxcvbnm")},
            {split("1234567890"), {"-", "/", ":", ";", "(", ")", "đ", "&", "@", "\""}, split(".,?!'")},
            {split("[]{}#%^*+="), {"_", "\\", "|", "~", "<", ">", "$", "¥", "€", "•"}, split(".,?!'")},
        };
        const int tray_y = plat::SCREEN_H - TRAY_H;
        const int y0 = tray_y + PAD_TOP;
        const int left = (plat::SCREEN_W - FULL) / 2;
        for (int r = 0; r < 3; ++r) {
            const auto &row = ROWS[layer_][r];
            const int n = static_cast<int>(row.size());
            // Punctuation on the third row of the number layers is wider, as on the phone.
            const bool wide_punct = r == 2 && layer_ != 0;
            const int room = FULL - 2 * (SIDE + SIDE_GAP);
            const int kw = wide_punct ? (room - (n - 1) * GAP) / n : UNIT;
            int x = (plat::SCREEN_W - (n * kw + (n - 1) * GAP)) / 2;
            for (int i = 0; i < n; ++i, x += kw + GAP) {
                std::string c = row[static_cast<size_t>(i)];
                if (shift_ && layer_ == 0) {
                    c[0] = static_cast<char>(c[0] - 'a' + 'A');
                }
                key(x, y0 + r * STEP, kw, c, Kind::Char, [this, c] { type(c); });
            }
        }
        const int y3 = y0 + 2 * STEP, y4 = y0 + 3 * STEP;
        if (layer_ == 0) {
            // Tap: one capital. Long press: caps lock, shown with a bar under the arrow; a tap ends it.
            lv_obj_t *k = key(left, y3, SIDE, ARROW_UP, shift_ ? Kind::On : Kind::Fn, [this] {
                shift_ = !shift_ && !caps_;
                caps_ = false;
                ui::redraw();
            });
            lv_obj_set_style_text_font(lv_obj_get_child(k, 0), &font_awesome_30_1, 0);
            ui::on_long_press(k, [this] {
                shift_ = caps_ = true;
                ui::redraw();
            });
            if (caps_) {
                lv_obj_t *arrow = lv_obj_get_child(k, 0);
                lv_obj_align(arrow, LV_ALIGN_CENTER, 0, -8);
                lv_obj_t *bar = ui::fill(k, 0, 0, 26, 4, false);
                lv_obj_align(bar, LV_ALIGN_CENTER, 0, 20);
            }
        } else {
            key(left, y3, SIDE, layer_ == 1 ? "#+=" : "123", Kind::Fn, [this] {
                layer_ = layer_ == 1 ? 2 : 1;
                ui::redraw();
            });
        }
        lv_obj_t *erase = key(left + FULL - SIDE, y3, SIDE, "", Kind::Fn, [this] {
            telex_.backspace();
            ui::redraw();
        });
        backspace_icon(erase);

        // Both ends of the bottom row are equally wide, so the space bar sits in the middle.
        const int side_w = 2 * BOTTOM + GAP;
        int x = left;
        key(x, y4, BOTTOM, layer_ == 0 ? "123" : "ABC", Kind::Fn, [this] {
            layer_ = layer_ == 0 ? 1 : 0;
            ui::redraw();
        });
        x += BOTTOM + GAP;
        // The globe switches language; the space bar names the one in use.
        lv_obj_t *g = key(x, y4, BOTTOM, GLOBE, Kind::Fn, [this] {
            telex_.set(value());
            vietnamese_ = !vietnamese_;
            ui::redraw();
        });
        lv_obj_set_style_text_font(lv_obj_get_child(g, 0), &font_awesome_30_1, 0);
        x += BOTTOM + GAP;
        const int done_w = side_w;
        // A blank space bar with the languages small in its corner, the one in use in black.
        lv_obj_t *space = key(x, y4, left + FULL - done_w - GAP - x, "", Kind::Char, [this] {
            commit(' ');
            ui::redraw();
        });
        // The language in use comes first, in black: "VI EN" or "EN VI".
        lv_obj_t *other = ui::label(space, vietnamese_ ? "EN" : "VI", ui::font(24));
        lv_obj_t *current = ui::label(space, vietnamese_ ? "VI" : "EN", ui::font(24));
        lv_obj_set_style_text_color(other, GRAY, 0);
        lv_obj_align(other, LV_ALIGN_BOTTOM_RIGHT, -12, -6);
        lv_obj_align_to(current, other, LV_ALIGN_OUT_LEFT_MID, -6, 0);
        // Return turns black once the text is long enough (8 for a Wi-Fi password); gray until then.
        const bool ready = static_cast<int>(text::utf8_to_u32(value()).size()) >= min_chars_;
        lv_obj_t *enter = key(left + FULL - done_w, y4, done_w, "", ready ? Kind::On : Kind::Char, [this] {
            if (static_cast<int>(text::utf8_to_u32(value()).size()) < min_chars_) {
                return;
            }
            auto done = done_;
            const std::string result = value();
            ui::pop();
            ui::defer([done, result] { done(result); });
        });
        if (!ready) {
            lv_obj_set_style_border_color(enter, GRAY, 0);
        }
        return_icon(enter, ready ? lv_color_white() : GRAY);
    }

private:
    // Telex yields letters with combining marks; the fonts want the composed characters.
    std::string value() const
    {
        // The dot below goes under the plain letter first (canonical order), then the hat: ê + dot -> ẹ + ^.
        static const char32_t HATS[][3] = {{U'â', U'a', 0x0302}, {U'ê', U'e', 0x0302}, {U'ô', U'o', 0x0302},
                                           {U'Â', U'A', 0x0302}, {U'Ê', U'E', 0x0302}, {U'Ô', U'O', 0x0302},
                                           {U'ă', U'a', 0x0306}, {U'Ă', U'A', 0x0306}};
        std::u32string s = text::utf8_to_u32(telex_.text());
        for (size_t i = 0; i + 1 < s.size(); ++i) {
            for (const auto &hat : HATS) {
                if (s[i + 1] == 0x0323 && s[i] == hat[0]) {
                    s[i] = hat[1];
                    s.insert(s.begin() + i + 2, hat[2]);
                }
            }
        }
        return text::u32_to_utf8(text::nfc_compose(s));
    }

    // Committed text is kept composed, so erasing takes back one whole letter.
    void commit(char sep)
    {
        telex_.commit(sep);
        telex_.set(value());
    }

    static std::vector<std::string> split(const char *keys)
    {
        std::vector<std::string> out;
        for (; *keys; ++keys) {
            out.emplace_back(1, *keys);
        }
        return out;
    }

    void type(const std::string &k)
    {
        const char c = k[0];
        const bool letter = k.size() == 1 && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'));
        if (letter && vietnamese_) {
            telex_.key(c);
        } else if (letter) {
            telex_.set(telex_.text() + c);
        } else {
            commit(0);
            telex_.set(value() + k);
        }
        shift_ = caps_;
        ui::redraw();
    }

    enum class Kind { Char, Fn, On };

    lv_obj_t *key(int x, int y, int w, const std::string &text, Kind kind, std::function<void()> fn)
    {
        lv_obj_t *b = ui::box(root_);
        lv_obj_set_pos(b, x, y);
        lv_obj_set_size(b, w, KEY_H);
        // Plain black and white, as the other buttons: a black outline, black when on.
        lv_obj_set_style_radius(b, 14, 0);
        lv_obj_set_style_bg_color(b, kind == Kind::On ? lv_color_black() : lv_color_white(), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(b, 3, 0);
        lv_obj_set_style_border_color(b, lv_color_black(), 0);
        const bool single = text::utf8_to_u32(text).size() == 1;
        lv_obj_t *l = ui::label(b, text, ui::font(single ? 40 : 28), kind == Kind::On);
        lv_obj_center(l);
        ui::on_click(b, std::move(fn));
        return b;
    }

    // The erase key: a left-pointing tag with a cross in it.
    static void backspace_icon(lv_obj_t *k)
    {
        static const lv_point_precise_t tag[] = {{0, 15}, {12, 1}, {41, 1}, {41, 29}, {12, 29}, {0, 15}};
        static const lv_point_precise_t a[] = {{19, 8}, {32, 22}};
        static const lv_point_precise_t b[] = {{32, 8}, {19, 22}};
        lv_obj_t *frame = ui::box(k);
        lv_obj_set_size(frame, 42, 30);
        lv_obj_center(frame);
        for (const auto &pts : {std::make_pair(tag, 6), std::make_pair(a, 2), std::make_pair(b, 2)}) {
            lv_obj_t *line = lv_line_create(frame);
            lv_line_set_points(line, pts.first, static_cast<uint32_t>(pts.second));
            lv_obj_set_style_line_width(line, 3, 0);
            lv_obj_set_style_line_color(line, lv_color_black(), 0);
            lv_obj_set_style_line_rounded(line, true, 0);
        }
    }

    // The return key: a line coming down and turning left into an arrow head.
    static void return_icon(lv_obj_t *k, lv_color_t color)
    {
        static const lv_point_precise_t bend[] = {{40, 1}, {40, 18}, {3, 18}};
        static const lv_point_precise_t head[] = {{12, 9}, {3, 18}, {12, 27}};
        lv_obj_t *frame = ui::box(k);
        lv_obj_set_size(frame, 42, 29);
        lv_obj_center(frame);
        for (const auto *pts : {bend, head}) {
            lv_obj_t *line = lv_line_create(frame);
            lv_line_set_points(line, pts, 3);
            lv_obj_set_style_line_width(line, 3, 0);
            lv_obj_set_style_line_color(line, color, 0);
            lv_obj_set_style_line_rounded(line, true, 0);
        }
    }

    std::string title_;
    std::function<void(const std::string &)> done_;
    ui::TelexInput telex_;
    bool shift_ = false;
    bool caps_ = false;
    int layer_ = 0; // 0 letters, 1 digits, 2 symbols
    bool vietnamese_;
    int min_chars_;
    lv_obj_t *root_ = nullptr;
    static constexpr const char *ARROW_UP = "\xef\x81\xa2"; // Font Awesome arrow-up
    static inline const lv_color_t GRAY = lv_color_make(150, 150, 150);
    static constexpr const char *GLOBE = "\xef\x82\xac";    // Font Awesome globe
    static constexpr int GAP = 10;
    static constexpr int FULL = 672;                  // the widest row
    static constexpr int UNIT = (FULL - 9 * GAP) / 10; // one character key
    static constexpr int SIDE = 78;                   // shift, erase, layer on row three
    static constexpr int SIDE_GAP = 22;               // the gap beside them
    static constexpr int BOTTOM = 78;                 // 123 and globe
    static constexpr int KEY_H = 84;
    static constexpr int STEP = KEY_H + 16;           // row pitch
    static constexpr int PAD_TOP = 14;
    static constexpr int TRAY_H = PAD_TOP + 4 * STEP + 18;
};

} // namespace

std::unique_ptr<ui::Screen> make_input(const std::string &title, const std::string &initial,
                                       std::function<void(const std::string &)> done, bool telex, int min_chars)
{
    return std::make_unique<Input>(title, initial, std::move(done), telex, min_chars);
}

void notice_page(lv_obj_t *root, const std::string &title, const std::string &body)
{
    const int top = ui::header(root, title);
    lv_obj_t *l = ui::label(root, body, ui::font(30));
    lv_obj_set_width(l, plat::SCREEN_W - 2 * ui::MARGIN);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(l, ui::MARGIN, top + 200);
}

} // namespace screens
