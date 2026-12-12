// Transfer: the stock v2.0.83 cloud page (cloud_chrome.cc). A pill tab row (From app, Access point, Wi-Fi, USB),
// opening on the tab used last (first time: the access point); "<" before the tab name goes back. Access point:
// two steps, each with a QR code. Unlike the stock, the access point has a password.
// The USB tab is the stock storage panel (settings_storage_tab.cc): its button shows the card to a computer as a USB
// drive. As the stock, leaving the tab or the page turns the drive off; a computer eject turns it off too.
// The Wi-Fi tab is the stock network transfer (network_wifi.cc): the device joins a Wi-Fi network and serves the
// same page there. Saved networks come first and are joined without asking; a password is asked once per network
// (and again only when it is wrong). The App tab says it is not built (on hold: no app yet).
// Wi-Fi runs only while the access point or Wi-Fi tab is open, and stops after 10 unused minutes.
#include <cstdio>
#include <cstdlib>

#include "screens/extra.hpp"

namespace screens {
namespace {

using ui::Str;

class Transfer : public ui::Screen {
public:
    // Opens on the tab used last time (the stock always opens on the access point, which then starts for nothing
    // when the Wi-Fi or USB tab is wanted).
    Transfer()
    {
        const int saved = std::atoi(plat::pref_get("transfer_tab", "1").c_str());
        tab_ = saved >= 0 && saved < 4 ? static_cast<Tab>(saved) : Tab::Ap;
    }

    ~Transfer() override
    {
        stop();
        plat::usb_drive_stop(true);
        plat::wifi_send_stop();
    }

    void build(lv_obj_t *root) override
    {
        const int status_h = ui::status_bar(root) - ui::INSET;
        int y = ui::INSET + status_h + ui::stock_y(12);
        tabs(root, y);
        y += TAB_H + ui::stock_y(8);
        // Header: "<" goes back (where the stock has a black dot with a star), then the tab name. The tab row
        // above has no room for it.
        lv_obj_t *back = ui::box(root);
        lv_obj_set_pos(back, 0, y - 8);
        lv_obj_set_size(back, ui::MARGIN + 52, 60);
        lv_obj_align(ui::label(back, "<", ui::font(40)), LV_ALIGN_LEFT_MID, ui::MARGIN + 6, 0);
        ui::on_click(back, [] { ui::pop(); });
        lv_obj_set_pos(ui::label(root, tab_name(tab_), ui::font(30, ui::Face::Bold)), ui::MARGIN + 56, y + 2);
        y += 58;
        switch (tab_) {
        case Tab::Usb:
            usb_panel(root, y);
            return;
        case Tab::Wifi:
            wifi_panel(root, y);
            return;
        case Tab::App:
            line(root, y, ui::tr(Str::NotBuilt), ui::font(30, ui::Face::Bold));
            y += 8;
            line(root, y, ui::tr(Str::FromAppBody), ui::font(30));
            return;
        case Tab::Ap:
            break;
        }
        if (!plat::sd_mounted()) {
            center(root, ui::tr(Str::NoCard));
            return;
        }
        if (!tried_) {
            center(root, ui::tr(Str::TransferStarting));
            ui::defer([this] {
                if (tab_ != Tab::Ap || tried_) {
                    return;
                }
                // The panel must be idle before Wi-Fi starts: the page-change waveform underruns next to it.
                ui::flush_display();
                tried_ = true;
                started_ = plat::net_start(info_);
                ui::redraw();
            });
            return;
        }
        if (!started_) {
            center(root, ui::tr(Str::TransferFailed));
            return;
        }
        renew_button(root, y - 58);
        step(root, y, Str::Step1, ui::tr(Str::ApJoin));
        // Scanning this joins the access point.
        qr(root, y, "WIFI:T:WPA;S:" + info_.ssid + ";P:" + info_.password + ";;");
        line(root, y, "Wi-Fi: " + info_.ssid, ui::font(30));
        line(root, y, std::string(ui::tr(Str::Password)) + ": " + info_.password, ui::font(30));
        y += 12;
        ui::fill(root, ui::MARGIN, y, plat::SCREEN_W - 2 * ui::MARGIN, 2);
        y += 20;
        step(root, y, Str::Step2, ui::tr(Str::ApOpen));
        line(root, y, info_.url, ui::font(30));
        line(root, y, ui::tr(Str::ApHint), ui::font(30));
        qr(root, y, info_.url);
    }

    // The USB drive changes state on its own task (and on a computer eject): follow it.
    void on_tick() override
    {
        const plat::UsbNote note = plat::usb_drive_take_note();
        if (note == plat::UsbNote::Ejected) {
            ui::toast(ui::tr(Str::UsbEjectedOff));
        } else if (note != plat::UsbNote::None) {
            usb_note_ = note;
        }
        const plat::UsbDrive state = plat::usb_drive_state();
        if (state != usb_state_ || note != plat::UsbNote::None) {
            usb_state_ = state;
            if (tab_ == Tab::Usb) {
                ui::redraw();
            }
        }
        if (tab_ == Tab::Wifi && send_tried_) {
            follow_send();
        }
    }

    void on_second() override { idle_check(true); }
    void on_second_below() override { idle_check(false); } // a keyboard for a password is on top

    // Forgotten open, a transfer would drain the battery (standby is blocked meanwhile): turn it off after
    // 10 minutes with no touch and no key, and for a page being served also no web request or transfer.
    // The Wi-Fi tab in any state (a list, a join, ready), the access point, a USB drive no computer has opened.
    void idle_check(bool on_top)
    {
        if (ui::idle_ms() < UNUSED_OFF_S * 1000U) {
            return;
        }
        bool off = false;
        if (tab_ == Tab::Wifi && send_tried_) {
            const plat::SendInfo info = plat::wifi_send_poll();
            off = info.state != plat::SendState::Off &&
                  (info.state != plat::SendState::Ready || info.unused_s >= UNUSED_OFF_S);
        } else if (tab_ == Tab::Usb) {
            off = plat::usb_drive_state() == plat::UsbDrive::Waiting;
        } else if (started_) {
            plat::NetInfo now = info_;
            plat::net_poll(now);
            off = now.unused_s >= UNUSED_OFF_S;
        }
        if (!off) {
            return;
        }
        stop();
        plat::wifi_send_stop();
        plat::usb_drive_stop(true);
        send_ = plat::SendInfo();
        if (on_top) {
            ui::pop();
        } else {
            ui::go_home(); // this page and the keyboard over it
        }
        ui::defer([] { ui::toast(ui::tr(Str::TransferIdleOff)); }); // after the pop, which closes toasts
    }

    // Next/Prev (and the volume keys) move through the four tabs, wrapping around; Home goes back.
    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.type != plat::KeyType::Short) {
            return false;
        }
        const bool next = ev.key == plat::Key::Next || ev.key == plat::Key::VolDown;
        const bool prev = ev.key == plat::Key::Prev || ev.key == plat::Key::VolUp;
        if (!next && !prev) {
            return false;
        }
        select(static_cast<Tab>((static_cast<int>(tab_) + (next ? 1 : 3)) % 4));
        return true;
    }

    bool allow_standby() const override
    {
        return !started_ && plat::usb_drive_state() == plat::UsbDrive::Off && send_.state == plat::SendState::Off;
    }

    void on_storage_lost() override
    {
        if (plat::usb_drive_state() == plat::UsbDrive::Off) {
            ui::pop();
        }
    }

private:
    enum class Tab { App, Ap, Wifi, Usb };
    static constexpr int TAB_H = ui::stock_y(48);
    static constexpr uint32_t UNUSED_OFF_S = 10 * 60;

    static const char *tab_name(Tab t)
    {
        switch (t) {
        case Tab::App:
            return ui::tr(Str::TabFromApp);
        case Tab::Ap:
            return ui::tr(Str::Ap);
        case Tab::Wifi:
            return "Wi-Fi";
        case Tab::Usb:
            break;
        }
        return "USB";
    }

    // The hotspot password is kept, so a phone that saved it joins again by itself; this makes a new one (not in
    // the stock, whose hotspot is open). Right of the tab name: the page has no room for another row.
    void renew_button(lv_obj_t *root, int head_y)
    {
        lv_obj_t *b = ui::box(root);
        lv_obj_set_size(b, LV_SIZE_CONTENT, 52);
        lv_obj_set_style_pad_hor(b, 20, 0);
        lv_obj_set_style_border_width(b, 3, 0);
        lv_obj_set_style_border_color(b, lv_color_black(), 0);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_center(ui::label(b, ui::tr(Str::ApNewPassword), ui::font(26)));
        lv_obj_align(b, LV_ALIGN_TOP_RIGHT, -ui::MARGIN, head_y - 4);
        ui::on_click(b, [this] {
            ui::dialog(ui::tr(Str::ApNewPasswordAsk), ui::tr(Str::ApNewPasswordOk), [this] {
                ui::defer([this] {
                    plat::net_new_password();
                    stop(); // the build starts the hotspot again, with a new password
                    ui::redraw();
                });
            }, ui::tr(Str::Cancel));
        });
    }

    void stop()
    {
        if (started_) {
            plat::net_stop();
        }
        started_ = tried_ = false;
    }

    // The stock pill: a black outline, the open tab filled black.
    void tabs(lv_obj_t *root, int y)
    {
        const int w = plat::SCREEN_W - 2 * ui::MARGIN, inset = ui::stock_x(3);
        lv_obj_t *row = ui::box(root);
        lv_obj_set_pos(row, ui::MARGIN, y);
        lv_obj_set_size(row, w, TAB_H);
        lv_obj_set_style_border_width(row, ui::stock_x(3), 0);
        lv_obj_set_style_border_color(row, lv_color_black(), 0);
        lv_obj_set_style_radius(row, LV_RADIUS_CIRCLE, 0);
        const int inner = w - 2 * inset - 2 * ui::stock_x(3);
        for (int i = 0; i < 4; ++i) {
            const Tab t = static_cast<Tab>(i);
            const bool on = t == tab_;
            lv_obj_t *b = ui::box(row);
            lv_obj_set_pos(b, inset + i * inner / 4, inset);
            lv_obj_set_size(b, inner / 4, TAB_H - 2 * inset - 2 * ui::stock_x(3));
            lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
            lv_obj_set_style_bg_color(b, lv_color_black(), 0);
            lv_obj_set_style_bg_opa(b, on ? LV_OPA_COVER : LV_OPA_TRANSP, 0);
            lv_obj_t *l = ui::label(b, tab_name(t), ui::font(28), on);
            lv_obj_center(l);
            ui::on_click(b, [this, t] { select(t); });
        }
    }

    void select(Tab t)
    {
        if (t == tab_) {
            return;
        }
        if (tab_ == Tab::Ap) {
            stop();
        }
        if (tab_ == Tab::Wifi) {
            plat::wifi_send_stop();
            send_ = plat::SendInfo();
            send_tried_ = false;
        }
        if (tab_ == Tab::Usb) {
            plat::usb_drive_stop(true);
            usb_state_ = plat::usb_drive_state();
            usb_note_ = plat::UsbNote::None;
        }
        tab_ = t;
        plat::pref_set("transfer_tab", std::to_string(static_cast<int>(t)));
        ui::redraw();
    }

    // The stock storage panel: "How to", the USB drive button, then hint, card and capacity lines.
    void usb_panel(lv_obj_t *root, int y)
    {
        line(root, y, ui::tr(Str::HowTo), ui::font(30));
        y += ui::stock_y(8);
        lv_obj_t *b = ui::box(root);
        lv_obj_set_pos(b, ui::MARGIN, y);
        lv_obj_set_size(b, plat::SCREEN_W - 2 * ui::MARGIN, ui::stock_y(64));
        lv_obj_set_style_border_width(b, ui::stock_x(2), 0);
        lv_obj_set_style_border_color(b, lv_color_black(), 0);
        lv_obj_set_style_radius(b, ui::stock_x(16), 0);
        const plat::UsbDrive state = plat::usb_drive_state();
        const bool on = state == plat::UsbDrive::Waiting || state == plat::UsbDrive::InUse;
        lv_obj_center(ui::label(b, ui::tr(on ? Str::UsbOff : Str::UsbOn), ui::font(30)));
        ui::on_click(b, [this] {
            const plat::UsbDrive now = plat::usb_drive_state();
            usb_note_ = plat::UsbNote::None;
            if (now == plat::UsbDrive::Off) {
                if (!plat::usb_drive_start()) {
                    usb_note_ = plat::usb_drive_take_note();
                }
            } else if (now == plat::UsbDrive::Waiting || now == plat::UsbDrive::InUse) {
                plat::usb_drive_stop(false);
            }
            usb_state_ = plat::usb_drive_state();
            ui::redraw();
        });
        y += ui::stock_y(64) + ui::stock_y(8);
        line(root, y, ui::tr(usb_hint(state)), ui::font(30));
        // While the drive is on the card is with the computer, still in the slot.
        const bool card = state != plat::UsbDrive::Off || plat::sd_mounted();
        line(root, y, ui::tr(card ? Str::SdInserted : Str::SdMissing), ui::font(30));
        uint64_t total = 0, free_bytes = 0;
        if (state == plat::UsbDrive::Off && card && plat::sd_space(total, free_bytes) && total > 0) {
            char text[80];
            std::snprintf(text, sizeof(text), ui::tr(Str::SdCapacity), free_bytes / 1e9, total / 1e9);
            line(root, y, text, ui::font(30));
        }
    }

    // The Wi-Fi session runs on its own task: redraw when it moves on; a wrong saved password asks again once.
    void follow_send()
    {
        const plat::SendInfo now = plat::wifi_send_poll();
        const bool changed = now.state != send_.state || now.ssid != send_.ssid || now.url != send_.url ||
                             now.error != send_.error || now.error_ssid != send_.error_ssid ||
                             now.nets.size() != send_.nets.size();
        send_ = now;
        if (!changed) {
            return;
        }
        if (now.state == plat::SendState::Ready) {
            asked_ssid_.clear();
        }
        ui::redraw();
        if (now.state == plat::SendState::Listed && now.error == plat::SendError::WrongPassword &&
                now.error_ssid != asked_ssid_) {
            asked_ssid_ = now.error_ssid;
            ask_password(now.error_ssid);
        }
    }

    static void ask_password(const std::string &ssid)
    {
        ui::push(make_input(ssid, "", [ssid](const std::string &password) { plat::wifi_send_join(ssid, password); },
                            false, 8)); // WPA passwords are 8 to 63 characters
    }

    void wifi_panel(lv_obj_t *root, int y)
    {
        if (!send_tried_) {
            if (!plat::sd_mounted()) {
                center(root, ui::tr(Str::NoCard));
                return;
            }
            center(root, ui::tr(Str::ScanningWifi));
            ui::defer([this] {
                if (tab_ != Tab::Wifi || send_tried_) {
                    return;
                }
                ui::flush_display(); // the panel idle before the radio starts, as for the access point
                send_tried_ = true;
                plat::wifi_send_start();
                send_ = plat::wifi_send_poll();
                ui::redraw();
            });
            return;
        }
        char text[120];
        switch (send_.state) {
        case plat::SendState::Off:
            center(root, ui::tr(Str::TransferFailed));
            return;
        case plat::SendState::Starting:
        case plat::SendState::Scanning:
            center(root, ui::tr(Str::ScanningWifi));
            return;
        case plat::SendState::Joining:
            std::snprintf(text, sizeof(text), ui::tr(Str::ConnectingTo), send_.ssid.c_str());
            center(root, text);
            return;
        case plat::SendState::Ready:
            ready_panel(root, y);
            return;
        case plat::SendState::Listed:
            break;
        }
        if (send_.error != plat::SendError::None) {
            const Str why = send_.error == plat::SendError::WrongPassword ? Str::BadPassword
                            : send_.error == plat::SendError::NotFound    ? Str::ApGone
                            : send_.error == plat::SendError::NoRadio     ? Str::TransferFailed
                                                                          : Str::ConnectFailed;
            const std::string where = send_.error_ssid.empty() ? std::string() : send_.error_ssid + ": ";
            line(root, y, where + ui::tr(why), ui::font(30, ui::Face::Bold));
            y += 4;
        }
        const int bottom = plat::SCREEN_H - 110;
        for (int pass = 0; pass < 2; ++pass) {
            const bool saved = pass == 0;
            lv_obj_set_pos(ui::label(root, ui::tr(saved ? Str::SavedNetworks : Str::NearbyNetworks),
                                     ui::font(30, ui::Face::Bold)), ui::MARGIN, y + 8);
            y += 52;
            int shown = 0;
            for (const auto &n : send_.nets) {
                if (n.saved != saved || y + ui::ROW_H > bottom) {
                    continue;
                }
                net_row(root, y, n);
                y += ui::ROW_H;
                ++shown;
            }
            if (shown == 0) {
                lv_obj_set_pos(ui::label(root, ui::tr(saved ? Str::NoSavedNearby : Str::NoUnsavedNearby),
                                         ui::font(25)), ui::MARGIN, y);
                y += 44;
            }
        }
        lv_obj_t *again = ui::button(root, ui::tr(Str::Refresh), [] { plat::wifi_send_list(); });
        lv_obj_align(again, LV_ALIGN_TOP_MID, 0, plat::SCREEN_H - 100);
    }

    // A saved network joins with its saved password; an open one joins; any other asks for the password.
    void net_row(lv_obj_t *root, int y, const plat::SendNet &n)
    {
        const int w = plat::SCREEN_W;
        lv_obj_t *r = ui::box(root);
        lv_obj_set_pos(r, 0, y);
        lv_obj_set_size(r, w, ui::ROW_H);
        lv_obj_t *name = ui::label(r, n.ssid, ui::font(30));
        ui::fit(name, w - 2 * ui::MARGIN - 150, ui::font(30));
        lv_obj_align(name, LV_ALIGN_LEFT_MID, ui::MARGIN, 0);
        lv_obj_align(ui::label(r, n.saved ? ui::tr(Str::SavedMark) : ">", ui::font(30)), LV_ALIGN_RIGHT_MID, -ui::MARGIN, 0);
        ui::fill(r, ui::MARGIN, ui::ROW_H - 2, w - 2 * ui::MARGIN, 1);
        const std::string ssid = n.ssid;
        const bool direct = n.saved || n.open;
        ui::on_click(r, [ssid, direct] {
            if (direct) {
                plat::wifi_send_join(ssid, "");
            } else {
                ask_password(ssid);
            }
        });
    }

    // The stock "ready" card: network, how to open, the code and address, what stops it, back to the list.
    void ready_panel(lv_obj_t *root, int y)
    {
        char text[120];
        line(root, y, ui::tr(Str::SendReady), ui::font(30, ui::Face::Bold));
        std::snprintf(text, sizeof(text), ui::tr(Str::SendNetwork), send_.ssid.c_str());
        line(root, y, text, ui::font(30));
        line(root, y, ui::tr(Str::SendOpenHint), ui::font(30));
        qr(root, y, send_.url);
        line(root, y, send_.url, ui::font(30, ui::Face::Bold));
        line(root, y, ui::tr(Str::SendStopHint), ui::font(30));
        lv_obj_t *back = ui::button(root, ui::tr(Str::BackToList), [] { plat::wifi_send_list(); });
        lv_obj_align(back, LV_ALIGN_TOP_MID, 0, y + 8);
    }

    // The stock hint line (UsbVirtualDisk::HintText): the state, or what went wrong last.
    Str usb_hint(plat::UsbDrive state) const
    {
        switch (state) {
        case plat::UsbDrive::Starting:
            return Str::UsbHintEnabling;
        case plat::UsbDrive::Stopping:
            return Str::UsbHintDisabling;
        case plat::UsbDrive::Waiting:
            return usb_note_ == plat::UsbNote::StopFailed ? Str::UsbHintDisableFail : Str::UsbHintLocal;
        case plat::UsbDrive::InUse:
            return usb_note_ == plat::UsbNote::StopFailed ? Str::UsbHintDisableFail : Str::UsbHintHost;
        case plat::UsbDrive::Off:
            break;
        }
        switch (usb_note_) {
        case plat::UsbNote::NoCard:
            return Str::UsbHintNoSd;
        case plat::UsbNote::StartFailed:
            return Str::UsbHintEnableFail;
        default:
            return Str::UsbHintIdle;
        }
    }

    void line(lv_obj_t *root, int &y, const std::string &text, const lv_font_t *f)
    {
        lv_obj_t *l = ui::label(root, text, f);
        lv_obj_set_width(l, plat::SCREEN_W - 2 * ui::MARGIN);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(l, ui::MARGIN, y);
        lv_obj_update_layout(l); // a stock hint has two lines
        y += lv_obj_get_height(l) + 4;
    }

    void step(lv_obj_t *root, int &y, Str number, const char *text)
    {
        line(root, y, ui::tr(number), ui::font(30, ui::Face::Bold));
        line(root, y, text, ui::font(30));
    }

    void qr(lv_obj_t *root, int &y, const std::string &data)
    {
        constexpr int SIZE = 270;
        lv_obj_t *code = lv_qrcode_create(root);
        lv_qrcode_set_size(code, SIZE);
        lv_qrcode_set_dark_color(code, lv_color_black());
        lv_qrcode_set_light_color(code, lv_color_white());
        lv_qrcode_update(code, data.data(), data.size());
        lv_obj_set_pos(code, (plat::SCREEN_W - SIZE) / 2, y + 8);
        y += SIZE + 20;
    }

    void center(lv_obj_t *root, const char *text)
    {
        lv_obj_t *l = ui::label(root, text, ui::font(32));
        lv_obj_set_width(l, plat::SCREEN_W - 100);
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_center(l);
    }

    Tab tab_ = Tab::Ap; // set from the last use; the stock opens on the access point
    plat::NetInfo info_;
    bool tried_ = false;
    bool started_ = false;
    plat::UsbDrive usb_state_ = plat::UsbDrive::Off;
    plat::UsbNote usb_note_ = plat::UsbNote::None;
    plat::SendInfo send_;
    bool send_tried_ = false;
    std::string asked_ssid_; // the network whose wrong saved password was asked for already
};

} // namespace

std::unique_ptr<ui::Screen> make_transfer() { return std::make_unique<Transfer>(); }

} // namespace screens
