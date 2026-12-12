#include "reader_core/encoding.hpp"

#include "reader_core/util.hpp"

namespace rc {

const char* encodingName(Encoding e) {
  switch (e) {
    case Encoding::Utf8: return "UTF-8";
    case Encoding::Utf16Le: return "UTF-16LE";
    case Encoding::Utf16Be: return "UTF-16BE";
    case Encoding::Latin1: return "CP1252";
  }
  return "?";
}

Encoding detectEncoding(const uint8_t* b, size_t len, size_t& bomLen) {
  bomLen = 0;
  if (len >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF) {
    bomLen = 3;
    return Encoding::Utf8;
  }
  if (len >= 2 && b[0] == 0xFF && b[1] == 0xFE) {
    bomLen = 2;
    return Encoding::Utf16Le;
  }
  if (len >= 2 && b[0] == 0xFE && b[1] == 0xFF) {
    bomLen = 2;
    return Encoding::Utf16Be;
  }
  // UTF-8: count valid multi-byte characters and bad sequences. A few bad bytes do not make the whole book mojibake.
  size_t u8ok = 0, u8bad = 0;
  for (size_t i = 0; i < len;) {
    if (b[i] < 0x80) {
      ++i;
      continue;
    }
    uint32_t cp;
    size_t n = utf8Decode(reinterpret_cast<const char*>(b + i), len - i, cp);
    if (cp == kReplacementChar && !(n == 3 && b[i] == 0xEF && b[i + 1] == 0xBF && b[i + 2] == 0xBD)) {
      if (i + n < len) ++u8bad;  // sequence cut off at end of sample: ignore
    } else {
      ++u8ok;
    }
    i += n ? n : 1;
  }
  if (u8bad == 0 || (u8ok >= 8 && u8bad * 50 <= u8ok)) return Encoding::Utf8;
  if (u8ok > u8bad * 4) return Encoding::Utf8;
  return Encoding::Latin1;
}

std::string cp1252ToUtf8(const char* s, size_t len) {
  static const uint16_t k80[32] = {0x20AC, 0xFFFD, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
                                   0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0xFFFD, 0x017D, 0xFFFD,
                                   0xFFFD, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
                                   0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0xFFFD, 0x017E, 0x0178};
  std::string out;
  out.reserve(len + len / 4);
  for (size_t i = 0; i < len; ++i) {
    uint8_t c = uint8_t(s[i]);
    if (c < 0x80) {
      if (c >= 0x20 || c == '\t' || c == '\n') out.push_back(char(c));
      else if (c != '\r') out.push_back(' ');
    } else {
      utf8Append(out, c < 0xA0 ? k80[c - 0x80] : c);
    }
  }
  return out;
}

}  // namespace rc
