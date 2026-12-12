// SPDX-License-Identifier: Apache-2.0
#include "input/telex.hpp"
#include <cctype>
#include <vector>
#include "input/unicode.hpp"

namespace ui {

namespace {
struct Ch { char32_t base; int tone; bool upper; };  // tone: 0 none, 1 acute, 2 grave, 3 hook, 4 tilde, 5 dot below
const char32_t kToneMark[] = {0, 0x301, 0x300, 0x309, 0x303, 0x323};
bool is_vowel(char32_t c) {
    switch (c) {
    case U'a': case U'ă': case U'â': case U'e': case U'ê': case U'i': case U'o': case U'ô': case U'ơ': case U'u': case U'ư': case U'y':
        return true;
    default: return false;
    }
}
bool has_hat(char32_t c) { return c == U'ă' || c == U'â' || c == U'ê' || c == U'ô' || c == U'ơ' || c == U'ư'; }
char32_t up(char32_t c) {
    switch (c) {
    case U'ă': return U'Ă'; case U'â': return U'Â'; case U'ê': return U'Ê'; case U'ô': return U'Ô';
    case U'ơ': return U'Ơ'; case U'ư': return U'Ư'; case U'đ': return U'Đ';
    default: return c < 128 ? char32_t(std::toupper(int(c))) : c;
    }
}
} // namespace

std::string telex_word(const std::string &keys) {
    std::vector<Ch> w;
    int tone = 0;
    for (char k : keys) {
        bool U = std::isupper((unsigned char)k);
        char32_t c = char32_t(std::tolower((unsigned char)k));
        Ch *last = w.empty() ? nullptr : &w.back();
        bool any_vowel = false;
        for (auto &x : w) any_vowel |= is_vowel(x.base);
        // tone marks
        if (any_vowel && (c == 's' || c == 'f' || c == 'r' || c == 'x' || c == 'j' || c == 'z')) {
            int t = c == 's' ? 1 : c == 'f' ? 2 : c == 'r' ? 3 : c == 'x' ? 4 : c == 'j' ? 5 : 0;
            if (t && t == tone) { tone = 0; w.push_back({c, 0, U}); continue; }  // typed twice → the plain letter
            tone = t;
            continue;
        }
        if (last && c == 'w') {
            // ươ: "uow", or "uo" + w
            if (last->base == U'o' && w.size() >= 2 && w[w.size() - 2].base == U'u') { w[w.size() - 2].base = U'ư'; last->base = U'ơ'; continue; }
            if (last->base == U'a') { last->base = U'ă'; continue; }
            if (last->base == U'o') { last->base = U'ơ'; continue; }
            if (last->base == U'u') { last->base = U'ư'; continue; }
        }
        if (last && c == last->base && (c == 'a' || c == 'e' || c == 'o')) { last->base = c == 'a' ? U'â' : c == 'e' ? U'ê' : U'ô'; continue; }
        if (last && c == 'd' && last->base == U'd') { last->base = U'đ'; continue; }
        if (c == 'w') { w.push_back({U'ư', 0, U}); continue; }
        w.push_back({c, 0, U});
    }
    if (tone) {
        // Where the tone goes: the vowel with a hat or horn; else by the vowel group (not the u of "qu" or i of "gi").
        int vs = -1, ve = -1;
        for (int i = 0; i < int(w.size()); ++i) {
            if (!is_vowel(w[i].base)) { if (vs >= 0) break; continue; }
            if (i > 0 && ((w[i].base == U'u' && w[i - 1].base == U'q') || (w[i].base == U'i' && w[i - 1].base == U'g' && i + 1 < int(w.size()) && is_vowel(w[i + 1].base)))) continue;
            if (vs < 0) vs = i;
            ve = i;
        }
        int pos = -1;
        for (int i = vs; vs >= 0 && i <= ve; ++i) if (has_hat(w[i].base)) pos = i;  // ươ → ơ (the later one)
        if (pos < 0 && vs >= 0) {
            bool final_cons = ve + 1 < int(w.size());
            pos = (ve > vs && !final_cons) ? (ve - vs >= 2 ? vs + 1 : vs) : ve;
        }
        if (pos >= 0) w[pos].tone = tone;
    }
    std::u32string out;
    for (auto &x : w) {
        std::u32string s{x.upper ? up(x.base) : x.base};
        if (x.tone) s.push_back(kToneMark[x.tone]);
        out += text::nfc_compose(s);
    }
    return text::u32_to_utf8(out);
}

void TelexInput::key(char c) { word_ += c; }
void TelexInput::backspace() {
    if (!word_.empty()) { word_.pop_back(); return; }
    // removes the last UTF-8 character of the committed text
    while (!done_.empty()) {
        unsigned char b = done_.back();
        done_.pop_back();
        if ((b & 0xC0) != 0x80) break;
    }
}
void TelexInput::commit(char sep) {
    done_ += telex_word(word_);
    word_.clear();
    if (sep) done_ += sep;
}

} // namespace ui
