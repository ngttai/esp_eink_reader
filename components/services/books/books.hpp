// Book list, reading progress and bookmarks on the SD card. No LVGL.
#pragma once

#include <string>
#include <vector>

#include "reader_core/paginate.hpp"

namespace books {

struct Entry {
    std::string path;
    std::string name; // file name
    bool folder = false;
};
// .epub and .txt below <root>/books and <root>/metalio/e-ink/books, sorted by name.
std::vector<Entry> scan(const std::string &sd_root);
// Folders (folder = true, first) and books directly in `dir`, sorted by name.
std::vector<Entry> list(const std::string &dir);
// The two folders books are kept in.
std::vector<std::string> roots(const std::string &sd_root);

std::string data_dir(const std::string &sd_root); // <root>/esp_reader, created
bool load_position(const std::string &sd_root, uint32_t book_id, rc::Position &pos);
void save_position(const std::string &sd_root, uint32_t book_id, const rc::Position &pos, uint32_t chapters,
                   int percent);

struct Bookmark {
    rc::Position pos;
    std::string text;
};
std::vector<Bookmark> bookmarks(const std::string &sd_root, uint32_t book_id);
bool add_bookmark(const std::string &sd_root, uint32_t book_id, const Bookmark &mark);

} // namespace books
