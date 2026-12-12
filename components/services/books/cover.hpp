// Cover picture and pictures inside an EPUB (raw file bytes).
#pragma once

#include <string>

namespace books {

bool epub_cover(const std::string &path, std::string &bytes);
bool epub_entry(const std::string &path, const std::string &entry, std::string &bytes);

} // namespace books
