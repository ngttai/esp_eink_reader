// StarDict dictionary (.ifo/.idx/.dict or .dict.dz). The index is not fully loaded into RAM:
// sidecar <base>.ridx stores the offset of every kSample-th entry; only the sample array is in RAM.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "reader_core/util.hpp"

namespace rc {

// Dictzip reader (gzip with RA field, split into independent chunks).
class DictZip {
 public:
  bool open(const std::string& path);
  void close();
  // Read [off, off+len) of the decompressed data.
  bool read(uint32_t off, uint32_t len, std::string& out);
  uint32_t chunkLen() const { return chlen_; }
  size_t chunkCount() const { return offs_.empty() ? 0 : offs_.size() - 1; }

 private:
  bool loadChunk(size_t idx);
  File f_;
  uint32_t chlen_ = 0;
  std::vector<uint32_t> offs_;  // file offset of each chunk, last element = end of data
  std::unique_ptr<uint8_t[]> comp_, plain_;
  size_t cached_ = SIZE_MAX;
  uint32_t cachedLen_ = 0;
};

class StarDict {
 public:
  static constexpr uint32_t kSample = 64;
  static constexpr size_t kMaxWord = 256;
  static constexpr uint32_t kMaxDefinition = 64 * 1024;

  enum class Result { Found, NotFound, Error };

  // ifoPath: path to the .ifo. cacheDir: where to write the .ridx (empty = next to the .idx).
  bool open(const std::string& ifoPath, const std::string& cacheDir = "");
  void close();
  const std::string& name() const { return name_; }
  uint32_t wordCount() const { return wordCount_; }
  const std::string& lastError() const { return err_; }
  bool sidecarBuilt() const { return built_; }  // this open had to rebuild the sidecar
  size_t ramBytes() const { return samples_.capacity() * sizeof(uint32_t); }

  // Exact lookup (ASCII case-insensitive), then tries variants (-s, -es, -ed, -ing, ...).
  Result lookup(const std::string& word, std::string& headword, std::string& definition);
  // Look up the exact word (no variants).
  Result lookupExact(const std::string& word, std::string& headword, std::string& definition);
  // Suggestions: at most the first n words >= prefix.
  bool suggest(const std::string& prefix, size_t n, std::vector<std::string>& out);

  // StarDict-style comparison: ascii-casecmp, strcmp on a tie.
  static int compare(const char* a, const char* b);
  static int casecmp(const char* a, const char* b);
  // Clean a user-selected word: strip leading/trailing punctuation, whitespace.
  static std::string cleanWord(const std::string& w);

 private:
  struct Entry {
    std::string word;
    uint32_t off = 0, size = 0;
  };
  bool buildSamples(const std::string& ridxPath);
  bool loadSidecar(const std::string& ridxPath);
  // Read the entry at an .idx offset. next = offset of the following entry.
  bool readEntryAt(uint32_t off, Entry& e, uint32_t& next);
  // offset of the last sample entry with word <= target (per compare). 0 if none.
  uint32_t lowerSample(const char* target);
  bool readDefinition(uint32_t off, uint32_t size, std::string& out);
  std::string extractText(const std::string& raw) const;

  std::string base_, name_, sameType_, err_;
  uint32_t wordCount_ = 0, idxSize_ = 0, suffix_ = 8;
  File idx_, dict_;
  bool dz_ = false;
  DictZip dzr_;
  std::vector<uint32_t> samples_;
  bool built_ = false;
  uint32_t idxHeadCrc_ = 0;  // CRC of the first 4 KB of .idx: sidecar must match
  // .idx read buffer (on heap)
  std::unique_ptr<uint8_t[]> buf_;
  uint32_t bufOff_ = 0, bufLen_ = 0;
  static constexpr uint32_t kBuf = 4096;
  bool fill(uint32_t off);
};

}  // namespace rc
