#pragma once
#include <memory>
#include <string>

#include "reader_core/book.hpp"

namespace rc {
std::unique_ptr<Book> openTxt(const std::string& path, std::string& err, const BookLimits& lim);
std::unique_ptr<Book> openEpub(const std::string& path, std::string& err, const BookLimits& lim);
// Whether a TXT line (UTF-8, already trimmed) is a chapter heading.
bool isTxtHeading(const std::string& line);
}  // namespace rc
