// Controls of the PC simulator.
#pragma once

#include <string>

#include "platform/platform.hpp"

namespace sim {

extern std::string asset_dir;
extern std::string card_dir;
extern int commits;
extern int screen_changes;
extern int sleeps;
extern int power_offs;
extern int black_depth;
extern int beeps;       // Bluetooth beeps played (modes 1 and 2)
extern int restarts;    // plat::restart() calls (after an update)
extern std::string online_release; // the tag of the latest release online; empty: no network
extern int beep_volume; // the volume of the last one
extern int light; // the front light brightness last applied
extern std::string sleep_image; // saved when the device goes to sleep
extern int accel[3];  // motion sensor sample in mg (x, y, z); upright portrait by default
extern bool motion;   // sampling switched on
// Ask AI session (see ai_poll in platform_sim.cpp)
extern std::string ai_code;      // set: the session stops at Activate with this code; cleared: it goes on
extern plat::AiError ai_fail;    // not None: ai_start fails at once with it
extern int ai_mic;               // microphone level while listening, 0..100
extern int ai_starts, ai_stops, ai_buttons; // calls made by the page
extern int ai_vol;               // the speaker volume last given (ai_start or ai_volume)

void advance(uint32_t ms);
void bt_line(); // the Bluetooth chip sends a line (mode 3: a song or lyrics while a phone plays)
void ai_set(plat::AiState state); // force a session state (the timed steps stop)
void ai_say(plat::AiRole role, const std::string &text, plat::AiNotice notice = plat::AiNotice::None);
void card(bool present);
void usb_host(bool attached); // a computer opens (or leaves) the USB drive
void usb_eject();             // the computer ejects the USB drive
void key(plat::Key k, plat::KeyType type = plat::KeyType::Short);
void touch(int x, int y, bool pressed);
bool save(const std::string &path); // PGM, 16 gray levels

} // namespace sim
