// Minimal flat JSON (1 object, values: string, integer, bool, null). Enough for progress/notes files.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace rc {

class JsonWriter {
 public:
  void str(const char* key, const std::string& v);
  void num(const char* key, int64_t v);
  void boolean(const char* key, bool v);
  std::string finish();  // returns "{...}" (1 line, no '\n')
  static void escape(const std::string& in, std::string& out);

 private:
  void keyPart(const char* key);
  std::string s_;
};

class JsonObject {
 public:
  // false if not a valid flat object. Strings are UTF-8 checked (error -> U+FFFD).
  bool parse(const char* s, size_t len);
  bool getStr(const char* key, std::string& out) const;
  bool getNum(const char* key, int64_t& out) const;
  bool has(const char* key) const;

 private:
  struct Val {
    std::string key, s;
    int64_t n = 0;
    enum { Str, Num, Bool, Null } t = Null;
  };
  const Val* find(const char* key) const;
  std::vector<Val> vals_;
};

}  // namespace rc
