#pragma once
// One user of the Wi-Fi radio at a time (platform_device.cpp). Taken and given back by the same user only: a user
// that stops late cannot free the radio another one holds by then.
namespace plat {
enum class RadioUser { None = 0, Fetch, Hotspot, Send, Ai }; // Fetch: weather, clock or a network scan
bool radio_take(RadioUser who); // false while another user holds it
void radio_give(RadioUser who); // nothing unless `who` holds it
RadioUser radio_user();
} // namespace plat
