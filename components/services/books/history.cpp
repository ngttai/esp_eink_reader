#include "history.hpp"

#include <algorithm>
#include <cstdlib>

namespace books {
namespace {

std::vector<std::string> split(const std::string &text, char by)
{
    std::vector<std::string> out;
    size_t at = 0;
    while (at <= text.size()) {
        const size_t end = std::min(text.find(by, at), text.size());
        out.push_back(text.substr(at, end - at));
        at = end + 1;
    }
    return out;
}

uint32_t number(const std::string &text) { return static_cast<uint32_t>(std::strtoul(text.c_str(), nullptr, 10)); }

} // namespace

std::vector<Recent> recent_from(const std::string &record)
{
    std::vector<Recent> out;
    for (const std::string &line : split(record, '\n')) {
        const size_t bar = line.rfind('|');
        if (bar != std::string::npos && bar > 0) {
            out.push_back({line.substr(0, bar), std::atoi(line.c_str() + bar + 1)});
        }
    }
    return out;
}

std::string recent_with(const std::string &record, const std::string &path, int percent)
{
    std::string out = path + "|" + std::to_string(percent);
    int kept = 1;
    for (const Recent &r : recent_from(record)) {
        if (r.path != path && kept < 4) {
            out += "\n" + r.path + "|" + std::to_string(r.percent);
            ++kept;
        }
    }
    return out;
}

int32_t monday_of(int32_t day)
{
    // 1970-01-01 was a Thursday.
    return day - ((day + 3) % 7);
}

ReadingTime time_from(const std::string &record)
{
    ReadingTime t;
    const std::vector<std::string> parts = split(record, ';');
    if (parts.size() < 4) {
        return t;
    }
    t.total = number(parts[0]);
    t.week = static_cast<int32_t>(number(parts[1]));
    const std::vector<std::string> days = split(parts[2], ',');
    for (size_t i = 0; i < t.days.size() && i < days.size(); ++i) {
        t.days[i] = number(days[i]);
    }
    for (const std::string &id : split(parts[3], ',')) {
        if (!id.empty()) {
            t.finished.push_back(number(id));
        }
    }
    return t;
}

std::string time_record(const ReadingTime &t)
{
    std::string out = std::to_string(t.total) + ";" + std::to_string(t.week) + ";";
    for (size_t i = 0; i < t.days.size(); ++i) {
        out += (i ? "," : "") + std::to_string(t.days[i]);
    }
    out += ";";
    for (size_t i = 0; i < t.finished.size(); ++i) {
        out += (i ? "," : "") + std::to_string(t.finished[i]);
    }
    return out;
}

void add_seconds(ReadingTime &t, int32_t day, uint32_t seconds)
{
    const int32_t monday = monday_of(day);
    if (t.week != monday) {
        t.week = monday;
        t.days.fill(0);
    }
    t.days[static_cast<size_t>(day - monday)] += seconds;
    t.total += seconds;
}

void add_finished(ReadingTime &t, uint32_t book_id)
{
    if (std::find(t.finished.begin(), t.finished.end(), book_id) == t.finished.end() && t.finished.size() < 200) {
        t.finished.push_back(book_id);
    }
}

} // namespace books
