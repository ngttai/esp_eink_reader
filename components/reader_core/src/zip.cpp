#include "reader_core/zip.hpp"

#include <cstring>
#include <memory>

namespace rc {

static constexpr uint32_t kEocdSig = 0x06054b50;
static constexpr uint32_t kCdSig = 0x02014b50;
static constexpr uint32_t kLocalSig = 0x04034b50;

bool ZipArchive::open(const std::string& path) {
  close();
  if (!file_.open(path, "rb")) return false;
  int64_t sz = file_.size();
  if (sz < 22 || sz > 0x7FFFFFFF) return false;
  fileSize_ = uint32_t(sz);

  // Search for EOCD in the last 64 KB + 22 bytes (comment is at most 65535).
  uint32_t tail = fileSize_ < 65557u ? fileSize_ : 65557u;
  std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[tail]);
  if (!buf || !file_.readAt(fileSize_ - tail, buf.get(), tail)) return false;
  long eocd = -1;
  for (long i = long(tail) - 22; i >= 0; --i) {
    if (le32(buf.get() + i) == kEocdSig) {
      eocd = i;
      break;
    }
  }
  if (eocd < 0) return false;
  const uint8_t* e = buf.get() + eocd;
  uint16_t total = le16(e + 10);
  uint32_t cdSize = le32(e + 12);
  uint32_t cdOff = le32(e + 16);
  if (total == 0xFFFF || cdOff == 0xFFFFFFFFu) return false;  // ZIP64
  if (total > kMaxEntries) return false;
  uint32_t eocdAbs = fileSize_ - tail + uint32_t(eocd);
  if (cdOff > eocdAbs || cdSize > eocdAbs - cdOff) return false;
  buf.reset();

  std::unique_ptr<uint8_t[]> cd(new (std::nothrow) uint8_t[cdSize ? cdSize : 1]);
  if (!cd || (cdSize && !file_.readAt(cdOff, cd.get(), cdSize))) return false;
  entries_.reserve(total);
  uint32_t p = 0;
  for (uint16_t i = 0; i < total; ++i) {
    if (cdSize - p < 46) return false;
    const uint8_t* h = cd.get() + p;
    if (le32(h) != kCdSig) return false;
    uint16_t flags = le16(h + 8);
    ZipEntry ent;
    ent.method = le16(h + 10);
    ent.crc = le32(h + 16);
    ent.compSize = le32(h + 20);
    ent.size = le32(h + 24);
    uint16_t nameLen = le16(h + 28), extraLen = le16(h + 30), commentLen = le16(h + 32);
    ent.localOffset = le32(h + 42);
    uint32_t recLen = 46u + nameLen + extraLen + commentLen;
    if (recLen > cdSize - p) return false;
    p += recLen;
    if (nameLen == 0 || nameLen > kMaxNameLen) continue;
    if (flags & 0x1) continue;  // encrypted: skip
    if (ent.compSize == 0xFFFFFFFFu || ent.size == 0xFFFFFFFFu || ent.localOffset == 0xFFFFFFFFu) continue;
    if (ent.localOffset >= cdOff) continue;
    ent.name.assign(reinterpret_cast<const char*>(h + 46), nameLen);
    if (ent.name.find('\0') != std::string::npos) continue;
    entries_.push_back(std::move(ent));
  }
  return true;
}

void ZipArchive::close() {
  file_.close();
  entries_.clear();
  fileSize_ = 0;
}

int ZipArchive::find(const std::string& name) const {
  for (size_t i = 0; i < entries_.size(); ++i)
    if (entries_[i].name == name) return int(i);
  return -1;
}

bool ZipArchive::dataOffset(const ZipEntry& e, uint32_t& off) {
  uint8_t h[30];
  if (e.localOffset > fileSize_ - 30 || fileSize_ < 30) return false;
  if (!file_.readAt(e.localOffset, h, 30) || le32(h) != kLocalSig) return false;
  uint32_t d = e.localOffset + 30u + le16(h + 26) + le16(h + 28);
  if (d > fileSize_ || e.compSize > fileSize_ - d) return false;
  off = d;
  return true;
}

bool ZipArchive::openStream(int index, Stream& s) {
  if (index < 0 || size_t(index) >= entries_.size()) return false;
  const ZipEntry& e = entries_[index];
  if (e.method != 0 && e.method != 8) return false;
  if (e.method == 0 && e.compSize != e.size) return false;
  uint32_t off;
  if (!dataOffset(e, off)) return false;
  s.file_ = &file_;
  s.entry_ = &e;
  s.dataOffset_ = off;
  s.compRead_ = 0;
  s.produced_ = 0;
  s.crc_ = 0;
  s.inPos_ = s.inLen_ = 0;
  s.ended_ = false;
  s.error_ = false;
  if (e.method == 8 && !s.inflater_.reset()) return false;
  return true;
}

bool ZipArchive::Stream::finish(long n) {
  (void)n;
  ended_ = true;
  if (produced_ != entry_->size || crc_ != entry_->crc) {
    error_ = true;
    return false;
  }
  return true;
}

long ZipArchive::Stream::read(uint8_t* buf, size_t cap) {
  if (error_ || !entry_) return -1;
  if (ended_ || cap == 0) return 0;
  const ZipEntry& e = *entry_;
  if (e.method == 0) {
    uint32_t left = e.size - produced_;
    if (left == 0) return finish(0) ? 0 : -1;
    size_t n = cap < left ? cap : left;
    if (!file_->readAt(dataOffset_ + produced_, buf, n)) {
      error_ = true;
      return -1;
    }
    produced_ += uint32_t(n);
    crc_ = crc32(buf, n, crc_);
    return long(n);
  }
  size_t outLen = 0;
  while (outLen < cap) {
    if (inPos_ == inLen_ && compRead_ < e.compSize) {
      uint32_t left = e.compSize - compRead_;
      size_t n = left < sizeof(inBuf_) ? left : sizeof(inBuf_);
      if (!file_->readAt(dataOffset_ + compRead_, inBuf_, n)) {
        error_ = true;
        return -1;
      }
      compRead_ += uint32_t(n);
      inPos_ = 0;
      inLen_ = n;
    }
    size_t used = 0, got = 0;
    Inflater::Result r = inflater_.run(inBuf_ + inPos_, inLen_ - inPos_, used, buf + outLen, cap - outLen, got);
    inPos_ += used;
    outLen += got;
    // Block zip bombs: never output more than the declared size.
    if (uint64_t(produced_) + outLen > e.size) {
      error_ = true;
      return -1;
    }
    if (r == Inflater::Result::Error) {
      error_ = true;
      return -1;
    }
    if (r == Inflater::Result::End) {
      crc_ = crc32(buf, outLen, crc_);
      produced_ += uint32_t(outLen);
      if (!finish(0)) return -1;
      return long(outLen);
    }
    if (r == Inflater::Result::NeedInput && compRead_ >= e.compSize && inPos_ == inLen_) {
      error_ = true;  // compressed data truncated
      return -1;
    }
  }
  crc_ = crc32(buf, outLen, crc_);
  produced_ += uint32_t(outLen);
  return long(outLen);
}

bool ZipArchive::readEntry(int index, std::string& out, size_t maxBytes) {
  out.clear();
  if (index < 0 || size_t(index) >= entries_.size()) return false;
  if (entries_[index].size > maxBytes) return false;
  std::unique_ptr<Stream> s(new (std::nothrow) Stream);
  if (!s || !openStream(index, *s)) return false;
  out.resize(entries_[index].size);
  size_t pos = 0;
  for (;;) {
    uint8_t tmp[1];
    uint8_t* dst = pos < out.size() ? reinterpret_cast<uint8_t*>(&out[pos]) : tmp;
    size_t cap = pos < out.size() ? out.size() - pos : 1;
    long n = s->read(dst, cap);
    if (n < 0) {
      out.clear();
      return false;
    }
    if (n == 0) break;
    if (dst == tmp) {  // exceeds declared size
      out.clear();
      return false;
    }
    pos += size_t(n);
  }
  if (pos != out.size()) {
    out.clear();
    return false;
  }
  return true;
}

}  // namespace rc
