// Minimal ZIP reader for EPUB: stored + deflate, no ZIP64, no encryption.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "reader_core/inflate.hpp"
#include "reader_core/util.hpp"

namespace rc {

struct ZipEntry {
  std::string name;
  uint32_t localOffset = 0;
  uint32_t compSize = 0;
  uint32_t size = 0;
  uint32_t crc = 0;
  uint16_t method = 0;
};

class ZipArchive {
 public:
  static constexpr size_t kMaxEntries = 4096;
  static constexpr size_t kMaxNameLen = 512;

  bool open(const std::string& path);
  void close();
  const std::vector<ZipEntry>& entries() const { return entries_; }
  // Find by exact name (case-sensitive, per the EPUB standard). -1 if not found.
  int find(const std::string& name) const;
  // Read the whole entry into out if size <= maxBytes. Checks CRC.
  bool readEntry(int index, std::string& out, size_t maxBytes);

  // Streamed partial reads (fixed RAM: 4 KB input + inflate state).
  class Stream {
   public:
    // Returns bytes read; 0 = end; -1 = error.
    long read(uint8_t* buf, size_t cap);
    bool ok() const { return !error_; }

   private:
    friend class ZipArchive;
    File* file_ = nullptr;
    const ZipEntry* entry_ = nullptr;
    uint32_t dataOffset_ = 0;
    uint32_t compRead_ = 0;
    uint32_t produced_ = 0;
    uint32_t crc_ = 0;
    uint8_t inBuf_[4096];
    size_t inPos_ = 0, inLen_ = 0;
    Inflater inflater_;
    bool ended_ = false;
    bool error_ = false;
    bool finish(long n);
  };
  bool openStream(int index, Stream& s);

 private:
  bool dataOffset(const ZipEntry& e, uint32_t& off);
  File file_;
  uint32_t fileSize_ = 0;
  std::vector<ZipEntry> entries_;
};

}  // namespace rc
