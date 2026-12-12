// Common hardware interface. components/platform/device implements it on the board; sim/ implements it on a PC.
// All functions are called from the UI task unless stated otherwise. No ESP-IDF or Brookesia types here.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <string>
#include <vector>

namespace plat {

constexpr int SCREEN_W = 684;
constexpr int SCREEN_H = 1216;

bool init();

// --- display ----------------------------------------------------------------------------------------------------
// flush() writes 8-bit gray into the panel buffer; commit() starts the waveform and returns at once.
// While busy() is true the UI must not draw (it keeps reading input).
enum class Refresh { Auto, Full };
void display_flush(int x1, int y1, int x2, int y2, const uint8_t *gray8); // x2/y2 exclusive
void display_commit(Refresh mode, bool screen_change);
bool display_busy();
void display_wait_idle();

// --- input ------------------------------------------------------------------------------------------------------
struct TouchState {
    int x = 0;
    int y = 0;
    bool pressed = false;
    bool more = false; // more queued edges: read again at once
};
TouchState touch_read();

enum class Key { Power, VolUp, VolDown, User, Home, Prev, Next };
enum class KeyType { Down, Short, Long, Hold, Up }; // Up: release (after Long too; Short comes only for a tap)
struct KeyEvent {
    Key key;
    KeyType type;
};
bool poll_key(KeyEvent &event);

// --- feedback ---------------------------------------------------------------------------------------------------
void vibrate(uint32_t ms);
void light_set(int brightness, int warmth); // 0..100; brightness 0 = off
// Panel black depth, as the stock: level 0..2 = VCOM 1200 / 1600 / 2000 mV, used from the next refresh. Only when
// the panel has no calibrated VCOM of its own; returns false then and does nothing.
bool black_depth_set(int level);
bool black_depth_available();

// --- clock and power --------------------------------------------------------------------------------------------
bool time_get(std::tm &out); // local time; false when the clock was never set
void time_set(const std::tm &local);
// Time zone as seconds east of UTC (stock NVS "clock"/"offset", default UTC+7). Setting it saves it and changes the
// local time shown; the clock itself (UTC) stays. Network time sets it from the geo-IP reply, as the stock.
int utc_offset();
void utc_offset_set(int seconds);
constexpr int UTC_OFFSET_MIN = -12 * 3600, UTC_OFFSET_MAX = 14 * 3600;
// The offset in a geo-IP reply: ipwho.is "timezone": {... "offset": 25200 ...} or ipapi.co "utc_offset": "+0700".
inline bool utc_offset_from_geo(const std::string &reply, int &seconds)
{
    const size_t zone = reply.find("\"timezone\"");
    size_t at = zone == std::string::npos ? std::string::npos : reply.find("\"offset\"", zone);
    if (at != std::string::npos) {
        at = reply.find(':', at);
        if (at == std::string::npos) {
            return false;
        }
        char *end = nullptr;
        const long v = std::strtol(reply.c_str() + at + 1, &end, 10);
        if (end == reply.c_str() + at + 1 || v < UTC_OFFSET_MIN || v > UTC_OFFSET_MAX) {
            return false;
        }
        seconds = static_cast<int>(v);
        return true;
    }
    at = reply.find("\"utc_offset\"");
    if (at == std::string::npos || (at = reply.find('"', reply.find(':', at))) == std::string::npos ||
            reply.size() < at + 6) {
        return false;
    }
    const char sign = reply[at + 1];
    const std::string digits = reply.substr(at + 2, 4);
    if ((sign != '+' && sign != '-') || digits.find_first_not_of("0123456789") != std::string::npos) {
        return false;
    }
    const int v = (std::stoi(digits.substr(0, 2)) * 3600 + std::stoi(digits.substr(2, 2)) * 60) * (sign == '-' ? -1 : 1);
    if (v < UTC_OFFSET_MIN || v > UTC_OFFSET_MAX) {
        return false;
    }
    seconds = v;
    return true;
}
struct Battery {
    int percent = -1; // -1 unknown
    bool charging = false;
    int voltage_mv = 0;
    int current_ma = 0;
};
Battery battery_get();
bool battery_empty(); // low-battery protection is about to cut the battery
// Charge current, the stock choice 500 / 1000 / 1500 mA (default 1000). Saved; applied at boot and when set.
// 0 when the boot write failed (the chip setting is unknown).
int charge_current_ma();
bool set_charge_current_ma(int ma);
enum class Wake { Key, Timer, Failed };
Wake sleep(uint32_t timer_s); // light sleep until POWER or the timer
void power_off();
uint32_t millis();

// --- storage ----------------------------------------------------------------------------------------------------
bool sd_mounted();
std::string sd_root();
bool sd_space(uint64_t &total, uint64_t &free_bytes);
// --- USB drive: the SD card as a disk on a computer (Transfer > USB) -------------------------------------------
// While it is on, the USB port belongs to the drive (no serial console) and the app has no card.
enum class UsbDrive { Off, Starting, Waiting, InUse, Stopping }; // Waiting: on, no computer has opened it yet
// Why the drive last went off, or why it did not come on. Read once.
enum class UsbNote { None, NoCard, StartFailed, StopFailed, Ejected };
bool usb_drive_start();         // false when it is not off
void usb_drive_stop(bool wait); // wait: return once the card is back with the app (or the stop failed)
UsbDrive usb_drive_state();
UsbNote usb_drive_take_note();
// Settings that survive power off (NVS on the device).
std::string pref_get(const std::string &key, const std::string &fallback);
void pref_set(const std::string &key, const std::string &value);

// --- network: Wi-Fi file transfer -------------------------------------------------------------------------------
struct NetInfo {
    std::string ssid;
    std::string password;
    std::string url;
    int clients = 0;
    uint32_t unused_s = 0; // seconds since the last web request or transfer
};
// The hotspot password is made once and kept (NVS "ap_pass"), so a phone that saved it joins again by itself.
bool net_start(NetInfo &info);
void net_poll(NetInfo &info);
void net_stop();
void net_new_password(); // forget the kept password: the next net_start() makes a new one

// --- network: Wi-Fi file transfer over a Wi-Fi network (Transfer > Wi-Fi) ------------------------------------
// The device joins a network as a station and serves the same web page there (no access point). Saved networks
// (this firmware's list, /sdcard/wifi.txt, the stock's) come first and are joined without asking.
enum class SendState { Off, Starting, Scanning, Joining, Ready, Listed };
enum class SendError { None, NoRadio, WrongPassword, NotFound, NoJoin, NoServer };
struct SendNet {
    std::string ssid;
    bool saved = false;
    bool open = false; // no password
};
struct SendInfo {
    SendState state = SendState::Off;
    std::vector<SendNet> nets; // saved ones first (most recent first), then the others by signal
    std::string ssid;          // the network being joined or joined
    std::string url;           // http://<ip>/ once ready
    SendError error = SendError::None;
    std::string error_ssid;    // the network the error is about
    uint32_t unused_s = 0;     // ready: seconds since the last web request or transfer
};
bool wifi_send_start(); // radio on, scan, then join the first saved network on the air; false when busy
void wifi_send_join(const std::string &ssid, const std::string &password); // empty: the saved password (or open)
void wifi_send_list();  // leave the network and scan again, without joining by itself
SendInfo wifi_send_poll();
void wifi_send_stop();  // waits until the radio is off

// --- Bluetooth audio chip (Settings > Connections > Bluetooth) ---------------------------------------------------
// The stock modes: 1 on-board speaker and microphone, 2 to a BT speaker / headset, 3 a phone plays on the speaker,
// 5 BT keyboard and microphone for a computer (not in every chip firmware). Commands run on a worker task (each can
// take seconds); the page reads bt_poll(). A new command while one runs is ignored.
enum class BtMode { Unknown = 0, Local = 1, Send = 2, Receive = 3, Keyboard = 5 };
enum class BtAction { None, Info, Mode, Restart, Scan, Connect, Music, Call };
enum class BtError { None, NotReady, NoReply, NotSupported, Failed };
struct BtInfo {
    bool ready = false;          // the chip answered at boot
    bool busy = false;           // `action` is running
    BtAction action = BtAction::None; // the last command, running or done
    BtMode asked = BtMode::Unknown;   // the mode of the last Mode command
    BtError error = BtError::None;    // of the last command once done
    BtMode mode = BtMode::Unknown;    // confirmed by the chip
    std::string version, name;        // empty until read
    struct Device {
        std::string addr; // 12 hex digits
        std::string name; // may be empty
    };
    std::vector<Device> devices;      // of the last scan (mode 2)
    std::string target;               // the address of the last Connect (or the restart reconnect)
    bool connected = false;           // mode 2: a speaker / headset is connected
    std::string connected_addr;       // the one this firmware connected (Connect or restart); empty when the chip
                                      // joined its last device by itself, or when none is connected
    uint32_t heard_ms = 0;            // millis() of the last line from the chip (mode 3: song and lyrics while a
                                      // phone plays; the chip reports no connection in mode 3), 0: none yet
    uint32_t changes = 0;             // grows with every change, for redraws
};
void bt_refresh();             // read the firmware version and the name
void bt_set_mode(BtMode mode);
// Power-cycle the chip, then set the mode it had; in mode 2 connect `reconnect` again (the stock reset).
void bt_restart(const std::string &reconnect = std::string());
// Mode 2 (stock "audio devices"): scan ~10 s, connect to an address, then the music (A2DP) or call (SCO) link.
void bt_scan();
void bt_connect(const std::string &addr);
void bt_music();
void bt_call();
// A short beep at `volume` (0..100): mode 1 from the speaker, mode 2 to the connected speaker / headset; nothing in
// modes 3 and 5 (no audio path from the ESP there). Returns at once (played on its own task).
void bt_beep(int volume);
BtInfo bt_poll();

// --- AI assistant (Ask AI): Xiaozhi voice chat, as the Claw4 phone ---------------------------------------------
// A session holds the radio: it joins a saved Wi-Fi network, asks the Xiaozhi server for its configuration (a new
// device first gets a 6-digit code to add on xiaozhi.me), then keeps a WebSocket link. The microphone button opens a
// conversation: the device listens, the server answers (text and voice), then the device listens again by itself
// until the button ends it or the server says goodbye. Half duplex: the microphone is not sent while the answer
// plays. Audio is the Bluetooth chip in mode 1 (on-board speaker and microphone). Texts come one sentence at a time.
enum class AiState {
    Off,        // no session
    Starting,   // radio on, joining a saved Wi-Fi network
    Fetching,   // asking the server for its configuration
    Activate,   // the server gave `code`: add the device on xiaozhi.me; asked again every 10 s
    Connecting, // linking to the server (also after a link drop: it links again by itself)
    Idle,       // linked, no conversation: the button starts one
    Opening,    // opening the voice channel
    Listening,  // the microphone goes to the server
    Thinking,   // the server heard a sentence and prepares the answer
    Speaking,   // the answer plays; the button cuts it and listens again
    Failed,     // the session gave up (`error`); ai_stop() then ai_start() to try again
};
enum class AiError { None, RadioBusy, NoNetwork, NoServer, NoLink };
enum class AiRole { User, Assistant, Notice };
enum class AiNotice { None, ServerError, LinkLost, NoChannel, NoAudio, NotLocalMode };
struct AiMessage {
    AiRole role = AiRole::Notice;
    std::string text;               // User: what the server understood; Assistant: one sentence of the answer
    AiNotice notice = AiNotice::None; // Notice: what went wrong (the page words it)
};
struct AiInfo {
    AiState state = AiState::Off;
    AiError error = AiError::None; // Failed: why
    std::string code;              // Activate: the code to enter on xiaozhi.me
    std::string ssid;              // the Wi-Fi network joined
    int mic_level = 0;             // Listening: 0..100, peak of the last frame sent
};
bool ai_start(int volume);  // false when a session runs already; the radio busy shows as Failed / RadioBusy
void ai_stop();             // ends the conversation and the session, radio off; waits (a few seconds at most)
void ai_button();           // the microphone button
void ai_volume(int volume); // 0..100, speaker volume of the answers
AiInfo ai_poll();
bool ai_take(AiMessage &msg); // next text from the server, in order; false when none

// --- Wi-Fi on the status bar -------------------------------------------------------------------------------------
// As the stock (WifiBoard::GetNetworkStateIcon): the hotspot is on, or a network is joined with this signal
// (>= -60 dBm Good, >= -70 Fair, else Weak), or Wi-Fi is off / not joined. Whatever holds the radio (transfer,
// weather, clock, Ask AI).
enum class WifiLink { Off, Weak, Fair, Good, Hotspot };
WifiLink wifi_link();

// --- Wi-Fi networks used for weather and clock ------------------------------------------------------------------
bool wifi_scan_start(); // false while the radio is busy; try again later
struct WifiSeen {
    std::string ssid;
    bool open = false; // no password
};
bool wifi_scan_take(std::vector<WifiSeen> &nets); // true once, when the scan has finished
std::vector<std::string> wifi_saved();                // networks saved by this firmware
void wifi_save(const std::string &ssid, const std::string &password);
void wifi_forget(const std::string &ssid);

// --- weather ----------------------------------------------------------------------------------------------------
// Start one request in the background: geo-IP reply from geo_url, then the URL that `next_url` builds from it.
// With set_clock the clock is also set from the network (NTP) in the same Wi-Fi session.
// False when no network is configured or a request is already running.
bool web_fetch_start(const std::string &geo_url, std::string (*next_url)(const std::string &geo_reply),
                     bool set_clock);

// --- motion sensor (SC7A20H) ------------------------------------------------------------------------------------
// Sampling at 100 Hz while started (the reader turns it on for auto rotation and shake to turn).
// Samples are in mg on the board axes, as the stock reader: +X up in portrait, +Y up when turned to the left.
bool motion_start();
void motion_stop();
bool motion_read(int &x, int &y, int &z); // latest sample; false when the sensor is off or missing

// --- network time -----------------------------------------------------------------------------------------------
enum class ClockSync { Idle, Running, Done, Failed };
// Join a saved Wi-Fi network in the background and set the clock (and RTC) by NTP.
// False when the radio is busy (Wi-Fi transfer, scan or weather request).
bool clock_sync_start();
ClockSync clock_sync_status();
// True once when the request has finished with both replies.
bool web_fetch_take(std::string &first_reply, std::string &second_reply);

// --- assets embedded in the firmware ----------------------------------------------------------------------------
enum class Asset { FontSans, FontSansBold, FontSerif, FontSerifItalic };
const uint8_t *asset(Asset id, size_t &size);

std::string device_info();
// The stock About tab lines (settings_about_tab.cc).
struct About {
    std::string firmware; // version
    std::string build;    // date and time of the build
    std::string chip;
    int cores = 0;
    int flash_mb = 0;
    int psram_mb = 0;
    std::string mac;
    std::string model;
};
About about();

// --- update from the card (Settings > Device > Update) -----------------------------------------------------------
// An app image (the esp_reader.bin of a build) in <card>/update/ is written to the other app slot on a worker task;
// the device then starts it. Until the new app calls app_confirm(), a reset rolls back to the one before.
enum class UpdateCheck { None, Found, Same, NotApp, OtherProject, TooLarge, Unreadable };
struct UpdateFile {
    UpdateCheck check = UpdateCheck::None; // None: no .bin in the folder
    std::string path;
    std::string version; // of the file (Found / Same)
    std::string built;   // its build date and time
    size_t size = 0;
};
UpdateFile update_find();
enum class UpdateState { Idle, Writing, Done, Failed };
struct UpdateProgress {
    UpdateState state = UpdateState::Idle;
    int percent = 0;
};
bool update_start(const std::string &path); // false when one runs already
UpdateProgress update_poll();
// --- update over Wi-Fi -------------------------------------------------------------------------------------------
// The latest release of the project on GitHub: its tag (v1.2.3) against the running version, then the image
// attached to it (esp_reader.bin or esp_reader-<version>.bin), downloaded straight into the other app slot (progress and restart as from the card). The
// repository is the "owner/name" line of <card>/update/repo.txt, else the built-in one.
enum class OnlineCheck { Idle, Checking, NoNetwork, Failed, NoImage, UpToDate, Found };
struct UpdateOnline {
    OnlineCheck state = OnlineCheck::Idle;
    std::string version; // the tag of the latest release (UpToDate / Found)
    size_t size = 0;     // of its image (Found)
};
std::string update_repo();
bool update_online_check(); // false while the radio is busy; try again later
UpdateOnline update_online();
bool update_online_start(); // download what the check found; false when one runs already or the radio is busy
void restart();
void app_confirm(); // the running app works (Home is up): no rollback any more
// Copy the device log to metalio/e-ink/logs/metalio_logs.txt on the card (stock log tab), and delete it.
void log_to_card(bool on);
bool log_clear();

} // namespace plat
