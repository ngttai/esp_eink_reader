// Software update (Settings > Device > About > Check for update): the running version, then two sources. The card:
// the image found in <card>/update/ (or why it cannot be used). Online: the latest release of the project on
// GitHub, asked for with a button. Either way Update asks first, writes with its progress and restarts into the new
// app. Not the stock online update (its server addresses are empty).
#include <algorithm>
#include <cstdio>
#include <functional>

#include "screens/extra.hpp"

namespace screens {
namespace {

using ui::Str;

constexpr int W = plat::SCREEN_W;
constexpr int M = ui::MARGIN;

std::string format(Str id, const std::string &arg)
{
    char text[240];
    std::snprintf(text, sizeof(text), ui::tr(id), arg.c_str());
    return text;
}

std::string base_name(const std::string &path) { return path.substr(path.find_last_of('/') + 1); }

class Update : public ui::Screen {
public:
    Update() : file_(plat::update_find()) {}

    void build(lv_obj_t *root) override
    {
        const plat::UpdateProgress p = plat::update_poll();
        shown_ = p.state == plat::UpdateState::Writing ? p.percent / 10 : -1;
        online_state_ = plat::update_online().state;
        const bool busy = p.state == plat::UpdateState::Writing || p.state == plat::UpdateState::Done;
        int y = ui::header(root, ui::tr(Str::SoftwareUpdate), nullptr, !busy) + 8; // no "<" while writing
        const plat::About a = plat::about();
        y = row(root, y, ui::tr(Str::UpdRunning), a.firmware);
        y = row(root, y, ui::tr(Str::UpdBuilt), a.build);
        y += 24;
        if (busy) {
            y = title(root, y, from_online_ ? Str::UpdOnline : Str::UpdOnCard);
            progress(root, y, p);
            return;
        }
        y = card(root, title(root, y, Str::UpdOnCard), p) + 32;
        online(root, title(root, y, Str::UpdOnline), p);
    }

    // What is in the update folder of the card; returns the y under it.
    int card(lv_obj_t *root, int y, const plat::UpdateProgress &p)
    {
        if (!plat::sd_mounted()) {
            return text(root, y, ui::tr(Str::UpdNoCard));
        }
        const std::string name = base_name(file_.path);
        switch (file_.check) {
        case plat::UpdateCheck::None:
            return text(root, y, ui::tr(Str::UpdHowTo));
        case plat::UpdateCheck::NotApp:
        case plat::UpdateCheck::OtherProject:
            return text(root, y, format(Str::UpdNotApp, name));
        case plat::UpdateCheck::TooLarge:
            return text(root, y, format(Str::UpdTooLarge, name));
        case plat::UpdateCheck::Unreadable:
            return text(root, y, format(Str::UpdUnreadable, name));
        case plat::UpdateCheck::Same:
        case plat::UpdateCheck::Found:
            break;
        }
        y = row(root, y, ui::tr(Str::UpdVersion), file_.version);
        y = row(root, y, ui::tr(Str::UpdBuilt), file_.built);
        y = row(root, y, ui::tr(Str::UpdFile), name + "  " + megabytes(file_.size));
        y += 24;
        if (file_.check == plat::UpdateCheck::Same) {
            return text(root, y, ui::tr(Str::UpdSame));
        }
        if (p.state == plat::UpdateState::Failed && !from_online_) {
            y = text(root, y, ui::tr(Str::UpdFailed)) + 16;
        }
        lv_obj_t *b = ui::button(root, ui::tr(Str::UpdInstall), [this, path = file_.path] {
            ask([this, path] {
                from_online_ = false;
                return plat::update_start(path);
            });
        }, true);
        lv_obj_set_size(b, W - 2 * M, 80);
        lv_obj_set_pos(b, M, y);
        return y + 80;
    }

    // The latest release on GitHub: asked for with the button, then offered when it is newer.
    void online(lv_obj_t *root, int y, const plat::UpdateProgress &p)
    {
        const plat::UpdateOnline o = plat::update_online();
        if (want_check_ || o.state == plat::OnlineCheck::Checking) {
            text(root, y, ui::tr(Str::UpdOnlineChecking));
            return;
        }
        if (o.state == plat::OnlineCheck::Found) {
            y = row(root, y, ui::tr(Str::UpdVersion), o.version);
            y = row(root, y, ui::tr(Str::UpdSize), megabytes(o.size));
            y += 24;
            if (p.state == plat::UpdateState::Failed && from_online_) {
                y = text(root, y, ui::tr(Str::UpdFailed)) + 16;
            }
            lv_obj_t *b = ui::button(root, ui::tr(Str::UpdOnlineInstall), [this] {
                ask([this] {
                    from_online_ = true;
                    return plat::update_online_start();
                });
            }, true);
            lv_obj_set_size(b, W - 2 * M, 80);
            lv_obj_set_pos(b, M, y);
            return;
        }
        switch (o.state) {
        case plat::OnlineCheck::NoNetwork:
            y = text(root, y, ui::tr(Str::UpdOnlineNoNet)) + 16;
            break;
        case plat::OnlineCheck::Failed:
            y = text(root, y, format(Str::UpdOnlineFailed, plat::update_repo())) + 16;
            break;
        case plat::OnlineCheck::NoImage:
            y = text(root, y, format(Str::UpdOnlineNoImage, plat::update_repo())) + 16;
            break;
        case plat::OnlineCheck::UpToDate:
            y = text(root, y, format(Str::UpdOnlineLatest, o.version)) + 16;
            break;
        default:
            break;
        }
        lv_obj_t *b = ui::button(root, ui::tr(Str::UpdOnlineCheck), [this] {
            want_check_ = !plat::update_online_check(); // the radio is busy: asked again every second
            ui::redraw();
        });
        lv_obj_set_size(b, W - 2 * M, 80);
        lv_obj_set_pos(b, M, y);
    }

    // The write runs on its own task: draw again every 10 % and when it ends; restart 2 s after it is done.
    void on_tick() override
    {
        const plat::UpdateProgress p = plat::update_poll();
        const int step = p.state == plat::UpdateState::Writing ? p.percent / 10 : -1;
        if (step != shown_ || p.state != state_ || plat::update_online().state != online_state_) {
            state_ = p.state;
            ui::redraw();
        }
    }

    void on_second() override
    {
        if (want_check_ && plat::update_online_check()) {
            want_check_ = false;
        }
        if (plat::update_poll().state == plat::UpdateState::Done && ++done_s_ >= 2) {
            plat::restart();
        }
    }

    // Not left, and no standby, while the slot is being written.
    bool on_key(const plat::KeyEvent &) override { return writing(); }
    bool allow_standby() const override { return !writing() && !checking(); }
    bool holds_on() const override { return writing(); } // Home held, "<" and pop() cannot leave

private:
    static bool writing() { return plat::update_poll().state == plat::UpdateState::Writing; }
    bool checking() const { return want_check_ || plat::update_online().state == plat::OnlineCheck::Checking; }

    static std::string megabytes(size_t bytes)
    {
        char size[24];
        std::snprintf(size, sizeof(size), "%.1f MB", bytes / (1024.0 * 1024.0));
        return size;
    }

    static int title(lv_obj_t *root, int y, Str id)
    {
        lv_obj_set_pos(ui::label(root, ui::tr(id), ui::font(30, ui::Face::Bold)), M, y);
        return y + 52;
    }

    static void ask(std::function<bool()> start)
    {
        const plat::Battery bat = plat::battery_get();
        if (!bat.charging && bat.percent >= 0 && bat.percent < 30) {
            ui::toast(ui::tr(Str::UpdLowBattery));
            return;
        }
        ui::dialog(ui::tr(Str::UpdAsk), ui::tr(Str::UpdInstall), [start] {
            if (start()) {
                ui::redraw();
            }
        }, ui::tr(Str::Cancel));
    }

    static int row(lv_obj_t *root, int y, const std::string &name, const std::string &value)
    {
        constexpr int H = 70;
        lv_obj_t *n = ui::label(root, name, ui::font(30));
        lv_obj_set_pos(n, M, y + 16);
        lv_obj_update_layout(n);
        const int value_w = W - 2 * M - lv_obj_get_width(n) - 10; // the value gets the rest of the row
        lv_obj_t *v = ui::label(root, value, ui::font(30));
        lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
        lv_obj_set_size(v, value_w, lv_font_get_line_height(ui::font(30)));
        lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
        lv_obj_set_pos(v, W - M - value_w, y + 16);
        ui::fill(root, M, y + H - 1, W - 2 * M, 1);
        return y + H;
    }

    static int text(lv_obj_t *root, int y, const std::string &value)
    {
        lv_obj_t *l = ui::label(root, value, ui::font(30));
        lv_obj_set_width(l, W - 2 * M);
        lv_obj_set_pos(l, M, y);
        lv_obj_update_layout(l);
        return y + lv_obj_get_height(l);
    }

    // Ten cells as the brightness level of Settings > Light, one black per 10 % written (the page is drawn again
    // every 10 %: one cell changes each time), the line under them.
    static void progress(lv_obj_t *root, int y, const plat::UpdateProgress &p)
    {
        const int step = (W - 2 * M) / 10, done = std::min(100, p.percent) / 10;
        for (int i = 0; i < 10; ++i) {
            lv_obj_t *cell = ui::fill(root, M + i * step + 3, y + 4, step - 6, 36, i < done);
            lv_obj_set_style_radius(cell, 4, 0);
            lv_obj_set_style_border_width(cell, 2, 0);
            lv_obj_set_style_border_color(cell, lv_color_black(), 0);
        }
        char line[200];
        std::snprintf(line, sizeof(line), ui::tr(Str::UpdWriting), std::min(100, p.percent));
        text(root, y + 70, p.state == plat::UpdateState::Done ? std::string(ui::tr(Str::UpdDone)) : std::string(line));
    }

    plat::UpdateFile file_;
    int shown_ = -1;
    plat::UpdateState state_ = plat::UpdateState::Idle;
    plat::OnlineCheck online_state_ = plat::OnlineCheck::Idle;
    bool want_check_ = false;  // Check was tapped while the radio was busy
    bool from_online_ = false; // the write in progress (or the one that failed) is the download
    int done_s_ = 0;
};

} // namespace

std::unique_ptr<ui::Screen> make_update() { return std::make_unique<Update>(); }

} // namespace screens
