#include "books.hpp"

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <dirent.h>
#include <sys/stat.h>

#include "reader_core/util.hpp"

namespace books {
namespace {

constexpr size_t MAX_BOOKS = 2000;

bool is_book(const std::string &name)
{
    const std::string low = rc::toLowerAscii(name);
    auto ends = [&low](const char *suffix) {
        const std::string s = suffix;
        return low.size() > s.size() && low.compare(low.size() - s.size(), s.size(), s) == 0;
    };
    return ends(".epub") || ends(".txt");
}

void walk(const std::string &dir, int depth, std::vector<Entry> &out)
{
    DIR *d = opendir(dir.c_str());
    if (d == nullptr) {
        return;
    }
    while (dirent *e = readdir(d)) {
        const std::string name = e->d_name;
        if (name.empty() || name[0] == '.') {
            continue;
        }
        const std::string path = dir + "/" + name;
        struct stat st {};
        if (stat(path.c_str(), &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            if (depth < 3) {
                walk(path, depth + 1, out);
            }
        } else if (is_book(name) && out.size() < MAX_BOOKS) {
            out.push_back({path, name});
        }
    }
    closedir(d);
}

std::string file_for(const std::string &sd_root, uint32_t book_id, const char *suffix)
{
    char name[32];
    std::snprintf(name, sizeof(name), "/%08x%s", static_cast<unsigned>(book_id), suffix);
    return data_dir(sd_root) + name;
}

} // namespace

std::vector<Entry> scan(const std::string &sd_root)
{
    std::vector<Entry> out;
    walk(sd_root + "/books", 1, out);
    walk(sd_root + "/metalio/e-ink/books", 1, out);
    std::sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) {
        return rc::toLowerAscii(a.name) < rc::toLowerAscii(b.name);
    });
    return out;
}

std::vector<std::string> roots(const std::string &sd_root)
{
    return {sd_root + "/books", sd_root + "/metalio/e-ink/books"};
}

std::vector<Entry> list(const std::string &dir)
{
    std::vector<Entry> out;
    DIR *d = opendir(dir.c_str());
    if (d == nullptr) {
        return out;
    }
    while (dirent *e = readdir(d)) {
        const std::string name = e->d_name;
        if (name.empty() || name[0] == '.' || out.size() >= MAX_BOOKS) {
            continue;
        }
        const std::string path = dir + "/" + name;
        struct stat st {};
        if (stat(path.c_str(), &st) != 0) {
            continue;
        }
        if (S_ISDIR(st.st_mode)) {
            out.push_back({path, name, true});
        } else if (is_book(name)) {
            out.push_back({path, name, false});
        }
    }
    closedir(d);
    std::sort(out.begin(), out.end(), [](const Entry &a, const Entry &b) {
        return a.folder != b.folder ? a.folder : rc::toLowerAscii(a.name) < rc::toLowerAscii(b.name);
    });
    return out;
}

std::string data_dir(const std::string &sd_root)
{
    const std::string dir = sd_root + "/esp_reader";
    mkdir(dir.c_str(), 0775);
    return dir;
}

bool load_position(const std::string &sd_root, uint32_t book_id, rc::Position &pos)
{
    rc::ReadingProgress p;
    if (!rc::loadProgress(file_for(sd_root, book_id, ".json"), p)) {
        return false;
    }
    pos = p.pos;
    return true;
}

void save_position(const std::string &sd_root, uint32_t book_id, const rc::Position &pos, uint32_t chapters,
                   int percent)
{
    rc::ReadingProgress p;
    p.pos = pos;
    p.chapterCount = chapters;
    p.percentX100 = static_cast<uint32_t>(percent) * 100;
    p.timestamp = static_cast<uint32_t>(std::time(nullptr));
    rc::saveProgress(file_for(sd_root, book_id, ".json"), p);
}

std::vector<Bookmark> bookmarks(const std::string &sd_root, uint32_t book_id)
{
    std::vector<Bookmark> out;
    FILE *f = std::fopen(file_for(sd_root, book_id, ".marks").c_str(), "rb");
    if (f == nullptr) {
        return out;
    }
    char line[256];
    while (std::fgets(line, sizeof(line), f) != nullptr && out.size() < 500) {
        unsigned c = 0, p = 0, o = 0;
        int used = 0;
        if (std::sscanf(line, "%u %u %u %n", &c, &p, &o, &used) == 3) {
            std::string text = line + used;
            while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
                text.pop_back();
            }
            out.push_back({{c, p, o}, text});
        }
    }
    std::fclose(f);
    return out;
}

bool add_bookmark(const std::string &sd_root, uint32_t book_id, const Bookmark &mark)
{
    FILE *f = std::fopen(file_for(sd_root, book_id, ".marks").c_str(), "ab");
    if (f == nullptr) {
        return false;
    }
    std::string text = mark.text.substr(0, rc::utf8SafePrefix(mark.text.data(), mark.text.size(), 160));
    std::replace(text.begin(), text.end(), '\n', ' ');
    const bool ok = std::fprintf(f, "%u %u %u %s\n", static_cast<unsigned>(mark.pos.chapter),
                                 static_cast<unsigned>(mark.pos.para), static_cast<unsigned>(mark.pos.offset),
                                 text.c_str()) > 0;
    return (std::fclose(f) == 0) && ok;
}

} // namespace books
