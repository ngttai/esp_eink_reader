#include "audit.hpp"

#include <algorithm>
#include <cstdio>
#include <vector>

#include "lvgl.h"
#include "platform/platform.hpp"
#include "ui/ui.hpp"

namespace audit {
namespace {

struct Text {
    lv_area_t ink;
    lv_obj_t *obj;
    std::string value;
};

std::vector<Text> s_texts;
std::vector<lv_area_t> s_rules;
std::vector<lv_area_t> s_images;
std::set<std::string> s_seen;

int width(const lv_area_t &a) { return a.x2 - a.x1 + 1; }
int height(const lv_area_t &a) { return a.y2 - a.y1 + 1; }

bool overlap(const lv_area_t &a, const lv_area_t &b, int slack)
{
    return std::min(a.x2, b.x2) - std::max(a.x1, b.x1) >= slack && std::min(a.y2, b.y2) - std::max(a.y1, b.y1) >= slack;
}

void walk(lv_obj_t *obj)
{
    if (lv_obj_has_flag(obj, LV_OBJ_FLAG_HIDDEN)) {
        return;
    }
    lv_area_t a;
    lv_obj_get_coords(obj, &a);
    const bool opaque = lv_obj_get_style_bg_opa(obj, LV_PART_MAIN) == LV_OPA_COVER;
    // A panel or dialog drawn later covers what is below it.
    if (opaque && width(a) >= 400 && height(a) >= 50) {
        auto covered = [&a](const lv_area_t &t) { return overlap(t, a, 1); };
        s_texts.erase(std::remove_if(s_texts.begin(), s_texts.end(), [&](const Text &t) { return covered(t.ink); }),
                      s_texts.end());
        // Rules are 1 px wide: any touch of the covering panel counts.
        s_rules.erase(std::remove_if(s_rules.begin(), s_rules.end(), [&a](const lv_area_t &r) { return overlap(r, a, 0); }),
                      s_rules.end());
        s_images.erase(std::remove_if(s_images.begin(), s_images.end(), covered), s_images.end());
    }
    if (opaque && (width(a) <= 3 || height(a) <= 3) && (width(a) > 20 || height(a) > 20) &&
            lv_color_eq(lv_obj_get_style_bg_color(obj, LV_PART_MAIN), lv_color_black())) {
        s_rules.push_back(a);
    }
    // Pictures and icons; full-width ones are backgrounds (the shelf under white titles).
    if (lv_obj_check_type(obj, &lv_image_class) && width(a) < 600) {
        s_images.push_back(a);
    }
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const std::string value = lv_label_get_text(obj);
        if (!value.empty() && static_cast<unsigned char>(value[0]) < 0xEE) { // not an icon glyph
            lv_area_t content;
            lv_obj_get_content_coords(obj, &content);
            const lv_font_t *font = lv_obj_get_style_text_font(obj, LV_PART_MAIN);
            const lv_label_long_mode_t mode = lv_label_get_long_mode(obj);
            lv_point_t size;
            lv_text_get_size(&size, value.c_str(), font, 0, 0,
                             mode == LV_LABEL_LONG_MODE_CLIP ? LV_COORD_MAX : width(content), LV_TEXT_FLAG_NONE);
            const lv_text_align_t align = lv_obj_get_style_text_align(obj, LV_PART_MAIN);
            int x = content.x1;
            if (align == LV_TEXT_ALIGN_CENTER) {
                x += (width(content) - size.x) / 2;
            } else if (align == LV_TEXT_ALIGN_RIGHT) {
                x += width(content) - size.x;
            }
            s_texts.push_back({{x, content.y1, x + size.x - 1, content.y1 + size.y - 1}, obj, value});
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        walk(lv_obj_get_child(obj, i));
    }
}

void report(const char *screen, const std::string &what)
{
    if (s_seen.insert(what).second) {
        std::printf("LAYOUT %s: %s\n", screen, what.c_str());
    }
}

} // namespace

void screen(const char *name)
{
    s_texts.clear();
    s_rules.clear();
    s_images.clear();
    lv_obj_update_layout(lv_screen_active());
    lv_obj_update_layout(lv_layer_top());
    walk(lv_screen_active());
    walk(lv_layer_top());
    for (size_t i = 0; i < s_texts.size(); ++i) {
        const Text &t = s_texts[i];
        if (t.ink.x1 < 0 || t.ink.x2 >= ui::screen_w() || t.ink.y1 < 0 || t.ink.y2 >= ui::screen_h()) {
            report(name, "off screen: [" + t.value + "]");
        }
        // Wider than the framed box that holds it (button, card).
        lv_obj_t *parent = lv_obj_get_parent(t.obj);
        if (parent != nullptr && (lv_obj_get_style_border_width(parent, LV_PART_MAIN) > 0 ||
                                  lv_obj_get_style_bg_opa(parent, LV_PART_MAIN) == LV_OPA_COVER)) {
            lv_area_t p;
            lv_obj_get_coords(parent, &p);
            if (t.ink.x1 < p.x1 || t.ink.x2 > p.x2) {
                report(name, "wider than its box: [" + t.value + "]");
            }
        }
        // Too small to read comfortably (below the 25 px size of this UI).
        if (lv_font_get_line_height(lv_obj_get_style_text_font(t.obj, LV_PART_MAIN)) <
                lv_font_get_line_height(ui::font(25))) {
            report(name, "small text: [" + t.value + "]");
        }
        // A number or a single word broken onto two lines.
        if (t.value.find_first_of(" \n") == std::string::npos &&
                height(t.ink) > lv_font_get_line_height(lv_obj_get_style_text_font(t.obj, LV_PART_MAIN)) + 2) {
            report(name, "word broken: [" + t.value + "]");
        }
        if (t.value.size() > 3 && t.value.compare(t.value.size() - 3, 3, "...") == 0) {
            report(name, "cut: [" + t.value + "]");
        }
        for (size_t j = i + 1; j < s_texts.size(); ++j) {
            const Text &u = s_texts[j];
            const bool shadow = t.value == u.value && std::abs(t.ink.x1 - u.ink.x1) <= 2; // stock light bold
            if (shadow) {
                continue;
            }
            if (overlap(t.ink, u.ink, 3)) {
                report(name, "overlap: [" + t.value + "] / [" + u.value + "]");
            } else if (t.value.back() != ' ' && u.value.back() != ' ' && std::min(t.ink.y2, u.ink.y2) - std::max(t.ink.y1, u.ink.y1) > 10 &&
                       std::max(t.ink.x1, u.ink.x1) - std::min(t.ink.x2, u.ink.x2) < 6) {
                report(name, "touching: [" + t.value + "] / [" + u.value + "]");
            }
        }
        for (const lv_area_t &image : s_images) {
            if (overlap(t.ink, image, 3)) {
                report(name, "over a picture: [" + t.value + "]");
            }
        }
        // Clipped by the object that holds it.
        if (parent != nullptr && !lv_obj_has_flag(parent, LV_OBJ_FLAG_OVERFLOW_VISIBLE)) {
            lv_area_t p;
            lv_obj_get_coords(parent, &p);
            if (t.ink.x1 < p.x1 - 1 || t.ink.x2 > p.x2 + 1 || t.ink.y1 < p.y1 - 3 || t.ink.y2 > p.y2 + 3) {
                report(name, "clipped: [" + t.value + "]");
            }
        }
        for (const lv_area_t &rule : s_rules) {
            const bool vertical = width(rule) <= 3;
            if (vertical && rule.x1 > t.ink.x1 - 5 && rule.x2 < t.ink.x2 + 5 &&
                    std::min(t.ink.y2, rule.y2) - std::max(t.ink.y1, rule.y1) > 3) {
                report(name, "crosses a rule: [" + t.value + "]");
            }
        }
    }
}

int problems() { return static_cast<int>(s_seen.size()); }

} // namespace audit
