#include "reader_core/stardict.hpp"

#include <cstdlib>
#include <cstring>

#include "reader_core/inflate.hpp"
#include "reader_core/xml.hpp"

namespace rc {

// ======================= DictZip =======================
void DictZip::close() {
  f_.close();
  offs_.clear();
  offs_.shrink_to_fit();
  comp_.reset();
  plain_.reset();
  cached_ = SIZE_MAX;
  chlen_ = 0;
}

bool DictZip::open(const std::string& path) {
  close();
  if (!f_.open(path, "rb")) return false;
  int64_t fsz = f_.size();
  if (fsz < 18 || fsz > 0x7FFFFFFF) return false;
  uint8_t h[12];
  if (!f_.readAt(0, h, 12)) return false;
  if (h[0] != 0x1F || h[1] != 0x8B || h[2] != 8) return false;
  uint8_t flg = h[3];
  if (!(flg & 4)) return false;  // no FEXTRA -> not dictzip
  uint16_t xlen = le16(h + 10);
  std::vector<uint8_t> extra(xlen);
  if (xlen && !f_.readExact(extra.data(), xlen)) return false;
  uint32_t chcnt = 0;
  bool found = false;
  for (size_t p = 0; p + 4 <= extra.size();) {
    uint8_t si1 = extra[p], si2 = extra[p + 1];
    uint16_t len = le16(&extra[p + 2]);
    if (p + 4 + len > extra.size()) return false;
    const uint8_t* d = &extra[p + 4];
    if (si1 == 'R' && si2 == 'A' && len >= 6) {
      uint16_t ver = le16(d);
      chlen_ = le16(d + 2);
      chcnt = le16(d + 4);
      if (ver != 1 || chlen_ == 0 || chcnt == 0 || len < 6 + 2 * chcnt) return false;
      offs_.resize(size_t(chcnt) + 1);
      uint32_t pos = 0;  // temporary, base added later
      offs_[0] = 0;
      for (uint32_t i = 0; i < chcnt; ++i) {
        pos += le16(d + 6 + 2 * i);
        offs_[i + 1] = pos;
      }
      found = true;
    }
    p += 4 + len;
  }
  if (!found) return false;
  uint32_t pos = 12u + xlen;
  auto skipZ = [&](void) -> bool {
    for (int k = 0; k < 4096; ++k) {
      uint8_t c;
      if (!f_.readAt(pos++, &c, 1)) return false;
      if (c == 0) return true;
    }
    return false;
  };
  if ((flg & 8) && !skipZ()) return false;
  if ((flg & 16) && !skipZ()) return false;
  if (flg & 2) pos += 2;
  uint32_t maxComp = 0;
  for (size_t i = 0; i < offs_.size(); ++i) {
    if (i) {
      uint32_t c = offs_[i] - offs_[i - 1];
      if (c > maxComp) maxComp = c;
    }
    offs_[i] += pos;
  }
  if (offs_.back() > uint64_t(fsz)) return false;
  comp_.reset(new (std::nothrow) uint8_t[maxComp ? maxComp : 1]);
  plain_.reset(new (std::nothrow) uint8_t[chlen_]);
  return comp_ && plain_;
}

bool DictZip::loadChunk(size_t idx) {
  if (idx == cached_) return true;
  cached_ = SIZE_MAX;
  uint32_t csz = offs_[idx + 1] - offs_[idx];
  if (csz && !f_.readAt(offs_[idx], comp_.get(), csz)) return false;
  long n = Inflater::inflateBlock(comp_.get(), csz, plain_.get(), chlen_);
  if (n < 0) return false;
  cachedLen_ = uint32_t(n);
  cached_ = idx;
  return true;
}

bool DictZip::read(uint32_t off, uint32_t len, std::string& out) {
  out.clear();
  if (len == 0) return true;
  if (offs_.empty()) return false;
  uint64_t end = uint64_t(off) + len;
  uint64_t total = uint64_t(chunkCount()) * chlen_;
  if (end > total) return false;
  out.reserve(len);
  uint64_t cur = off;
  while (cur < end) {
    size_t c = size_t(cur / chlen_);
    if (!loadChunk(c)) return false;
    uint32_t in = uint32_t(cur - uint64_t(c) * chlen_);
    if (in >= cachedLen_) return false;  // chunk shorter than expected: corrupt
    uint64_t take = cachedLen_ - in;
    if (take > end - cur) take = end - cur;
    out.append(reinterpret_cast<const char*>(plain_.get()) + in, size_t(take));
    cur += take;
  }
  return true;
}

// ======================= StarDict =======================
int StarDict::casecmp(const char* a, const char* b) {
  for (;; ++a, ++b) {
    unsigned char x = uint8_t(*a), y = uint8_t(*b);
    if (x >= 'A' && x <= 'Z') x = uint8_t(x - 'A' + 'a');
    if (y >= 'A' && y <= 'Z') y = uint8_t(y - 'A' + 'a');
    if (x != y || !x) return int(x) - int(y);
  }
}

int StarDict::compare(const char* a, const char* b) {
  int c = casecmp(a, b);
  return c ? c : std::strcmp(a, b);
}

std::string StarDict::cleanWord(const std::string& w) {
  std::string s = utf8Sanitize(w.data(), w.size());
  auto isPunctAscii = [](char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '.' || c == ',' || c == ';' || c == ':' || c == '!' ||
           c == '?' || c == '"' || c == '\'' || c == '(' || c == ')' || c == '[' || c == ']' || c == '{' ||
           c == '}' || c == '*' || c == '_' || c == '<' || c == '>';
  };
  static const char* kUni[] = {"\xE2\x80\x9C", "\xE2\x80\x9D", "\xE2\x80\x98", "\xE2\x80\x99", "\xC2\xAB",
                               "\xC2\xBB",     "\xE2\x80\xA6", "\xE2\x80\x94", "\xE2\x80\x93", "\xC2\xA0",
                               "\xE3\x80\x82", "\xEF\xBC\x8C", "\xE3\x80\x81"};
  bool changed = true;
  while (changed && !s.empty()) {
    changed = false;
    if (isPunctAscii(s.front())) {
      s.erase(0, 1);
      changed = true;
      continue;
    }
    if (!s.empty() && isPunctAscii(s.back())) {
      s.pop_back();
      changed = true;
      continue;
    }
    for (const char* u : kUni) {
      size_t n = std::strlen(u);
      if (s.size() >= n && s.compare(0, n, u) == 0) {
        s.erase(0, n);
        changed = true;
        break;
      }
      if (s.size() >= n && s.compare(s.size() - n, n, u) == 0) {
        s.resize(s.size() - n);
        changed = true;
        break;
      }
    }
  }
  if (s.size() > kMaxWord) s.resize(utf8SafePrefix(s.data(), s.size(), kMaxWord));
  return s;
}

void StarDict::close() {
  idx_.close();
  dict_.close();
  samples_.clear();
  samples_.shrink_to_fit();
  dzr_.close();
  dz_ = false;
  buf_.reset();
  bufOff_ = bufLen_ = 0;
  name_.clear();
  sameType_.clear();
  wordCount_ = 0;
  idxSize_ = 0;
  suffix_ = 8;
}

bool StarDict::open(const std::string& ifoPath, const std::string& cacheDir) {
  close();
  err_.clear();
  built_ = false;
  if (ifoPath.size() < 5 || toLowerAscii(ifoPath.substr(ifoPath.size() - 4)) != ".ifo") {
    err_ = "cần đường dẫn .ifo";
    return false;
  }
  base_ = ifoPath.substr(0, ifoPath.size() - 4);
  std::string ifo;
  if (!readWholeFile(ifoPath, ifo, 64 * 1024)) {
    err_ = "không đọc được .ifo";
    return false;
  }
  if (ifo.compare(0, 22, "StarDict's dict ifo fi") != 0) {
    err_ = ".ifo sai chữ ký";
    return false;
  }
  uint32_t idxFileSize = 0, offBits = 32;
  size_t p = 0;
  while (p < ifo.size()) {
    size_t nl = ifo.find('\n', p);
    if (nl == std::string::npos) nl = ifo.size();
    std::string line = trim(ifo.substr(p, nl - p));
    p = nl + 1;
    size_t eq = line.find('=');
    if (eq == std::string::npos) continue;
    std::string k = line.substr(0, eq), v = line.substr(eq + 1);
    if (k == "bookname") name_ = utf8Sanitize(v.data(), v.size());
    else if (k == "wordcount") wordCount_ = uint32_t(std::strtoul(v.c_str(), nullptr, 10));
    else if (k == "idxfilesize") idxFileSize = uint32_t(std::strtoul(v.c_str(), nullptr, 10));
    else if (k == "idxoffsetbits") offBits = uint32_t(std::strtoul(v.c_str(), nullptr, 10));
    else if (k == "sametypesequence") sameType_ = v;
  }
  if (offBits != 32 && offBits != 64) {
    err_ = "idxoffsetbits lạ";
    return false;
  }
  suffix_ = offBits == 64 ? 12 : 8;
  if (!idx_.open(base_ + ".idx", "rb")) {
    err_ = "thiếu .idx (không hỗ trợ .idx.gz)";
    return false;
  }
  int64_t isz = idx_.size();
  if (isz <= 0 || isz > 0x7FFFFFFF) {
    err_ = ".idx rỗng/quá lớn";
    return false;
  }
  idxSize_ = uint32_t(isz);
  (void)idxFileSize;  // some dictionaries record it wrong; use the real size
  if (dict_.open(base_ + ".dict", "rb")) {
    dz_ = false;
  } else if (dzr_.open(base_ + ".dict.dz")) {
    dz_ = true;
  } else {
    err_ = "thiếu .dict hoặc .dict.dz hỏng";
    return false;
  }
  buf_.reset(new (std::nothrow) uint8_t[kBuf]);
  if (!buf_) {
    err_ = "hết RAM";
    return false;
  }
  {
    uint32_t n = idxSize_ < kBuf ? idxSize_ : kBuf;
    if (!idx_.readAt(0, buf_.get(), n)) {
      err_ = "lỗi đọc .idx";
      return false;
    }
    idxHeadCrc_ = crc32(buf_.get(), n);
    bufOff_ = 0;
    bufLen_ = n;
  }
  std::string ridx;
  if (cacheDir.empty()) {
    ridx = base_ + ".ridx";
  } else {
    size_t s = base_.find_last_of('/');
    ridx = cacheDir + "/" + (s == std::string::npos ? base_ : base_.substr(s + 1)) + ".ridx";
  }
  if (!loadSidecar(ridx) && !buildSamples(ridx)) {
    if (err_.empty()) err_ = ".idx hỏng";
    return false;
  }
  return true;
}

bool StarDict::fill(uint32_t off) {
  if (off >= idxSize_) return false;
  uint32_t n = idxSize_ - off < kBuf ? idxSize_ - off : kBuf;
  if (!idx_.readAt(off, buf_.get(), n)) return false;
  bufOff_ = off;
  bufLen_ = n;
  return true;
}

bool StarDict::readEntryAt(uint32_t off, Entry& e, uint32_t& next) {
  if (off >= idxSize_) return false;
  const uint32_t need = uint32_t(kMaxWord) + 1 + suffix_;
  if (off < bufOff_ || off >= bufOff_ + bufLen_ ||
      (off + need > bufOff_ + bufLen_ && bufOff_ + bufLen_ < idxSize_)) {
    if (!fill(off)) return false;
  }
  const uint8_t* p = buf_.get() + (off - bufOff_);
  uint32_t avail = bufOff_ + bufLen_ - off;
  uint32_t lim = avail < kMaxWord + 1 ? avail : uint32_t(kMaxWord + 1);
  const void* z = std::memchr(p, 0, lim);
  if (!z) return false;  // word too long or file truncated
  uint32_t wl = uint32_t(static_cast<const uint8_t*>(z) - p);
  if (avail < wl + 1 + suffix_) return false;
  e.word.assign(reinterpret_cast<const char*>(p), wl);
  const uint8_t* s = p + wl + 1;
  if (suffix_ == 12) {
    if (be32(s) != 0) return false;  // offset > 4 GiB
    e.off = be32(s + 4);
    e.size = be32(s + 8);
  } else {
    e.off = be32(s);
    e.size = be32(s + 4);
  }
  next = off + wl + 1 + suffix_;
  return true;
}

// Sidecar: "RCSI" | ver | idxSize | entries | sample | nSamples | idxHeadCrc | samples... | crc32
static constexpr uint32_t kSiMagic = 0x49534352;
static constexpr uint32_t kSiVer = 2;
static constexpr size_t kSiHdr = 28;

bool StarDict::loadSidecar(const std::string& path) {
  restoreAtomic(path);
  File f;
  if (!f.open(path, "rb")) return false;
  uint8_t h[kSiHdr];
  if (!f.readExact(h, kSiHdr)) return false;
  if (le32(h) != kSiMagic || le32(h + 4) != kSiVer || le32(h + 8) != idxSize_ || le32(h + 16) != kSample ||
      le32(h + 24) != idxHeadCrc_)
    return false;
  uint32_t entries = le32(h + 12), n = le32(h + 20);
  if (n == 0 || n != (entries + kSample - 1) / kSample || n > idxSize_ / 10 + 1) return false;
  int64_t fsz = f.size();
  if (fsz < 0 || uint64_t(fsz) != kSiHdr + uint64_t(n) * 4 + 4) return false;  // allocate based on the real file
  std::vector<uint8_t> body(size_t(n) * 4 + 4);
  if (!f.readExact(body.data(), body.size())) return false;
  uint32_t crc = crc32(h, kSiHdr);
  crc = crc32(body.data(), size_t(n) * 4, crc);
  if (crc != le32(&body[size_t(n) * 4])) return false;
  samples_.resize(n);
  for (uint32_t i = 0; i < n; ++i) {
    samples_[i] = le32(&body[i * 4]);
    if (samples_[i] >= idxSize_ || (i && samples_[i] <= samples_[i - 1]) || (i == 0 && samples_[0] != 0)) {
      samples_.clear();
      return false;
    }
  }
  wordCount_ = entries;
  return true;
}

bool StarDict::buildSamples(const std::string& path) {
  samples_.clear();
  built_ = true;
  uint32_t off = 0, count = 0;
  Entry e;
  while (off < idxSize_) {
    uint32_t next;
    if (!readEntryAt(off, e, next)) {
      err_ = ".idx hỏng tại offset " + std::to_string(off);
      samples_.clear();
      return false;
    }
    if (count % kSample == 0) samples_.push_back(off);
    ++count;
    off = next;
  }
  if (count == 0) {
    err_ = ".idx rỗng";
    return false;
  }
  wordCount_ = count;
  samples_.shrink_to_fit();
  // write the sidecar (a write error does not block lookups)
  std::vector<uint8_t> out(kSiHdr + samples_.size() * 4 + 4);
  putLe32(&out[0], kSiMagic);
  putLe32(&out[4], kSiVer);
  putLe32(&out[8], idxSize_);
  putLe32(&out[12], count);
  putLe32(&out[16], kSample);
  putLe32(&out[20], uint32_t(samples_.size()));
  putLe32(&out[24], idxHeadCrc_);
  for (size_t i = 0; i < samples_.size(); ++i) putLe32(&out[kSiHdr + i * 4], samples_[i]);
  putLe32(&out[out.size() - 4], crc32(out.data(), out.size() - 4));
  writeFileAtomic(path, out.data(), out.size());
  return true;
}

uint32_t StarDict::lowerSample(const char* target) {
  // last sample with word <= target, then back up 1 more sample to catch words equal when ignoring case
  size_t lo = 0, hi = samples_.size();
  Entry e;
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    uint32_t nx;
    if (!readEntryAt(samples_[mid], e, nx)) return 0;
    if (compare(e.word.c_str(), target) <= 0)
      lo = mid + 1;
    else
      hi = mid;
  }
  // lo = number of samples <= target
  size_t i = lo >= 2 ? lo - 2 : 0;
  return samples_.empty() ? 0 : samples_[i];
}

std::string StarDict::extractText(const std::string& raw) const {
  auto strip = [](const std::string& s, bool markup) {
    std::string clean = utf8Sanitize(s.data(), s.size());
    if (!markup) return clean;
    std::string t;  // strip tags, then decode entities, then sanitize again (&#1; must not leak a control char)
    for (size_t i = 0; i < clean.size(); ++i) {
      if (clean[i] == '<') {
        size_t e = clean.find('>', i);
        if (e == std::string::npos) break;
        std::string tag = toLowerAscii(clean.substr(i + 1, e - i - 1));
        if (tag == "br" || tag == "br/" || tag == "br /" || tag == "/p" || tag == "/div" || tag == "/li")
          t.push_back('\n');
        i = e;
      } else {
        t.push_back(clean[i]);
      }
    }
    std::string dec;
    XmlParser::decodeEntities(t.data(), t.size(), dec);
    return utf8Sanitize(dec.data(), dec.size());
  };
  auto isText = [](char t) { return std::strchr("mltgxykwh", t) != nullptr; };
  auto isMarkup = [](char t) { return t == 'g' || t == 'x' || t == 'h'; };
  std::string out;
  auto add = [&](char t, const std::string& d) {
    if (!isText(t) || d.empty()) return;
    if (!out.empty()) out.push_back('\n');
    out += strip(d, isMarkup(t));
  };
  const char* p = raw.data();
  size_t n = raw.size(), i = 0;
  if (!sameType_.empty()) {
    for (size_t k = 0; k < sameType_.size() && i <= n; ++k) {
      char t = sameType_[k];
      bool last = k + 1 == sameType_.size();
      if (last) {
        add(t, raw.substr(i));
        break;
      }
      if (t >= 'a' && t <= 'z') {
        const void* z = std::memchr(p + i, 0, n - i);
        size_t e = z ? size_t(static_cast<const char*>(z) - p) : n;
        add(t, raw.substr(i, e - i));
        i = e + 1;
      } else {
        if (n - i < 4) break;
        uint32_t sz = be32(reinterpret_cast<const uint8_t*>(p + i));
        i += 4;
        if (sz > n - i) break;
        i += sz;
      }
    }
  } else {
    while (i < n) {
      char t = p[i++];
      if (t >= 'a' && t <= 'z') {
        const void* z = std::memchr(p + i, 0, n - i);
        size_t e = z ? size_t(static_cast<const char*>(z) - p) : n;
        add(t, raw.substr(i, e - i));
        i = e + 1;
      } else if (t >= 'A' && t <= 'Z') {
        if (n - i < 4) break;
        uint32_t sz = be32(reinterpret_cast<const uint8_t*>(p + i));
        i += 4;
        if (sz > n - i) break;
        i += sz;
      } else {
        break;
      }
    }
  }
  return out;
}

bool StarDict::readDefinition(uint32_t off, uint32_t size, std::string& out) {
  out.clear();
  if (size > kMaxDefinition) size = kMaxDefinition;  // truncate overlong definitions
  std::string raw;
  if (dz_) {
    if (!dzr_.read(off, size, raw)) return false;
  } else {
    int64_t dsz = dict_.size();
    if (dsz < 0 || uint64_t(off) + size > uint64_t(dsz)) return false;
    raw.resize(size);
    if (size && !dict_.readAt(off, &raw[0], size)) return false;
  }
  out = extractText(raw);
  return true;
}

StarDict::Result StarDict::lookupExact(const std::string& word, std::string& headword, std::string& definition) {
  headword.clear();
  definition.clear();
  if (samples_.empty()) return Result::Error;
  if (word.empty() || word.size() > kMaxWord || word.find('\0') != std::string::npos) return Result::NotFound;
  const char* target = word.c_str();
  uint32_t off = lowerSample(target);
  Entry e, cand;
  bool haveCand = false;
  for (uint32_t scanned = 0; off < idxSize_ && scanned < 3 * kSample; ++scanned) {
    uint32_t next;
    if (!readEntryAt(off, e, next)) return Result::Error;
    int c = casecmp(e.word.c_str(), target);
    if (c == 0) {
      if (std::strcmp(e.word.c_str(), target) == 0) {
        cand = e;
        haveCand = true;
        break;
      }
      if (!haveCand) {
        cand = e;
        haveCand = true;
      }
    } else if (c > 0) {
      break;
    }
    off = next;
  }
  if (!haveCand) return Result::NotFound;
  headword = utf8Sanitize(cand.word.data(), cand.word.size());
  return readDefinition(cand.off, cand.size, definition) ? Result::Found : Result::Error;
}

StarDict::Result StarDict::lookup(const std::string& raw, std::string& headword, std::string& definition) {
  std::string w = cleanWord(raw);
  Result r = lookupExact(w, headword, definition);
  if (r != Result::NotFound) return r;
  std::string low = toLowerAscii(w);
  std::vector<std::string> v;
  auto ends = [&](const char* suf) {
    size_t n = std::strlen(suf);
    return low.size() > n + 1 && low.compare(low.size() - n, n, suf) == 0;
  };
  auto cut = [&](size_t n) { return low.substr(0, low.size() - n); };
  if (ends("'s")) v.push_back(cut(2));
  if (ends("ies")) v.push_back(cut(3) + "y");
  if (ends("es")) v.push_back(cut(2));
  if (ends("s")) v.push_back(cut(1));
  if (ends("ed")) {
    v.push_back(cut(2));
    v.push_back(cut(1));
  }
  if (ends("ing")) {
    v.push_back(cut(3));
    v.push_back(cut(3) + "e");
    std::string b = cut(3);
    if (b.size() >= 2 && b[b.size() - 1] == b[b.size() - 2]) v.push_back(b.substr(0, b.size() - 1));
  }
  for (const auto& cand : v) {
    r = lookupExact(cand, headword, definition);
    if (r != Result::NotFound) return r;
  }
  return Result::NotFound;
}

bool StarDict::suggest(const std::string& prefix, size_t n, std::vector<std::string>& out) {
  out.clear();
  if (samples_.empty() || prefix.empty() || prefix.size() > kMaxWord) return false;
  uint32_t off = lowerSample(prefix.c_str());
  Entry e;
  std::string lp = toLowerAscii(prefix);
  for (uint32_t scanned = 0; off < idxSize_ && out.size() < n && scanned < 3 * kSample + n; ++scanned) {
    uint32_t next;
    if (!readEntryAt(off, e, next)) return false;
    std::string head = toLowerAscii(e.word.substr(0, lp.size()));
    int c = std::strcmp(head.c_str(), lp.c_str());
    if (c == 0) out.push_back(utf8Sanitize(e.word.data(), e.word.size()));
    else if (c > 0) break;  // casecmp order => lowercase prefix is non-decreasing
    off = next;
  }
  return true;
}

}  // namespace rc
