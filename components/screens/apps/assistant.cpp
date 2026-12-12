// Ask AI: a Xiaozhi voice chat, as the Claw4 phone assistant, drawn for e-ink. The session starts when the page
// opens (speaker volume: the Bluetooth page volume) and stops when it closes. What the user said (as the server
// understood it) and the answer, one sentence at a time, show as a text chat: user bubbles on the right, answers on
// the left, notices centred. No typing, no wake word, no face. A big microphone button at the bottom starts and
// ends a conversation; its label says what the session does.
// E-ink: the page is built again only when the state or the texts change; the microphone level bar is resized in
// place at most 3 times a second. The chat shows the newest messages that fit; older ones are a page back (the
// "Earlier messages" button or PREV), not a scrolling list.
#include <cstdio>
#include <deque>
#include <vector>

#include "screens/extra.hpp"

namespace screens {
namespace {

using ui::Str;
using plat::AiError;
using plat::AiNotice;
using plat::AiRole;
using plat::AiState;

constexpr int W = plat::SCREEN_W;
constexpr int H = plat::SCREEN_H;
constexpr int M = ui::MARGIN;
constexpr size_t MAX_MESSAGES = 30;    // kept in RAM; the history is not saved
constexpr size_t MAX_BUBBLE_TEXT = 360; // answer sentences join one bubble up to this many bytes
constexpr int BUBBLE_W = W - 2 * M - 90; // widest bubble
constexpr int PAD_X = 20, PAD_Y = 12, GAP = 16;
constexpr int NAV_H = 60;               // "Earlier / Newer messages"
constexpr int MIC_AREA = 310;           // bottom part: microphone button, its label, the level bar
constexpr int MIC_D = 150;              // the round button
constexpr int LEVEL_W = 320, LEVEL_H = 20;
constexpr uint32_t LEVEL_MS = 400;      // the level bar at most this often
constexpr int VOLUME_STEP = 10;

const lv_color_t GRAY_FILL = lv_color_hex(0xDDDDDD);
const lv_color_t GRAY_TEXT = lv_color_hex(0x555555);
const lv_color_t GRAY_LINE = lv_color_hex(0x999999);

struct Message {
    AiRole role = AiRole::Notice;
    std::string text;
};

bool running(AiState s) { return s != AiState::Off && s != AiState::Failed; }
bool linked(AiState s)
{
    return s == AiState::Idle || s == AiState::Opening || s == AiState::Listening || s == AiState::Thinking ||
           s == AiState::Speaking;
}

std::string notice_text(const plat::AiMessage &m)
{
    switch (m.notice) {
    case AiNotice::ServerError:
        return ui::tr(Str::AiServerError);
    case AiNotice::LinkLost:
        return ui::tr(Str::AiLinkLost);
    case AiNotice::NoChannel:
        return ui::tr(Str::AiNoChannel);
    case AiNotice::NoAudio:
        return ui::tr(Str::AiNoAudio);
    case AiNotice::NotLocalMode:
        return ui::tr(Str::AiNotLocalMode);
    case AiNotice::None:
        break;
    }
    return m.text;
}

// The line under the title: how far the session is.
std::string status_text(const plat::AiInfo &ai)
{
    switch (ai.state) {
    case AiState::Starting:
        return ai.ssid.empty() ? ui::tr(Str::AiJoining) : std::string(ui::tr(Str::AiJoining)) + " " + ai.ssid;
    case AiState::Fetching:
        return ui::tr(Str::AiFetching);
    case AiState::Activate:
        return ui::tr(Str::AiActivateWait);
    case AiState::Connecting:
        return ui::tr(Str::AiConnecting);
    case AiState::Failed: // the panel says it
    case AiState::Off:
        return std::string();
    default: {
        char text[160];
        std::snprintf(text, sizeof(text), ui::tr(Str::AiConnected), ai.ssid.c_str());
        return text;
    }
    }
}

// The label under the microphone.
Str mic_text(AiState s)
{
    switch (s) {
    case AiState::Idle:
        return Str::AiTapToTalk;
    case AiState::Opening:
        return Str::AiOpening;
    case AiState::Listening:
        return Str::AiListening;
    case AiState::Thinking:
        return Str::AiThinking;
    case AiState::Speaking:
        return Str::AiSpeaking;
    default:
        return Str::AiWait;
    }
}

// A microphone drawn with boxes (the 30 px icon font is too small for the button): capsule, cradle, stem, base.
// The drawing is 72 x 106 in a box of its own, centred in the button (inside its border).
void draw_mic(lv_obj_t *button, lv_color_t c)
{
    constexpr int ICON_W = 72, ICON_H = 106, TOP = 24; // the shapes below span y 24..130
    lv_obj_t *parent = ui::box(button);
    lv_obj_set_size(parent, ICON_W, ICON_H);
    lv_obj_align(parent, LV_ALIGN_CENTER, 0, 0);
    // positions below are as drawn for a 150 px button: shift them to the icon box
    const int cx = ICON_W / 2;
    lv_obj_t *capsule = ui::fill(parent, cx - 20, 24 - TOP, 40, 68);
    lv_obj_set_style_bg_color(capsule, c, 0);
    lv_obj_set_style_radius(capsule, 20, 0);
    lv_obj_t *cradle = ui::box(parent);
    lv_obj_set_pos(cradle, cx - 36, 54 - TOP);
    lv_obj_set_size(cradle, 72, 58);
    lv_obj_set_style_border_width(cradle, 6, 0);
    lv_obj_set_style_border_color(cradle, c, 0);
    lv_obj_set_style_border_side(cradle, static_cast<lv_border_side_t>(LV_BORDER_SIDE_LEFT | LV_BORDER_SIDE_RIGHT |
                                                                      LV_BORDER_SIDE_BOTTOM), 0);
    lv_obj_set_style_radius(cradle, 36, 0);
    lv_obj_t *stem = ui::fill(parent, cx - 3, 112 - TOP, 6, 14);
    lv_obj_set_style_bg_color(stem, c, 0);
    lv_obj_t *base = ui::fill(parent, cx - 22, 124 - TOP, 44, 6);
    lv_obj_set_style_bg_color(base, c, 0);
    lv_obj_set_style_radius(base, 3, 0);
}

class Assistant : public ui::Screen {
public:
    Assistant() { start(); }
    ~Assistant() override { plat::ai_stop(); }

    bool allow_standby() const override { return !running(plat::ai_poll().state); }

    void on_tick() override
    {
        plat::AiInfo ai = plat::ai_poll();
        // Back from the Wi-Fi page (the session was stopped to free the radio). A start refused (an earlier session
        // still stopping) is tried again once a second, not at every tick.
        if (ai.state == AiState::Off && plat::millis() - start_ms_ >= 1000) {
            start();
            ai = plat::ai_poll();
        }
        bool changed = ai.state != shown_.state || ai.error != shown_.error || ai.code != shown_.code ||
                       ai.ssid != shown_.ssid;
        plat::AiMessage m;
        while (plat::ai_take(m)) {
            add(m);
            changed = true;
        }
        if (changed) {
            ui::redraw();
            return;
        }
        // The level bar alone: resized in place, not the whole page.
        if (ai.state == AiState::Listening && level_ != nullptr && plat::millis() - level_ms_ >= LEVEL_MS) {
            const int w = (LEVEL_W - 8) * LV_CLAMP(0, ai.mic_level, 100) / 100;
            const int step = w / 16 * 16; // coarse steps: no refresh for small changes
            if (step != lv_obj_get_width(level_)) {
                lv_obj_set_width(level_, step);
                level_ms_ = plat::millis();
            }
        }
    }

    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.key == plat::Key::VolUp || ev.key == plat::Key::VolDown) {
            if (ev.type == plat::KeyType::Short) {
                volume_step(ev.key == plat::Key::VolUp ? 1 : -1);
            }
            return true;
        }
        if (ev.type != plat::KeyType::Short) {
            return false;
        }
        if (ev.key == plat::Key::Prev && older_) {
            older();
            return true;
        }
        if (ev.key == plat::Key::Next && !pages_.empty()) {
            newer();
            return true;
        }
        return false;
    }

    void build(lv_obj_t *root) override
    {
        level_ = nullptr;
        older_ = false;
        const plat::AiInfo ai = plat::ai_poll();
        shown_ = ai;
        int y = ui::header(root, ui::tr(Str::AskAI));
        lv_obj_t *status = ui::label(root, status_text(ai), ui::font(25));
        lv_obj_set_style_text_color(status, GRAY_TEXT, 0);
        lv_obj_set_style_text_align(status, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(status, M, y - 6);
        ui::fit(status, W - 2 * M, ui::font(25), 1);
        y += 40;
        switch (ai.state) {
        case AiState::Activate:
            activate(root, y, ai);
            return;
        case AiState::Failed:
            failed(root, y, ai);
            return;
        default:
            break;
        }
        chat(root, y, H - MIC_AREA - 10);
        mic(root, ai);
    }

private:
    void start()
    {
        start_ms_ = plat::millis();
        plat::ai_start(ui::settings().volume);
        shown_ = plat::AiInfo();
    }

    void volume_step(int dir)
    {
        ui::Settings &st = ui::settings();
        st.volume = LV_CLAMP(0, st.volume + dir * VOLUME_STEP, 100);
        st.mute = false;
        ui::settings_save();
        plat::ai_volume(st.volume);
        ui::status_bar_update();
        char text[60];
        std::snprintf(text, sizeof(text), ui::tr(Str::AiVolume), st.volume);
        ui::toast(text);
    }

    // A new text: answer sentences join the last answer until the user speaks again (fewer, fuller bubbles).
    void add(const plat::AiMessage &m)
    {
        const std::string text = m.role == AiRole::Notice ? notice_text(m) : m.text;
        if (text.empty()) {
            return;
        }
        if (m.role == AiRole::Assistant && !messages_.empty() && messages_.back().role == AiRole::Assistant &&
                messages_.back().text.size() + text.size() < MAX_BUBBLE_TEXT) {
            messages_.back().text += " " + text;
        } else {
            messages_.push_back({m.role, text});
            while (messages_.size() > MAX_MESSAGES) {
                messages_.pop_front();
            }
        }
        // Something new: back to the newest page.
        skip_ = 0;
        pages_.clear();
    }

    void older()
    {
        pages_.push_back(skip_);
        skip_ = static_cast<int>(messages_.size()) - first_;
        ui::redraw(); // partial refresh: a page change flashed the whole panel at every page
    }

    void newer()
    {
        skip_ = pages_.back();
        pages_.pop_back();
        ui::redraw();
    }

    // The text area of a message: its width and height when wrapped.
    static lv_point_t text_size(const Message &m)
    {
        const bool notice = m.role == AiRole::Notice;
        const lv_font_t *f = ui::font(notice ? 25 : 30);
        lv_point_t size;
        lv_text_get_size(&size, m.text.c_str(), f, 0, 0, notice ? W - 2 * M : BUBBLE_W - 2 * PAD_X,
                         LV_TEXT_FLAG_NONE);
        return size;
    }
    static int height(const Message &m)
    {
        const lv_point_t size = text_size(m);
        return m.role == AiRole::Notice ? size.y : size.y + 2 * PAD_Y;
    }

    // The newest messages that fit between top and bottom (skip_ newer ones are on later pages).
    void chat(lv_obj_t *root, int top, int bottom)
    {
        const int n = static_cast<int>(messages_.size());
        if (n == 0) {
            lv_obj_t *hint = ui::label(root, ui::tr(Str::AiTapHint), ui::font(30));
            lv_obj_set_style_text_color(hint, GRAY_TEXT, 0);
            lv_obj_set_width(hint, W - 2 * M);
            lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(hint, M, top + (bottom - top) / 2 - 40);
            return;
        }
        skip_ = LV_CLAMP(0, skip_, n - 1);
        const int end = n - skip_;
        int avail = bottom - top;
        if (skip_ > 0) {
            avail -= NAV_H + GAP;
        }
        int used = 0, first = end;
        while (first > 0) {
            const int h = height(messages_[static_cast<size_t>(first - 1)]);
            const int need = used + (used > 0 ? GAP : 0) + h;
            const int reserve = first - 1 > 0 ? NAV_H + GAP : 0;
            if (used > 0 && need + reserve > avail) {
                break;
            }
            used = need;
            --first;
        }
        first_ = first;
        older_ = first > 0;
        int y = top;
        if (older_) {
            y = nav(root, y, Str::AiOlder, [this] { older(); }) + GAP;
        }
        const int last_bottom = skip_ > 0 ? bottom - NAV_H - GAP : bottom;
        for (int i = first; i < end; ++i) {
            y = bubble(root, y, messages_[static_cast<size_t>(i)], last_bottom - y) + GAP;
        }
        if (skip_ > 0) {
            nav(root, bottom - NAV_H, Str::AiNewer, [this] { newer(); });
        }
    }

    static int nav(lv_obj_t *root, int y, Str text, std::function<void()> fn)
    {
        lv_obj_t *b = ui::button(root, ui::tr(text), std::move(fn));
        lv_obj_set_size(b, W - 2 * M, NAV_H);
        lv_obj_set_pos(b, M, y);
        lv_obj_set_style_border_width(b, 2, 0);
        lv_obj_set_style_text_font(lv_obj_get_child(b, 0), ui::font(25), 0);
        return y + NAV_H;
    }

    // One message from y; `room` caps a single message taller than the whole area. Returns its bottom.
    static int bubble(lv_obj_t *root, int y, const Message &m, int room)
    {
        const lv_point_t size = text_size(m);
        if (m.role == AiRole::Notice) {
            lv_obj_t *l = ui::label(root, m.text, ui::font(25));
            lv_obj_set_style_text_color(l, GRAY_TEXT, 0);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            const int h = LV_MIN(size.y, room);
            lv_obj_set_size(l, W - 2 * M, h);
            lv_label_set_long_mode(l, size.y > h ? LV_LABEL_LONG_MODE_DOTS : LV_LABEL_LONG_MODE_WRAP);
            lv_obj_set_pos(l, M, y);
            return y + h;
        }
        const bool user = m.role == AiRole::User;
        const int th = LV_MIN(size.y, room - 2 * PAD_Y);
        const int bw = size.x + 2 * PAD_X + 2;
        lv_obj_t *b = ui::box(root);
        lv_obj_set_size(b, bw, th + 2 * PAD_Y);
        lv_obj_set_pos(b, user ? W - M - bw : M, y);
        lv_obj_set_style_bg_color(b, user ? GRAY_FILL : lv_color_white(), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(b, 2, 0);
        lv_obj_set_style_border_color(b, lv_color_black(), 0);
        lv_obj_set_style_radius(b, 18, 0);
        lv_obj_t *l = ui::label(b, m.text, ui::font(30));
        lv_obj_set_size(l, size.x + 2, th);
        lv_label_set_long_mode(l, size.y > th ? LV_LABEL_LONG_MODE_DOTS : LV_LABEL_LONG_MODE_WRAP);
        lv_obj_set_pos(l, PAD_X, PAD_Y);
        return y + th + 2 * PAD_Y;
    }

    // The round button, its label, and while listening the microphone level.
    void mic(lv_obj_t *root, const plat::AiInfo &ai)
    {
        const int top = H - MIC_AREA;
        ui::fill(root, M, top, W - 2 * M, 1);
        const bool active = ai.state == AiState::Listening;
        const bool enabled = ai.state == AiState::Idle || ai.state == AiState::Listening ||
                             ai.state == AiState::Thinking || ai.state == AiState::Speaking;
        lv_obj_t *b = ui::box(root);
        lv_obj_set_size(b, MIC_D, MIC_D);
        lv_obj_set_pos(b, (W - MIC_D) / 2, top + 22);
        lv_obj_set_style_radius(b, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_bg_color(b, active ? lv_color_black() : lv_color_white(), 0);
        lv_obj_set_style_bg_opa(b, LV_OPA_COVER, 0);
        lv_obj_set_style_border_width(b, 5, 0);
        lv_obj_set_style_border_color(b, enabled ? lv_color_black() : GRAY_LINE, 0);
        draw_mic(b, active ? lv_color_white() : enabled ? lv_color_black() : GRAY_LINE);
        if (enabled) {
            ui::on_click(b, [] {
                plat::ai_button();
                ui::redraw();
            });
        }
        lv_obj_t *l = ui::label(root, ui::tr(mic_text(ai.state)), ui::font(30, linked(ai.state) ? ui::Face::Bold
                                                                                                : ui::Face::Sans));
        lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(l, M, top + 22 + MIC_D + 18);
        ui::fit(l, W - 2 * M, ui::font(25), 2);
        if (active) {
            lv_obj_t *frame = ui::box(root);
            lv_obj_set_size(frame, LEVEL_W, LEVEL_H);
            lv_obj_set_pos(frame, (W - LEVEL_W) / 2, H - 52);
            lv_obj_set_style_border_width(frame, 2, 0);
            lv_obj_set_style_border_color(frame, lv_color_black(), 0);
            lv_obj_set_style_radius(frame, 4, 0);
            const int w = (LEVEL_W - 8) * LV_CLAMP(0, ai.mic_level, 100) / 100 / 16 * 16;
            // Valid until the next build: on_tick only runs while this page is on top, and is built again first.
            level_ = ui::fill(frame, 4, 4, w, LEVEL_H - 8);
            level_ms_ = plat::millis();
        }
    }

    // A new device: the code to add on xiaozhi.me; the session asks again by itself.
    void activate(lv_obj_t *root, int y, const plat::AiInfo &ai)
    {
        y += 80;
        lv_obj_t *t = ui::label(root, ui::tr(Str::AiActivateTitle), ui::font(36, ui::Face::Bold));
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(t, M, y);
        y += ui::fit(t, W - 2 * M, ui::font(30, ui::Face::Bold), 2) + 60;
        lv_obj_t *frame = ui::box(root);
        lv_obj_set_size(frame, W - 2 * M, 200);
        lv_obj_set_pos(frame, M, y);
        lv_obj_set_style_border_width(frame, 3, 0);
        lv_obj_set_style_border_color(frame, lv_color_black(), 0);
        lv_obj_set_style_radius(frame, 18, 0);
        lv_obj_t *code = ui::label(frame, ai.code, ui::font(110, ui::Face::Bold));
        lv_obj_set_style_text_letter_space(code, 14, 0);
        lv_obj_center(code);
        y += 200 + 50;
        lv_obj_t *body = ui::label(root, ui::tr(Str::AiActivateBody), ui::font(30));
        lv_obj_set_width(body, W - 2 * M);
        lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(body, M, y);
    }

    // The session gave up: why, and Try again (Wi-Fi settings too when no network could be joined).
    void failed(lv_obj_t *root, int y, const plat::AiInfo &ai)
    {
        Str why = Str::AiNoLink;
        switch (ai.error) {
        case AiError::RadioBusy:
            why = Str::AiRadioBusy;
            break;
        case AiError::NoNetwork:
            why = Str::AiNoNetwork;
            break;
        case AiError::NoServer:
            why = Str::AiNoServer;
            break;
        default:
            break;
        }
        y += 160;
        lv_obj_t *t = ui::label(root, ui::tr(Str::AiFailedTitle), ui::font(36, ui::Face::Bold));
        lv_obj_set_style_text_align(t, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(t, M, y);
        y += ui::fit(t, W - 2 * M, ui::font(30, ui::Face::Bold), 2) + 40;
        lv_obj_t *body = ui::label(root, ui::tr(why), ui::font(30));
        lv_obj_set_width(body, W - 2 * M);
        lv_obj_set_style_text_align(body, LV_TEXT_ALIGN_CENTER, 0);
        lv_obj_set_pos(body, M, y);
        int by = H - 200;
        lv_obj_t *retry = ui::button(root, ui::tr(Str::Retry), [] {
            plat::ai_stop();
            plat::ai_start(ui::settings().volume);
            ui::redraw();
        }, true);
        lv_obj_set_size(retry, W - 2 * M, 88);
        lv_obj_set_pos(retry, M, by);
        if (ai.error == AiError::NoNetwork) {
            by -= 104;
            lv_obj_t *wifi = ui::button(root, ui::tr(Str::AiWifiSettings), [] {
                plat::ai_stop(); // frees the radio for the scan; the session starts again on return
                ui::push(make_wifi());
            });
            lv_obj_set_size(wifi, W - 2 * M, 88);
            lv_obj_set_pos(wifi, M, by);
        }
    }

    plat::AiInfo shown_;
    std::deque<Message> messages_;
    int skip_ = 0;            // newest messages not shown (a page back in the history)
    std::vector<int> pages_;  // skip_ of the pages before, for "Newer messages"
    int first_ = 0;           // the first message shown
    bool older_ = false;      // older messages than those shown
    lv_obj_t *level_ = nullptr;
    uint32_t level_ms_ = 0;
    uint32_t start_ms_ = 0;
};

} // namespace

std::unique_ptr<ui::Screen> make_assistant() { return std::make_unique<Assistant>(); }

} // namespace screens
