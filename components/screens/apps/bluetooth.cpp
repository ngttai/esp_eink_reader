// Bluetooth (Settings > Connections): the stock bluetooth_screen.cc in the esp_reader settings style. The name and
// firmware of the chip, a restart, then the four stock modes as a 2 x 2 grid with the description of the current
// one and a status line. A mode the chip firmware lacks (mode 5 on V1.00) stays offered and is reported.
// Mode 2 opens "Audio devices" (stock OpenAudioDevices): scan, tap to connect, then Music / Call. The last device
// connected is kept, and a restart connects it again, as the stock reset.
// Not yet: the keyboard test (mode 5), volume (later steps of the Bluetooth plan).
#include <algorithm>
#include <cstdio>
#include <cstdlib>

#include "screens/extra.hpp"

LV_FONT_DECLARE(font_awesome_30_1);

namespace screens {
namespace {

using ui::Str;
using plat::BtAction;
using plat::BtError;
using plat::BtMode;

constexpr int W = plat::SCREEN_W;
constexpr int H = plat::SCREEN_H;
constexpr int M = ui::MARGIN;
constexpr const char *ADDR_KEY = "bt_addr"; // the last device connected (mode 2)
constexpr const char *NAME_KEY = "bt_name";
constexpr int VOLUME_STEP = 10;

// Volume and mute of the ESP sounds (ui::Settings). A step changes the volume and switches mute off, then beeps
// at the new volume (modes 1 and 2; the number only in 3 and 5).
void volume_set(int v, bool mute, bool beep)
{
    ui::Settings &st = ui::settings();
    st.volume = LV_CLAMP(0, v, 100);
    st.mute = mute;
    ui::settings_save();
    if (beep && !mute && !plat::bt_poll().busy) {
        plat::bt_beep(st.volume);
    }
    ui::status_bar_update(); // the muted speaker on the status bar
    ui::redraw();
}

void volume_step(int dir) { volume_set(ui::settings().volume + dir * VOLUME_STEP, false, true); }

struct ModeEntry {
    BtMode mode;
    Str name;
    Str description;
};
constexpr ModeEntry MODES[] = {
    {BtMode::Local, Str::BtModeLocal, Str::BtDescLocal},
    {BtMode::Send, Str::BtModeSend, Str::BtDescSend},
    {BtMode::Receive, Str::BtModeReceive, Str::BtDescReceive},
    {BtMode::Keyboard, Str::BtModeKeyboard, Str::BtDescKeyboard},
};

const ModeEntry *entry(BtMode mode)
{
    for (const auto &m : MODES) {
        if (m.mode == mode) {
            return &m;
        }
    }
    return nullptr;
}

// A device by name when it has one (found by the last scan, or the kept one), else by address.
std::string device_name(const plat::BtInfo &bt, const std::string &addr)
{
    for (const auto &d : bt.devices) {
        if (d.addr == addr && !d.name.empty()) {
            return d.name;
        }
    }
    if (addr == plat::pref_get(ADDR_KEY, "") && !plat::pref_get(NAME_KEY, "").empty()) {
        return plat::pref_get(NAME_KEY, "");
    }
    return addr;
}

std::string format(Str id, const std::string &arg)
{
    char text[200];
    std::snprintf(text, sizeof(text), ui::tr(id), arg.c_str());
    return text;
}

// The status line: the command running, else how the last one ended.
std::string status(const plat::BtInfo &bt)
{
    if (!bt.ready) {
        return ui::tr(Str::BtNotReady);
    }
    if (bt.busy) {
        switch (bt.action) {
        case BtAction::Mode:
            return ui::tr(Str::BtSwitching);
        case BtAction::Restart:
            return ui::tr(Str::BtRestarting);
        case BtAction::Scan:
            return ui::tr(Str::BtScanning);
        case BtAction::Connect:
            return format(Str::BtConnecting, device_name(bt, bt.target));
        default:
            return ui::tr(Str::BtReading);
        }
    }
    switch (bt.error) {
    case BtError::NotSupported:
        return format(Str::BtNotSupported, bt.version.empty() ? "?" : bt.version);
    case BtError::NoReply:
        return ui::tr(Str::BtNoReply);
    case BtError::NotReady:
        return ui::tr(Str::BtNotReady);
    case BtError::Failed:
        if (bt.action == BtAction::Connect) {
            return format(Str::BtConnectFailed, device_name(bt, bt.target));
        }
        return ui::tr(bt.action == BtAction::Scan ? Str::BtNeedSend : Str::BtFailed);
    case BtError::None:
        break;
    }
    switch (bt.action) {
    case BtAction::Restart:
        return ui::tr(Str::BtRestarted);
    case BtAction::Mode:
        if (const ModeEntry *m = entry(bt.asked)) {
            return format(Str::BtModeSet, ui::tr(m->name));
        }
        break;
    case BtAction::Scan: {
        if (bt.devices.empty()) {
            return ui::tr(Str::BtNoneFound);
        }
        char text[120];
        std::snprintf(text, sizeof(text), ui::tr(Str::BtFound), static_cast<int>(bt.devices.size()));
        return text;
    }
    case BtAction::Connect:
        return format(Str::BtConnected, device_name(bt, bt.target));
    case BtAction::Music:
        return ui::tr(Str::BtMusicSet);
    case BtAction::Call:
        return ui::tr(Str::BtCallSet);
    default:
        break;
    }
    return std::string();
}

// A chip command from a tap; while another one runs (a scan takes ~13 s) say so instead of ignoring the tap.
std::function<void()> when_free(std::function<void()> fn)
{
    return [fn] {
        if (plat::bt_poll().busy) {
            ui::toast(ui::tr(Str::BtBusy));
        } else {
            fn();
        }
    };
}

lv_obj_t *status_label(lv_obj_t *root, const plat::BtInfo &bt, int y)
{
    lv_obj_t *s = ui::label(root, status(bt), ui::font(30, ui::Face::Bold));
    lv_obj_set_width(s, W - 2 * M);
    lv_obj_set_pos(s, M, y);
    return s;
}

// A name on the left, a value on the right; `tap` makes the row a button.
int row(lv_obj_t *root, int y, const std::string &name, const std::string &value, std::function<void()> tap,
        bool bold = false)
{
    constexpr int ROW_H = 76;
    lv_obj_t *r = ui::box(root);
    lv_obj_set_pos(r, M, y);
    lv_obj_set_size(r, W - 2 * M, ROW_H - 1);
    lv_obj_t *n = ui::label(r, name, ui::font(30, bold ? ui::Face::Bold : ui::Face::Sans));
    lv_label_set_long_mode(n, LV_LABEL_LONG_MODE_DOTS);
    // The name takes what it needs (the value keeps at least 240 px); the value gets the rest of the row.
    lv_point_t name_size;
    lv_text_get_size(&name_size, name.c_str(), lv_obj_get_style_text_font(n, LV_PART_MAIN), 0, 0, LV_COORD_MAX, LV_TEXT_FLAG_NONE);
    const int name_w = std::min<int>(name_size.x + 2, W - 2 * M - 250);
    lv_obj_set_size(n, name_w, lv_font_get_line_height(ui::font(30)));
    lv_obj_align(n, LV_ALIGN_LEFT_MID, 0, 0);
    lv_obj_t *v = ui::label(r, value, ui::font(30, bold ? ui::Face::Bold : ui::Face::Sans));
    lv_label_set_long_mode(v, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(v, W - 2 * M - name_w - 10, lv_font_get_line_height(ui::font(30)));
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_align(v, LV_ALIGN_RIGHT_MID, 0, 0);
    if (tap) {
        ui::on_click(r, std::move(tap));
    }
    ui::fill(root, M, y + ROW_H - 1, W - 2 * M, 1);
    return y + ROW_H;
}

// "Volume   [mute]  [-]  60  [+]": the mute button black while muted (the volume is kept).
int volume_row(lv_obj_t *root, int y)
{
    constexpr int ROW_H = 92, BW = 80;
    lv_obj_t *name = ui::label(root, ui::tr(Str::BtVolume), ui::font(30));
    lv_obj_set_pos(name, M, y + (ROW_H - lv_font_get_line_height(ui::font(30))) / 2);
    const bool muted = ui::settings().mute;
    // FONT_AWESOME_VOLUME_XMARK while muted, FONT_AWESOME_VOLUME_HIGH otherwise
    lv_obj_t *mute = ui::button(root, muted ? "\xef\x9a\xa9" : "\xef\x80\xa8", [muted] {
        volume_set(ui::settings().volume, !muted, muted);
    }, muted);
    lv_obj_set_size(mute, BW, 64);
    lv_obj_set_pos(mute, W - M - 4 * BW - 40, y + (ROW_H - 64) / 2);
    lv_obj_set_style_text_font(lv_obj_get_child(mute, 0), &font_awesome_30_1, 0);
    for (const int dir : {-1, 1}) {
        lv_obj_t *b = ui::button(root, dir < 0 ? "-" : "+", [dir] { volume_step(dir); }, false);
        lv_obj_set_size(b, BW, 64);
        lv_obj_set_pos(b, dir < 0 ? W - M - 3 * BW - 16 : W - M - BW, y + (ROW_H - 64) / 2);
        lv_obj_set_style_text_font(lv_obj_get_child(b, 0), ui::font(40), 0);
    }
    lv_obj_t *v = ui::label(root, std::to_string(ui::settings().volume), ui::font(30, ui::Face::Bold));
    lv_obj_set_width(v, BW + 16);
    lv_obj_set_style_text_align(v, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(v, W - M - 2 * BW - 8, y + (ROW_H - lv_font_get_line_height(ui::font(30))) / 2);
    ui::fill(root, M, y + ROW_H - 1, W - 2 * M, 1);
    return y + ROW_H;
}

// Draws again when the chip changed something (it answers on its own task).
class BtScreen : public ui::Screen {
public:
    // Also a connection the chip makes or loses by itself (it joins its last device on entering mode 2).
    void on_tick() override
    {
        const plat::BtInfo bt = plat::bt_poll();
        if (bt.changes != shown_ || bt.connected != connected_) {
            ui::redraw();
        }
    }
    bool allow_standby() const override { return !plat::bt_poll().busy; }

protected:
    plat::BtInfo poll()
    {
        plat::BtInfo bt = plat::bt_poll();
        shown_ = bt.changes;
        connected_ = bt.connected;
        if (bt.connected && bt.connected_addr.empty()) {
            bt.connected_addr = plat::pref_get(ADDR_KEY, ""); // connected by the chip itself: its last device
        }
        return bt;
    }

private:
    uint32_t shown_ = 0;
    bool connected_ = false;
};

// Mode 2: scan, the devices found (tap: connect; the connected one bold), Music / Call, the status.
class Devices : public BtScreen {
public:
    void build(lv_obj_t *root) override
    {
        const plat::BtInfo bt = poll();
        keep_connected(bt);
        int y = ui::header(root, ui::tr(Str::BtAudioDevices)) + 12;
        const bool send = bt.mode == BtMode::Send;
        const bool scanning = bt.busy && bt.action == BtAction::Scan;
        lv_obj_t *scan = ui::button(root, ui::tr(scanning ? Str::BtScanning : Str::BtScan), when_free([send] {
            if (send) {
                plat::bt_scan();
            }
        }), false);
        lv_obj_set_size(scan, W - 2 * M, 80);
        lv_obj_set_pos(scan, M, y);
        y += 96;
        // The list: the devices of the last scan, else the kept device; PER_PAGE a page.
        std::vector<plat::BtInfo::Device> list = bt.devices;
        const std::string kept = plat::pref_get(ADDR_KEY, "");
        if (list.empty() && !kept.empty()) {
            list.push_back({kept, plat::pref_get(NAME_KEY, "")});
        }
        const int pages = std::max<int>(1, (static_cast<int>(list.size()) + PER_PAGE - 1) / PER_PAGE);
        page_ = LV_CLAMP(0, page_, pages - 1);
        if (list.empty()) {
            lv_obj_t *hint = ui::label(root, ui::tr(send ? Str::BtScanHint : Str::BtNeedSend), ui::font(30));
            lv_obj_set_width(hint, W - 2 * M);
            lv_obj_set_pos(hint, M, y + 20);
        }
        for (int i = page_ * PER_PAGE; i < std::min<int>(list.size(), (page_ + 1) * PER_PAGE); ++i) {
            const auto d = list[static_cast<size_t>(i)];
            const bool on = bt.connected && d.addr == bt.connected_addr;
            const std::string tag = on ? ui::tr(Str::BtConnectedTag) : "";
            y = row(root, y, d.name.empty() ? d.addr : d.name, tag, when_free([d, send, on] {
                if (on) {
                    return; // already connected to it
                }
                if (send) {
                    plat::bt_connect(d.addr);
                }
            }), on);
        }
        // Bottom up: the page arrows (if any), Music / Call, the status above them.
        const int buttons_y = H - (pages > 1 ? 104 : 0) - 24 - 80;
        const int half = (W - 2 * M - 16) / 2;
        const struct {
            Str name;
            void (*fn)();
        } links[] = {{Str::BtMusic, plat::bt_music}, {Str::BtCall, plat::bt_call}};
        for (int i = 0; i < 2; ++i) {
            const auto fn = links[i].fn;
            const bool connected = bt.connected;
            lv_obj_t *b = ui::button(root, ui::tr(links[i].name), when_free([fn, connected] {
                if (connected) {
                    fn();
                } else {
                    ui::toast(ui::tr(Str::BtNeedConnect));
                }
            }), false);
            lv_obj_set_size(b, half, 80);
            lv_obj_set_pos(b, M + i * (half + 16), buttons_y);
        }
        status_label(root, bt, buttons_y - 96);
        ui::pager(root, page_, pages, [this, pages](int delta) {
            page_ = LV_CLAMP(0, page_ + delta, pages - 1);
            ui::redraw_screen();
        });
    }

    // Connected only while this page is up: the stock holds the audio power on its page only (not in mode 3).
    bool allow_standby() const override { return BtScreen::allow_standby() && !plat::bt_poll().connected; }

private:
    static constexpr int PER_PAGE = 6;

    // A connect that worked: keep the device, so a restart connects it again.
    static void keep_connected(const plat::BtInfo &bt)
    {
        if (!bt.busy && bt.action == BtAction::Connect && bt.error == BtError::None && bt.connected &&
                bt.connected_addr == bt.target && plat::pref_get(ADDR_KEY, "") != bt.target) {
            plat::pref_set(ADDR_KEY, bt.target);
            const std::string name = device_name(bt, bt.target);
            plat::pref_set(NAME_KEY, name == bt.target ? std::string() : name);
        }
    }

    int page_ = 0;
};

class Bluetooth : public BtScreen {
public:
    Bluetooth() { plat::bt_refresh(); }

    // VOL+ / VOL- on this page: the volume, as the stock side keys (elsewhere they turn pages); held: max / mute.
    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.key != plat::Key::VolUp && ev.key != plat::Key::VolDown) {
            return false;
        }
        const bool up = ev.key == plat::Key::VolUp;
        if (ev.type == plat::KeyType::Short) {
            volume_step(up ? 1 : -1);
        } else if (ev.type == plat::KeyType::Long) {
            // As the stock: hold VOL- to mute, hold VOL+ for the maximum.
            volume_set(up ? 100 : ui::settings().volume, !up, up);
            ui::toast(ui::tr(up ? Str::BtMaxVolume : Str::BtMuted));
        }
        return true;
    }

    void build(lv_obj_t *root) override
    {
        const plat::BtInfo bt = poll();
        int y = ui::header(root, "Bluetooth") + 8;
        const bool reading = bt.busy && bt.action == BtAction::Info;
        y = row(root, y, ui::tr(Str::BtName), reading ? ui::tr(Str::BtReading) : bt.name, nullptr);
        y = row(root, y, ui::tr(Str::BtFirmware), reading ? ui::tr(Str::BtReading) : bt.version,
                when_free([] { plat::bt_refresh(); }));
        y = row(root, y, ui::tr(Str::BtRestart), ">",
                when_free([] { plat::bt_restart(plat::pref_get(ADDR_KEY, "")); }));
        y = volume_row(root, y);
        y += 24;
        lv_obj_set_pos(ui::label(root, ui::tr(Str::BtModeTitle), ui::font(30)), M, y);
        y += 48;
        const int bw = (W - 2 * M - 16) / 2;
        for (int i = 0; i < 4; ++i) {
            const BtMode mode = MODES[i].mode;
            lv_obj_t *b = ui::button(root, ui::tr(MODES[i].name), when_free([mode] { plat::bt_set_mode(mode); }),
                                     bt.mode == mode);
            lv_obj_set_size(b, bw, 80);
            lv_obj_set_pos(b, M + (i % 2) * (bw + 16), y + (i / 2) * 96);
            lv_obj_t *l = lv_obj_get_child(b, 0);
            ui::fit(l, bw - 24, ui::font(25), 1);
            lv_obj_set_width(l, bw - 24);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_center(l);
        }
        y += 2 * 96 + 8;
        if (const ModeEntry *current = entry(bt.mode)) {
            // Mode 3: which name to look for on the phone.
            std::string text = ui::tr(current->description);
            if (bt.mode == BtMode::Receive && !bt.name.empty()) {
                text += " " + format(Str::BtReceiveHint, bt.name);
            }
            lv_obj_t *d = ui::label(root, text, ui::font(25));
            lv_obj_set_width(d, W - 2 * M);
            lv_obj_set_pos(d, M, y);
            lv_obj_update_layout(d);
            y += std::max<int>(72, lv_obj_get_height(d) + 16);
        } else {
            y += 72;
        }
        if (bt.mode == BtMode::Send) {
            // The connected device (or none yet) on the entry to its page.
            const std::string value = bt.connected ? device_name(bt, bt.connected_addr) : std::string();
            y = row(root, y, ui::tr(Str::BtAudioDevices), value.empty() ? ">" : value + "  >",
                    [] { ui::push(std::make_unique<Devices>()); });
            y += 8;
        } else {
            ui::fill(root, M, y, W - 2 * M, 1);
        }
        status_label(root, bt, y + 20);
    }
};

} // namespace

std::unique_ptr<ui::Screen> make_bluetooth() { return std::make_unique<Bluetooth>(); }

} // namespace screens
