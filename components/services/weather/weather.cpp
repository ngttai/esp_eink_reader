// WMO code mapping and condition names as an earlier vendor-based firmware (standby_classic_weather_*.cc).
#include "weather.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <strings.h>

namespace weather {
namespace {

struct Phenomenon {
    const char *icon;
    const char *en;
    const char *vi;
};

const Phenomenon PHENOMENA[] = {
    {"00", "Clear", "Nắng"},                 {"01", "Cloudy", "Nhiều mây"},
    {"02", "Overcast", "U ám"},              {"03", "Shower", "Mưa rào"},
    {"04", "Thundershower", "Dông"},         {"05", "Thundershower with hail", "Dông kèm mưa đá"},
    {"07", "Light rain", "Mưa nhỏ"},         {"08", "Moderate rain", "Mưa vừa"},
    {"09", "Heavy rain", "Mưa to"},          {"10", "Storm", "Mưa rất to"},
    {"13", "Snow flurry", "Tuyết rơi nhẹ"},  {"14", "Light snow", "Tuyết nhẹ"},
    {"15", "Moderate snow", "Tuyết vừa"},    {"16", "Heavy snow", "Tuyết dày"},
    {"18", "Fog", "Sương mù"},               {"19", "Ice rain", "Mưa băng"},
};

const char *icon_of_wmo(int wmo)
{
    switch (wmo) {
    case 0: return "00";
    case 1: case 2: return "01";
    case 3: return "02";
    case 45: case 48: return "18";
    case 51: case 53: case 61: return "07";
    case 55: case 63: return "08";
    case 65: return "09";
    case 56: case 57: case 66: case 67: return "19";
    case 71: return "14";
    case 73: return "15";
    case 75: return "16";
    case 77: case 85: case 86: return "13";
    case 80: case 81: return "03";
    case 82: return "10";
    case 95: return "04";
    case 96: case 99: return "05";
    default: return nullptr;
    }
}

// Position of the value of `"key":` at or after `from`. Replies may be pretty-printed
// (ipwho.is without an address answers `"city": "..."`), so spaces around the colon are skipped.
size_t value_of(const std::string &json, const char *key, size_t from = 0)
{
    const std::string pattern = std::string("\"") + key + "\"";
    for (size_t at = json.find(pattern, from); at != std::string::npos; at = json.find(pattern, at + 1)) {
        size_t i = at + pattern.size();
        while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i]))) {
            ++i;
        }
        if (i < json.size() && json[i] == ':') {
            ++i;
            while (i < json.size() && std::isspace(static_cast<unsigned char>(json[i]))) {
                ++i;
            }
            return i;
        }
    }
    return std::string::npos;
}

bool number_at(const std::string &json, size_t at, double &out)
{
    if (at == std::string::npos) {
        return false;
    }
    while (at < json.size() && (json[at] == '[' || std::isspace(static_cast<unsigned char>(json[at])))) {
        ++at;
    }
    char *end = nullptr;
    out = std::strtod(json.c_str() + at, &end);
    return end != json.c_str() + at;
}

std::string string_at(const std::string &json, size_t at)
{
    if (at == std::string::npos || at >= json.size() || json[at] != '"') {
        return {};
    }
    std::string out;
    for (size_t i = at + 1; i < json.size() && json[i] != '"' && out.size() < 48; ++i) {
        if (json[i] == '\\' || json[i] == '|') {
            break; // escaped names are cut rather than shown wrong
        }
        out += json[i];
    }
    return out;
}

// Cities of Vietnam as the geo-IP services name them (English), with the Vietnamese name. Other places keep the
// name the service gives in both languages.
struct CityName {
    const char *en;
    const char *vi;
};
const CityName CITIES[] = {
    {"Ho Chi Minh City", "TP. Hồ Chí Minh"},
    {"Hanoi", "Hà Nội"},
    {"Da Nang", "Đà Nẵng"},
    {"Haiphong", "Hải Phòng"},
    {"Hai Phong", "Hải Phòng"},
    {"Can Tho", "Cần Thơ"},
    {"Hue", "Huế"},
    {"Bien Hoa", "Biên Hòa"},
    {"Nha Trang", "Nha Trang"},
    {"Vung Tau", "Vũng Tàu"},
    {"Thu Duc", "Thủ Đức"},
    {"Di An", "Dĩ An"},
    {"Thuan An", "Thuận An"},
    {"Thu Dau Mot", "Thủ Dầu Một"},
    {"Buon Ma Thuot", "Buôn Ma Thuột"},
    {"Quy Nhon", "Quy Nhơn"},
    {"Long Xuyen", "Long Xuyên"},
    {"Vinh", "Vinh"},
    {"Da Lat", "Đà Lạt"},
    {"Dalat", "Đà Lạt"},
    {"Thai Nguyen", "Thái Nguyên"},
    {"Nam Dinh", "Nam Định"},
    {"Thanh Hoa", "Thanh Hóa"},
    {"Ha Long", "Hạ Long"},
    {"Rach Gia", "Rạch Giá"},
    {"My Tho", "Mỹ Tho"},
    {"Phan Thiet", "Phan Thiết"},
    {"Pleiku", "Pleiku"},
    {"Cam Pha", "Cẩm Phả"},
    {"Ca Mau", "Cà Mau"},
    {"Bac Lieu", "Bạc Liêu"},
    {"Soc Trang", "Sóc Trăng"},
    {"Tra Vinh", "Trà Vinh"},
    {"Vinh Long", "Vĩnh Long"},
    {"Ben Tre", "Bến Tre"},
    {"Cao Lanh", "Cao Lãnh"},
    {"Tan An", "Tân An"},
    {"Tay Ninh", "Tây Ninh"},
    {"Dong Hoi", "Đồng Hới"},
    {"Dong Ha", "Đông Hà"},
    {"Tam Ky", "Tam Kỳ"},
    {"Quang Ngai", "Quảng Ngãi"},
    {"Tuy Hoa", "Tuy Hòa"},
    {"Kon Tum", "Kon Tum"},
    {"Gia Nghia", "Gia Nghĩa"},
    {"Bao Loc", "Bảo Lộc"},
    {"Phan Rang-Thap Cham", "Phan Rang - Tháp Chàm"},
    {"Bac Ninh", "Bắc Ninh"},
    {"Bac Giang", "Bắc Giang"},
    {"Hai Duong", "Hải Dương"},
    {"Hung Yen", "Hưng Yên"},
    {"Ninh Binh", "Ninh Bình"},
    {"Thai Binh", "Thái Bình"},
    {"Phu Ly", "Phủ Lý"},
    {"Viet Tri", "Việt Trì"},
    {"Vinh Yen", "Vĩnh Yên"},
    {"Hoa Binh", "Hòa Bình"},
    {"Son La", "Sơn La"},
    {"Dien Bien Phu", "Điện Biên Phủ"},
    {"Lai Chau", "Lai Châu"},
    {"Lao Cai", "Lào Cai"},
    {"Yen Bai", "Yên Bái"},
    {"Tuyen Quang", "Tuyên Quang"},
    {"Ha Giang", "Hà Giang"},
    {"Cao Bang", "Cao Bằng"},
    {"Bac Kan", "Bắc Kạn"},
    {"Lang Son", "Lạng Sơn"},
    {"Uong Bi", "Uông Bí"},
    {"Mong Cai", "Móng Cái"},
    {"Ha Tinh", "Hà Tĩnh"},
    {"Sa Dec", "Sa Đéc"},
    {"Chau Doc", "Châu Đốc"},
    {"Vi Thanh", "Vị Thanh"},
    {"Ba Ria", "Bà Rịa"},
    {"Dong Xoai", "Đồng Xoài"},
    {"Long Khanh", "Long Khánh"},
    {"Cam Ranh", "Cam Ranh"},
    {"Hoi An", "Hội An"},
    {"Sam Son", "Sầm Sơn"},
    {"Ha Dong", "Hà Đông"},
    {"Hoa Thanh", "Hòa Thành"},
    {"Ky Anh", "Kỳ Anh"},
    {"Sa Pa", "Sa Pa"},
    {"Phu Quoc", "Phú Quốc"},
};

} // namespace

std::string city_name(const std::string &city, bool vietnamese)
{
    const std::string prefix = "Thành phố "; // older records: "Thành phố Hồ Chí Minh"
    const std::string bare = city.compare(0, prefix.size(), prefix) == 0 ? city.substr(prefix.size()) : city;
    for (const CityName &c : CITIES) {
        const std::string vi = c.vi;
        const bool vi_match = bare == vi || (vi.compare(0, 4, "TP. ") == 0 && bare == vi.substr(4));
        if (strcasecmp(bare.c_str(), c.en) == 0 || vi_match) {
            return vietnamese ? c.vi : c.en;
        }
    }
    return city.compare(0, prefix.size(), prefix) == 0 ? "TP. " + bare : city;
}

Today from_record(const std::string &record, const std::string &day, bool vietnamese)
{
    Today today;
    const size_t a = record.find('|');
    const size_t b = record.find('|', a + 1);
    const size_t c = record.find('|', b + 1);
    if (a == std::string::npos || b == std::string::npos || c == std::string::npos || record.substr(0, a) != day) {
        return today;
    }
    const char *icon = icon_of_wmo(std::atoi(record.c_str() + a + 1));
    if (icon == nullptr) {
        return today;
    }
    for (const Phenomenon &p : PHENOMENA) {
        if (today.text.empty() && std::string(p.icon) == icon) {
            today.text = vietnamese ? p.vi : p.en;
        }
    }
    today.icon = icon;
    today.temp = std::atoi(record.c_str() + b + 1);
    const size_t d = record.find('|', c + 1);
    today.city = city_name(record.substr(c + 1, d == std::string::npos ? std::string::npos : d - c - 1), vietnamese);
    if (d != std::string::npos && d + 1 < record.size()) {
        const int minute = std::atoi(record.c_str() + d + 1);
        today.minute = minute >= 0 && minute < 24 * 60 ? minute : -1;
    }
    today.valid = true;
    return today;
}

std::string forecast_url(const std::string &geo_json)
{
    double lat = 0, lon = 0;
    if (!number_at(geo_json, value_of(geo_json, "latitude"), lat) ||
            !number_at(geo_json, value_of(geo_json, "longitude"), lon) || (lat == 0 && lon == 0)) {
        return {};
    }
    char url[256];
    // Two decimals (about 1 km) are enough for a forecast.
    std::snprintf(url, sizeof(url),
                  "https://api.open-meteo.com/v1/forecast?latitude=%.2f&longitude=%.2f"
                  "&current=temperature_2m,weather_code&timezone=auto", lat, lon);
    return url;
}

std::string make_record(const std::string &day, int minute, const std::string &geo_json,
                        const std::string &meteo_json)
{
    // "current_units" comes first in the reply and has the same keys; the key with its quotes skips it.
    const size_t current = value_of(meteo_json, "current");
    double code = 0, temp = 0;
    if (current == std::string::npos ||
            !number_at(meteo_json, value_of(meteo_json, "weather_code", current), code) ||
            !number_at(meteo_json, value_of(meteo_json, "temperature_2m", current), temp)) {
        return {};
    }
    return day + "|" + std::to_string(static_cast<int>(code)) + "|" + std::to_string(std::lround(temp)) + "|" +
           string_at(geo_json, value_of(geo_json, "city")) + "|" + std::to_string(minute);
}

} // namespace weather
