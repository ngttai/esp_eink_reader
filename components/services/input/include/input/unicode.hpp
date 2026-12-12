// UTF-8 → UTF-32, NFC composition (enough for Vietnamese and Latin), character classes.
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <cstdint>
#include <string>
#include <string_view>

namespace text {

std::u32string utf8_to_u32(std::string_view s);
std::string u32_to_utf8(std::u32string_view s);
// Composes a base and a combining mark (U+0300..U+036F) into a precomposed character; table made from unicodedata.
std::u32string nfc_compose(std::u32string_view s);

inline bool is_space(char32_t c) { return c == U' ' || c == U'\t' || c == 0x00A0; }
inline bool is_ascii_letter(char32_t c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }

} // namespace text
