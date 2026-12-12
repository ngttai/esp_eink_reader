// Entry points of the screens.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "ui/ui.hpp"

namespace screens {

ui::Shell shell(); // the pages ui shows by itself: quick panel, Home first page, standby, power-off picture
std::unique_ptr<ui::Screen> make_home();
void home_first_page(ui::Screen &home);
void home_preview(lv_obj_t *parent, ui::Theme theme, int w, int h); // a small drawing of Home in one style
std::unique_ptr<ui::Screen> make_library();
std::unique_ptr<ui::Screen> make_reader(const std::string &path);
std::unique_ptr<ui::Screen> make_transfer();
std::unique_ptr<ui::Screen> make_settings();
void build_standby(lv_obj_t *root);

std::string file_title(const std::string &path); // file name without folder and extension

// Reading fonts: the two built in (Serif, Sans), then the .ttf files of <card>/fonts by name.
struct FontChoice {
    std::string name;
    int family = 0;   // built in: 0 Serif, 1 Sans
    std::string file; // a card font; empty for a built-in one
};
std::vector<FontChoice> font_choices();
bool font_chosen(const FontChoice &f); // the one the reader uses now
void font_choose(const FontChoice &f); // sets and saves it (the reader reflows itself)

} // namespace screens
