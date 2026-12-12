// A minimal Telex input method: the ASCII keys of one word → Vietnamese text with its marks.
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <string>

namespace ui {
std::string telex_word(const std::string &keys);  // "thuwowngf" → "thường"
class TelexInput {
public:
    void key(char c);        // an ASCII letter
    void backspace();
    void commit(char sep);   // space or punctuation: commits the current word
    std::string text() const { return done_ + telex_word(word_); }
    void set(const std::string &s) { done_ = s; word_.clear(); }
private:
    std::string done_, word_;
};
}
