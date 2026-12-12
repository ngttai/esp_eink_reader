// Applications: to-do list, programs on the card (standby pictures: wallpapers.cpp).
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <strings.h>
#include <sys/stat.h>

#include "ui/image.hpp"
#include "screens/extra.hpp"

namespace screens {
namespace {

using ui::Str;
constexpr int W = plat::SCREEN_W;
constexpr int H = plat::SCREEN_H;
constexpr int M = ui::MARGIN;
constexpr size_t MAX_TASKS = 100;

std::string tasks_path() { return plat::sd_root() + "/esp_reader/tasks.txt"; }

// One line per task: "0|text" or "1|text".
bool save_tasks(const std::vector<Task> &tasks)
{
    mkdir((plat::sd_root() + "/esp_reader").c_str(), 0775);
    const std::string temp = tasks_path() + ".new";
    std::FILE *f = std::fopen(temp.c_str(), "wb");
    if (f == nullptr) {
        return false;
    }
    bool ok = true;
    for (const Task &t : tasks) {
        ok = std::fprintf(f, "%d|%s\n", t.done ? 1 : 0, t.text.c_str()) > 0 && ok;
    }
    ok = std::fclose(f) == 0 && ok;
    if (ok) {
        std::remove(tasks_path().c_str());
        ok = std::rename(temp.c_str(), tasks_path().c_str()) == 0;
    }
    return ok;
}

void store(const std::vector<Task> &tasks)
{
    if (!plat::sd_mounted() || !save_tasks(tasks)) {
        ui::toast(ui::tr(Str::NoCard));
    }
}

lv_obj_t *frame(lv_obj_t *root, int x, int y, int w, int h, int border = 3)
{
    lv_obj_t *o = ui::box(root);
    lv_obj_set_pos(o, x, y);
    lv_obj_set_size(o, w, h);
    lv_obj_set_style_border_width(o, border, 0);
    lv_obj_set_style_border_color(o, lv_color_black(), 0);
    lv_obj_set_style_radius(o, 14, 0);
    return o;
}

void centered(lv_obj_t *root, int y, const std::string &text, int size = 30)
{
    lv_obj_t *l = ui::label(root, text, ui::font(size));
    lv_obj_set_width(l, W - 2 * M);
    lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(l, M, y);
}

class Tasks : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        const int top = ui::header(root, ui::tr(Str::TodoTitle));
        const auto tasks = load_tasks();
        lv_obj_t *add = ui::button(root, ui::tr(Str::AddTask), [] {
            ui::push(make_input(ui::tr(Str::AddTask), "", [](const std::string &text) {
                auto list = load_tasks();
                if (!text.empty() && list.size() < MAX_TASKS) {
                    list.push_back({false, text});
                    store(list);
                    ui::redraw();
                }
            }));
        }, true);
        lv_obj_set_size(add, 300, 80);
        lv_obj_set_pos(add, (W - 300) / 2, top + 16);
        if (tasks.empty()) {
            centered(root, top + 300, ui::tr(Str::NoTasks));
            return;
        }
        const int row_h = 116;
        const int y0 = top + 116;
        const int per = std::max(1, (H - y0 - 130) / row_h);
        const int pages = (static_cast<int>(tasks.size()) + per - 1) / per;
        page_ = LV_CLAMP(0, page_, pages - 1);
        for (int i = 0; i < per && page_ * per + i < static_cast<int>(tasks.size()); ++i) {
            const size_t at = page_ * per + i;
            const Task &t = tasks[at];
            lv_obj_t *r = ui::box(root);
            lv_obj_set_pos(r, 0, y0 + i * row_h);
            lv_obj_set_size(r, W, row_h);
            lv_obj_t *check = frame(r, M, (row_h - 44) / 2, 44, 44);
            lv_obj_remove_flag(check, LV_OBJ_FLAG_CLICKABLE);
            if (t.done) {
                ui::fill(check, 7, 7, 24, 24);
            }
            lv_obj_t *l = ui::label(r, t.text, ui::font(30));
            if (t.done) {
                lv_obj_set_style_text_decor(l, LV_TEXT_DECOR_STRIKETHROUGH, 0);
            }
            ui::fit(l, W - 2 * M - 64, ui::font(30));
            lv_obj_align(l, LV_ALIGN_LEFT_MID, M + 64, 0);
            ui::fill(r, M, row_h - 2, W - 2 * M, 1);
            ui::on_click(r, [at] {
                auto list = load_tasks();
                if (at < list.size()) {
                    list[at].done = !list[at].done;
                    store(list);
                    ui::redraw();
                }
            });
            ui::on_long_press(r, [at] {
                ui::dialog(ui::tr(Str::DeleteTaskAsk), ui::tr(Str::Delete), [at] {
                    auto list = load_tasks();
                    if (at < list.size()) {
                        list.erase(list.begin() + at);
                        store(list);
                        ui::redraw();
                    }
                }, ui::tr(Str::Cancel));
            });
        }
        if (pages > 1) {
            ui::pager(root, page_, pages, [this, pages](int delta) { // the pager gives -1 or +1, not a page
                page_ = LV_CLAMP(0, page_ + delta, pages - 1);
                ui::redraw_screen();
            });
        } else {
            centered(root, H - 90, ui::tr(Str::TaskHint), 25);
        }
    }

private:
    int page_ = 0;
};

std::vector<std::string> entries(const std::string &folder, bool (*keep)(const char *))
{
    std::vector<std::string> out;
    DIR *dir = opendir(folder.c_str());
    if (dir != nullptr) {
        while (dirent *e = readdir(dir)) {
            if (keep(e->d_name) && out.size() < 200) {
                out.push_back(folder + "/" + e->d_name);
            }
        }
        closedir(dir);
    }
    std::sort(out.begin(), out.end());
    return out;
}

bool is_program(const char *name) { return name[0] != '.'; }

class AppStore : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        const int top = ui::header(root, ui::tr(Str::AppStore));
        const Str tabs[] = {Str::OnCard, Str::Online};
        for (int i = 0; i < 2; ++i) {
            lv_obj_t *b = ui::button(root, ui::tr(tabs[i]), [this, i] {
                online_ = i == 1;
                ui::redraw_screen();
            }, online_ == (i == 1));
            lv_obj_set_size(b, 300, 76);
            lv_obj_set_pos(b, i == 0 ? M : W - M - 300, top + 16);
        }
        if (online_) {
            centered(root, top + 300, ui::tr(Str::StoreBody));
            return;
        }
        const auto apps = entries(plat::sd_root() + "/metalio/e-ink/apps", is_program);
        if (apps.empty()) {
            centered(root, top + 300, ui::tr(Str::NoApps));
            return;
        }
        const int row_h = ui::ROW_H;
        const int y0 = top + 120;
        for (size_t i = 0; i < apps.size() && y0 + static_cast<int>(i + 1) * row_h < H - 130; ++i) {
            lv_obj_t *r = ui::box(root);
            lv_obj_set_pos(r, 0, y0 + static_cast<int>(i) * row_h);
            lv_obj_set_size(r, W, row_h);
            lv_obj_t *n = ui::label(r, apps[i].substr(apps[i].rfind('/') + 1), ui::font(30));
            ui::fit(n, W - 2 * M - 60, ui::font(30));
            lv_obj_align(n, LV_ALIGN_LEFT_MID, M, 0);
            lv_obj_align(ui::label(r, ">", ui::font(30)), LV_ALIGN_RIGHT_MID, -M, 0);
            ui::fill(r, M, row_h - 2, W - 2 * M, 1);
            ui::on_click(r, [] { ui::dialog(ui::tr(Str::CannotRunApps), ui::tr(Str::Ok), nullptr); });
        }
        centered(root, H - 100, ui::tr(Str::CannotRunApps), 25);
    }

    // Next/Prev (and the volume keys) switch between the two tabs; Home goes back.
    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.type != plat::KeyType::Short) {
            return false;
        }
        if (ev.key != plat::Key::Next && ev.key != plat::Key::Prev && ev.key != plat::Key::VolUp &&
                ev.key != plat::Key::VolDown) {
            return false;
        }
        online_ = !online_;
        ui::redraw_screen();
        return true;
    }

private:
    bool online_ = false;
};

} // namespace

std::vector<Task> load_tasks()
{
    std::vector<Task> out;
    std::FILE *f = plat::sd_mounted() ? std::fopen(tasks_path().c_str(), "rb") : nullptr;
    if (f == nullptr) {
        return out;
    }
    char line[512];
    while (out.size() < MAX_TASKS && std::fgets(line, sizeof(line), f) != nullptr) {
        std::string s = line;
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
            s.pop_back();
        }
        if (s.size() > 2 && s[1] == '|') {
            out.push_back({s[0] == '1', s.substr(2)});
        }
    }
    std::fclose(f);
    return out;
}


std::unique_ptr<ui::Screen> make_tasks() { return std::make_unique<Tasks>(); }
std::unique_ptr<ui::Screen> make_app_store() { return std::make_unique<AppStore>(); }

} // namespace screens
