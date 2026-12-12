// PC implementation of platform.hpp: an in-memory panel, scripted input. Used to render and check the screens.
#include "platform_sim.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <vector>

namespace sim {
bool save(const std::string &path);
extern std::string sleep_image;
extern int black_depth;
extern int light;
extern int accel[3];
extern bool motion;
extern std::string ai_code;
extern plat::AiError ai_fail;
extern int ai_mic;
extern int ai_starts;
extern int ai_stops;
extern int ai_buttons;
extern int ai_vol;
}

namespace plat {
namespace {

std::vector<uint8_t> s_fb(SCREEN_W * SCREEN_H, 0xFF);
std::map<std::string, std::string> s_prefs;
std::map<Asset, std::vector<uint8_t>> s_assets;
std::deque<KeyEvent> s_keys;
std::deque<TouchState> s_touch;
TouchState s_last;
uint32_t s_ms = 1000;
std::tm s_time{};
bool s_card = true;

} // namespace

bool init()
{
    s_time.tm_year = 126;
    s_time.tm_mon = 10;
    s_time.tm_mday = 29;
    s_time.tm_wday = 0;
    s_time.tm_hour = 12;
    s_time.tm_min = 45;
    return true;
}

void display_flush(int x1, int y1, int x2, int y2, const uint8_t *gray8)
{
    for (int y = y1; y < y2; ++y) {
        std::memcpy(&s_fb[y * SCREEN_W + x1], gray8 + (y - y1) * (x2 - x1), x2 - x1);
    }
}
void display_commit(Refresh, bool screen_change)
{
    ++sim::commits;
    sim::screen_changes += screen_change ? 1 : 0;
}
bool display_busy() { return false; }
void display_wait_idle() {}

TouchState touch_read()
{
    if (!s_touch.empty()) {
        s_last = s_touch.front();
        s_touch.pop_front();
    }
    TouchState t = s_last;
    t.more = false;
    return t;
}
bool poll_key(KeyEvent &event)
{
    if (s_keys.empty()) {
        return false;
    }
    event = s_keys.front();
    s_keys.pop_front();
    return true;
}

void vibrate(uint32_t) {}
void light_set(int brightness, int) { sim::light = brightness; }

bool motion_start()
{
    sim::motion = true;
    return true;
}
void motion_stop() { sim::motion = false; }
bool motion_read(int &x, int &y, int &z)
{
    if (!sim::motion) {
        return false;
    }
    x = sim::accel[0];
    y = sim::accel[1];
    z = sim::accel[2];
    return true;
}
bool black_depth_set(int level)
{
    sim::black_depth = level;
    return true;
}
bool black_depth_available() { return true; }
bool time_get(std::tm &out)
{
    out = s_time;
    return true;
}
void time_set(const std::tm &local) { s_time = local; }
namespace {
int s_utc_offset = 7 * 3600;
}
int utc_offset() { return s_utc_offset; }
void utc_offset_set(int seconds) { s_utc_offset = seconds; }
Battery battery_get() { return {82, false, 3987, -142}; }
bool wifi_scan_start() { return true; }
bool wifi_scan_take(std::vector<WifiSeen> &nets)
{
    nets = {{"Nha minh 5G", false}, {"Quan ca phe Ben Song - tang hai", false}, {"TP-Link_4F2A", false}, {"FPT Telecom", true}};
    return true;
}
std::vector<std::string> wifi_saved()
{
    std::vector<std::string> out;
    const std::string list = pref_get("wifi_list", "");
    size_t at = 0;
    while (at < list.size()) {
        const size_t end = std::min(list.find('\n', at), list.size());
        out.push_back(list.substr(at, list.find('\t', at) - at));
        at = end + 1;
    }
    return out;
}
void wifi_save(const std::string &ssid, const std::string &password)
{
    wifi_forget(ssid);
    const std::string list = pref_get("wifi_list", "");
    pref_set("wifi_list", ssid + "\t" + password + (list.empty() ? "" : "\n" + list));
}
void wifi_forget(const std::string &ssid)
{
    const std::string list = pref_get("wifi_list", "");
    std::string kept;
    size_t at = 0;
    while (at < list.size()) {
        const size_t end = std::min(list.find('\n', at), list.size());
        const std::string line = list.substr(at, end - at);
        if (line.compare(0, ssid.size() + 1, ssid + "\t") != 0) {
            kept += (kept.empty() ? "" : "\n") + line;
        }
        at = end + 1;
    }
    pref_set("wifi_list", kept);
}
bool battery_empty() { return false; }
namespace {
int s_charge_ma = 1000;
}
int charge_current_ma() { return s_charge_ma; }
bool set_charge_current_ma(int ma)
{
    if (ma != 500 && ma != 1000 && ma != 1500) {
        return false;
    }
    s_charge_ma = ma;
    return true;
}
Wake sleep(uint32_t)
{
    ++sim::sleeps;
    if (!sim::sleep_image.empty()) {
        sim::save(sim::sleep_image);
        sim::sleep_image.clear();
    }
    return Wake::Key;
}
void power_off() { ++sim::power_offs; }
uint32_t millis() { return s_ms; }

namespace {
UsbDrive s_usb = UsbDrive::Off;
UsbNote s_usb_note = UsbNote::None;
} // namespace
// The sim drive comes on at once; sim::usb_host() and sim::usb_eject() play the computer.
bool usb_drive_start()
{
    if (s_usb != UsbDrive::Off) {
        return false;
    }
    if (!s_card) {
        s_usb_note = UsbNote::NoCard;
        return false;
    }
    s_usb = UsbDrive::Waiting;
    return true;
}
void usb_drive_stop(bool) { s_usb = UsbDrive::Off; }
UsbDrive usb_drive_state() { return s_usb; }
UsbNote usb_drive_take_note()
{
    const UsbNote note = s_usb_note;
    s_usb_note = UsbNote::None;
    return note;
}

bool sd_mounted() { return s_card && s_usb == UsbDrive::Off; }
std::string sd_root() { return sim::card_dir; }
bool sd_space(uint64_t &total, uint64_t &free_bytes)
{
    total = 15931539456ULL;
    free_bytes = 14200000000ULL;
    return true;
}
std::string pref_get(const std::string &key, const std::string &fallback)
{
    const auto it = s_prefs.find(key);
    return it == s_prefs.end() ? fallback : it->second;
}
void pref_set(const std::string &key, const std::string &value) { s_prefs[key] = value; }

bool s_hotspot = false; // net_start() .. net_stop()

// As the device: the hotspot password is kept; a new one after net_new_password() (the sim takes them in turn).
bool net_start(NetInfo &info)
{
    static const char *const made[] = {"k7m2p9qx4t", "n4w8c3r6ya", "p2h9t5vx7e"};
    static int next = 0;
    std::string pass = pref_get("ap_pass", "");
    if (pass.size() < 8) {
        pass = made[next++ % 3];
        pref_set("ap_pass", pass);
    }
    info = {"esp_reader-1C29", pass, "http://192.168.4.1/", 0};
    s_hotspot = true;
    return true;
}
void net_poll(NetInfo &) {}
void net_stop() { s_hotspot = false; }
void net_new_password() { pref_set("ap_pass", ""); }

// Wi-Fi transfer over a network: the sim scan list is on the air; a saved one is joined at once. The password
// "wrongpass1" fails as a wrong password.
namespace {
SendInfo s_send;
}
void wifi_send_list()
{
    if (s_send.state == SendState::Off) {
        return;
    }
    std::vector<WifiSeen> seen;
    (void)wifi_scan_take(seen);
    std::vector<std::string> air;
    for (const auto &n : seen) {
        air.push_back(n.ssid);
    }
    const std::vector<std::string> saved = wifi_saved();
    s_send.nets.clear();
    for (const auto &name : saved) {
        if (std::find(air.begin(), air.end(), name) != air.end()) {
            s_send.nets.push_back({name, true, false});
        }
    }
    for (const auto &name : air) {
        if (std::find(saved.begin(), saved.end(), name) == saved.end()) {
            s_send.nets.push_back({name, false, name == "FPT Telecom"});
        }
    }
    s_send.state = SendState::Listed;
    s_send.ssid.clear();
    s_send.url.clear();
    s_send.error = SendError::None;
}
void wifi_send_join(const std::string &ssid, const std::string &password)
{
    if (s_send.state == SendState::Off) {
        return;
    }
    const auto saved = wifi_saved();
    const bool known = std::find(saved.begin(), saved.end(), ssid) != saved.end();
    if (password == "wrongpass1" || (!known && password.empty() && ssid != "FPT Telecom")) {
        s_send.state = SendState::Listed;
        s_send.error = SendError::WrongPassword;
        s_send.error_ssid = ssid;
        return;
    }
    if (!password.empty() || !known) {
        wifi_save(ssid, password);
    }
    s_send.state = SendState::Ready;
    s_send.ssid = ssid;
    s_send.url = "http://192.168.1.23/";
    s_send.error = SendError::None;
}
bool wifi_send_start()
{
    if (s_send.state != SendState::Off) {
        return false;
    }
    s_send = SendInfo();
    s_send.state = SendState::Listed;
    wifi_send_list();
    for (const auto &n : s_send.nets) {
        if (n.saved) {
            wifi_send_join(n.ssid, "");
            break;
        }
    }
    return true;
}
SendInfo wifi_send_poll() { return s_send; }
void wifi_send_stop() { s_send = SendInfo(); }

bool web_fetch_start(const std::string &, std::string (*)(const std::string &), bool) { return false; }
namespace {
ClockSync s_clock_sync = ClockSync::Idle;
}
// The sim has no network: a sync "succeeds" at once so the page shows its result.
bool clock_sync_start()
{
    s_clock_sync = ClockSync::Done;
    return true;
}
ClockSync clock_sync_status() { return s_clock_sync; }
bool web_fetch_take(std::string &, std::string &) { return false; }

const uint8_t *asset(Asset id, size_t &size)
{
    auto &data = s_assets[id];
    if (data.empty()) {
        const char *name = id == Asset::FontSansBold ? "BeVietnamPro-SemiBold.ttf"
                           : id == Asset::FontSerif ? "NotoSerif-Regular.ttf"
                           : id == Asset::FontSerifItalic ? "NotoSerif-Italic.ttf" : "BeVietnamPro-Regular.ttf";
        std::ifstream f(sim::asset_dir + "/" + name, std::ios::binary);
        data.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        if (data.empty()) {
            std::fprintf(stderr, "missing asset %s\n", name);
            std::exit(1);
        }
    }
    size = data.size();
    return data.data();
}

About about()
{
    About a;
    a.firmware = "0.2.0-abc1234-dirty";
    a.build = "Nov 30 2026 12:00:00";
    a.chip = "ESP32S31 rev 0.0";
    a.cores = 2;
    a.flash_mb = 16;
    a.psram_mb = 16;
    a.mac = "00:00:00:00:00:00";
    a.model = "Metalio E-Ink 4 Plus";
    return a;
}

void log_to_card(bool) {}
bool log_clear() { return true; }

std::string device_info() { return "esp_reader (PC simulator)\nMetalio E-Ink 4 Plus"; }

// Update: a fake image is a text file "esp_reader <version> <built>" (Found), "same ..." (Same), "other ..."
// (OtherProject); anything else is not an app. Writing takes 3 s (simulated).
UpdateState s_update = UpdateState::Idle;
uint32_t s_update_from = 0;

UpdateFile update_find()
{
    UpdateFile out;
    const std::string dir = sim::card_dir + "/update";
    if (!s_card || !std::filesystem::is_directory(dir)) {
        return out;
    }
    std::vector<std::string> bins;
    for (const auto &e : std::filesystem::directory_iterator(dir)) {
        if (e.path().extension() == ".bin") {
            bins.push_back(e.path().string());
        }
    }
    std::sort(bins.begin(), bins.end());
    for (const auto &path : bins) {
        UpdateFile f;
        f.path = path;
        std::FILE *file = std::fopen(path.c_str(), "rb");
        char word[32] = "", version[32] = "", built[64] = "";
        if (file != nullptr) {
            (void)std::fscanf(file, "%31s %31s %63[^\n]", word, version, built);
            std::fclose(file);
        }
        f.size = static_cast<size_t>(std::filesystem::file_size(path));
        f.version = version;
        f.built = built;
        f.check = std::strcmp(word, "esp_reader") == 0 ? UpdateCheck::Found
                  : std::strcmp(word, "same") == 0    ? UpdateCheck::Same
                  : std::strcmp(word, "other") == 0   ? UpdateCheck::OtherProject
                                                      : UpdateCheck::NotApp;
        if (out.check == UpdateCheck::None || f.check == UpdateCheck::Found) {
            out = f;
        }
        if (f.check == UpdateCheck::Found) {
            break;
        }
    }
    return out;
}

bool update_start(const std::string &)
{
    if (s_update == UpdateState::Writing) {
        return false;
    }
    s_update = UpdateState::Writing;
    s_update_from = s_ms;
    return true;
}

UpdateProgress update_poll()
{
    UpdateProgress p;
    if (s_update == UpdateState::Writing && s_ms - s_update_from >= 3000) {
        s_update = UpdateState::Done;
    }
    p.state = s_update;
    p.percent = s_update == UpdateState::Done ? 100 : static_cast<int>((s_ms - s_update_from) / 30);
    return p;
}

// Online: the check takes 1 s; sim::online_release is the tag it finds ("" = no network). The download is the
// same simulated write.
OnlineCheck s_online = OnlineCheck::Idle;
uint32_t s_online_from = 0;

std::string update_repo() { return "ngttai/esp_eink_reader"; }

bool update_online_check()
{
    s_online = OnlineCheck::Checking;
    s_online_from = s_ms;
    return true;
}

UpdateOnline update_online()
{
    if (s_online == OnlineCheck::Checking && s_ms - s_online_from >= 1000) {
        s_online = sim::online_release.empty()      ? OnlineCheck::NoNetwork
                   : sim::online_release == "0.2.0" ? OnlineCheck::UpToDate
                                                    : OnlineCheck::Found;
    }
    UpdateOnline o;
    o.state = s_online;
    o.version = sim::online_release;
    o.size = 4711136;
    return o;
}

bool update_online_start() { return update_start(""); }

void restart()
{
    ++sim::restarts;
    s_update = UpdateState::Idle;
    s_online = OnlineCheck::Idle;
}

void app_confirm() {}

// Bluetooth: a chip like the one on the test device (V1.00: no mode 5). A command ends 1.5 s (simulated) later.
BtInfo s_bt;
uint32_t s_bt_due = 0;
BtMode s_bt_mode = BtMode::Local;

bool s_bt_connected = false;
uint32_t s_bt_heard = 0;

void bt_post(BtAction action, BtMode mode, const std::string &addr = std::string())
{
    if (s_bt.busy) {
        return;
    }
    s_bt.busy = true;
    s_bt.action = action;
    if (action == BtAction::Mode) {
        s_bt.asked = mode;
    }
    if (action == BtAction::Connect || (action == BtAction::Restart && !addr.empty())) {
        s_bt.target = addr;
    }
    s_bt.error = BtError::None;
    ++s_bt.changes;
    s_bt_due = s_ms + (action == BtAction::Scan ? 10000 : 1500);
}

void bt_refresh() { bt_post(BtAction::Info, BtMode::Unknown); }
void bt_set_mode(BtMode mode) { bt_post(BtAction::Mode, mode); }
void bt_restart(const std::string &reconnect) { bt_post(BtAction::Restart, BtMode::Unknown, reconnect); }
void bt_scan() { bt_post(BtAction::Scan, BtMode::Unknown); }
void bt_connect(const std::string &addr) { bt_post(BtAction::Connect, BtMode::Unknown, addr); }
void bt_music() { bt_post(BtAction::Music, BtMode::Unknown); }
void bt_call() { bt_post(BtAction::Call, BtMode::Unknown); }
void bt_beep(int volume)
{
    if (s_bt_mode == BtMode::Local || s_bt_mode == BtMode::Send) {
        ++sim::beeps;
        sim::beep_volume = volume;
    }
}

BtInfo bt_poll()
{
    if (s_bt.busy && s_ms >= s_bt_due) {
        s_bt.busy = false;
        ++s_bt.changes;
        if (s_bt.action == BtAction::Info) {
            s_bt.version = "V1.00";
            s_bt.name = "BH1098_cloud_z";
        } else if (s_bt.action == BtAction::Mode) {
            if (s_bt.asked == BtMode::Keyboard) {
                s_bt.error = BtError::NotSupported;
            } else {
                s_bt_mode = s_bt.asked;
                s_bt_connected = s_bt_connected && s_bt_mode == BtMode::Send;
            }
        } else if (s_bt.action == BtAction::Scan) {
            // Two named speakers and one without a name; the last one never answers a connect.
            s_bt.devices = {{"F44EFD123456", "JBL Go 3"}, {"1C2904D3C6AA", "BH1098_claw4"}, {"A1B2C3D4E5F6", ""}};
            s_bt.error = s_bt_mode == BtMode::Send ? BtError::None : BtError::Failed;
        } else if (s_bt.action == BtAction::Connect || (s_bt.action == BtAction::Restart && !s_bt.target.empty() &&
                   s_bt_mode == BtMode::Send)) {
            const bool ok = s_bt_mode == BtMode::Send && s_bt.target != "A1B2C3D4E5F6";
            s_bt_connected = s_bt_connected || ok;
            s_bt.connected_addr = ok ? s_bt.target : s_bt.connected_addr;
            s_bt.error = ok ? BtError::None : BtError::Failed;
        } else if (s_bt.action == BtAction::Restart) {
            s_bt_connected = false;
        } else if (s_bt.action == BtAction::Music || s_bt.action == BtAction::Call) {
            s_bt.error = s_bt_connected ? BtError::None : BtError::Failed;
        }
    }
    s_bt.ready = true;
    s_bt.mode = s_bt_mode; // the confirmed one, as the device
    s_bt.connected = s_bt_connected;
    if (!s_bt_connected) {
        s_bt.connected_addr.clear();
    }
    s_bt.heard_ms = s_bt_heard;
    return s_bt;
}

// Ask AI: a Xiaozhi session that walks Starting -> Fetching -> (Activate while sim::ai_code is set) -> Connecting
// -> Idle, one step a second (simulated), on the first saved Wi-Fi network (Failed / NoNetwork without one). The
// button: Idle -> Opening -> Listening; Listening or Thinking -> Idle; Speaking -> Listening. Tests force other
// states and push texts with sim::ai_set / sim::ai_say.
AiInfo s_ai;
std::deque<AiMessage> s_ai_texts;
uint32_t s_ai_due = 0;

void ai_next(AiState state, uint32_t ms)
{
    s_ai.state = state;
    s_ai_due = s_ms + ms;
}

bool ai_start(int volume)
{
    if (s_ai.state != AiState::Off) {
        return false;
    }
    ++sim::ai_starts;
    sim::ai_vol = volume;
    s_ai = AiInfo();
    if (sim::ai_fail != AiError::None) {
        s_ai.state = AiState::Failed;
        s_ai.error = sim::ai_fail;
        return true;
    }
    ai_next(AiState::Starting, 1000);
    return true;
}

void ai_stop()
{
    ++sim::ai_stops;
    s_ai = AiInfo();
    s_ai_texts.clear();
    s_ai_due = 0;
}

void ai_button()
{
    ++sim::ai_buttons;
    switch (s_ai.state) {
    case AiState::Idle:
        ai_next(AiState::Opening, 500);
        break;
    case AiState::Listening:
    case AiState::Thinking:
        ai_next(AiState::Idle, 0);
        break;
    case AiState::Speaking:
        ai_next(AiState::Listening, 0);
        break;
    default:
        break;
    }
    s_ai_due = s_ai.state == AiState::Opening ? s_ai_due : 0;
}

void ai_volume(int volume) { sim::ai_vol = volume; }

// As the device: whatever holds the radio; the sim joins with a good signal.
WifiLink wifi_link()
{
    if (s_hotspot) {
        return WifiLink::Hotspot;
    }
    const bool ai_joined = s_ai.state != AiState::Off && s_ai.state != AiState::Starting && s_ai.state != AiState::Failed;
    return s_send.state == SendState::Ready || ai_joined ? WifiLink::Good : WifiLink::Off;
}

AiInfo ai_poll()
{
    if (s_ai_due != 0 && s_ms >= s_ai_due) {
        s_ai_due = 0;
        switch (s_ai.state) {
        case AiState::Starting: {
            const auto saved = wifi_saved();
            if (saved.empty()) {
                s_ai.state = AiState::Failed;
                s_ai.error = AiError::NoNetwork;
            } else {
                s_ai.ssid = saved.front();
                ai_next(AiState::Fetching, 1000);
            }
            break;
        }
        case AiState::Fetching:
        case AiState::Activate: // asked again every 10 s
            if (!sim::ai_code.empty()) {
                s_ai.code = sim::ai_code;
                ai_next(AiState::Activate, 10000);
            } else {
                s_ai.code.clear();
                ai_next(AiState::Connecting, 1000);
            }
            break;
        case AiState::Connecting:
            s_ai.state = AiState::Idle;
            break;
        case AiState::Opening:
            s_ai.state = AiState::Listening;
            break;
        default:
            break;
        }
    }
    s_ai.mic_level = s_ai.state == AiState::Listening ? sim::ai_mic : 0;
    return s_ai;
}

bool ai_take(AiMessage &msg)
{
    if (s_ai_texts.empty()) {
        return false;
    }
    msg = s_ai_texts.front();
    s_ai_texts.pop_front();
    return true;
}

} // namespace plat

namespace sim {

std::string asset_dir;
std::string card_dir;
int commits = 0;
int screen_changes = 0;
int sleeps = 0;
int power_offs = 0;
int black_depth = 0;
int beeps = 0;
int restarts = 0;
std::string online_release;
int beep_volume = -1;
int light = 0;
int accel[3] = {1000, 0, 0};
bool motion = false;
std::string sleep_image;
std::string ai_code;
plat::AiError ai_fail = plat::AiError::None;
int ai_mic = 0;
int ai_starts = 0;
int ai_stops = 0;
int ai_buttons = 0;
int ai_vol = -1;

void ai_set(plat::AiState state)
{
    plat::s_ai.state = state;
    plat::s_ai_due = 0;
}
void ai_say(plat::AiRole role, const std::string &text, plat::AiNotice notice)
{
    plat::s_ai_texts.push_back({role, text, notice});
}

void advance(uint32_t ms) { plat::s_ms += ms; }
void bt_line() { plat::s_bt_heard = plat::s_ms; }
void card(bool present) { plat::s_card = present; }
void usb_host(bool attached)
{
    if (plat::s_usb == plat::UsbDrive::Waiting || plat::s_usb == plat::UsbDrive::InUse) {
        plat::s_usb = attached ? plat::UsbDrive::InUse : plat::UsbDrive::Waiting;
    }
}
void usb_eject()
{
    if (plat::s_usb != plat::UsbDrive::Off) {
        plat::s_usb = plat::UsbDrive::Off;
        plat::s_usb_note = plat::UsbNote::Ejected;
    }
}
void key(plat::Key k, plat::KeyType type) { plat::s_keys.push_back({k, type}); }
void touch(int x, int y, bool pressed) { plat::s_touch.push_back({x, y, pressed, false}); }

bool save(const std::string &path)
{
    FILE *f = std::fopen(path.c_str(), "wb");
    if (f == nullptr) {
        return false;
    }
    std::fprintf(f, "P5\n%d %d\n255\n", plat::SCREEN_W, plat::SCREEN_H);
    // The panel has 16 gray levels; layers drawn on top (dialogs, toasts) are already composed by LVGL.
    for (uint8_t v : plat::s_fb) {
        std::fputc(((v * 15 + 127) / 255) * 17, f);
    }
    return std::fclose(f) == 0;
}

} // namespace sim
