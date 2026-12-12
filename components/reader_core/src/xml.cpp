#include "reader_core/xml.hpp"

#include <cstring>

#include "reader_core/util.hpp"

namespace rc {

namespace {
struct NamedEnt {
  const char* name;
  uint32_t cp;
};
// Small set of HTML entities common in EPUB (XHTML has no DTD).
const NamedEnt kNamed[] = {
    {"amp", '&'},       {"lt", '<'},         {"gt", '>'},        {"quot", '"'},     {"apos", '\''},
    {"nbsp", 0xA0},     {"shy", 0xAD},       {"mdash", 0x2014},  {"ndash", 0x2013}, {"hellip", 0x2026},
    {"lsquo", 0x2018},  {"rsquo", 0x2019},   {"ldquo", 0x201C},  {"rdquo", 0x201D}, {"laquo", 0xAB},
    {"raquo", 0xBB},    {"copy", 0xA9},      {"reg", 0xAE},      {"trade", 0x2122}, {"middot", 0xB7},
    {"bull", 0x2022},   {"deg", 0xB0},       {"times", 0xD7},    {"eacute", 0xE9},  {"egrave", 0xE8},
    {"agrave", 0xE0},   {"ccedil", 0xE7},    {"ouml", 0xF6},     {"uuml", 0xFC},    {"auml", 0xE4},
    {"szlig", 0xDF},    {"thinsp", 0x2009},  {"ensp", 0x2002},   {"emsp", 0x2003},  {"zwnj", 0x200C},
    {"zwj", 0x200D},
};

bool isNameChar(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '#';
}
bool isWs(char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; }

// Normalize a name: strip the "ns:" prefix, lowercase. Overwrites in place, returns the pointer.
char* localName(char* s) {
  char* colon = std::strrchr(s, ':');
  char* n = colon ? colon + 1 : s;
  for (char* p = n; *p; ++p)
    if (*p >= 'A' && *p <= 'Z') *p = char(*p - 'A' + 'a');
  return n;
}
}  // namespace

bool XmlParser::decodeEntity(const char* name, size_t len, std::string& out) {
  if (len >= 2 && name[0] == '#') {
    uint32_t v = 0;
    bool hex = name[1] == 'x' || name[1] == 'X';
    size_t i = hex ? 2 : 1;
    if (i >= len) return false;
    for (; i < len; ++i) {
      char c = name[i];
      int d;
      if (c >= '0' && c <= '9')
        d = c - '0';
      else if (hex && c >= 'a' && c <= 'f')
        d = c - 'a' + 10;
      else if (hex && c >= 'A' && c <= 'F')
        d = c - 'A' + 10;
      else
        return false;
      v = v * (hex ? 16 : 10) + uint32_t(d);
      if (v > 0x10FFFF) v = 0x110000;  // keep an error value, avoid overflow
    }
    if (v == 0 || v > 0x10FFFF) v = kReplacementChar;
    utf8Append(out, v);
    return true;
  }
  for (const auto& e : kNamed) {
    if (std::strlen(e.name) == len && std::memcmp(e.name, name, len) == 0) {
      if (e.cp != 0xAD) utf8Append(out, e.cp);  // soft hyphen: drop
      return true;
    }
  }
  return false;
}

void XmlParser::decodeEntities(const char* s, size_t len, std::string& out) {
  out.clear();
  for (size_t i = 0; i < len; ++i) {
    if (s[i] == '&') {
      size_t j = i + 1;
      while (j < len && j - i <= 11 && isNameChar(s[j])) ++j;
      if (j < len && s[j] == ';' && decodeEntity(s + i + 1, j - i - 1, out)) {
        i = j;
        continue;
      }
    }
    out.push_back(s[i]);
  }
}

void XmlParser::flushText() {
  if (textLen_) {
    h_.onText(text_, textLen_);
    textLen_ = 0;
  }
}

void XmlParser::textByte(char c) {
  if (textLen_ == sizeof(text_)) flushText();
  text_[textLen_++] = c;
}

void XmlParser::emitTag() {
  if (tagOverflow_) {
    ++dropped_;
    return;
  }
  tag_[tagLen_] = '\0';
  if (tagLen_ == 0 || tag_[0] == '!') return;
  char* p = tag_;
  if (*p == '/') {
    ++p;
    while (isWs(*p)) ++p;
    char* e = p;
    while (*e && !isWs(*e)) ++e;
    *e = '\0';
    if (*p) h_.onEnd(localName(p));
    return;
  }
  bool selfClosing = false;
  if (tagLen_ > 0 && tag_[tagLen_ - 1] == '/') {
    selfClosing = true;
    tag_[--tagLen_] = '\0';
  }
  char* name = p;
  while (*p && !isWs(*p)) ++p;
  if (*p) *p++ = '\0';
  if (!*name) return;
  name = localName(name);

  XmlAttr attrs[kMaxAttrs];
  std::string* vals = vals_;
  size_t n = 0;
  while (*p) {
    while (isWs(*p)) ++p;
    if (!*p) break;
    char* an = p;
    while (*p && !isWs(*p) && *p != '=') ++p;
    char* anEnd = p;
    while (isWs(*p)) ++p;
    char* val = nullptr;
    size_t vlen = 0;
    if (*p == '=') {
      ++p;
      while (isWs(*p)) ++p;
      if (*p == '"' || *p == '\'') {
        char q = *p++;
        val = p;
        while (*p && *p != q) ++p;
        vlen = size_t(p - val);
        if (*p) ++p;
      } else {
        val = p;
        while (*p && !isWs(*p)) ++p;
        vlen = size_t(p - val);
      }
    }
    *anEnd = '\0';
    if (anEnd > an && n < kMaxAttrs) {
      // val may lie after anEnd, so decode entities before overwriting anything else.
      if (val)
        decodeEntities(val, vlen, vals[n]);
      else
        vals[n].clear();
      attrs[n].name = localName(an);
      attrs[n].value = vals[n].c_str();
      ++n;
    }
    if (p == anEnd && !val) ++p;  // avoid an infinite loop
  }
  h_.onStart(name, attrs, n, selfClosing);
  if (selfClosing) h_.onEnd(name);
}

void XmlParser::feed(const char* data, size_t len) {
  for (size_t i = 0; i < len; ++i) {
    char c = data[i];
  again:
    switch (st_) {
      case St::Text:
        if (c == '<') {
          flushText();
          st_ = St::Tag;
          tagLen_ = 0;
          tagOverflow_ = false;
          quote_ = 0;
          bracket_ = 0;
        } else if (c == '&') {
          st_ = St::Entity;
          entLen_ = 0;
        } else {
          textByte(c);
        }
        break;
      case St::Entity:
        if (c == ';') {
          std::string dec;
          if (decodeEntity(ent_, entLen_, dec)) {
            for (char d : dec) textByte(d);
          } else {
            textByte('&');
            for (size_t k = 0; k < entLen_; ++k) textByte(ent_[k]);
            textByte(';');
          }
          st_ = St::Text;
        } else if (isNameChar(c) && entLen_ < sizeof(ent_)) {
          ent_[entLen_++] = c;
        } else {
          textByte('&');
          for (size_t k = 0; k < entLen_; ++k) textByte(ent_[k]);
          st_ = St::Text;
          goto again;
        }
        break;
      case St::Tag:
        if (tagLen_ == 0 && c == '?') {
          st_ = St::Skip;
          break;
        }
        if (quote_) {
          if (c == quote_) quote_ = 0;
        } else if (c == '>' && (tagLen_ == 0 || tag_[0] != '!' || bracket_ <= 0)) {
          emitTag();
          st_ = St::Text;
          break;
        } else if (c == '"' || c == '\'') {
          // Inside <!DOCTYPE, quotes can also contain '>'.
          quote_ = c;
        } else if (tagLen_ > 0 && tag_[0] == '!') {
          if (c == '[') ++bracket_;
          if (c == ']') --bracket_;
        }
        if (tagLen_ < kTagMax)
          tag_[tagLen_++] = c;
        else
          tagOverflow_ = true;
        if (tagLen_ == 3 && std::memcmp(tag_, "!--", 3) == 0) {
          st_ = St::Comment;
          tail_ = 0;
        } else if (tagLen_ == 8 && std::memcmp(tag_, "![CDATA[", 8) == 0) {
          st_ = St::CData;
          tail_ = 0;
          bracket_ = 0;
        }
        break;
      case St::Comment:
        if (c == '-') {
          if (tail_ < 2) ++tail_;
        } else if (c == '>' && tail_ >= 2) {
          st_ = St::Text;
        } else {
          tail_ = 0;
        }
        break;
      case St::CData:
        if (c == ']') {
          if (tail_ < 2)
            ++tail_;
          else
            textByte(']');
        } else if (c == '>' && tail_ >= 2) {
          st_ = St::Text;
        } else {
          for (uint8_t k = 0; k < tail_; ++k) textByte(']');
          tail_ = 0;
          textByte(c);
        }
        break;
      case St::Skip:
        if (c == '>') st_ = St::Text;
        break;
    }
  }
}

void XmlParser::finish() {
  if (st_ == St::Entity) {
    textByte('&');
    for (size_t k = 0; k < entLen_; ++k) textByte(ent_[k]);
  }
  flushText();
  st_ = St::Text;
}

}  // namespace rc
