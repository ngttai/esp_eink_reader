// Wallpapers: pictures of the card for the standby and power-off pages, after the stock wallpaper screen
// (wallpaper_screen/): a 3 x 3 grid of thumbnails with the file name, a preview page that sets the picture for
// standby or power-off and deletes it. The first cell, "Default", goes back to the built-in pages. Pictures are decoded once and kept in gray in <card>/esp_reader/cache
// (the stock keeps thumbnails too), so pages open and the device goes to standby without decoding again.
// Not ported: reading background, transparent mode, rotate/mirror, multi-select delete.
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <memory>
#include <set>
#include <strings.h>
#include <sys/stat.h>

#include "ui/image.hpp"
#include "screens/extra.hpp"
#include "ui/icons.h"

namespace screens {
namespace {

using ui::Str;

constexpr int W = plat::SCREEN_W;
constexpr int H = plat::SCREEN_H;
constexpr int M = ui::MARGIN;
constexpr const char *STANDBY_KEY = "wallpaper";
constexpr const char *POWER_OFF_KEY = "wallpaper_off";

bool is_picture(const char *name)
{
    const char *dot = std::strrchr(name, '.');
    return name[0] != '.' && dot != nullptr &&
           (strcasecmp(dot, ".png") == 0 || strcasecmp(dot, ".jpg") == 0 || strcasecmp(dot, ".jpeg") == 0);
}

std::vector<std::string> pictures_in(const std::string &folder)
{
    std::vector<std::string> out;
    if (DIR *dir = opendir(folder.c_str())) {
        while (dirent *e = readdir(dir)) {
            if (is_picture(e->d_name) && out.size() < 200) {
                out.push_back(folder + "/" + e->d_name);
            }
        }
        closedir(dir);
    }
    std::sort(out.begin(), out.end());
    return out;
}

// <card>/wallpaper first, then the stock folder.
std::vector<std::string> wallpaper_files()
{
    if (!plat::sd_mounted()) {
        return {};
    }
    std::vector<std::string> out = pictures_in(plat::sd_root() + "/wallpaper");
    const auto stock = pictures_in(plat::sd_root() + "/metalio/e-ink/wallpaper");
    out.insert(out.end(), stock.begin(), stock.end());
    return out;
}

// --- gray cache -------------------------------------------------------------------------------------------------

uint32_t fnv(const std::string &text, uint32_t h = 2166136261u)
{
    for (const char c : text) {
        h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
    }
    return h;
}

std::string cache_dir() { return plat::sd_root() + "/esp_reader/cache"; }

// "<path>_<fit>_<version>.g8" (hashes): the fit is the size asked for (a thumbnail, the full screen), the version
// the file size and time, so a changed file is decoded again. "<path>_<fit>_" finds the older versions of a copy to
// remove, "<path>_" every copy of a deleted picture.
std::string cache_prefix(const std::string &path, int max_w, int max_h, bool enlarge)
{
    char name[24];
    const std::string fit = std::to_string(max_w) + "x" + std::to_string(max_h) + (enlarge ? "+" : "");
    std::snprintf(name, sizeof(name), "%08x_%08x_", static_cast<unsigned>(fnv(path)), static_cast<unsigned>(fnv(fit)));
    return name;
}

std::string cache_file(const std::string &path, int max_w, int max_h, bool enlarge)
{
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) {
        return {};
    }
    char version[16];
    std::snprintf(version, sizeof(version), "%08x.g8", static_cast<unsigned>(fnv(
                      std::to_string(st.st_size) + "|" + std::to_string(static_cast<long long>(st.st_mtime)))));
    return cache_dir() + "/" + cache_prefix(path, max_w, max_h, enlarge) + version;
}

// Removes the cached copies of a picture whose names start with `prefix`, except `keep` (a file name, may be empty).
// Names of the first cache format ("<path>_<hash>.g8", 20 characters) go with any prefix of the same picture.
void drop_cached(const std::string &path, const std::string &prefix, const std::string &keep)
{
    char mine[16];
    std::snprintf(mine, sizeof(mine), "%08x_", static_cast<unsigned>(fnv(path)));
    if (DIR *dir = opendir(cache_dir().c_str())) {
        std::vector<std::string> doomed;
        while (dirent *e = readdir(dir)) {
            const std::string name = e->d_name;
            const bool old_format = name.size() == 20 && name.compare(0, 9, mine) == 0;
            if ((old_format || name.compare(0, prefix.size(), prefix) == 0) && name != keep) {
                doomed.push_back(cache_dir() + "/" + name);
            }
        }
        closedir(dir);
        for (const auto &f : doomed) {
            std::remove(f.c_str());
        }
    }
}

bool read_cache(const std::string &file, std::vector<uint8_t> &pixels, int &w, int &h)
{
    FILE *f = std::fopen(file.c_str(), "rb");
    if (f == nullptr) {
        return false;
    }
    uint8_t head[6];
    bool ok = std::fread(head, 1, 6, f) == 6 && head[0] == 'G' && head[1] == '8';
    if (ok) {
        w = head[2] | (head[3] << 8);
        h = head[4] | (head[5] << 8);
        ok = w > 0 && h > 0 && w <= 4096 && h <= 4096;
    }
    if (ok) {
        pixels.resize(static_cast<size_t>(w) * h);
        ok = std::fread(pixels.data(), 1, pixels.size(), f) == pixels.size();
    }
    std::fclose(f);
    return ok;
}

void write_cache(const std::string &file, const std::vector<uint8_t> &pixels, int w, int h)
{
    mkdir((plat::sd_root() + "/esp_reader").c_str(), 0775);
    mkdir(cache_dir().c_str(), 0775);
    const std::string part = file + ".part";
    FILE *f = std::fopen(part.c_str(), "wb");
    if (f == nullptr) {
        return;
    }
    const uint8_t head[6] = {'G', '8', static_cast<uint8_t>(w), static_cast<uint8_t>(w >> 8), static_cast<uint8_t>(h),
                             static_cast<uint8_t>(h >> 8)
                            };
    const bool ok = std::fwrite(head, 1, 6, f) == 6 && std::fwrite(pixels.data(), 1, pixels.size(), f) == pixels.size();
    if (std::fclose(f) == 0 && ok) {
        std::rename(part.c_str(), file.c_str()); // never a half-written cache file
    } else {
        std::remove(part.c_str());
    }
}

// Bilinear enlargement to fit max_w x max_h, aspect kept.
images::Gray enlarge(const images::Gray &in, int max_w, int max_h)
{
    const double scale = std::min(static_cast<double>(max_w) / in.w, static_cast<double>(max_h) / in.h);
    if (scale <= 1.0) {
        return in;
    }
    images::Gray out;
    out.w = std::min(max_w, static_cast<int>(in.w * scale));
    out.h = std::min(max_h, static_cast<int>(in.h * scale));
    out.pixels.resize(static_cast<size_t>(out.w) * out.h);
    for (int y = 0; y < out.h; ++y) {
        const double sy = std::max(0.0, (y + 0.5) / scale - 0.5);
        const int y0 = std::min(static_cast<int>(sy), in.h - 1), y1 = std::min(y0 + 1, in.h - 1);
        const double fy = sy - y0;
        for (int x = 0; x < out.w; ++x) {
            const double sx = std::max(0.0, (x + 0.5) / scale - 0.5);
            const int x0 = std::min(static_cast<int>(sx), in.w - 1), x1 = std::min(x0 + 1, in.w - 1);
            const double fx = sx - x0;
            const auto at = [&](int px, int py) { return in.pixels[static_cast<size_t>(py) * in.w + px]; };
            const double top = at(x0, y0) * (1 - fx) + at(x1, y0) * fx;
            const double bottom = at(x0, y1) * (1 - fx) + at(x1, y1) * fx;
            out.pixels[static_cast<size_t>(y) * out.w + x] = static_cast<uint8_t>(top * (1 - fy) + bottom * fy + 0.5);
        }
    }
    return out;
}

bool cached(const std::string &path, int max_w, int max_h, bool grow)
{
    struct stat st {};
    const std::string file = cache_file(path, max_w, max_h, grow);
    return !file.empty() && stat(file.c_str(), &st) == 0;
}

// Removes every cached copy of a picture.
void drop_cache(const std::string &path)
{
    char prefix[16];
    std::snprintf(prefix, sizeof(prefix), "%08x_", static_cast<unsigned>(fnv(path)));
    drop_cached(path, prefix, std::string());
}

// --- pages ------------------------------------------------------------------------------------------------------

constexpr int THUMB_PAD = 8;

// Under a thumbnail: its name, then what it is used for (bold); both open the preview, as the picture does.
void caption(lv_obj_t *root, int x, int y, int cw, const std::string &name, bool bold, bool standby, bool power_off,
             const std::function<void()> &open)
{
    constexpr int LINE = 32;
    lv_obj_t *n = ui::label(root, name, ui::font(25, bold ? ui::Face::Bold : ui::Face::Sans));
    lv_label_set_long_mode(n, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(n, cw, LINE);
    lv_obj_set_style_text_align(n, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(n, x, y);
    ui::on_click(n, open);
    if (!standby && !power_off) {
        return;
    }
    const std::string uses = ui::tr(standby && power_off ? Str::ChipBoth : standby ? Str::StandbyScreen : Str::ChipPowerOff);
    lv_obj_t *u = ui::label(root, uses, ui::font(25, ui::Face::Bold));
    lv_label_set_long_mode(u, LV_LABEL_LONG_MODE_DOTS);
    lv_obj_set_size(u, cw, LINE);
    lv_obj_set_style_text_align(u, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_pos(u, x, y + LINE);
    ui::on_click(u, open);
}

std::string size_text(const std::string &path)
{
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) {
        return {};
    }
    char text[32];
    if (st.st_size >= 1024 * 1024) {
        std::snprintf(text, sizeof(text), "%.1f MB", st.st_size / (1024.0 * 1024.0));
    } else {
        std::snprintf(text, sizeof(text), "%ld KB", static_cast<long>((st.st_size + 1023) / 1024));
    }
    return text;
}

class Preview : public ui::Screen {
public:
    explicit Preview(std::string path) : path_(std::move(path)) {}

    void build(lv_obj_t *root) override
    {
        const bool builtin = path_.empty(); // "Default": the built-in standby and power-off pages
        const int top = ui::header(root, builtin ? ui::tr(Str::DefaultPicture) : file_title(path_));
        // Bottom up: delete, the two uses, their caption, the size line; the picture fills what is left.
        const int delete_y = H - 24 - 72, uses_y = delete_y - 24 - 76, caption_y = uses_y - 44;
        const int meta_y = caption_y - 48;
        const int pic_h = meta_y - 12 - (top + 12);
        int w = 0, h = 0;
        std::vector<uint8_t> pixels;
        if (builtin) {
            lv_obj_t *cat = ui::icon(root, &icon_standby_cat);
            lv_obj_align(cat, LV_ALIGN_TOP_MID, 0, top + 12 + pic_h / 2 - 100);
        } else if ((pixels = cached_picture(path_, W - 2 * M, pic_h, false, w, h)).empty()) {
            lv_obj_t *l = ui::label(root, ui::tr(Str::CannotShow), ui::font(30));
            lv_obj_align(l, LV_ALIGN_TOP_MID, 0, top + pic_h / 2);
        } else {
            lv_obj_t *img = ui::picture(root, std::move(pixels), w, h);
            lv_obj_set_pos(img, (W - w) / 2, top + 12 + (pic_h - h) / 2);
        }
        lv_obj_t *meta = ui::label(root, builtin ? std::string(ui::tr(Str::BuiltIn)) : size_text(path_), ui::font(25));
        lv_obj_align(meta, LV_ALIGN_TOP_MID, 0, meta_y);
        lv_obj_set_pos(ui::label(root, ui::tr(Str::UseFor), ui::font(25)), M, caption_y);
        const int half = (W - 2 * M - 16) / 2;
        const struct {
            Str name;
            const char *key;
        } uses[] = {{Str::StandbyScreen, STANDBY_KEY}, {Str::PowerOffScreen, POWER_OFF_KEY}};
        for (int i = 0; i < 2; ++i) {
            const char *key = uses[i].key;
            const bool on = plat::pref_get(key, "") == path_;
            lv_obj_t *b = ui::button(root, ui::tr(uses[i].name), [this, key, on] {
                if (on) {
                    if (path_.empty()) {
                        return; // already the default
                    }
                } else if (!path_.empty()) {
                    int fw = 0, fh = 0; // the full-screen copy now, so standby and power-off need no decoding
                    if (cached_picture(path_, W, H, true, fw, fh).empty()) {
                        ui::toast(ui::tr(Str::CannotShow));
                        return;
                    }
                }
                plat::pref_set(key, on ? std::string() : path_);
                ui::toast(ui::tr(Str::Saved));
                ui::redraw();
            }, on);
            lv_obj_set_size(b, half, 76);
            lv_obj_set_pos(b, M + i * (half + 16), uses_y);
        }
        if (builtin) {
            return; // nothing to delete
        }
        lv_obj_t *del = ui::button(root, ui::tr(Str::DeleteWallpaper), [this] {
            ui::dialog(ui::tr(Str::DeleteWallpaperAsk), ui::tr(Str::Delete), [this] { remove_picture(); },
                       ui::tr(Str::Cancel));
        });
        lv_obj_set_size(del, W - 2 * M, 72);
        lv_obj_set_pos(del, M, delete_y);
    }

private:
    void remove_picture()
    {
        if (std::remove(path_.c_str()) != 0) {
            ui::toast(ui::tr(Str::NoCard));
            return;
        }
        for (const char *key : {STANDBY_KEY, POWER_OFF_KEY}) {
            if (plat::pref_get(key, "") == path_) {
                plat::pref_set(key, "");
            }
        }
        drop_cache(path_);
        ui::pop();
        ui::defer([] { ui::toast(ui::tr(Str::Deleted)); }); // after the pop, which closes toasts
    }

    std::string path_;
};

class Wallpapers : public ui::Screen {
public:
    void build(lv_obj_t *root) override
    {
        const int top = ui::header(root, ui::tr(Str::Wallpapers));
        files_ = wallpaper_files();
        files_.insert(files_.begin(), std::string()); // "Default" first
        pages_ = (static_cast<int>(files_.size()) + PER_PAGE - 1) / PER_PAGE;
        page_ = LV_CLAMP(0, page_, pages_ - 1);
        const int cw = (W - 2 * M - 2 * GAP) / 3;
        const int row_h = (H - 104 - top - 12) / 3;
        const int cover_h = row_h - 2 * NAME_H - 12; // name and use lines below
        const std::string standby = standby_picture(), power_off = power_off_picture();
        bool missing = false;
        for (int i = 0; i < PER_PAGE && page_ * PER_PAGE + i < static_cast<int>(files_.size()); ++i) {
            const std::string path = files_[static_cast<size_t>(page_ * PER_PAGE + i)];
            const int x = M + (i % 3) * (cw + GAP), y = top + 12 + (i / 3) * row_h;
            const bool used = path == standby || path == power_off;
            if (path.empty()) {
                default_cell(root, x, y, cw, cover_h, standby.empty(), power_off.empty());
                continue;
            }
            lv_obj_t *cell = ui::box(root);
            lv_obj_set_pos(cell, x, y);
            lv_obj_set_size(cell, cw, cover_h);
            lv_obj_set_style_border_width(cell, used ? 4 : 2, 0);
            lv_obj_set_style_border_color(cell, lv_color_black(), 0);
            lv_obj_set_style_radius(cell, 12, 0);
            lv_obj_set_style_clip_corner(cell, true, 0);
            const int tw = cw - 2 * THUMB_PAD, th = cover_h - 2 * THUMB_PAD;
            int w = 0, h = 0;
            std::vector<uint8_t> pixels;
            if (failed_.count(path) == 0 && cached(path, tw, th, false)) {
                pixels = cached_picture(path, tw, th, false, w, h);
            }
            if (!pixels.empty()) {
                lv_obj_center(ui::picture(cell, std::move(pixels), w, h));
            } else {
                // Not decoded yet (done right after this page is shown), or not readable.
                const bool bad = failed_.count(path) != 0;
                missing = missing || !bad;
                lv_obj_t *l = ui::label(cell, bad ? ui::tr(Str::Unreadable) : "...", ui::font(25));
                lv_obj_set_width(l, cw - 16);
                lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
                lv_obj_center(l);
            }
            const auto open = [path] { ui::push(std::make_unique<Preview>(path)); };
            caption(root, x, y + cover_h + 4, cw, file_title(path), false, path == standby, path == power_off, open);
            ui::on_click(cell, open);
        }
        if (files_.size() == 1) {
            // Only "Default": where pictures come from.
            const int y = top + 12 + row_h + 12;
            lv_obj_t *l = ui::label(root, ui::tr(plat::sd_mounted() ? Str::NoWallpapers : Str::NoCard), ui::font(30));
            lv_obj_set_width(l, W - 2 * M);
            lv_obj_set_style_text_align(l, LV_TEXT_ALIGN_CENTER, 0);
            lv_obj_set_pos(l, M, y);
        }
        ui::pager(root, page_, pages_, [this](int delta) { turn(delta); });
        if (missing && decoding_ != page_) {
            // After this page is on the panel: its new pictures, one per pass of the main loop (keys and taps still
            // work between them), then the page drawn again once.
            decoding_ = page_;
            next_decode(cw - 2 * THUMB_PAD, cover_h - 2 * THUMB_PAD, page_);
        }
    }

    ~Wallpapers() override { *alive_ = false; }

    bool on_key(const plat::KeyEvent &ev) override
    {
        if (ev.type != plat::KeyType::Short || pages_ <= 1) {
            return false; // one page: Prev goes back as everywhere
        }
        const bool next = ev.key == plat::Key::Next || ev.key == plat::Key::VolDown;
        const bool prev = ev.key == plat::Key::Prev || ev.key == plat::Key::VolUp;
        if (!next && !prev) {
            return false;
        }
        turn(next ? 1 : -1);
        return true;
    }

private:
    static constexpr int PER_PAGE = 9;
    static constexpr int GAP = 16;
    static constexpr int NAME_H = 32;

    // The built-in pages: the standby cat, "Default" below; tagged when they are in use.
    static void default_cell(lv_obj_t *root, int x, int y, int cw, int cover_h, bool standby, bool power_off)
    {
        lv_obj_t *cell = ui::box(root);
        lv_obj_set_pos(cell, x, y);
        lv_obj_set_size(cell, cw, cover_h);
        lv_obj_set_style_border_width(cell, standby || power_off ? 4 : 2, 0);
        lv_obj_set_style_border_color(cell, lv_color_black(), 0);
        lv_obj_set_style_radius(cell, 12, 0);
        lv_obj_set_style_clip_corner(cell, true, 0);
        lv_obj_t *cat = ui::icon(cell, &icon_standby_cat);
        lv_image_set_inner_align(cat, LV_IMAGE_ALIGN_CONTAIN);
        lv_obj_set_size(cat, cw - 2 * THUMB_PAD, cover_h / 2);
        lv_obj_center(cat);
        const auto open = [] { ui::push(std::make_unique<Preview>(std::string())); };
        caption(root, x, y + cover_h + 4, cw, ui::tr(Str::DefaultPicture), true, standby, power_off, open);
        ui::on_click(cell, open);
    }

    void next_decode(int tw, int th, int page)
    {
        ui::defer([alive = alive_, this, tw, th, page] {
            if (!*alive) {
                return; // the page was closed meanwhile
            }
            if (page != page_) {
                decoding_ = -1; // turned to another page: it starts its own
                return;
            }
            for (int i = 0; i < PER_PAGE && page * PER_PAGE + i < static_cast<int>(files_.size()); ++i) {
                const std::string &path = files_[static_cast<size_t>(page * PER_PAGE + i)];
                if (path.empty() || failed_.count(path) != 0 || cached(path, tw, th, false)) {
                    continue;
                }
                int w = 0, h = 0;
                if (cached_picture(path, tw, th, false, w, h).empty()) {
                    failed_.insert(path);
                }
                next_decode(tw, th, page);
                return;
            }
            decoding_ = -1;
            ui::redraw();
        });
    }

    void turn(int delta)
    {
        const int to = page_ + delta;
        if (to >= 0 && to < pages_) {
            page_ = to;
            ui::redraw_screen();
        }
    }

    std::vector<std::string> files_;
    std::set<std::string> failed_;
    std::shared_ptr<bool> alive_ = std::make_shared<bool>(true); // deferred decodes check it before using `this`
    int decoding_ = -1; // the page whose pictures are being decoded
    int page_ = 0;
    int pages_ = 1;
};

} // namespace

std::string standby_picture() { return plat::pref_get(STANDBY_KEY, ""); }
std::string power_off_picture() { return plat::pref_get(POWER_OFF_KEY, ""); }

std::vector<uint8_t> cached_picture(const std::string &path, int max_w, int max_h, bool grow, int &w, int &h)
{
    std::vector<uint8_t> pixels;
    const std::string file = cache_file(path, max_w, max_h, grow);
    if (file.empty()) {
        return pixels; // the picture is gone (or no card)
    }
    if (read_cache(file, pixels, w, h)) {
        return pixels;
    }
    std::string bytes;
    if (!images::read_file(path, bytes, 4 * 1024 * 1024)) {
        return {};
    }
    images::Gray g = images::decode(bytes, max_w, max_h);
    if (g.empty()) {
        return {};
    }
    if (grow) {
        g = enlarge(g, max_w, max_h);
    }
    write_cache(file, g.pixels, g.w, g.h);
    // The older versions of this copy (the picture was replaced or edited) are no longer of use.
    drop_cached(path, cache_prefix(path, max_w, max_h, grow), file.substr(file.find_last_of('/') + 1));
    w = g.w;
    h = g.h;
    return std::move(g.pixels);
}

bool build_power_off(lv_obj_t *root)
{
    const std::string path = power_off_picture();
    int w = 0, h = 0;
    std::vector<uint8_t> pixels;
    if (path.empty() || !plat::sd_mounted() || (pixels = cached_picture(path, W, H, true, w, h)).empty()) {
        return false;
    }
    ui::fill(root, 0, 0, W, H, false);
    lv_obj_center(ui::picture(root, std::move(pixels), w, h));
    return true;
}

std::unique_ptr<ui::Screen> make_wallpapers() { return std::make_unique<Wallpapers>(); }

} // namespace screens
