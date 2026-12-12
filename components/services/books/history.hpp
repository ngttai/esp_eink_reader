// Recent books and reading time, kept as short strings (stored by the caller). No LVGL, no hardware.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace books {

struct Recent {
    std::string path;
    int percent = 0;
};
std::vector<Recent> recent_from(const std::string &record);
// Move `path` to the front (kept: the 4 latest).
std::string recent_with(const std::string &record, const std::string &path, int percent);

struct ReadingTime {
    uint32_t total = 0;                 // seconds
    int32_t week = 0;                   // day number of this week's Monday
    std::array<uint32_t, 7> days{};     // Monday .. Sunday
    std::vector<uint32_t> finished;     // book ids read to the end
};
ReadingTime time_from(const std::string &record);
std::string time_record(const ReadingTime &time);
// Day number (days since 1970) of the Monday of the week holding `day`.
int32_t monday_of(int32_t day);
void add_seconds(ReadingTime &time, int32_t day, uint32_t seconds);
void add_finished(ReadingTime &time, uint32_t book_id);

} // namespace books
