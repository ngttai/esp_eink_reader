#include "reader_core/util.hpp"

#include <atomic>
#include <cstring>
#include <unistd.h>
#include <vector>

namespace rc {

namespace {
std::atomic<uint32_t> g_epoch{0};
}

void filesInvalidate() { g_epoch.fetch_add(1); }

bool File::open(const std::string& path, const char* mode) {
  close();
  path_ = path;
  mode_ = mode;
  epoch_ = g_epoch.load();
  f_ = std::fopen(path.c_str(), mode);
  return f_ != nullptr;
}

bool File::live() {
  if (f_ && epoch_ != g_epoch.load()) {
    f_ = nullptr; // dead: left as it is (its FILE struct is lost, a few hundred bytes of PSRAM)
    epoch_ = g_epoch.load();
    if (mode_ == "rb") {
      f_ = std::fopen(path_.c_str(), "rb"); // every user of a long-lived handle reads at an offset (readAt)
    }
  }
  return f_ != nullptr;
}

void File::close() {
  if (live()) {
    std::fclose(f_);
  }
  f_ = nullptr;
}

size_t File::read(void* buf, size_t n) {
  if (!live() || n == 0) return 0;
  return std::fread(buf, 1, n, f_);
}

bool File::write(const void* buf, size_t n) {
  if (!live()) return false;
  if (n == 0) return true;
  return std::fwrite(buf, 1, n, f_) == n;
}

bool File::seek(uint32_t off) {
  if (!live()) return false;
  if (off > 0x7FFFFFFFu) return false;
  return std::fseek(f_, long(off), SEEK_SET) == 0;
}

bool File::flush() { return live() && std::fflush(f_) == 0; }

bool File::sync() {
  if (!live() || std::fflush(f_) != 0) return false;
  return fsync(fileno(f_)) == 0;
}

int64_t File::size() {
  if (!live()) return -1;
  long cur = std::ftell(f_);
  if (cur < 0 || std::fseek(f_, 0, SEEK_END) != 0) return -1;
  long end = std::ftell(f_);
  std::fseek(f_, cur, SEEK_SET);
  return end < 0 ? -1 : int64_t(end);
}

bool fileExists(const std::string& path) {
  FILE* f = std::fopen(path.c_str(), "rb");
  if (!f) return false;
  std::fclose(f);
  return true;
}

int64_t fileSize(const std::string& path) {
  File f;
  if (!f.open(path, "rb")) return -1;
  return f.size();
}

bool readWholeFile(const std::string& path, std::string& out, size_t maxBytes) {
  out.clear();
  File f;
  if (!f.open(path, "rb")) return false;
  int64_t sz = f.size();
  if (sz < 0 || uint64_t(sz) > maxBytes) return false;
  out.resize(size_t(sz));
  if (sz > 0 && !f.readExact(&out[0], size_t(sz))) {
    out.clear();
    return false;
  }
  return true;
}

bool writeFileAtomic(const std::string& path, const void* data, size_t len) {
  std::string tmp = path + ".tmp", bak = path + ".bak";
  restoreAtomic(path);
  std::remove(tmp.c_str());
  {
    File f;
    if (!f.open(tmp, "wb")) return false;
    if (!f.write(data, len) || !f.sync()) {
      f.close();
      std::remove(tmp.c_str());
      return false;
    }
  }
  std::remove(bak.c_str());
  bool had = fileExists(path);
  if (had && std::rename(path.c_str(), bak.c_str()) != 0) return false;
  if (std::rename(tmp.c_str(), path.c_str()) != 0) {
    if (had) std::rename(bak.c_str(), path.c_str());
    return false;
  }
  std::remove(bak.c_str());
  return true;
}

void restoreAtomic(const std::string& path) {
  if (fileExists(path)) {
    // Do not delete .tmp/.bak here: on power loss in the middle of f_rename, FatFs may leave 2 directory entries
    // pointing at 1 cluster chain (cross-link); unlinking 1 entry would destroy path's data.
    // writeFileAtomic cleans up on the next write.
    return;
  }
  std::string tmp = path + ".tmp", bak = path + ".bak";
  // A .bak means .tmp was fully written + fsynced before the rename.
  if (fileExists(bak)) {
    if (fileExists(tmp) && std::rename(tmp.c_str(), path.c_str()) == 0) {
      std::remove(bak.c_str());
      return;
    }
    std::rename(bak.c_str(), path.c_str());
    return;
  }
  // only .tmp and no .bak: the first write was interrupted after fsync, or midway -> discard
  std::remove(tmp.c_str());
}

// ---------------- UTF-8 ----------------
size_t utf8Decode(const char* s, size_t len, uint32_t& cp) {
  const auto* u = reinterpret_cast<const uint8_t*>(s);
  if (len == 0) {
    cp = kReplacementChar;
    return 0;
  }
  uint8_t c = u[0];
  if (c < 0x80) {
    cp = c;
    return 1;
  }
  size_t need;
  uint32_t min;
  if ((c & 0xE0) == 0xC0) {
    need = 1;
    cp = c & 0x1F;
    min = 0x80;
  } else if ((c & 0xF0) == 0xE0) {
    need = 2;
    cp = c & 0x0F;
    min = 0x800;
  } else if ((c & 0xF8) == 0xF0) {
    need = 3;
    cp = c & 0x07;
    min = 0x10000;
  } else {
    cp = kReplacementChar;
    return 1;
  }
  for (size_t k = 1; k <= need; ++k) {
    if (k >= len || (u[k] & 0xC0) != 0x80) {
      cp = kReplacementChar;
      return k;  // consume the valid bytes seen, do not swallow the next character's lead byte
    }
    cp = (cp << 6) | (u[k] & 0x3F);
  }
  if (cp < min || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = kReplacementChar;
  return need + 1;
}

void utf8Append(std::string& out, uint32_t cp) {
  if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) cp = kReplacementChar;
  if (cp < 0x80) {
    out.push_back(char(cp));
  } else if (cp < 0x800) {
    out.push_back(char(0xC0 | (cp >> 6)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(char(0xE0 | (cp >> 12)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  } else {
    out.push_back(char(0xF0 | (cp >> 18)));
    out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  }
}

bool utf8Valid(const char* s, size_t len, bool allowTruncatedTail) {
  size_t i = 0;
  while (i < len) {
    uint32_t cp;
    size_t n = utf8Decode(s + i, len - i, cp);
    if (cp == kReplacementChar) {
      // The text itself may contain a valid U+FFFD (EF BF BD).
      bool literal = n == 3 && uint8_t(s[i]) == 0xEF && uint8_t(s[i + 1]) == 0xBF && uint8_t(s[i + 2]) == 0xBD;
      if (!literal) {
        if (allowTruncatedTail && i + n >= len) return true;
        return false;
      }
    }
    i += n;
  }
  return true;
}

std::string utf8Sanitize(const char* s, size_t len) {
  std::string out;
  out.reserve(len);
  size_t i = 0;
  while (i < len) {
    uint32_t cp;
    size_t n = utf8Decode(s + i, len - i, cp);
    if (n == 0) break;
    if (cp < 0x20 && cp != '\t' && cp != '\n') {
      if (cp == '\r') {
        // drop CR
      } else {
        out.push_back(' ');
      }
    } else if (cp < 0x80) {
      out.push_back(char(cp));
    } else if (cp == kReplacementChar) {
      utf8Append(out, cp);
    } else {
      out.append(s + i, n);
    }
    i += n;
  }
  return out;
}

size_t utf8SafePrefix(const char* s, size_t len, size_t maxBytes) {
  if (len <= maxBytes) return len;
  size_t i = maxBytes;
  // back up to a character start (byte that is not 10xxxxxx)
  while (i > 0 && (uint8_t(s[i]) & 0xC0) == 0x80) --i;
  return i;
}

bool isSpaceCp(uint32_t cp) {
  return cp == ' ' || cp == '\t' || cp == 0xA0 || (cp >= 0x2000 && cp <= 0x200A);
}

// ---------------- hash ----------------
uint32_t fnv1a(const void* data, size_t len, uint32_t h) {
  const auto* p = static_cast<const uint8_t*>(data);
  for (size_t i = 0; i < len; ++i) {
    h ^= p[i];
    h *= 16777619u;
  }
  return h;
}

uint32_t crc32(const void* data, size_t len, uint32_t crc) {
  const auto* p = static_cast<const uint8_t*>(data);
  crc = ~crc;
  for (size_t i = 0; i < len; ++i) {
    crc ^= p[i];
    for (int k = 0; k < 8; ++k) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1u)));
  }
  return ~crc;
}

void putLe32(uint8_t* p, uint32_t v) {
  p[0] = uint8_t(v);
  p[1] = uint8_t(v >> 8);
  p[2] = uint8_t(v >> 16);
  p[3] = uint8_t(v >> 24);
}

std::string toLowerAscii(std::string s) {
  for (auto& c : s)
    if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
  return s;
}

std::string trim(const std::string& s) {
  size_t b = 0, e = s.size();
  while (b < e && (s[b] == ' ' || s[b] == '\t' || s[b] == '\r' || s[b] == '\n')) ++b;
  while (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t' || s[e - 1] == '\r' || s[e - 1] == '\n')) --e;
  return s.substr(b, e - b);
}

std::string resolveRelPath(const std::string& baseFile, const std::string& rel) {
  std::string joined;
  if (!rel.empty() && rel[0] == '/') {
    joined = rel.substr(1);
  } else {
    size_t slash = baseFile.rfind('/');
    joined = (slash == std::string::npos ? std::string() : baseFile.substr(0, slash + 1)) + rel;
  }
  std::vector<std::string> parts;
  size_t i = 0;
  while (i <= joined.size()) {
    size_t j = joined.find('/', i);
    if (j == std::string::npos) j = joined.size();
    std::string seg = joined.substr(i, j - i);
    if (seg == "..") {
      if (!parts.empty()) parts.pop_back();
    } else if (!seg.empty() && seg != ".") {
      parts.push_back(seg);
    }
    i = j + 1;
  }
  std::string out;
  for (size_t k = 0; k < parts.size(); ++k) {
    if (k) out.push_back('/');
    out += parts[k];
  }
  return out;
}

static int hexVal(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return c - 'a' + 10;
  if (c >= 'A' && c <= 'F') return c - 'A' + 10;
  return -1;
}

std::string percentDecode(const std::string& s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size()) {
      int h = hexVal(s[i + 1]);
      int l = hexVal(s[i + 2]);
      if (h >= 0 && l >= 0) {
        out.push_back(char(h * 16 + l));
        i += 2;
        continue;
      }
    }
    out.push_back(s[i]);
  }
  return out;
}

}  // namespace rc
