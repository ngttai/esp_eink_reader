// The weather now for the Home screen. Data: Open-Meteo (no key), place from a geo-IP lookup. No LVGL.
#pragma once

#include <string>

namespace weather {

struct Today {
    bool valid = false;
    int temp = 0;          // now, Celsius
    std::string icon;      // stock phenomenon code, "00".."19"
    std::string text;      // condition name in the requested language
    std::string city;      // in the requested language (city_name)
    int minute = -1;       // minute of the day it was fetched; -1 in records of older firmware
};

// The cached record ("YYYYMMDD|wmo|temp|city|minute"); invalid when it is not from `day`.
Today from_record(const std::string &record, const std::string &day, bool vietnamese);
// The city in the UI language: Vietnamese cities have both names (geo-IP gives English), others are as given.
std::string city_name(const std::string &city, bool vietnamese);
// Build a record from the geo-IP and Open-Meteo replies; empty when they cannot be read.
// `minute`: minute of the day now.
std::string make_record(const std::string &day, int minute, const std::string &geo_json,
                        const std::string &meteo_json);
// Request URL for the current conditions; empty when the geo-IP reply has no position.
std::string forecast_url(const std::string &geo_json);

constexpr const char *GEO_URL = "https://ipwho.is/";

} // namespace weather
