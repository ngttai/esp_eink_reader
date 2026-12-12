// Screens beyond the reading core: input, system pages and applications.
#pragma once

#include <functional>
#include <string>

#include "screens/screens.hpp"

namespace screens {

// On-screen keyboard (Latin with Vietnamese Telex). `done` gets the text; the screen pops itself first.
// `telex` false (passwords) starts in English; the globe key still switches.
// Return works (and turns black) once the text has `min_chars` characters.
std::unique_ptr<ui::Screen> make_input(const std::string &title, const std::string &initial,
                                       std::function<void(const std::string &)> done, bool telex = true,
                                       int min_chars = 1);
std::unique_ptr<ui::Screen> make_wifi();
std::unique_ptr<ui::Screen> make_power();
std::unique_ptr<ui::Screen> make_log();
std::unique_ptr<ui::Screen> make_about();
std::unique_ptr<ui::Screen> make_tasks();
std::unique_ptr<ui::Screen> make_wallpapers();
std::unique_ptr<ui::Screen> make_app_store();
std::unique_ptr<ui::Screen> make_bluetooth();
std::unique_ptr<ui::Screen> make_pager();
std::unique_ptr<ui::Screen> make_assistant();
std::unique_ptr<ui::Screen> make_cloud();
std::unique_ptr<ui::Screen> make_update();
void quick_panel(); // swipe down, as the stock

// To-do list kept on the card: done flag and text per line.
struct Task {
    bool done = false;
    std::string text;
};
std::vector<Task> load_tasks();
// The chosen standby and power-off pictures (files on the card), empty when none.
std::string standby_picture();
std::string power_off_picture();
// Draws the power-off picture on `root` (white around it); false when none is chosen or it cannot be read.
bool build_power_off(lv_obj_t *root);
// A picture of the card in 8-bit gray, fitted into max_w x max_h (a smaller one enlarged when `enlarge`).
// Decoded once, then read from <card>/esp_reader/cache; empty when it cannot be read.
std::vector<uint8_t> cached_picture(const std::string &path, int max_w, int max_h, bool enlarge, int &w, int &h);

// A title, a short explanation and optional buttons: pages whose function is not built yet.
void notice_page(lv_obj_t *root, const std::string &title, const std::string &body);

} // namespace screens
