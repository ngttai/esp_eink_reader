// Scripted walk through every screen: checks behaviour and writes one image per state.
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "platform_sim.hpp"
#include "audit.hpp"
#include "screens/extra.hpp"
#include "books.hpp"
#include "weather.hpp"
#include "../components/platform/net/dns_reply.h"

namespace {

std::string s_out;
int s_failed = 0;

// flow.jsonl: every tap, key, shot and scripted jump in order, so make_flow.py can link the shots.
FILE *s_flow = nullptr;
std::string json_text(const std::string &s)
{
    std::string out;
    for (const char c : s) {
        if (c == '"' || c == '\\') {
            out += '\\';
        }
        if (static_cast<unsigned char>(c) >= 0x20) {
            out += c;
        }
    }
    return out;
}
void flow(const std::string &line)
{
    if (s_flow != nullptr) {
        std::fprintf(s_flow, "%s\n", line.c_str());
        std::fflush(s_flow);
    }
}
// The next shot is not reached by a user action (the script changed state directly).
void jump() { flow(R"({"t":"jump"})"); }

void run(int ms = 200)
{
    for (int t = 0; t < ms; t += 20) {
        sim::advance(20);
        ui::loop_once();
    }
}
// label and box (the tapped text) only describe the tap in flow.jsonl.
void tap(int x, int y, const std::string &label = "", const lv_area_t *box = nullptr)
{
    std::string line = "{\"t\":\"tap\",\"x\":" + std::to_string(x) + ",\"y\":" + std::to_string(y) +
                       ",\"label\":\"" + json_text(label) + "\"";
    if (box != nullptr) {
        line += ",\"box\":[" + std::to_string(box->x1) + "," + std::to_string(box->y1) + "," +
                std::to_string(box->x2) + "," + std::to_string(box->y2) + "]";
    }
    flow(line + "}");
    sim::touch(x, y, true);
    run(80);
    sim::touch(x, y, false);
    run(200);
}
void key(plat::Key k, plat::KeyType type = plat::KeyType::Short)
{
    static const char *const names[] = {"POWER", "VOL+", "VOL-", "USER", "HOME", "PREV", "NEXT"};
    static const char *const types[] = {"down", "short", "long", "hold", "up"};
    flow(std::string("{\"t\":\"key\",\"key\":\"") + names[static_cast<int>(k)] + "\",\"type\":\"" +
         types[static_cast<int>(type)] + "\"}");
    sim::key(k, type);
    run();
}
// "Go Home" as before: Home closes an open dialog; otherwise a long press goes Home (a tap now goes back).
void home_key()
{
    key(plat::Key::Home, ui::dialog_open() ? plat::KeyType::Short : plat::KeyType::Long);
}
// A vertical swipe in the drawing's own directions (portrait here): dy > 0 down.
void swipe(int x, int y0, int y1, const char *label)
{
    flow(std::string("{\"t\":\"swipe\",\"x\":") + std::to_string(x) + ",\"y0\":" + std::to_string(y0) +
         ",\"y1\":" + std::to_string(y1) + ",\"label\":\"" + label + "\"}");
    sim::touch(x, y0, true);
    run(40);
    for (int i = 1; i <= 4; ++i) {
        sim::touch(x, y0 + (y1 - y0) * i / 4, true);
        run(40);
    }
    sim::touch(x, y1, false);
    run(300);
}
std::string s_last_shot;
void shot(const char *name)
{
    s_last_shot = name;
    run(100);
    sim::save(s_out + "/" + name + ".pgm");
    audit::screen(name);
    flow(std::string("{\"t\":\"shot\",\"name\":\"") + name + "\"}");
}
// The standby picture is saved when the device sleeps; log it as reached with POWER.
void shot_on_sleep(const char *name)
{
    sim::sleep_image = s_out + "/" + name + ".pgm";
    flow(R"({"t":"key","key":"POWER","type":"short"})");
    flow(std::string("{\"t\":\"shot\",\"name\":\"") + name + "\"}");
}
void check(bool ok, const char *what)
{
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    s_failed += ok ? 0 : 1;
}

// Find a label with this text on the screen or its top layer and tap its centre.
lv_obj_t *find(lv_obj_t *obj, const std::string &text)
{
    if (lv_obj_check_type(obj, &lv_label_class)) {
        const std::string shown = lv_label_get_text(obj);
        // A label cut with dots matches the text it was cut from.
        const bool cut = shown.size() > 5 && shown.compare(shown.size() - 3, 3, "...") == 0 &&
                         text.compare(0, shown.size() - 3, shown, 0, shown.size() - 3) == 0;
        if (shown == text || cut) {
            return obj;
        }
    }
    for (uint32_t i = 0; i < lv_obj_get_child_count(obj); ++i) {
        if (lv_obj_t *hit = find(lv_obj_get_child(obj, i), text)) {
            return hit;
        }
    }
    return nullptr;
}
// The area a user would tap for this label: the nearest clickable parent (a whole tile or row),
// or the label itself. Only used to draw the hotspot in flow.jsonl.
lv_area_t touch_box(lv_obj_t *label)
{
    lv_area_t a;
    lv_obj_get_coords(label, &a);
    for (lv_obj_t *o = label; o != nullptr; o = lv_obj_get_parent(o)) {
        if (lv_obj_has_flag(o, LV_OBJ_FLAG_CLICKABLE)) {
            lv_area_t b;
            lv_obj_get_coords(o, &b);
            if (lv_area_get_width(&b) < plat::SCREEN_W - 20 || lv_area_get_height(&b) < plat::SCREEN_H / 3) {
                a = b;
            }
            break;
        }
    }
    return a;
}
bool shows(const std::string &text)
{
    lv_obj_update_layout(lv_screen_active());
    return find(lv_layer_top(), text) != nullptr || find(lv_screen_active(), text) != nullptr;
}
void tap_text(const std::string &text)
{
    lv_obj_update_layout(lv_screen_active());
    lv_obj_update_layout(lv_layer_top());
    lv_obj_t *hit = find(lv_layer_top(), text);
    if (hit == nullptr) {
        hit = find(lv_screen_active(), text);
    }
    if (hit == nullptr) {
        check(false, ("tap target missing: " + text).c_str());
        return;
    }
    lv_area_t a;
    lv_obj_get_coords(hit, &a);
    const lv_area_t box = touch_box(hit);
    tap((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2, text, &box);
}
// Record, without tapping, that this text on the last shot leads to another shot. For screens the
// walk opens directly, so the prototype page can still reach them from where a user would tap.
void link_text(const std::string &text, const char *to)
{
    lv_obj_update_layout(lv_screen_active());
    lv_obj_t *hit = find(lv_screen_active(), text);
    if (hit == nullptr) {
        check(false, ("link target missing: " + text).c_str());
        return;
    }
    const lv_area_t a = touch_box(hit);
    flow("{\"t\":\"link\",\"from\":\"" + s_last_shot + "\",\"to\":\"" + to + "\",\"label\":\"" +
         json_text(text) + "\",\"x\":" + std::to_string((a.x1 + a.x2) / 2) + ",\"y\":" +
         std::to_string((a.y1 + a.y2) / 2) + ",\"box\":[" + std::to_string(a.x1) + "," + std::to_string(a.y1) +
         "," + std::to_string(a.x2) + "," + std::to_string(a.y2) + "]}");
}
// Same as link_text for a fixed area, such as the "<" at the left of a page header.
void link_area(int x1, int y1, int x2, int y2, const char *label, const char *to)
{
    flow("{\"t\":\"link\",\"from\":\"" + s_last_shot + "\",\"to\":\"" + to + "\",\"label\":\"" +
         json_text(label) + "\",\"x\":" + std::to_string((x1 + x2) / 2) + ",\"y\":" +
         std::to_string((y1 + y2) / 2) + ",\"box\":[" + std::to_string(x1) + "," + std::to_string(y1) + "," +
         std::to_string(x2) + "," + std::to_string(y2) + "]}");
}
void link_back(const char *to) { link_area(0, 43, 96, 103, "<", to); }
// One shot leads to another with this key (type: short or long).
void link_key(const char *key_name, const char *type, const char *from, const char *to)
{
    flow(std::string("{\"t\":\"link\",\"from\":\"") + from + "\",\"to\":\"" + to + "\",\"key\":\"" +
         key_name + "\",\"type\":\"" + type + "\"}");
}
// The same screen in another state (weather, no card, standby picture): listed, not tapped.
void variant(const char *from, const char *to, const char *what)
{
    flow(std::string("{\"t\":\"variant\",\"from\":\"") + from + "\",\"to\":\"" + to +
         "\",\"label\":\"" + json_text(what) + "\"}");
}
// Press and hold the centre of the label with this text.
void hold_text(const std::string &text)
{
    lv_obj_update_layout(lv_screen_active());
    lv_obj_t *hit = find(lv_screen_active(), text);
    if (hit == nullptr) {
        check(false, ("hold target missing: " + text).c_str());
        return;
    }
    lv_area_t a;
    lv_obj_get_coords(hit, &a);
    const int x = (a.x1 + a.x2) / 2, y = (a.y1 + a.y2) / 2;
    flow("{\"t\":\"tap\",\"x\":" + std::to_string(x) + ",\"y\":" + std::to_string(y) + ",\"label\":\"" +
         json_text(text) + " (giữ)\",\"hold\":true}");
    sim::touch(x, y, true);
    run(1200);
    sim::touch(x, y, false);
    run(200);
}

} // namespace

int main(int argc, char **argv)
{
    if (argc < 4) {
        std::fprintf(stderr, "usage: sim <assets dir> <card dir> <output dir>\n");
        return 2;
    }
    sim::asset_dir = argv[1];
    sim::card_dir = argv[2];
    s_out = argv[3];
    s_flow = std::fopen((s_out + "/flow.jsonl").c_str(), "w");
    plat::init();
    ui::start(screens::make_home(), screens::shell());
    using ui::Str;
    using ui::tr;
    auto &settings = ui::settings();
    settings.standby_min = 0;

    run(400);
    shot("home_border");
    check(shows(tr(Str::Books)), "home shows the Books tile");
    key(plat::Key::Next);
    shot("home_page2");
    check(shows(tr(Str::AppStore)), "NEXT turns the home page");
    home_key();
    check(shows(tr(Str::Books)), "HOME returns to page 1");
    for (const auto theme : {ui::Theme::White, ui::Theme::Gray, ui::Theme::Slash, ui::Theme::Pixel}) {
        settings.theme = theme;
        ui::redraw();
        jump();
        shot(("home_theme" + std::to_string(static_cast<int>(theme))).c_str());
    }
    settings.theme = ui::Theme::Slash;
    jump();
    key(plat::Key::Next);
    shot("home_slash_page2");
    link_key("NEXT", "short", "home_theme3", "home_slash_page2");
    key(plat::Key::Next);
    settings.theme = ui::Theme::Border;
    ui::redraw();
    run();
    jump();

    {
        const std::string geo = R"({"city":"Ho Chi Minh City","latitude":10.82,"longitude":106.63})";
        // The reply as Open-Meteo sends it: the units first, with the same keys.
        const std::string meteo = R"({"current_units":{"time":"iso8601","interval":"seconds","temperature_2m":"°C",)"
                                  R"("weather_code":"wmo code"},"current":{"time":"2026-11-29T14:00","interval":900,)"
                                  R"("temperature_2m":33.6,"weather_code":61}})";
        const std::string record = weather::make_record("20261129", 840, geo, meteo);
        check(record == "20261129|61|34|Ho Chi Minh City|840", "weather replies are parsed");
        check(weather::forecast_url(geo).find("current=temperature_2m,weather_code") != std::string::npos,
              "the current weather is asked for");
        {
            const weather::Today t = weather::from_record(record, "20261129", false);
            check(t.valid && t.temp == 34 && t.minute == 840 && t.city == "Ho Chi Minh City", "the record is read back");
            const weather::Today old = weather::from_record("20261129|61|34|Ho Chi Minh City", "20261129", false);
            check(old.valid && old.minute == -1 && old.city == "Ho Chi Minh City",
                  "an older record is shown and has no time");
        }
        check(weather::forecast_url(geo).find("latitude=10.82&longitude=106.63") != std::string::npos,
              "forecast URL uses the position");
        check(weather::make_record("20261129", 840, geo, "{}").empty(), "a bad reply gives no record");
        {
            // Hotspot captive DNS: a phone's query for connectivitycheck.gstatic.com, with an EDNS record.
            const uint8_t ip[4] = {192, 168, 4, 1};
            std::vector<uint8_t> q = {0x12, 0x34, 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 1};
            for (const char *label : {"connectivitycheck", "gstatic", "com"}) {
                q.push_back(static_cast<uint8_t>(std::strlen(label)));
                q.insert(q.end(), label, label + std::strlen(label));
            }
            q.push_back(0);
            const size_t question_end = q.size() + 4;
            q.insert(q.end(), {0, 1, 0, 1});                                     // A, IN
            q.insert(q.end(), {0, 0, 0x29, 0x10, 0, 0, 0, 0, 0, 0, 0});          // EDNS OPT
            uint8_t out[600];
            size_t n = dns_reply(q.data(), q.size(), out, sizeof(out), ip);
            check(n == question_end + 16 && out[0] == 0x12 && out[1] == 0x34 && out[2] == 0x85 && out[3] == 0x80 &&
                      out[5] == 1 && out[7] == 1 && out[9] == 0 && out[11] == 0,
                  "captive DNS: an A query is answered, EDNS dropped");
            check(std::memcmp(out + question_end, "\xC0\x0C\x00\x01\x00\x01", 6) == 0 &&
                      std::memcmp(out + n - 4, ip, 4) == 0,
                  "captive DNS: the answer is 192.168.4.1");
            std::vector<uint8_t> aaaa = q;
            aaaa[question_end - 3] = 28; // AAAA
            n = dns_reply(aaaa.data(), aaaa.size(), out, sizeof(out), ip);
            check(n == question_end && out[7] == 0 && out[3] == 0x80, "captive DNS: AAAA gets an empty answer at once");
            std::vector<uint8_t> resp = q;
            resp[2] |= 0x80;
            check(dns_reply(resp.data(), resp.size(), out, sizeof(out), ip) == 0, "captive DNS: replies are ignored");
            check(dns_reply(q.data(), question_end - 2, out, sizeof(out), ip) == 0 &&
                      dns_reply(q.data(), 11, out, sizeof(out), ip) == 0,
                  "captive DNS: cut packets are ignored");
            std::vector<uint8_t> bad = q;
            bad[12] = 64; // a label longer than 63
            check(dns_reply(bad.data(), bad.size(), out, sizeof(out), ip) == 0, "captive DNS: a bad name is ignored");
            check(dns_reply(q.data(), q.size(), out, question_end + 15, ip) == 0, "captive DNS: never past the buffer");
        }
        {
            int offset = 0;
            check(plat::utc_offset_from_geo(R"({"ip":"1.2.3.4","timezone":{"id":"Asia\/Ho_Chi_Minh","abbr":"+07",)"
                                            R"("is_dst":false,"offset":25200,"utc":"+07:00"}})", offset) &&
                      offset == 25200, "the ipwho.is time zone is read");
            check(plat::utc_offset_from_geo(R"({"city":"Kathmandu","utc_offset": "+0545"})", offset) &&
                      offset == 5 * 3600 + 45 * 60, "the ipapi.co time zone is read");
            check(plat::utc_offset_from_geo(R"({"utc_offset":"-0330"})", offset) && offset == -(3 * 3600 + 30 * 60),
                  "a zone west of UTC is read");
            check(!plat::utc_offset_from_geo(R"({"success":false})", offset), "a reply without a zone is refused");
            check(!plat::utc_offset_from_geo(R"({"timezone":{"offset":99999}})", offset), "an impossible zone is refused");
        }
        {
            // ipwho.is asked for the caller's own address answers pretty-printed JSON.
            const std::string geo_pretty = "{\n    \"city\": \"Ho Chi Minh City\",\n    \"latitude\": 10.82,\n"
                                           "    \"longitude\": 106.63\n}";
            const std::string meteo_pretty = "{\n  \"current\": {\n    \"temperature_2m\": 33.6,\n"
                                             "    \"weather_code\": 61\n  }\n}";
            check(weather::make_record("20261129", 840, geo_pretty, meteo_pretty) ==
                      "20261129|61|34|Ho Chi Minh City|840",
                  "pretty-printed replies keep the city");
            check(!weather::forecast_url(geo_pretty).empty(), "pretty-printed position is read");
        }
        check(weather::city_name("Ho Chi Minh City", true) == "TP. Hồ Chí Minh" &&
                  weather::city_name("Ho Chi Minh City", false) == "Ho Chi Minh City" &&
                  weather::city_name("Thành phố Hồ Chí Minh", false) == "Ho Chi Minh City" &&
                  weather::city_name("hanoi", true) == "Hà Nội" && weather::city_name("Kathmandu", true) == "Kathmandu",
              "the city name follows the language");
        check(!weather::from_record(record, "20261130", true).valid, "yesterday's weather is not shown");
        plat::pref_set("weather", record);
        jump();
        for (const auto theme : {ui::Theme::Border, ui::Theme::Slash}) {
            settings.theme = theme;
            ui::redraw();
            jump();
            shot(theme == ui::Theme::Border ? "weather_border" : "weather_slash");
        variant(theme == ui::Theme::Border ? "home_border" : "home_theme3", s_last_shot.c_str(), "Khi có thời tiết");
        }
        check(shows("Mưa nhỏ"), "Home shows the weather");
        settings.theme = ui::Theme::Border;
        ui::redraw();
        run();
    }

    tap_text(tr(Str::Tasks));
    shot("tasks");
    check(shows(tr(Str::TodoTitle)), "the Tasks tile opens the to-do list");
    home_key();

    tap_text(tr(Str::Books));
    shot("library_home");
    check(shows(tr(Str::ContinueReading)), "Books opens the reading home");
    tap_text(std::string(tr(Str::MyShelf)) + "  >");
    shot("shelf_cover");
    check(shows("1/2"), "bookshelf is paged");
    key(plat::Key::Next);
    check(shows("2/2"), "NEXT turns the shelf page");
    key(plat::Key::Prev);
    tap_text(tr(Str::ViewList));
    shot("shelf_list");
    check(shows("Truyen ngan.txt"), "list view shows file names");
    tap_text(tr(Str::ViewCover));

    tap_text("Truyen tranh");
    shot("g1_folder");
    check(shows("Cuon trong thu muc"), "a folder opens on the shelf");
    key(plat::Key::Prev);
    tap_text("Bia va hinh");
    shot("g1_epub_picture");
    tap(342, 600);
    shot("g1_reader_options");
    tap_text(tr(Str::Background));
    tap_text(tr(Str::Underline));
    tap_text(tr(Str::PageTurn));
    tap(342, 200);
    shot("g1_reader_ground");
    check(settings.background == 1 && settings.underline == 1 && settings.auto_turn == 15, "reading options change");
    settings.background = settings.underline = settings.auto_turn = 0;
    home_key();
    tap_text(tr(Str::Books));
    tap_text(std::string(tr(Str::MyShelf)) + "  >");
    {
        // A long press starts the selection; cancel leaves the files alone.
        lv_obj_update_layout(lv_screen_active());
        lv_area_t a{};
        if (lv_obj_t *hit = find(lv_screen_active(), "Sach epub")) {
            lv_obj_get_coords(hit, &a);
        }
        flow("{\"t\":\"tap\",\"x\":" + std::to_string((a.x1 + a.x2) / 2) + ",\"y\":" +
             std::to_string((a.y1 + a.y2) / 2) + ",\"label\":\"Sach epub (giữ)\",\"hold\":true}");
        sim::touch((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2, true);
        run(900);
        sim::touch((a.x1 + a.x2) / 2, (a.y1 + a.y2) / 2, false);
        run(300);
        shot("g1_select");
        check(shows(tr(Str::SelectAll)), "long press starts selecting");
        tap_text(tr(Str::Cancel));
    }

    tap_text("Truyen ngan");
    shot("reader_page1");
    check(plat::pref_get("last_book", "").find("Truyen ngan") != std::string::npos, "book opened");
    const int before = sim::commits;
    key(plat::Key::Next);
    shot("reader_page2");
    check(sim::commits > before, "NEXT turns the page");
    swipe(342, 900, 500, "vuốt lên");
    check(shows(tr(Str::ReadingSettings)), "a swipe up opens the reading menu");
    key(plat::Key::Home);
    check(!shows(tr(Str::ReadingSettings)) && plat::pref_get("last_book", "").find("Truyen ngan") != std::string::npos,
          "Home closes the reading menu");
    swipe(342, 300, 700, "vuốt xuống");
    check(ui::dialog_open(), "a swipe down in the book opens the quick panel");
    key(plat::Key::Home);
    {
        // Prev/Next held: 10 pages a second from the press (stock VkPageRepeat), until let go.
        const int start = sim::commits;
        key(plat::Key::Next, plat::KeyType::Long);
        run(1700);
        check(sim::commits > start, "holding NEXT turns 10 pages a second");
        key(plat::Key::Next, plat::KeyType::Up);
        const int held = sim::commits;
        run(2000);
        check(sim::commits == held, "letting go stops it");
        key(plat::Key::Prev, plat::KeyType::Long);
        run(3700);
        key(plat::Key::Prev, plat::KeyType::Up);
    }
    tap(600, 600);
    key(plat::Key::Prev);
    tap(342, 600);
    shot("reader_menu");
    check(shows(tr(Str::ReadingSettings)), "middle tap opens the reading menu");
    tap_text(tr(Str::TabFont));
    shot("reader_font");
    tap_text(tr(Str::AddBookmark));
    tap(342, 600);
    tap_text(tr(Str::Bookmarks));
    shot("reader_bookmarks");
    check(!shows(tr(Str::NoBookmarks)), "bookmark saved and listed");
    home_key();
    check(shows(tr(Str::Books)), "HOME leaves the reader");

    // Reader rotation and shake to turn. Taps here are panel (portrait) coordinates, as the touch chip gives them.
    {
        const std::string book = plat::pref_get("last_book", "");
        const auto rotation = [] { return lv_display_get_rotation(lv_display_get_default()); };
        const auto footer = [] {
            // "pct%  page/pages ..." of the reader footer
            std::string found;
            std::function<void(lv_obj_t *)> walk = [&](lv_obj_t *o) {
                if (lv_obj_check_type(o, &lv_label_class) && std::string(lv_label_get_text(o)).find("%  ") != std::string::npos) {
                    found = lv_label_get_text(o);
                }
                for (uint32_t i = 0; i < lv_obj_get_child_count(o); ++i) {
                    walk(lv_obj_get_child(o, i));
                }
            };
            lv_obj_update_layout(lv_screen_active());
            walk(lv_screen_active());
            return found;
        };
        settings.orient = 1;
        jump();
        ui::push(screens::make_reader(book));
        run(600);
        shot("reader_land_left");
        check(rotation() == LV_DISPLAY_ROTATION_270 && ui::screen_w() == 1216 && ui::screen_h() == 684,
              "landscape left turns the reader");
        tap(342, 608); // the middle of the panel is the middle zone in any orientation
        run(300);
        shot("reader_land_menu");
        check(shows(tr(Str::ReadingSettings)), "the reading menu opens in landscape");
        // Landscape left (270): the panel point (683 - y, x) lands on the turned point (x, y).
        const auto tap_turned = [&](const std::string &text) {
            lv_obj_update_layout(lv_screen_active());
            lv_obj_t *hit = find(lv_screen_active(), text);
            check(hit != nullptr, ("landscape tab found: " + text).c_str());
            if (hit != nullptr) {
                lv_area_t a;
                lv_obj_get_coords(hit, &a);
                tap(683 - (a.y1 + a.y2) / 2, (a.x1 + a.x2) / 2, text);
            }
        };
        tap_turned(tr(Str::Contents));
        shot("reader_land_contents");
        check(shows(tr(Str::Contents)) && !shows(tr(Str::ReadingSettings)), "landscape contents opens");
        tap_turned(tr(Str::TabFont));
        shot("reader_land_font");
        check(shows(tr(Str::AddBookmark)) && shows(tr(Str::TextSize)), "landscape font tab fits in two columns");
        tap_turned(tr(Str::Bookmarks));
        shot("reader_land_marks");
        home_key();
        run(300);
        check(rotation() == LV_DISPLAY_ROTATION_0 && ui::screen_w() == 684, "leaving the reader turns the screen back");
        settings.orient = 2;
        jump();
        ui::push(screens::make_reader(book));
        run(600);
        shot("reader_land_right");
        check(rotation() == LV_DISPLAY_ROTATION_90, "landscape right");
        home_key();
        settings.orient = 3;
        sim::accel[0] = 0;
        sim::accel[1] = 1000;
        jump();
        ui::push(screens::make_reader(book));
        run(400);
        check(rotation() == LV_DISPLAY_ROTATION_0, "auto waits for a steady position");
        run(1000);
        shot("reader_auto_left");
        check(sim::motion && rotation() == LV_DISPLAY_ROTATION_270, "auto rotation follows the sensor");
        sim::accel[0] = 1000;
        sim::accel[1] = 0;
        run(1200);
        check(rotation() == LV_DISPLAY_ROTATION_0, "and turns back upright");
        settings.orient = 0;
        settings.shake_turn = true;
        run(200);
        const std::string page = footer();
        // A quick swing of the top to the right (portrait: Y falls): next page.
        for (const int y : {0, -150, -320, -480}) {
            sim::accel[1] = y;
            run(60);
        }
        sim::accel[1] = 0;
        run(400);
        const std::string after = footer();
        check(!page.empty() && after != page, "a shake to the right turns to the next page");
        for (const int y : {0, 150, 320, 480}) {
            sim::accel[1] = y;
            run(60);
        }
        sim::accel[1] = 0;
        run(400);
        check(footer() == page, "a shake to the left turns back");
        for (const int y : {0, -40, -80, -120}) {
            sim::accel[1] = y;
            run(60);
        }
        sim::accel[1] = 0;
        run(400);
        check(footer() == page, "a small movement does not turn");
        settings.shake_turn = false;
        run(200);
        check(!sim::motion, "the sensor stops when not needed");
        home_key();
    }

    tap_text(tr(Str::Books));
    shot("library_home_recent");
    tap_text(tr(Str::ContinueReading));
    check(!shows(tr(Str::ReadingSettings)) && plat::pref_get("recent", "").find("Truyen ngan") != std::string::npos,
          "continue opens the last book");
    tap(342, 300);
    tap_text(tr(Str::TabFont));
    tap_text("A+");
    shot("reader_bigger");
    check(settings.font_size == 38, "text size changes");
    check(shows(tr(Str::Serif)) && shows(tr(Str::Sans)) && shows("Noto Serif Italic") && shows("Interface SemiBold"),
          "the reader's Font tab lists every font by name");
    tap_text("Noto Serif Italic");
    shot("reader_font_card");
    check(settings.font_file.find("/fonts/Noto Serif Italic.ttf") != std::string::npos &&
          shows(tr(Str::AddBookmark)), "a card font is chosen in the reader and the menu stays open");
    tap_text(tr(Str::Sans));
    check(settings.font_family == 1 && settings.font_file.empty(), "a built-in font in the reader clears the card one");
    tap_text(tr(Str::Serif));
    {
        // Fourteen fonts: four a page with arrows under them, so the sheet does not grow over the page.
        const std::string dir = sim::card_dir + "/fonts/";
        for (int i = 1; i <= 10; ++i) {
            char name[32];
            std::snprintf(name, sizeof(name), "Extra %02d.ttf", i);
            std::filesystem::copy_file(dir + "Noto Serif Italic.ttf", dir + name);
        }
        tap_text(tr(Str::Contents));
        tap_text(tr(Str::TabFont));
        check(shows("1 / 4") && shows("Extra 02") && !shows("Extra 03"), "many fonts: four a page, with a page count");
        tap_text(">");
        shot("reader_font_many");
        check(shows("2 / 4") && shows("Extra 03") && shows("Extra 06") && shows(tr(Str::AddBookmark)),
              "the arrow shows the next four, the bookmark button stays");
        tap_text("Extra 05");
        check(settings.font_file.find("/fonts/Extra 05.ttf") != std::string::npos, "a font on a later page is chosen");
        tap_text(tr(Str::Contents));
        tap_text(tr(Str::TabFont));
        check(shows("2 / 4") && shows("Extra 05"), "the Font tab opens on the page of the chosen font");
        tap_text("<");
        tap_text(tr(Str::Serif));
        for (int i = 1; i <= 10; ++i) {
            char name[32];
            std::snprintf(name, sizeof(name), "Extra %02d.ttf", i);
            std::filesystem::remove(dir + name);
        }
    }
    tap_text(tr(Str::Contents));
    shot("reader_contents");
    home_key();

    tap_text(tr(Str::Books));
    tap_text(std::string(tr(Str::MyShelf)) + "  >");
    tap_text("Sach epub");
    shot("reader_epub");
    check(shows(tr(Str::OpenFailed)) == false, "EPUB opens");
    home_key();

    tap_text(tr(Str::SettingsT));
    shot("settings");
    tap_text(tr(Str::Language)); // a row of the Display tab
    shot("settings_language");
    tap_text("English");
    shot("settings_en");
    check(shows("Language") && shows("English"), "language switches to English");
    tap(48, 73); // back to the Display tab
    shot("settings_theme_en");
    link_text(tr(Str::ShortWhite), "home_theme0");
    link_text(tr(Str::ShortGray), "home_theme1");
    link_text(tr(Str::ShortBorder), "home_border");
    link_text(tr(Str::ShortSlash), "home_theme3");
    link_text(tr(Str::ShortPixel), "home_theme4");
    tap_text("Slash");
    check(settings.theme == ui::Theme::Slash, "a Home style is chosen directly");
    tap(594, 320); // the Pixel drawing, not its name
    check(settings.theme == ui::Theme::Pixel, "tapping a Home style drawing chooses it");
    shot("settings_theme_pixel");
    tap_text("Border");
    tap_text("Medium");
    shot("depth_warning");
    check(ui::dialog_open() && sim::black_depth == 0, "a deeper black asks first");
    tap_text("Cancel");
    check(sim::black_depth == 0, "cancel keeps the default");
    tap_text("Medium");
    tap_text("OK");
    check(sim::black_depth == 1 && settings.black_depth == 1, "accepting sets medium");
    tap_text("Default");
    check(sim::black_depth == 0 && !ui::dialog_open(), "back to default without asking");
    key(plat::Key::VolDown);
    shot("settings_reading");
    check(shows("Text size") && shows("Page turning"), "VOL- shows the reading tab");
    {
        const int size = settings.font_size;
        tap_text("+");
        check(settings.font_size == size + 4, "the text size steps up");
        tap_text("-");
        check(settings.font_size == size, "and down");
    }
    {
        // A font file too large to sample (over 4 MB): named, with a note instead of the sample.
        std::FILE *f = std::fopen((sim::card_dir + "/fonts/Huge.ttf").c_str(), "wb");
        std::vector<char> zero(5 * 1024 * 1024);
        std::fwrite(zero.data(), 1, zero.size(), f);
        std::fclose(f);
    }
    tap_text("Font");
    check(shows("Huge") && shows(tr(Str::FontTooBig)), "a font file too large for a sample says so");
    tap(48, 73);
    std::filesystem::remove(sim::card_dir + "/fonts/Huge.ttf");
    tap_text("Font");
    shot("settings_fonts");
    check(shows("Serif") && shows("Sans") && shows("Interface SemiBold") && shows("Noto Serif Italic") &&
          shows("Card font") && shows(tr(Str::FontAddHint)) && shows("Aa Bb Cc · The quick brown fox"),
          "the font page lists the built-in and card fonts, the sample in the menu language");
    tap_text("Sans");
    check(settings.font_family == 1 && settings.font_file.empty(), "a built-in typeface is chosen");
    tap_text("Interface SemiBold");
    check(settings.font_file.find("/fonts/Interface SemiBold.ttf") != std::string::npos, "a card font is chosen");
    shot("settings_fonts_card");
    tap_text("Serif");
    check(settings.font_family == 0 && settings.font_file.empty(), "a built-in one again clears the card font");
    tap(48, 73); // back
    check(shows("Text size") && shows("Serif"), "the Reading tab shows the chosen font");
    tap_text("Page turning");
    shot("settings_page_turning");
    tap_text("30 s");
    check(settings.auto_turn == 30, "auto page turn is chosen");
    tap_text("Manual");
    tap_text("Shake to turn pages");
    check(settings.shake_turn && shows("Sensitivity"), "shake to turn shows its sensitivity");
    tap_text("5");
    check(settings.shake_level == 5, "sensitivity is chosen");
    shot("settings_shake");
    tap_text("3");
    tap_text("Shake to turn pages");
    tap(48, 73);
    tap_text("Orientation");
    shot("settings_orientation");
    tap_text("Auto");
    check(settings.orient == 3, "orientation is chosen");
    tap_text("Portrait");
    tap(48, 73);
    key(plat::Key::VolDown);
    shot("settings_light");
    check(shows("Brightness"), "VOL- shows the light tab");
    tap_text("+");
    check(settings.light == 10, "front light brightness changes");
    tap_text("Evening");
    check(settings.light == 20 && settings.warmth == 80 && sim::light == 20, "a quick level sets the light");
    shot("settings_light_evening");
    tap_text("+");
    hold_text("Bedtime");
    check(settings.light_presets[2][0] == 30 && settings.light_presets[2][1] == 80, "holding a level stores the light");
    tap_text("Bedtime");
    check(settings.light == 30 && ui::light_preset_active() == 2, "the stored level applies");
    settings.light_presets[2][0] = 5;
    settings.light_presets[2][1] = 100;
    ui::light_switch(false);
    ui::redraw();
    jump();
    run();
    check(!settings.light_on && sim::light == 0 && settings.light == 30, "the switch turns the light off and keeps the level");
    shot("settings_light_off");
    tap_text("+");
    check(settings.light_on && sim::light == 40, "raising the brightness switches the light on");
    tap_text("Connect");
    shot("settings_connect");
    check(shows("Weather") && shows("Page turner"), "connections tab");
    check(!shows(tr(Str::Transfer)), "Transfer opens only from Home, not from Settings > Connect");
    tap_text("Device");
    shot("settings_device");
    check(shows("Power off") && shows("Date and time"), "device tab");
    tap_text("10");
    check(settings.standby_min == 10, "standby time is chosen directly");
    tap_text("Never");
    tap_text("Date and time");
    shot("datetime");
    check(shows("Network time") && shows("Set by hand"), "the date page has network time and manual setting");
    tap_text("Sync now");
    run(1100);
    shot("datetime_synced");
    check(shows("Time set from the network."), "sync now reports the result");
    check(shows("Turn Network time off to set the time by hand.") && !shows("Save"),
          "with network time on the time cannot be set by hand");
    check(shows("Time zone: UTC+7, from the network."), "with network time on the zone is shown as automatic");
    settings.net_time = false;
    ui::redraw();
    run(100);
    shot("datetime_by_hand");
    check(shows("Save"), "with network time off the fields come back");
    check(shows("Time zone") && shows("UTC+7"), "with network time off the zone can be set");
    plat::utc_offset_set(5 * 3600 + 45 * 60);
    ui::redraw();
    run(100);
    check(shows("UTC+5:45"), "a quarter-hour zone is shown");
    plat::utc_offset_set(7 * 3600);
    ui::redraw();
    run(100);
    tap_text("Save");
    check(shows("Power off"), "saving returns to the device tab");
    settings.net_time = true;
    {
        const int light = settings.light, warmth = settings.warmth;
        const bool on = settings.light_on;
        ui::light_level(0, warmth);
        check(!settings.light_on, "brightness 0 switches the light off");
        ui::light_level(20, warmth);
        check(settings.light_on, "raising the brightness switches it on");
        settings.light = light;
        settings.light_on = on;
        ui::apply_light();
    }
    home_key();
    shot("home_en");

    tap_text("Transfer");
    run(300);
    shot("transfer");
    check(shows("Wi-Fi: esp_reader-1C29"), "transfer shows the network name");
    home_key();

    sim::key(plat::Key::Power, plat::KeyType::Short);
    shot_on_sleep("standby");
    run();
    jump();
    check(sim::sleeps == 1, "POWER enters standby");
    check(shows("Transfer"), "wake returns to Home");
    run(1000);

    sim::card(false);
    jump();
    run(1500);
    tap_text("Books");
    shot("no_card");
    variant("library_home", "no_card", "Khi không có thẻ nhớ");
    check(shows(tr(Str::NoCard)), "missing card is reported");
    sim::card(true);
    tap_text(tr(Str::Retry));
    check(shows(tr(Str::ContinueReading)), "retry finds the card again");
    home_key();

    swipe(342, 300, 700, "vuốt xuống");
    check(ui::dialog_open(), "a swipe down opens the quick panel");
    swipe(342, 900, 500, "vuốt lên");
    check(!ui::dialog_open(), "a swipe up closes it");
    swipe(342, 300, 700, "vuốt xuống");
    key(plat::Key::Prev);
    check(!ui::dialog_open(), "Prev closes the quick panel");
    tap_text(tr(Str::Tasks));
    key(plat::Key::Prev);
    check(shows(tr(Str::Books)), "Prev goes back");
    tap_text(tr(Str::SettingsT));
    key(plat::Key::Next);
    check(shows("Text size"), "Next moves to the next Settings tab");
    key(plat::Key::Prev);
    key(plat::Key::Prev);
    check(shows("Storage"), "Prev moves back, wrapping to the last tab");
    key(plat::Key::Home);
    tap_text(tr(Str::Transfer));
    key(plat::Key::Prev);
    key(plat::Key::Prev);
    check(shows(tr(Str::Ap)) && !shows(tr(Str::Books)), "Prev moves through the Transfer tabs, not back");
    {
        std::tm t{};
        plat::time_get(t);
        const std::tm was = t;
        t.tm_min = (t.tm_min + 1) % 60;
        t.tm_hour = t.tm_min == 0 ? (t.tm_hour + 1) % 24 : t.tm_hour;
        char next[8];
        std::snprintf(next, sizeof(next), "%02d:%02d", t.tm_hour, t.tm_min);
        check(!shows(next), "the status bar clock shows the time before");
        const int changes = sim::screen_changes;
        plat::time_set(t);
        run(1100);
        check(shows(next) && sim::screen_changes == changes,
              "the status bar clock moves on a screen that is not built again (Transfer)");
        plat::time_set(was);
        run(1100);
    }
    key(plat::Key::Home);
    check(shows(tr(Str::Books)), "Home leaves Transfer");
    {
        // Transfer opens on the tab used last; "<" before the tab name goes back.
        tap_text(tr(Str::Transfer));
        run(400);
        tap_text("USB");
        key(plat::Key::Home);
        tap_text(tr(Str::Transfer));
        run(400);
        shot("vi_transfer_last_tab");
        check(shows(tr(Str::UsbOn)) && !shows(tr(Str::ApJoin)),
              "Transfer opens on the tab used last (USB), not the hotspot");
        tap_text("<");
        check(shows(tr(Str::Books)), "\"<\" on Transfer goes back");
        tap_text(tr(Str::Transfer));
        tap_text(tr(Str::Ap)); // the tests below start on the hotspot
        run(400);
        key(plat::Key::Home);
    }
    {
        // The hotspot password is kept between starts; "Change password" makes a new one, which is kept too.
        const auto pass_line = [] { return std::string(tr(Str::Password)) + ": " + plat::pref_get("ap_pass", "?"); };
        tap_text(tr(Str::Transfer));
        run(400);
        const std::string first = pass_line();
        check(shows(first), "the hotspot shows its password");
        key(plat::Key::Home);
        tap_text(tr(Str::Transfer));
        run(400);
        check(shows(first), "the hotspot keeps its password when started again");
        tap_text(tr(Str::ApNewPassword));
        check(shows(tr(Str::ApNewPasswordAsk)), "Change password asks first");
        tap_text(tr(Str::Cancel));
        run(400);
        check(shows(first), "Cancel keeps the password");
        tap_text(tr(Str::ApNewPassword));
        tap_text(tr(Str::ApNewPasswordOk));
        run(400);
        const std::string second = pass_line();
        check(second != first && shows(second) && !shows(first), "Change makes a new password and shows it");
        shot("transfer_ap_password");
        const ui::Lang lang = ui::settings().lang;
        ui::settings().lang = ui::Lang::Vi;
        ui::redraw();
        run(400);
        shot("vi_transfer_ap_password");
        ui::settings().lang = lang;
        ui::redraw();
        run(400);
        key(plat::Key::Home);
        tap_text(tr(Str::Transfer));
        run(400);
        check(shows(second), "the new password is kept");
        key(plat::Key::Home);
    }
    tap_text(tr(Str::SettingsT));
    key(plat::Key::Home);
    check(shows(tr(Str::Books)), "a tap on Home goes back");

    settings.standby_min = 1;
    run(61000);
    check(sim::sleeps >= 2, "idle time enters standby");
    settings.standby_min = 0;
    {
        // Standby "Never" still powers off after the auto power off time untouched, once per idle stretch.
        const int offs = sim::power_offs, off_min = settings.off_min;
        settings.off_min = 1;
        tap(342, 1100);
        run(61000);
        check(sim::power_offs == offs + 1, "standby Never still powers off when untouched");
        run(61000);
        check(sim::power_offs == offs + 1, "the idle power off runs once while untouched");
        settings.off_min = off_min;
        tap(342, 1100);
    }
    {
        // Auto page turn is use (stock NotifyUserActivity): no standby while it turns pages.
        tap_text("Books");
        tap_text("Continue");
        const int sleeps = sim::sleeps;
        settings.auto_turn = 15;
        settings.standby_min = 1;
        run(61000);
        check(sim::sleeps == sleeps, "auto page turn keeps the device out of standby");
        settings.auto_turn = 0;
        run(61000);
        check(sim::sleeps == sleeps + 1, "standby comes once the pages stop turning");
        settings.standby_min = 0;
        home_key();
    }

    // Open and close screens repeatedly.
    for (int i = 0; i < 50; ++i) {
        tap_text("Books");
        tap_text("Continue");
        key(plat::Key::Next);
        home_key();
        tap_text("Settings");
        home_key();
    }
    check(shows("Books"), "50 open/close cycles");
    const int offs_before_hold = sim::power_offs;
    key(plat::Key::Power, plat::KeyType::Hold);
    check(sim::power_offs == offs_before_hold + 1, "holding POWER powers off");

    // Vietnamese tour with long titles: every screen and view is checked for overlapping or cut text.
    settings.lang = ui::Lang::Vi;
    jump();
    settings.theme = ui::Theme::Border;
    settings.font_size = 34;
    const std::string long_book = sim::card_dir + "/books/" +
                                  "A Những người khốn khổ và cuộc hành trình rất dài của người tù khổ sai.txt";
    {
        FILE *f = std::fopen(long_book.c_str(), "wb");
        for (int c = 1; c <= 3; ++c) {
            std::fprintf(f, "Chương %d: Đêm trường gió thổi và những ngọn đèn dầu leo lét bên sông\n\n", c);
            for (int i = 0; i < 20; ++i) {
                std::fprintf(f, "Người lái đò đứng ở đầu bến, nhìn sang bờ bên kia.\n\n");
            }
        }
        std::fclose(f);
    }
    plat::pref_set("weather", "20261129|61|34|Thành phố Hồ Chí Minh");
    for (int t = 0; t < static_cast<int>(ui::Theme::Count); ++t) {
        settings.theme = static_cast<ui::Theme>(t);
        ui::go_home();
        ui::redraw();
        run();
        jump();
        shot(("vi_home" + std::to_string(t)).c_str());
        if (settings.theme == ui::Theme::Border) {
            link_text(tr(Str::Tasks), "vi_tasks");
        }
        key(plat::Key::Next);
        shot(("vi_home" + std::to_string(t) + "_p2").c_str());
        if (settings.theme == ui::Theme::Border) {
            link_text(tr(Str::AppStore), "vi_g_apps");
        }
        home_key();
    }
    settings.theme = ui::Theme::Border;
    ui::redraw();
    run();
    jump();
    tap_text(tr(Str::Tasks));
    shot("vi_tasks");
    home_key();
    tap_text(tr(Str::Books));
    shot("vi_library_before");
    tap_text(std::string(tr(Str::MyShelf)) + "  >");
    shot("vi_shelf");
    tap_text(tr(Str::ViewList));
    shot("vi_shelf_list");
    tap_text("A Những người khốn khổ và cuộc hành trình rất dài của người tù khổ sai.txt");
    shot("vi_reader");
    tap(342, 600);
    shot("vi_menu_settings");
    tap_text(tr(Str::FooterInfo));
    shot("vi_menu_footer_off");
    tap_text(tr(Str::FooterInfo));
    tap_text(tr(Str::Orientation));
    run(300);
    shot("vi_menu_landscape");
    check(settings.orient == 1 && ui::screen_w() == 1216, "the orientation card turns the reader");
    settings.orient = 0;
    jump();
    ui::redraw_screen();
    run(300);
    tap_text(tr(Str::FrontLight));
    shot("vi_frontlight");
    tap_text(tr(Str::Close));
    tap_text(tr(Str::TabFont));
    shot("vi_menu_font");
    tap_text(tr(Str::AddBookmark));
    shot("vi_bookmark_toast");
    run(3000);
    tap(342, 600);
    tap_text(tr(Str::Bookmarks));
    shot("vi_menu_marks");
    tap_text(tr(Str::Contents));
    shot("vi_menu_toc");
    home_key();
    tap_text(tr(Str::Books));
    shot("vi_library_after");
    home_key();
    tap_text(tr(Str::SettingsT));
    shot("vi_settings");
    for (int t = 0; t < static_cast<int>(ui::Theme::Count); ++t) {
        static const Str names[] = {Str::ShortWhite, Str::ShortGray, Str::ShortBorder, Str::ShortSlash, Str::ShortPixel};
        link_text(tr(names[t]), ("vi_home" + std::to_string(t)).c_str());
    }
    tap_text(tr(Str::DepthMedium));
    shot("vi_depth_warning");
    tap_text(tr(Str::Cancel));
    tap_text(tr(Str::TabReading));
    shot("vi_settings_reading");
    tap_text(tr(Str::Light));
    shot("vi_settings_light");
    tap_text(tr(Str::TabConnect));
    shot("vi_settings_connect");
    tap_text(tr(Str::TabDevice));
    shot("vi_settings_system");
    tap_text(tr(Str::DateTime));
    shot("vi_datetime");
    settings.net_time = false;
    ui::redraw();
    run(100);
    shot("vi_datetime_by_hand");
    tap_text(tr(Str::Save));
    settings.net_time = true;
    shot("vi_saved_toast");
    run(3000);
    tap_text(tr(Str::PowerOff));
    shot("vi_poweroff_dialog");
    tap_text(tr(Str::Cancel));
    home_key();
    tap_text(tr(Str::Transfer));
    run(300);
    shot("vi_transfer");
    tap_text("USB");
    run(300);
    shot("vi_transfer_usb");
    check(shows(tr(Str::UsbHintIdle)), "the USB tab says what the drive does");
    // USB drive: on, a computer opens it, it ejects; the card is never reported lost meanwhile.
    tap_text(tr(Str::UsbOn));
    run(300);
    check(plat::usb_drive_state() == plat::UsbDrive::Waiting && shows(tr(Str::UsbOff)) &&
              shows(tr(Str::UsbHintLocal)), "the USB drive comes on and waits for a computer");
    shot("vi_transfer_usb_on");
    sim::usb_host(true);
    run(300);
    check(shows(tr(Str::UsbHintHost)), "the USB tab says the computer has the drive");
    check(!shows(tr(Str::CardLost)) && shows(tr(Str::SdInserted)), "the drive's card is not a lost card");
    shot("vi_transfer_usb_host");
    sim::usb_eject();
    run(300);
    check(plat::usb_drive_state() == plat::UsbDrive::Off && shows(tr(Str::UsbOn)) && shows(tr(Str::UsbEjectedOff)),
          "a computer eject turns the drive off");
    shot("vi_transfer_usb_ejected");
    run(3000);
    tap_text(tr(Str::UsbOn));
    run(300);
    tap_text(tr(Str::UsbOff));
    run(300);
    check(plat::usb_drive_state() == plat::UsbDrive::Off && shows(tr(Str::UsbOn)), "the button turns the drive off");
    tap_text(tr(Str::UsbOn));
    run(300);
    sim::card(false);
    run(2000);
    check(shows(tr(Str::UsbOff)), "the page stays while the drive holds the card");
    sim::card(true);
    tap_text(tr(Str::TabFromApp));
    run(300);
    check(plat::usb_drive_state() == plat::UsbDrive::Off, "leaving the USB tab turns the drive off");
    // Wi-Fi tab: no saved network yet -> the list; a password asked once; next time joined without asking.
    tap_text("Wi-Fi");
    run(300);
    check(shows(tr(Str::NoSavedNearby)) && shows("TP-Link_4F2A"), "the Wi-Fi tab lists the networks nearby");
    shot("vi_transfer_wifi_list");
    tap_text("TP-Link_4F2A");
    run(300);
    for (const char *c : {"a", "b", "c", "d", "e", "f", "g", "h"}) {
        tap_text(c);
    }
    tap(595, plat::SCREEN_H - 60); // return key
    run(500);
    check(plat::wifi_send_poll().state == plat::SendState::Ready && shows(tr(Str::SendReady)) &&
              shows("http://192.168.1.23/"), "a typed password joins the network and the page is ready");
    shot("vi_transfer_wifi_ready");
    tap_text(tr(Str::BackToList));
    run(300);
    check(shows(tr(Str::SavedMark)) && shows("TP-Link_4F2A"), "the joined network is listed as saved");
    shot("vi_transfer_wifi_saved");
    tap_text("USB");
    run(300);
    check(plat::wifi_send_poll().state == plat::SendState::Off, "leaving the Wi-Fi tab turns the radio off");
    tap_text("Wi-Fi");
    run(300);
    check(plat::wifi_send_poll().state == plat::SendState::Ready && shows(tr(Str::SendReady)),
          "a saved network is joined without asking");
    plat::wifi_send_join("TP-Link_4F2A", "wrongpass1");
    run(300);
    check(shows("EN") && shows("TP-Link_4F2A"), "a wrong saved password asks for the password again");
    shot("vi_transfer_wifi_reask");
    ui::pop();
    run(300);
    check(shows(std::string("TP-Link_4F2A: ") + tr(Str::BadPassword)), "the list says the password was wrong");
    shot("vi_transfer_wifi_wrong");
    // Forgotten on the list, the radio still goes off after 10 untouched minutes, and also under the keyboard.
    run(601000);
    check(plat::wifi_send_poll().state == plat::SendState::Off && shows(tr(Str::Books)),
          "a forgotten Wi-Fi list turns off after 10 minutes");
    tap_text(tr(Str::Transfer));
    run(300);
    tap_text("Wi-Fi");
    run(300);
    plat::wifi_send_join("TP-Link_4F2A", "wrongpass1");
    run(300);
    check(shows("EN") && plat::wifi_send_poll().state == plat::SendState::Listed, "the password keyboard is open");
    run(601000);
    check(plat::wifi_send_poll().state == plat::SendState::Off && shows(tr(Str::Books)),
          "a Wi-Fi list under the password keyboard turns off after 10 minutes");
    tap_text(tr(Str::Transfer));
    run(300);
    tap_text("USB");
    run(300);
    tap_text(tr(Str::UsbOn));
    run(601000);
    check(plat::usb_drive_state() == plat::UsbDrive::Off && shows(tr(Str::Books)),
          "a USB drive no computer opened turns off after 10 minutes");
    tap_text(tr(Str::Transfer));
    run(300);
    plat::wifi_forget("TP-Link_4F2A");
    tap_text(tr(Str::TabFromApp));
    run(300);
    shot("vi_transfer_app");
    tap_text(tr(Str::Ap));
    run(300);
    check(shows("Wi-Fi: esp_reader-1C29") || shows(tr(Str::TransferStarting)), "the access point comes back on its tab");
    shot("vi_transfer_back");
    home_key();
    shot_on_sleep("vi_standby");
    sim::key(plat::Key::Power, plat::KeyType::Short);
    run();
    run(1000);
    jump();
    ui::defer([] {
        lv_obj_t *root = lv_obj_get_child(lv_screen_active(), 0);
        lv_obj_clean(root);
        screens::build_standby(root);
    });
    run();
    audit::screen("vi_standby");
    ui::redraw();
    run();
    sim::card(false);
    jump();
    run(1500);
    tap_text(tr(Str::Books));
    shot("vi_no_card");
    variant("vi_library_before", "vi_no_card", "Khi không có thẻ nhớ");
    sim::card(true);
    {
        // Groups 2-4: system pages, applications and the pages that are not built yet.
        using ui::Str;
        using ui::tr;
        auto open = [](std::unique_ptr<ui::Screen> (*make)()) {
            home_key();
            jump();
            ui::push(make());
            run(1500);
        };
        home_key();
        run(1500);
        shot("vi_g_home");
        link_key("SWIPE DOWN", "swipe", "vi_g_home", "vi_g_quick");
        link_text(tr(Str::Books), "vi_library_before");
        link_text(tr(Str::Tasks), "vi_g_tasks");
        link_text(tr(Str::SettingsT), "vi_settings");
        link_text(tr(Str::Transfer), "vi_transfer");
        link_text(tr(Str::AskAI), "vi_g_assistant");
        link_text(tr(Str::Wallpapers), "vi_g_wallpapers");
        jump();
        screens::quick_panel();
        run(300);
        shot("vi_g_quick");
        tap_text(tr(Str::Close));
        open(screens::make_wifi);
        shot("vi_g_wifi");
        link_back("vi_g_settings_connect");
        tap_text("Quan ca phe Ben Song - tang hai");
        tap_text("\xef\x81\xa2"); // shift
        tap_text("P");
        shot("vi_g_keyboard_password");
        tap_text("123");
        tap_text("1");
        tap_text("2");
        shot("vi_g_keyboard_digits");
        tap_text("#+=");
        tap_text("#");
        shot("vi_g_keyboard_symbols");
        tap_text("ABC");
        tap(595, plat::SCREEN_H - 60); // return key: only 4 characters, so nothing happens
        check(plat::wifi_saved().empty(), "a Wi-Fi password shorter than 8 is not taken");
        hold_text("\xef\x81\xa2"); // long press shift: caps lock
        for (const char *c : {"A", "B", "C", "D"}) {
            tap_text(c);
        }
        shot("vi_g_keyboard_caps_ready");
        tap(595, plat::SCREEN_H - 60); // return key
        run(1500);
        check(plat::wifi_saved().size() == 1, "a Wi-Fi network is saved");
        shot("vi_g_wifi_saved");
        tap_text("FPT Telecom"); // an open network: saved at once, no keyboard
        run(300);
        check(plat::wifi_saved().size() == 2 && shows(tr(Str::NearbyNetworks)),
              "an open Wi-Fi network is saved without asking for a password");
        plat::wifi_forget("FPT Telecom");
        open(screens::make_power);
        shot("vi_g_power");
        link_back("vi_g_settings_system");
        tap_text("1.5A");
        check(plat::charge_current_ma() == 1500, "the charge current choice is applied");
        tap_text(tr(Str::Off3Hours));
        check(ui::settings().off_min == 180, "the auto power off choice is saved");
        shot("vi_g_power_choices");
        tap_text("1A");
        tap_text(tr(Str::Off30Min));
        open(screens::make_tasks);
        shot("vi_g_tasks");
        tap_text(tr(Str::AddTask));
        for (const char *c : {"v", "i", "e", "e", "j", "t"}) {
            tap_text(c);
        }
        shot("vi_g_keyboard");
        tap(595, plat::SCREEN_H - 60); // return key
        run(500);
        {
            const auto tasks = screens::load_tasks();
            check(tasks.size() == 4 && tasks.back().text == "việt", "a task typed with Telex is saved");
        }
        tap_text("Mua pin dự phòng");
        {
            const auto tasks = screens::load_tasks();
            check(tasks.size() == 4 && tasks[2].done, "tapping a task marks it done");
        }
        shot("vi_g_tasks_after");
        open(screens::make_wallpapers);
        run(300); // the thumbnails are decoded right after the first drawing
        shot("vi_g_wallpapers");
        check(shows(tr(Str::DefaultPicture)) && shows("nui") && shows("song") && !shows("..."),
              "wallpapers: Default first, then each picture with its name, thumbnails decoded");
        check(std::filesystem::exists(sim::card_dir + "/esp_reader/cache") &&
              !std::filesystem::is_empty(sim::card_dir + "/esp_reader/cache"), "thumbnails are kept in the card cache");
        {
            // A picture changed on the card: decoded again, and its old cached copy removed (not one more file).
            const auto count = [] {
                int n = 0;
                for (const auto &e : std::filesystem::directory_iterator(sim::card_dir + "/esp_reader/cache")) {
                    n += e.is_regular_file() ? 1 : 0;
                }
                return n;
            };
            const int before = count();
            std::FILE *f = std::fopen((sim::card_dir + "/wallpaper/song.png").c_str(), "ab");
            std::fputc(0, f); // a different size: a new version
            std::fclose(f);
            ui::redraw();
            run(1000);
            check(count() == before && !shows("..."), "a changed picture replaces its cached copy");
        }
        tap(341, 320); // the second cell: nui.png
        shot("vi_g_wallpaper_preview");
        check(shows("nui") && shows(tr(Str::StandbyScreen)) && shows(tr(Str::PowerOffScreen)) &&
              shows(tr(Str::DeleteWallpaper)), "the preview names the picture and offers standby, power-off, delete");
        link_text(tr(Str::StandbyScreen), "vi_g_standby_picture");
        tap_text(tr(Str::StandbyScreen));
        check(screens::standby_picture().find("nui.png") != std::string::npos, "a standby picture is chosen");
        tap_text(tr(Str::PowerOffScreen));
        check(screens::power_off_picture().find("nui.png") != std::string::npos, "a power-off picture is chosen");
        shot("vi_g_wallpaper_preview_used");
        tap_text("<");
        shot("vi_g_wallpapers_used");
        check(shows(tr(Str::ChipBoth)), "the grid tags the pictures in use");
        jump();
        ui::defer([] {
            lv_obj_t *root = lv_obj_get_child(lv_screen_active(), 0);
            lv_obj_clean(root);
            check(screens::build_power_off(root), "the power-off page shows the chosen picture");
        });
        run();
        shot("vi_g_power_off_picture");
        ui::redraw();
        run();
        tap(130, 320); // Default
        shot("vi_g_wallpaper_default");
        check(!shows(tr(Str::DeleteWallpaper)), "Default cannot be deleted");
        tap_text(tr(Str::PowerOffScreen));
        check(screens::power_off_picture().empty() && !screens::standby_picture().empty(),
              "Default brings back the built-in power-off page, standby keeps its picture");
        tap_text("<");
        {
            // Twelve more pictures: nine a page, the arrows and Next turn; one is deleted from its preview.
            const std::string dir = sim::card_dir + "/wallpaper/";
            for (int i = 1; i <= 12; ++i) {
                char name[32];
                std::snprintf(name, sizeof(name), "z%02d.png", i);
                std::filesystem::copy_file(dir + "song.png", dir + name);
            }
            ui::redraw();
            run(300);
            check(shows("1 / 2"), "15 entries make two pages");
            tap_text(">");
            run(300);
            check(shows("2 / 2") && shows("z12"), "the arrow reaches the last page");
            key(plat::Key::Prev);
            run(300);
            check(shows("1 / 2"), "Prev turns back a page");
            key(plat::Key::Next);
            run(300);
            shot("vi_g_wallpapers_page2");
            tap_text("z12");
            tap_text(tr(Str::DeleteWallpaper));
            check(ui::dialog_open(), "deleting asks first");
            tap_text(tr(Str::Delete));
            run(300);
            check(!std::filesystem::exists(dir + "z12.png") && !shows("z12"), "the picture is deleted");
            for (int i = 1; i <= 11; ++i) {
                char name[32];
                std::snprintf(name, sizeof(name), "z%02d.png", i);
                std::filesystem::remove(dir + name);
            }
        }
        home_key();
        jump();
        ui::defer([] {
            lv_obj_t *root = lv_obj_get_child(lv_screen_active(), 0);
            lv_obj_clean(root);
            screens::build_standby(root);
        });
        run();
        shot("vi_g_standby_picture");
        variant("vi_standby", "vi_g_standby_picture", "Có ảnh màn chờ");
        plat::pref_set("wallpaper", "");
        plat::pref_set("wallpaper_off", "");
        jump();
        ui::defer([] {
            lv_obj_t *root = lv_obj_get_child(lv_screen_active(), 0);
            lv_obj_clean(root);
            screens::build_standby(root);
        });
        run();
        shot("vi_g_standby_tasks");
        variant("vi_standby", "vi_g_standby_tasks", "Danh sách việc");
        ui::redraw();
        open(screens::make_app_store);
        shot("vi_g_apps");
        tap_text(tr(Str::Online));
        shot("vi_g_apps_online");
        {
            // Ask AI: the session starts on opening (Bluetooth volume) and stops on leaving; texts as a chat.
            using plat::AiNotice;
            using plat::AiRole;
            using plat::AiState;
            const auto state = [] { return plat::ai_poll().state; };
            const int mic_x = plat::SCREEN_W / 2, mic_y = plat::SCREEN_H - 310 + 22 + 75; // the round button
            int starts = sim::ai_starts, stops = sim::ai_stops;
            home_key();
            jump();
            ui::push(screens::make_assistant());
            run(300);
            check(sim::ai_starts == starts + 1 && sim::ai_vol == settings.volume,
                  "Ask AI starts a session with the Bluetooth page volume");
            check(shows(tr(Str::AiJoining)) && shows(tr(Str::AiWait)), "Ask AI: joining Wi-Fi, the button waits");
            shot("vi_g_assistant_connecting");
            run(3500);
            check(state() == AiState::Idle && shows(tr(Str::AiTapHint)) && shows(tr(Str::AiTapToTalk)),
                  "Ask AI linked: the hint and Tap to talk");
            shot("vi_g_assistant");
            link_back("vi_g_home");
            {
                const int sleeps = sim::sleeps;
                key(plat::Key::Power);
                check(sim::sleeps == sleeps && shows(tr(Str::StandbyHeld)), "no standby while the session runs");
                ui::toast_close();
                run();
            }
            const int buttons = sim::ai_buttons;
            sim::ai_mic = 40;
            tap(mic_x, mic_y, "micro");
            run(800);
            check(sim::ai_buttons == buttons + 1 && state() == AiState::Listening && shows(tr(Str::AiListening)),
                  "the microphone button opens a conversation: listening");
            {
                const int commits = sim::commits;
                sim::ai_mic = 90;
                run(600);
                check(sim::commits > commits && shows(tr(Str::AiListening)), "the level bar follows the microphone");
            }
            shot("vi_g_assistant_listening");
            sim::ai_say(AiRole::User, "Hôm nay trời Sài Gòn thế nào?");
            sim::ai_set(AiState::Thinking);
            run(300);
            check(shows("Hôm nay trời Sài Gòn thế nào?") && shows(tr(Str::AiThinking)),
                  "what the server heard shows, then Thinking");
            shot("vi_g_assistant_thinking");
            sim::ai_set(AiState::Speaking);
            sim::ai_say(AiRole::Assistant, "Hôm nay Sài Gòn nắng, khoảng 33 độ.");
            sim::ai_say(AiRole::Assistant, "Chiều tối có thể có mưa rào, bạn nhớ mang áo mưa nhé.");
            run(300);
            check(shows("Hôm nay Sài Gòn nắng, khoảng 33 độ. Chiều tối có thể có mưa rào, bạn nhớ mang áo mưa nhé.") &&
                  shows(tr(Str::AiSpeaking)), "answer sentences join one bubble while answering");
            shot("vi_g_assistant_speaking");
            tap(mic_x, mic_y, "micro");
            check(state() == AiState::Listening, "the button cuts the answer and listens again");
            tap(mic_x, mic_y, "micro");
            check(state() == AiState::Idle, "and ends the conversation");
            sim::ai_say(AiRole::User, "Kể cho mình nghe một câu chuyện cười ngắn");
            sim::ai_say(AiRole::Assistant, "Có anh chàng hỏi bạn: sao cậu đọc sách mà cứ cười mãi?");
            sim::ai_say(AiRole::Assistant, "Bạn đáp: vì đây là sách dạy nấu ăn, mà tớ đang nhịn đói!");
            sim::ai_say(AiRole::Notice, "", AiNotice::LinkLost);
            run(300);
            check(shows(tr(Str::AiLinkLost)) && shows("Kể cho mình nghe một câu chuyện cười ngắn"),
                  "notices are worded by the page, between the bubbles");
            shot("vi_g_assistant_chat");
            for (int i = 1; i <= 16; ++i) {
                sim::ai_say(AiRole::User, "Câu hỏi số " + std::to_string(i));
                sim::ai_say(AiRole::Assistant, "Câu trả lời số " + std::to_string(i) + ".");
            }
            run(300);
            check(shows("Câu trả lời số 16.") && shows(tr(Str::AiOlder)) && !shows(tr(Str::AiNewer)),
                  "a long chat shows the newest messages, older ones a page back");
            key(plat::Key::Prev);
            check(shows(tr(Str::AiNewer)) && !shows("Câu trả lời số 16."), "PREV shows earlier messages");
            shot("vi_g_assistant_older");
            for (int i = 0; i < 20 && shows(tr(Str::AiOlder)); ++i) {
                tap_text(tr(Str::AiOlder));
            }
            // 5 + 32 messages sent, 30 kept: from "Câu hỏi số 2".
            check(shows("Câu hỏi số 2") && !shows("Câu trả lời số 1.") && !shows(tr(Str::AiOlder)),
                  "at most 30 messages are kept");
            for (int i = 0; i < 20 && shows(tr(Str::AiNewer)); ++i) {
                key(plat::Key::Next);
            }
            check(shows("Câu trả lời số 16.") && !shows(tr(Str::AiNewer)), "NEXT goes back to the newest");
            {
                const int volume = settings.volume;
                key(plat::Key::VolUp);
                check(settings.volume == std::min(100, volume + 10) && sim::ai_vol == settings.volume &&
                      plat::pref_get("bt_volume", "") == std::to_string(settings.volume),
                      "VOL+ raises the answer volume and saves it");
                key(plat::Key::VolDown);
                check(settings.volume == volume && sim::ai_vol == volume, "VOL- lowers it");
                ui::toast_close();
            }
            home_key();
            check(sim::ai_stops == stops + 1 && state() == AiState::Off, "leaving Ask AI ends the session");
            // A new device: the activation code, then it goes on by itself once added.
            sim::ai_code = "428913";
            jump();
            ui::push(screens::make_assistant());
            run(3500);
            check(state() == AiState::Activate && shows("428913") && shows(tr(Str::AiActivateBody)),
                  "activation: the 6-digit code and where to enter it");
            shot("vi_g_assistant_activate");
            sim::ai_code.clear();
            run(11500);
            check(state() == AiState::Idle && shows(tr(Str::AiTapHint)), "added on xiaozhi.me: the chat comes by itself");
            sim::ai_say(AiRole::Notice, "", AiNotice::NotLocalMode);
            run(300);
            check(shows(tr(Str::AiNotLocalMode)), "the Bluetooth chip mode notice");
            home_key();
            // Failures: why, Try again, Wi-Fi settings when no network could be joined.
            sim::ai_fail = plat::AiError::NoNetwork;
            jump();
            ui::push(screens::make_assistant());
            run(500);
            check(shows(tr(Str::AiNoNetwork)) && shows(tr(Str::Retry)) && shows(tr(Str::AiWifiSettings)),
                  "no Wi-Fi network: said, with Try again and Wi-Fi settings");
            shot("vi_g_assistant_failed");
            {
                const int sleeps = sim::sleeps;
                ui::toast_close();
                starts = sim::ai_starts;
                stops = sim::ai_stops;
                sim::ai_fail = plat::AiError::RadioBusy;
                tap_text(tr(Str::Retry));
                run(300);
                check(sim::ai_stops == stops + 1 && sim::ai_starts == starts + 1 && shows(tr(Str::AiRadioBusy)),
                      "Try again stops and starts the session (radio busy now)");
                shot("vi_g_assistant_busy");
                check(sim::sleeps == sleeps, "no standby taken by the test");
            }
            sim::ai_fail = plat::AiError::NoServer;
            tap_text(tr(Str::Retry));
            run(300);
            check(shows(tr(Str::AiNoServer)), "server not reachable: said");
            sim::ai_fail = plat::AiError::NoNetwork;
            tap_text(tr(Str::Retry));
            run(300);
            tap_text(tr(Str::AiWifiSettings));
            run(500);
            check(state() == AiState::Off && !shows(tr(Str::AiNoNetwork)), "Wi-Fi settings: the session stops for the scan");
            sim::ai_fail = plat::AiError::None;
            key(plat::Key::Home); // back
            run(3500);
            check(state() == AiState::Idle && shows(tr(Str::AiTapToTalk)), "back from Wi-Fi settings: it starts again");
            home_key();
        }
        open(screens::make_bluetooth);
        check(plat::bt_poll().action == plat::BtAction::Info, "Bluetooth reads the chip name and version on opening");
        run(2000);
        shot("vi_g_bluetooth");
        check(shows("BH1098_cloud_z") && shows("V1.00") && shows(tr(Str::BtModeKeyboard)),
              "Bluetooth shows the chip name, version and the four modes");
        {
            // Volume: + and VOL- step by 10, kept, each step beeps at the new volume (mode 1 here).
            const int beeps = sim::beeps;
            check(shows(tr(Str::BtVolume)) && shows("60"), "the volume row shows 60 at first");
            tap_text("+");
            check(sim::beeps == beeps + 1 && sim::beep_volume == 70 && plat::pref_get("bt_volume", "") == "70" &&
                  shows("70"), "+ raises the volume by 10 and beeps at 70");
            key(plat::Key::VolDown);
            check(sim::beeps == beeps + 2 && sim::beep_volume == 60 && shows("60"),
                  "VOL- on the Bluetooth page lowers it and beeps");
            for (int i = 0; i < 8; ++i) {
                key(plat::Key::VolDown);
            }
            check(plat::pref_get("bt_volume", "") == "0", "the volume stops at 0");
            for (int i = 0; i < 6; ++i) {
                key(plat::Key::VolUp);
            }
            check(plat::pref_get("bt_volume", "") == "60", "and goes back up with VOL+");
            // Mute: the button, the status bar speaker, hold VOL- / VOL+ as the stock.
            const char *const speaker = "\xef\x80\xa8", *const crossed = "\xef\x9a\xa9";
            int n = sim::beeps;
            tap_text(speaker);
            check(settings.mute && settings.volume == 60 && shows(crossed) && sim::beeps == n,
                  "the mute button mutes without a beep, keeps the volume, the status bar shows a crossed speaker");
            shot("vi_g_bluetooth_muted");
            home_key();
            check(shows(crossed), "the crossed speaker is on every screen's status bar");
            open(screens::make_bluetooth);
            run(2000);
            tap(336, 454); // the mute button (the same crossed speaker is on the status bar)
            check(!settings.mute && sim::beeps == n + 1 && sim::beep_volume == 60,
                  "tapping it again unmutes and beeps at the kept volume");
            key(plat::Key::VolDown, plat::KeyType::Long);
            check(settings.mute && shows(tr(Str::BtMuted)), "holding VOL- mutes and says so");
            key(plat::Key::VolUp);
            check(!settings.mute && settings.volume == 70, "a VOL step unmutes");
            n = sim::beeps;
            key(plat::Key::VolUp, plat::KeyType::Long);
            check(settings.volume == 100 && !settings.mute && sim::beeps == n + 1 && shows(tr(Str::BtMaxVolume)),
                  "holding VOL+ goes to the maximum and beeps");
            for (int i = 0; i < 4; ++i) {
                key(plat::Key::VolDown);
            }
            check(settings.volume == 60, "back to 60");
        }
        tap_text(tr(Str::BtModeSend));
        check(shows(tr(Str::BtSwitching)), "a mode switch says it is running");
        run(2000);
        check(plat::bt_poll().mode == plat::BtMode::Send && shows(tr(Str::BtDescSend)),
              "mode 2 is set, with its description");
        shot("vi_g_bluetooth_send");
        tap_text(tr(Str::BtAudioDevices));
        shot("vi_g_bt_devices_empty");
        check(shows(tr(Str::BtScanHint)), "audio devices: a hint before the first scan");
        tap_text(tr(Str::BtMusic));
        check(shows(tr(Str::BtNeedConnect)), "Music asks for a connected device first");
        tap_text(tr(Str::BtScan));
        check(shows(tr(Str::BtScanning)), "the scan says it is running");
        tap_text(tr(Str::BtScanning));
        check(shows(tr(Str::BtBusy)), "a tap while the chip is busy says so");
        run(11000);
        check(shows("JBL Go 3") && shows("BH1098_claw4") && shows("A1B2C3D4E5F6"),
              "the devices found are listed, by address when they have no name");
        tap_text("A1B2C3D4E5F6");
        run(2000);
        {
            char text[200];
            std::snprintf(text, sizeof(text), tr(Str::BtConnectFailed), "A1B2C3D4E5F6");
            check(shows(text), "a failed connect is reported");
        }
        tap_text("JBL Go 3");
        {
            char text[200];
            std::snprintf(text, sizeof(text), tr(Str::BtConnecting), "JBL Go 3");
            check(shows(text), "connecting says to which device");
        }
        run(2000);
        shot("vi_g_bt_devices_connected");
        check(shows(tr(Str::BtConnectedTag)) && plat::pref_get("bt_addr", "") == "F44EFD123456" &&
              plat::pref_get("bt_name", "") == "JBL Go 3", "connected: tagged, and the device is kept");
        {
            const int before = sim::sleeps;
            key(plat::Key::Power);
            run(500);
            check(sim::sleeps == before, "no standby while a device is connected on this page");
        }
        tap_text("A1B2C3D4E5F6");
        run(2000);
        check(plat::bt_poll().connected_addr == "F44EFD123456" && plat::pref_get("bt_addr", "") == "F44EFD123456",
              "a failed connect to another device keeps the connected one, tagged and kept");
        tap_text(tr(Str::BtMusic));
        run(2000);
        check(shows(tr(Str::BtMusicSet)), "Music link");
        tap_text(tr(Str::BtCall));
        run(2000);
        check(shows(tr(Str::BtCallSet)), "Call link");
        tap(48, 73); // back
        check(shows("JBL Go 3  >"), "the main page names the connected device");
        tap_text(tr(Str::BtRestart));
        run(2000);
        check(plat::bt_poll().connected && shows(tr(Str::BtRestarted)), "a restart connects the kept device again");
        tap_text(tr(Str::BtModeKeyboard));
        run(2000);
        shot("vi_g_bluetooth_keyboard");
        {
            char text[160];
            std::snprintf(text, sizeof(text), tr(Str::BtNotSupported), "V1.00");
            check(shows(text) && plat::bt_poll().mode == plat::BtMode::Send,
                  "mode 5 on a V1.00 chip: reported, the chip keeps its mode");
        }
        tap_text(tr(Str::BtRestart));
        check(shows(tr(Str::BtRestarting)), "restart says it is running");
        run(2000);
        check(shows(tr(Str::BtRestarted)), "restart ends");
        tap_text(tr(Str::BtModeLocal));
        run(2000);
        check(plat::bt_poll().mode == plat::BtMode::Local, "back to mode 1");
        {
            // Mode 3: the hint names the device to look for; no standby anywhere; 10 min untouched -> mode 1.
            tap_text(tr(Str::BtModeReceive));
            run(2000);
            char hint[200];
            std::snprintf(hint, sizeof(hint), tr(Str::BtReceiveHint), "BH1098_cloud_z");
            check(plat::bt_poll().mode == plat::BtMode::Receive &&
                  shows(std::string(tr(Str::BtDescReceive)) + " " + hint), "mode 3 names the device for the phone");
            shot("vi_g_bluetooth_receive");
            {
                const int beeps = sim::beeps;
                key(plat::Key::VolUp);
                check(sim::beeps == beeps && plat::pref_get("bt_volume", "") == "70",
                      "mode 3: the volume changes without a beep (no audio path from the ESP)");
                key(plat::Key::VolDown);
            }
            home_key();
            const int before = sim::sleeps;
            key(plat::Key::Power);
            check(shows(tr(Str::StandbyHeldReceive)), "POWER in mode 3 says why there is no standby");
            run(500);
            check(sim::sleeps == before, "mode 3 keeps the device out of standby, on any screen");
            // A phone playing: the chip sends song / lyrics lines; untouched for 20 minutes, mode 3 stays.
            for (int i = 0; i < 20; ++i) {
                sim::bt_line();
                run(60 * 1000);
            }
            check(plat::bt_poll().mode == plat::BtMode::Receive, "mode 3 stays while a phone plays (chip lines)");
            // The last line came a minute before the loop ended: a 28-minute track later, still mode 3; then it goes.
            run(28 * 60 * 1000);
            check(plat::bt_poll().mode == plat::BtMode::Receive,
                  "mode 3 stays for 30 minutes after the last chip line (a long track)");
            const int sleeps = sim::sleeps, offs = sim::power_offs;
            bool said = false;
            for (int i = 0; i < 180 && !said && sim::sleeps == sleeps && sim::power_offs == offs; ++i) {
                run(1000);
                said = shows(tr(Str::BtReceiveOff));
            }
            // The notice comes once the chip confirms mode 1; idle that long, standby or the idle power off (standby
            // Never) may follow at once.
            check(said || sim::sleeps > sleeps || sim::power_offs > offs,
                  "30 minutes quiet and 10 untouched: mode 3 goes off (said, asleep or powered off)");
            run(2000);
            check(plat::bt_poll().mode == plat::BtMode::Local, "and mode 1 is set");
            open(screens::make_bluetooth);
            run(2000);
        }
        link_back("vi_g_settings_connect");
        open(screens::make_pager);
        shot("vi_g_pager");
        link_back("vi_g_settings_connect");
        open(screens::make_cloud);
        shot("vi_g_cloud");
        link_back("vi_g_settings_connect");
        open(screens::make_update);
        shot("vi_g_update");
        check(shows(tr(Str::UpdHowTo)) && shows(tr(Str::UpdRunning)), "update: how to, with no file on the card");
        {
            // Update from the card: an image found, confirmed, written with its progress, then a restart.
            const std::string dir = sim::card_dir + "/update";
            std::filesystem::create_directories(dir);
            const auto put = [&](const char *name, const char *text) {
                std::FILE *f = std::fopen((dir + "/" + name).c_str(), "wb");
                std::fputs(text, f);
                std::fclose(f);
            };
            put("old.bin", "other 9.9 Jan 01 2026");
            home_key();
            open(screens::make_update);
            {
                char text[200];
                std::snprintf(text, sizeof(text), tr(Str::UpdNotApp), "old.bin");
                check(shows(text), "a file of another project is refused, by name");
            }
            put("esp_reader.bin", "esp_reader 0.2.1 Dec 05 2026 10:00:00");
            home_key();
            open(screens::make_update);
            shot("vi_g_update_found");
            check(shows("0.2.1") && shows("Dec 05 2026 10:00:00") && shows(tr(Str::UpdInstall)),
                  "an image on the card: its version, build time and the Update button");
            tap_text(tr(Str::UpdInstall));
            check(ui::dialog_open() && shows(tr(Str::UpdAsk)), "Update asks first");
            shot("vi_g_update_ask");
            tap_text(tr(Str::UpdInstall)); // the dialog's button (the top layer is searched first)
            run(1500);
            shot("vi_g_update_writing");
            check(plat::update_poll().state == plat::UpdateState::Writing && !ui::dialog_open(),
                  "the write runs with its progress");
            key(plat::Key::Home);
            check(shows(tr(Str::SoftwareUpdate)), "Home does not leave the page while writing");
            check(!shows("<"), "no back arrow while writing");
            key(plat::Key::Home, plat::KeyType::Long);
            check(shows(tr(Str::SoftwareUpdate)), "Home held does not leave the page while writing");
            tap(48, 73); // where the arrow is on other pages
            check(shows(tr(Str::SoftwareUpdate)), "a tap where the arrow was does not leave either");
            // The restart comes 1-2 s after the end, by the once-a-second tick: catch the Done page first.
            for (int i = 0; i < 30 && !shows(tr(Str::UpdDone)); ++i) {
                run(100);
            }
            check(shows(tr(Str::UpdDone)), "done, then restarting");
            const int restarts = sim::restarts;
            run(3000);
            check(sim::restarts == restarts + 1, "the device restarts into the new app");
            put("esp_reader.bin", "same 0.2.0 Dec 05 2026");
            std::filesystem::remove(dir + "/old.bin");
            home_key();
            open(screens::make_update);
            check(shows(tr(Str::UpdSame)) && !shows(tr(Str::UpdInstall)), "the running version is not offered again");
            std::filesystem::remove_all(dir);
            home_key();
            open(screens::make_update);
            // Online: asked for with the button; no network, the latest already, then a newer release downloaded.
            check(shows(tr(Str::UpdOnline)) && shows(tr(Str::UpdOnlineCheck)), "update: the online check is offered");
            tap_text(tr(Str::UpdOnlineCheck));
            check(shows(tr(Str::UpdOnlineChecking)), "the online check runs");
            run(1500);
            check(shows(tr(Str::UpdOnlineNoNet)) && shows(tr(Str::UpdOnlineCheck)), "no network: said, and Check again");
            shot("vi_g_update_online_nonet");
            sim::online_release = "0.2.0";
            tap_text(tr(Str::UpdOnlineCheck));
            run(1500);
            check(!shows(tr(Str::UpdOnlineInstall)), "the running version is not offered online either");
            shot("vi_g_update_online_latest");
            sim::online_release = "v0.3.0";
            tap_text(tr(Str::UpdOnlineCheck));
            run(1500);
            check(shows("v0.3.0") && shows("4.5 MB") && shows(tr(Str::UpdOnlineInstall)),
                  "a newer release: its version, size and the download button");
            shot("vi_g_update_online_found");
            tap_text(tr(Str::UpdOnlineInstall));
            check(ui::dialog_open() && shows(tr(Str::UpdAsk)), "the download asks first");
            tap_text(tr(Str::UpdInstall));
            run(1500);
            check(plat::update_poll().state == plat::UpdateState::Writing && shows(tr(Str::UpdOnline)) &&
                  !shows(tr(Str::UpdOnCard)), "the download runs with its progress, under the Online title");
            shot("vi_g_update_online_writing");
            const int before = sim::restarts;
            run(6000);
            check(sim::restarts == before + 1, "the device restarts after the download");
            sim::online_release.clear();
            home_key();
            open(screens::make_update);
        }
        link_back("vi_g_settings_system");
        open(screens::make_log);
        shot("vi_g_log");
        link_back("vi_g_settings_system");
        tap_text(tr(Str::ClearLogs));
        check(shows(tr(Str::LogsCleared)), "clearing the log reports it");
        open(screens::make_about);
        shot("vi_g_about");
        link_back("vi_g_settings_system");
        link_text(tr(Str::CheckForUpdate), "vi_g_update");
        home_key();
        open(screens::make_settings);
        shot("vi_g_settings_display");
        link_text(tr(Str::Language), "vi_g_language");
        tap_text(tr(Str::TabConnect));
        shot("vi_g_settings_connect");
        for (const auto &[label, to] : std::initializer_list<std::pair<const char *, const char *>>{
                 {"Wi-Fi", "vi_g_wifi"}, {"Bluetooth", "vi_g_bluetooth"}, {"Bộ lật trang", "vi_g_pager"},
                 {"Đồng bộ", "vi_g_cloud"}}) {
            link_text(label, to);
        }
        tap_text(tr(Str::TabDevice));
        shot("vi_g_settings_system");
        for (const auto &[label, to] : std::initializer_list<std::pair<const char *, const char *>>{
                 {"Pin và sạc", "vi_g_power"}, {"Ngày giờ", "vi_datetime"}, {"Cập nhật", "vi_g_update"},
                 {"Nhật ký", "vi_g_log"}, {"Giới thiệu", "vi_g_about"}, {"Tắt máy", "vi_poweroff_dialog"}}) {
            link_text(label, to);
        }
        tap_text(tr(Str::TabDisplay));
        tap_text(tr(Str::Language));
        shot("vi_g_language");
        check(shows("Tiếng Việt") && shows("English"), "the language page lists both languages");
        link_back("vi_g_settings_display");
        home_key();

        // The same pages in English, for the layout checks (long English words) and the review.
        settings.lang = ui::Lang::En;
        const struct {
            const char *name;
            std::unique_ptr<ui::Screen> (*make)();
        } pages[] = {{"library", screens::make_library}, {"transfer", screens::make_transfer},
                     {"tasks", screens::make_tasks}, {"wallpapers", screens::make_wallpapers},
                     {"apps", screens::make_app_store}, {"assistant", screens::make_assistant},
                     {"bluetooth", screens::make_bluetooth}, {"pager", screens::make_pager},
                     {"cloud", screens::make_cloud}, {"update", screens::make_update}, {"wifi", screens::make_wifi},
                     {"power", screens::make_power}, {"log", screens::make_log}, {"about", screens::make_about}};
        for (const auto &page : pages) {
            open(page.make);
            shot((std::string("en_g_") + page.name).c_str());
        }
        {
            // Ask AI in English: chat, activation, failure (layout of the longer texts).
            using plat::AiRole;
            home_key();
            jump();
            ui::push(screens::make_assistant());
            run(3500);
            sim::ai_say(plat::AiRole::User, "What is the weather like in Saigon today?");
            sim::ai_say(plat::AiRole::Assistant, "It is sunny in Saigon today, around 33 degrees.");
            sim::ai_say(plat::AiRole::Assistant, "There may be showers this evening, so take a raincoat.");
            sim::ai_say(plat::AiRole::Notice, "", plat::AiNotice::NoAudio);
            sim::ai_mic = 60;
            sim::ai_set(plat::AiState::Listening);
            run(300);
            shot("en_g_assistant_chat");
            home_key();
            sim::ai_code = "428913";
            jump();
            ui::push(screens::make_assistant());
            run(3500);
            shot("en_g_assistant_activate");
            sim::ai_code.clear();
            home_key();
            sim::ai_fail = plat::AiError::NoNetwork;
            jump();
            ui::push(screens::make_assistant());
            run(500);
            shot("en_g_assistant_failed");
            sim::ai_fail = plat::AiError::None;
        }
        home_key();
        run(1500);
        shot("en_g_home");
        jump();
        screens::quick_panel();
        run(300);
        shot("en_g_quick");
        tap_text("Close");
        open(screens::make_settings);
        static const char *const tabs[] = {"Display", "Reading", "Light", "Connect", "Device"};
        for (const char *tab : tabs) {
            tap_text(tab);
            shot((std::string("en_g_settings_") + tab).c_str());
        }
        tap_text("Battery and charging");
        shot("en_g_power_page");
        home_key();
        jump();
        ui::push(screens::make_reader(sim::card_dir + "/books/Sach epub.epub"));
        run(1500);
        tap(342, 600);
        shot("en_g_reader_menu");
        tap_text(tr(Str::TabFont));
        shot("en_g_reader_font");
        home_key();
        settings.lang = ui::Lang::Vi;
    }
    std::printf("layout problems=%d\n", audit::problems());

    std::printf("commits=%d screen_changes=%d failed=%d\n", sim::commits, sim::screen_changes, s_failed);
    return s_failed == 0 ? 0 : 1;
}
