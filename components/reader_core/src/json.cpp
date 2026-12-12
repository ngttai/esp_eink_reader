#include "reader_core/json.hpp"

#include <cstdio>
#include <cstring>

#include "reader_core/util.hpp"

namespace rc {

void JsonWriter::escape(const std::string& in, std::string& out) {
  std::string clean = utf8Sanitize(in.data(), in.size());
  // utf8Sanitize turns C0 into ' ' except \t \n
  for (char c : clean) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\n': out += "\\n"; break;
      case '\t': out += "\\t"; break;
      default: out.push_back(c);
    }
  }
}

void JsonWriter::keyPart(const char* key) {
  s_.push_back(s_.empty() ? '{' : ',');
  s_.push_back('"');
  escape(key, s_);
  s_ += "\":";
}

void JsonWriter::str(const char* key, const std::string& v) {
  keyPart(key);
  s_.push_back('"');
  escape(v, s_);
  s_.push_back('"');
}

void JsonWriter::num(const char* key, int64_t v) {
  keyPart(key);
  char b[24];
  std::snprintf(b, sizeof(b), "%lld", static_cast<long long>(v));
  s_ += b;
}

void JsonWriter::boolean(const char* key, bool v) {
  keyPart(key);
  s_ += v ? "true" : "false";
}

std::string JsonWriter::finish() {
  if (s_.empty()) s_ = "{";
  s_.push_back('}');
  std::string r;
  r.swap(s_);
  return r;
}

namespace {
struct Cur {
  const char* p;
  const char* e;
  void ws() {
    while (p < e && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) ++p;
  }
  bool eat(char c) {
    ws();
    if (p < e && *p == c) {
      ++p;
      return true;
    }
    return false;
  }
};

int hexv(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

bool parseString(Cur& c, std::string& out) {
  out.clear();
  if (!c.eat('"')) return false;
  std::string raw;
  while (c.p < c.e) {
    char ch = *c.p++;
    if (ch == '"') {
      out = utf8Sanitize(raw.data(), raw.size());
      return true;
    }
    if (ch != '\\') {
      raw.push_back(ch);
      continue;
    }
    if (c.p >= c.e) return false;
    char esc = *c.p++;
    switch (esc) {
      case '"': raw.push_back('"'); break;
      case '\\': raw.push_back('\\'); break;
      case '/': raw.push_back('/'); break;
      case 'b': raw.push_back(' '); break;
      case 'f': raw.push_back(' '); break;
      case 'n': raw.push_back('\n'); break;
      case 'r': break;
      case 't': raw.push_back('\t'); break;
      case 'u': {
        if (c.e - c.p < 4) return false;
        uint32_t v = 0;
        for (int k = 0; k < 4; ++k) {
          int h = hexv(c.p[k]);
          if (h < 0) return false;
          v = (v << 4) | uint32_t(h);
        }
        c.p += 4;
        if (v >= 0xD800 && v <= 0xDBFF && c.e - c.p >= 6 && c.p[0] == '\\' && c.p[1] == 'u') {
          uint32_t lo = 0;
          bool ok = true;
          for (int k = 0; k < 4; ++k) {
            int h = hexv(c.p[2 + k]);
            if (h < 0) ok = false;
            lo = (lo << 4) | uint32_t(h < 0 ? 0 : h);
          }
          if (ok && lo >= 0xDC00 && lo <= 0xDFFF) {
            v = 0x10000 + ((v - 0xD800) << 10) + (lo - 0xDC00);
            c.p += 6;
          }
        }
        utf8Append(raw, v);
        break;
      }
      default: return false;
    }
  }
  return false;
}
}  // namespace

bool JsonObject::parse(const char* s, size_t len) {
  vals_.clear();
  Cur c{s, s + len};
  if (!c.eat('{')) return false;
  if (c.eat('}')) return true;
  for (;;) {
    Val v;
    if (!parseString(c, v.key)) return false;
    if (!c.eat(':')) return false;
    c.ws();
    if (c.p >= c.e) return false;
    if (*c.p == '"') {
      if (!parseString(c, v.s)) return false;
      v.t = Val::Str;
    } else if (*c.p == '-' || (*c.p >= '0' && *c.p <= '9')) {
      bool neg = *c.p == '-';
      if (neg) ++c.p;
      if (c.p >= c.e || *c.p < '0' || *c.p > '9') return false;
      int64_t n = 0;
      while (c.p < c.e && *c.p >= '0' && *c.p <= '9') {
        if (n > (INT64_MAX - 9) / 10) return false;
        n = n * 10 + (*c.p++ - '0');
      }
      // skip the fraction/exponent part if any
      while (c.p < c.e && (*c.p == '.' || *c.p == 'e' || *c.p == 'E' || *c.p == '+' || *c.p == '-' ||
                           (*c.p >= '0' && *c.p <= '9')))
        ++c.p;
      v.n = neg ? -n : n;
      v.t = Val::Num;
    } else if (c.e - c.p >= 4 && std::memcmp(c.p, "true", 4) == 0) {
      c.p += 4;
      v.n = 1;
      v.t = Val::Bool;
    } else if (c.e - c.p >= 5 && std::memcmp(c.p, "false", 5) == 0) {
      c.p += 5;
      v.t = Val::Bool;
    } else if (c.e - c.p >= 4 && std::memcmp(c.p, "null", 4) == 0) {
      c.p += 4;
    } else {
      return false;  // nested object/array: not supported
    }
    if (vals_.size() >= 64) return false;
    vals_.push_back(std::move(v));
    if (c.eat(',')) continue;
    if (c.eat('}')) return true;
    return false;
  }
}

const JsonObject::Val* JsonObject::find(const char* key) const {
  for (const auto& v : vals_)
    if (v.key == key) return &v;
  return nullptr;
}

bool JsonObject::getStr(const char* key, std::string& out) const {
  const Val* v = find(key);
  if (!v || v->t != Val::Str) return false;
  out = v->s;
  return true;
}

bool JsonObject::getNum(const char* key, int64_t& out) const {
  const Val* v = find(key);
  if (!v || (v->t != Val::Num && v->t != Val::Bool)) return false;
  out = v->n;
  return true;
}

bool JsonObject::has(const char* key) const { return find(key) != nullptr; }

}  // namespace rc
