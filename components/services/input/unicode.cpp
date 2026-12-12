// SPDX-License-Identifier: Apache-2.0
#include "input/unicode.hpp"
#include <algorithm>

namespace text {

namespace {
struct NfcPair { uint32_t base, mark, composed; };
const NfcPair kNfc[] = {
#include "nfc_table.inc"
};
char32_t compose(char32_t b, char32_t m) {
    auto it = std::lower_bound(std::begin(kNfc), std::end(kNfc), NfcPair{b, m, 0}, [](const NfcPair &a, const NfcPair &v) {
        return a.base != v.base ? a.base < v.base : a.mark < v.mark;
    });
    if (it != std::end(kNfc) && it->base == b && it->mark == m) return it->composed;
    return 0;
}
} // namespace

std::u32string utf8_to_u32(std::string_view s) {
    std::u32string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        unsigned char c = s[i];
        char32_t cp;
        int n;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c >> 5) == 6) { cp = c & 0x1F; n = 2; }
        else if ((c >> 4) == 14) { cp = c & 0x0F; n = 3; }
        else if ((c >> 3) == 30) { cp = c & 0x07; n = 4; }
        else { out.push_back(0xFFFD); ++i; continue; }
        if (i + n > s.size()) { out.push_back(0xFFFD); break; }
        bool ok = true;
        for (int k = 1; k < n; ++k) {
            unsigned char cc = s[i + k];
            if ((cc >> 6) != 2) { ok = false; break; }
            cp = (cp << 6) | (cc & 0x3F);
        }
        if (!ok) { out.push_back(0xFFFD); ++i; continue; }
        out.push_back(cp);
        i += n;
    }
    return out;
}

std::string u32_to_utf8(std::u32string_view s) {
    std::string o;
    for (char32_t c : s) {
        if (c < 0x80) o += char(c);
        else if (c < 0x800) { o += char(0xC0 | (c >> 6)); o += char(0x80 | (c & 0x3F)); }
        else if (c < 0x10000) { o += char(0xE0 | (c >> 12)); o += char(0x80 | ((c >> 6) & 0x3F)); o += char(0x80 | (c & 0x3F)); }
        else { o += char(0xF0 | (c >> 18)); o += char(0x80 | ((c >> 12) & 0x3F)); o += char(0x80 | ((c >> 6) & 0x3F)); o += char(0x80 | (c & 0x3F)); }
    }
    return o;
}

std::u32string nfc_compose(std::u32string_view s) {
    std::u32string out;
    out.reserve(s.size());
    for (char32_t c : s) {
        if (c >= 0x300 && c <= 0x36F && !out.empty()) {
            if (char32_t k = compose(out.back(), c)) { out.back() = k; continue; }
        }
        out.push_back(c);
    }
    return out;
}

} // namespace text
