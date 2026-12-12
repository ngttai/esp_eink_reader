// Detect TXT encoding and convert CP1252 -> UTF-8.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace rc {

enum class Encoding : uint8_t { Utf8 = 0, Utf16Le = 2, Utf16Be = 3, Latin1 = 4 };

const char* encodingName(Encoding e);
// Detect from a sample of the file head (should be >= 4 KB). bomLen = number of BOM bytes to skip.
// No BOM: valid UTF-8 -> Utf8; otherwise -> Latin1 (CP1252).
Encoding detectEncoding(const uint8_t* buf, size_t len, size_t& bomLen);
// CP1252 -> UTF-8 (fallback for non-UTF-8 TXT).
std::string cp1252ToUtf8(const char* s, size_t len);

}  // namespace rc
