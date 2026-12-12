// reader_core: common utilities (file, UTF-8, hash). C++17, no IDF dependency.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

namespace rc {

// ---------- File: FILE* wrapper (runs on host and on VFS /sdcard) ----------
class File {
 public:
  File() = default;
  ~File() { close(); }
  File(const File&) = delete;
  File& operator=(const File&) = delete;
  File(File&& o) noexcept : f_(o.f_), epoch_(o.epoch_), path_(std::move(o.path_)), mode_(std::move(o.mode_)) {
    o.f_ = nullptr;
  }
  File& operator=(File&& o) noexcept {
    if (this != &o) {
      close();
      f_ = o.f_;
      epoch_ = o.epoch_;
      path_ = std::move(o.path_);
      mode_ = std::move(o.mode_);
      o.f_ = nullptr;
    }
    return *this;
  }

  bool open(const std::string& path, const char* mode);
  void close();
  bool isOpen() { return live(); }
  // Returns bytes read (may be < n on EOF/error).
  size_t read(void* buf, size_t n);
  // Read exactly n bytes; false if short.
  bool readExact(void* buf, size_t n) { return read(buf, n) == n; }
  bool readAt(uint32_t off, void* buf, size_t n) { return seek(off) && readExact(buf, n); }
  bool write(const void* buf, size_t n);
  bool seek(uint32_t off);
  bool flush();
  // fflush + fsync (push down to the SD card).
  bool sync();
  bool error() { return live() && std::ferror(f_); }
  // File size; -1 on error. Limited to 2 GiB (enough for books/dictionaries).
  int64_t size();
  FILE* raw() { return live() ? f_ : nullptr; }

 private:
  // False when not open. A handle from before filesInvalidate() is dropped (never closed: its descriptor may belong
  // to another file by now) and a read-only one opened again at the same path.
  bool live();

  FILE* f_ = nullptr;
  uint32_t epoch_ = 0;
  std::string path_;
  std::string mode_;
};

// The card was unmounted and mounted again (light sleep): every FILE* open before is dead.
void filesInvalidate();

bool fileExists(const std::string& path);
int64_t fileSize(const std::string& path);
// Read the whole file if its size <= maxBytes.
bool readWholeFile(const std::string& path, std::string& out, size_t maxBytes);
// Safe write on FAT (rename cannot overwrite): write path.tmp + fsync, path -> path.bak,
// path.tmp -> path, delete path.bak. Power loss at any step still leaves 1 complete copy.
bool writeFileAtomic(const std::string& path, const void* data, size_t len);
// Call before reading a file written with writeFileAtomic: recovers if the previous write was interrupted.
void restoreAtomic(const std::string& path);

// ---------- UTF-8 ----------
constexpr uint32_t kReplacementChar = 0xFFFD;

// Decode 1 code point at s[i] (len bytes remaining counted from s). Returns bytes consumed (>=1),
// cp = U+FFFD if the sequence is invalid (overlong, surrogate, >U+10FFFF, truncated).
size_t utf8Decode(const char* s, size_t len, uint32_t& cp);
void utf8Append(std::string& out, uint32_t cp);
// true if buf is valid UTF-8. allowTruncatedTail: accept a character cut off at the end of the buffer.
bool utf8Valid(const char* s, size_t len, bool allowTruncatedTail = false);
// Replace bad bytes with U+FFFD, drop C0 control characters except \t \n.
std::string utf8Sanitize(const char* s, size_t len);
// Length (bytes) of the longest prefix <= maxBytes that does not cut mid-character.
size_t utf8SafePrefix(const char* s, size_t len, size_t maxBytes);
bool isSpaceCp(uint32_t cp);

// ---------- Hash / numbers ----------
uint32_t fnv1a(const void* data, size_t len, uint32_t seed = 2166136261u);
uint32_t crc32(const void* data, size_t len, uint32_t crc = 0);
inline uint32_t be32(const uint8_t* p) {
  return (uint32_t(p[0]) << 24) | (uint32_t(p[1]) << 16) | (uint32_t(p[2]) << 8) | p[3];
}
inline uint16_t le16(const uint8_t* p) { return uint16_t(p[0] | (p[1] << 8)); }
inline uint32_t le32(const uint8_t* p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
void putLe32(uint8_t* p, uint32_t v);

std::string toLowerAscii(std::string s);
std::string trim(const std::string& s);
// Join paths: dir of base + rel, normalizing "./" and "../" (never escapes above the root).
std::string resolveRelPath(const std::string& baseFile, const std::string& rel);
// Decode %XX in an href.
std::string percentDecode(const std::string& s);

}  // namespace rc
