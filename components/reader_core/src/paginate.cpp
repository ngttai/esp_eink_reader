#include "reader_core/paginate.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "reader_core/json.hpp"

namespace rc {

namespace {
constexpr uint32_t kAlgoVersion = 1;

// Closing punctuation: must not start a line -> allowed to "hang" at the end of the line.
bool isClosingPunct(uint32_t cp) {
  switch (cp) {
    case ',': case '.': case ';': case ':': case '!': case '?': case ')': case ']': case '}':
    case 0x201D: case 0x2019:
    case 0x2026:
      return true;
    default:
      return false;
  }
}
}  // namespace

int Paginator::spaceWidth(uint8_t style) {
  uint8_t s = style & 7;
  if (spaceW_[s] < 0) spaceW_[s] = std::max(0, m_.measure(" ", 1, style));
  return spaceW_[s];
}

Paginator::Break Paginator::breakLine(const Paragraph& para, uint32_t offset, int maxW) {
  const std::string& t = para.text;
  const char* s = t.data();
  const uint32_t len = uint32_t(t.size());
  uint32_t pos = offset;
  if (maxW < 1) maxW = 1;
  int w = 0;
  // best break point seen so far
  uint32_t brkEnd = 0, brkNext = 0;
  int brkW = 0;
  bool haveBrk = false;

  while (pos < len) {
    uint32_t cp;
    uint32_t n = uint32_t(utf8Decode(s + pos, len - pos, cp));
    if (n == 0) break;
    uint8_t style = para.styleAt(pos);
    if (cp == '\n') return Break{pos, pos + 1, w};
    if (cp == ' ' || cp == '\t') {
      int sw = spaceWidth(style);
      if (w + sw > maxW && pos > offset) {
        uint32_t nx = pos;
        while (nx < len && (s[nx] == ' ' || s[nx] == '\t')) ++nx;
        return Break{pos, nx, w};
      }
      brkEnd = pos;
      brkW = w;
      w += sw;
      pos += n;
      brkNext = pos;
      haveBrk = true;
      continue;
    }
    if (isClosingPunct(cp)) {
      int cw = m_.measure(s + pos, n, style);
      // closing punctuation hangs, but only 1 mark past the margin (w <= maxW before it)
      if (w + cw > maxW && pos > offset && w > maxW) {
        if (haveBrk) return Break{brkEnd, brkNext, brkW};
        return Break{pos, pos, w};
      }
      w += cw;
      pos += n;
      brkEnd = brkNext = pos;
      brkW = w;
      haveBrk = true;
      continue;
    }
    // Word: runs until whitespace / '\n' / style change
    uint32_t e = pos;
    while (e < len) {
      uint32_t c2;
      uint32_t n2 = uint32_t(utf8Decode(s + e, len - e, c2));
      if (n2 == 0 || c2 == ' ' || c2 == '\t' || c2 == '\n') break;
      if (e > pos && para.styleAt(e) != style) break;
      e += n2;
      if (c2 == '-' || c2 == 0x2014 || c2 == '/') break;  // allow a break after a hyphen
    }
    int ww = m_.measure(s + pos, e - pos, style);
    if (w + ww <= maxW) {
      w += ww;
      pos = e;
      uint32_t last = pos > 0 ? uint8_t(s[pos - 1]) : 0;
      if (last == '-' || last == '/' || (pos >= 3 && std::memcmp(s + pos - 3, "\xE2\x80\x94", 3) == 0)) {
        brkEnd = brkNext = pos;
        brkW = w;
        haveBrk = true;
      }
      continue;
    }
    if (haveBrk) return Break{brkEnd, brkNext, brkW};
    // Word longer than the whole line: cut by character (at least 1 character)
    uint32_t q = pos;
    while (q < e) {
      uint32_t c3;
      uint32_t n3 = uint32_t(utf8Decode(s + q, e - q, c3));
      int cw = m_.measure(s + q, n3, style);
      if (w + cw > maxW && q > offset) break;
      w += cw;
      q += n3;
    }
    return Break{q, q, w};
  }
  return Break{len, len, w};
}

Page Paginator::layoutPage(const Chapter& ch, uint32_t chapterIndex, Position start) {
  Page pg;
  start.chapter = chapterIndex;
  pg.start = start;
  int y = 0;
  uint32_t pi = start.para;
  uint32_t off = start.offset;
  const uint32_t np = uint32_t(ch.paras.size());
  bool first = true;
  // bad position (inside a UTF-8 character): move to the start of the next character
  if (pi < np)
    while (off < ch.paras[pi].text.size() && (uint8_t(ch.paras[pi].text[off]) & 0xC0) == 0x80) ++off;
  while (pi < np) {
    const Paragraph& p = ch.paras[pi];
    if (off >= p.text.size() && p.kind != ParaKind::Image) {
      ++pi;
      off = 0;
      continue;
    }
    int lh = std::max(1, m_.lineHeight(p.kind, p.level));
    if (off == 0 && !first) {
      if (y + p_.paraSpacing + lh > p_.height) break;
      y += p_.paraSpacing;
    }
    if (p.kind == ParaKind::Image) {
      // Image + caption block: kept whole.
      std::vector<Line> blk;
      int by = 0;
      Line img;
      img.para = pi;
      img.image = true;
      img.height = std::min(p_.imageHeight, p_.height);
      blk.push_back(img);
      by += img.height;
      uint32_t o = 0;
      while (o < p.text.size()) {
        Break b = breakLine(p, o, p_.width);
        Line l;
        l.para = pi;
        l.start = o;
        l.end = b.end;
        l.x = std::max(0, (p_.width - b.width) / 2);
        l.y = by;
        l.height = lh;
        blk.push_back(l);
        by += lh;
        if (b.next <= o) break;
        o = b.next;
      }
      if (!first && y + by > p_.height) break;
      for (auto& l : blk) {
        l.y += y;
        pg.lines.push_back(l);
      }
      y += by;
      first = false;
      ++pi;
      off = 0;
      continue;
    }
    bool stop = false;
    while (off < p.text.size()) {
      if (!first && y + lh > p_.height) {
        stop = true;
        break;
      }
      // skip leading whitespace on a soft line break (except Pre)
      if (off > 0 && p.kind != ParaKind::Pre)
        while (off < p.text.size() && (p.text[off] == ' ' || p.text[off] == '\t')) ++off;
      if (off >= p.text.size()) break;
      int indent = (off == 0 && p.kind == ParaKind::Body) ? p_.indent : 0;
      Break b = breakLine(p, off, p_.width - indent);
      if (b.next <= off) b.next = b.end = uint32_t(p.text.size());  // defensive: always advance
      Line l;
      l.para = pi;
      l.start = off;
      l.end = b.end;
      l.x = indent;
      l.y = y;
      l.height = lh;
      pg.lines.push_back(l);
      y += lh;
      first = false;
      off = b.next;
    }
    if (stop) break;
    ++pi;
    off = 0;
  }
  pg.next = Position{chapterIndex, pi, off};
  // normalize: if stopped at the end of a paragraph, point to the start of the next one
  if (pi < np && off >= ch.paras[pi].text.size() && ch.paras[pi].kind != ParaKind::Image && off > 0)
    pg.next = Position{chapterIndex, pi + 1, 0};
  return pg;
}

std::vector<Position> Paginator::paginate(const Chapter& ch, uint32_t chapterIndex) {
  std::vector<Position> starts;
  Position pos{chapterIndex, 0, 0};
  const uint32_t np = uint32_t(ch.paras.size());
  starts.push_back(pos);
  for (;;) {
    Page pg = layoutPage(ch, chapterIndex, pos);
    if (pg.next.para >= np) break;
    if (!(pos < pg.next)) break;  // defensive: no progress
    pos = pg.next;
    starts.push_back(pos);
  }
  return starts;
}

uint32_t Paginator::signature() const {
  uint32_t v[7] = {kAlgoVersion, uint32_t(p_.width), uint32_t(p_.height), uint32_t(p_.paraSpacing),
                   uint32_t(p_.indent), uint32_t(p_.imageHeight), m_.signature()};
  return fnv1a(v, sizeof(v));
}

size_t pageIndexFor(const std::vector<Position>& starts, const Position& pos) {
  if (starts.empty()) return 0;
  auto it = std::upper_bound(starts.begin(), starts.end(), pos);
  if (it == starts.begin()) return 0;
  return size_t(it - starts.begin()) - 1;
}

// ---------------- PageCache ----------------
// Record: "RCPG" | ver u32 | chapter u32 | count u32 | count*(para u32, off u32) | crc32 (of all prior fields)
static constexpr uint32_t kPgMagic = 0x47504352;  // "RCPG"
static constexpr uint32_t kPgVer = 1;
static constexpr uint32_t kPgMaxPages = 200000;

bool PageCache::open(const std::string& dir, uint32_t bookId, uint32_t layoutSig) {
  map_.clear();
  needRewrite_ = false;
  char name[48];
  std::snprintf(name, sizeof(name), "/%08x_%08x.pg", unsigned(bookId), unsigned(layoutSig));
  path_ = dir + name;
  restoreAtomic(path_);
  File f;
  if (!f.open(path_, "rb")) return true;  // not there yet: empty
  int64_t fsz = f.size();
  uint64_t good = 0;
  size_t records = 0;
  for (;;) {
    uint8_t h[16];
    if (!f.readExact(h, 16)) break;
    if (le32(h) != kPgMagic || le32(h + 4) != kPgVer) break;
    uint32_t chapter = le32(h + 8), count = le32(h + 12);
    if (count == 0 || count > kPgMaxPages) break;
    if (fsz < 0 || good + 16 + uint64_t(count) * 8 + 4 > uint64_t(fsz)) break;  // allocate based on the real file
    std::vector<uint8_t> body(size_t(count) * 8 + 4);
    if (!f.readExact(body.data(), body.size())) break;
    uint32_t crc = crc32(h, 16);
    crc = crc32(body.data(), size_t(count) * 8, crc);
    if (crc != le32(body.data() + size_t(count) * 8)) break;
    std::vector<Position> v(count);
    for (uint32_t i = 0; i < count; ++i) {
      v[i].chapter = chapter;
      v[i].para = le32(body.data() + i * 8);
      v[i].offset = le32(body.data() + i * 8 + 4);
    }
    map_[chapter] = std::move(v);
    good += 16 + uint64_t(count) * 8 + 4;
    ++records;
  }
  bool ioError = f.error();
  f.close();
  if (ioError) return true;  // transient read error: keep the file as is, do not rewrite
  // Garbage at the tail (partial write on power loss) or a duplicate chapter record: rewrite only the good part,
  // otherwise every record appended after the garbage would never be readable.
  if (fsz >= 0 && (uint64_t(fsz) != good || records != map_.size())) needRewrite_ = !rewrite();
  return true;
}

void PageCache::encode(uint32_t chapter, const std::vector<Position>& starts, std::vector<uint8_t>& rec) {
  size_t base = rec.size();
  rec.resize(base + 16 + starts.size() * 8 + 4);
  uint8_t* r = &rec[base];
  putLe32(r, kPgMagic);
  putLe32(r + 4, kPgVer);
  putLe32(r + 8, chapter);
  putLe32(r + 12, uint32_t(starts.size()));
  for (size_t i = 0; i < starts.size(); ++i) {
    putLe32(r + 16 + i * 8, starts[i].para);
    putLe32(r + 16 + i * 8 + 4, starts[i].offset);
  }
  size_t n = 16 + starts.size() * 8;
  putLe32(r + n, crc32(r, n));
}

bool PageCache::rewrite() {
  std::vector<uint8_t> all;
  for (const auto& kv : map_) encode(kv.first, kv.second, all);
  if (all.empty()) {
    std::remove(path_.c_str());
    return true;
  }
  return writeFileAtomic(path_, all.data(), all.size());
}

const std::vector<Position>* PageCache::get(uint32_t chapter) const {
  auto it = map_.find(chapter);
  return it == map_.end() ? nullptr : &it->second;
}

bool PageCache::put(uint32_t chapter, const std::vector<Position>& starts) {
  if (starts.empty() || starts.size() > kPgMaxPages || path_.empty()) return false;
  map_[chapter] = starts;
  // file still has garbage at the tail: an append could never be read back -> rewrite the whole file
  if (needRewrite_) return !(needRewrite_ = !rewrite());
  std::vector<uint8_t> rec;
  encode(chapter, starts, rec);
  File f;
  if (!f.open(path_, "ab")) return false;
  return f.write(rec.data(), rec.size()) && f.sync();
}

// ---------------- Progress ----------------
uint32_t progressPercentX100(uint32_t chapter, uint32_t chapterCount, size_t page, size_t pages) {
  if (chapterCount == 0) return 0;
  double frac = pages ? double(page + 1) / double(pages) : 0.0;
  double v = (double(chapter) + frac) / double(chapterCount) * 10000.0;
  if (v < 0) v = 0;
  if (v > 10000) v = 10000;
  return uint32_t(v);
}

bool saveProgress(const std::string& path, const ReadingProgress& p) {
  JsonWriter w;
  w.num("v", 1);
  w.num("chapter", p.pos.chapter);
  w.num("para", p.pos.para);
  w.num("offset", p.pos.offset);
  w.num("chapters", p.chapterCount);
  w.num("pct", p.percentX100);
  w.num("ts", p.timestamp);
  std::string s = w.finish() + "\n";
  return writeFileAtomic(path, s.data(), s.size());
}

bool loadProgress(const std::string& path, ReadingProgress& p) {
  std::string s;
  restoreAtomic(path);
  if (!readWholeFile(path, s, 4096)) return false;
  JsonObject o;
  if (!o.parse(s.data(), s.size())) return false;
  int64_t v;
  if (!o.getNum("chapter", v) || v < 0 || v > 0xFFFFFF) return false;
  p.pos.chapter = uint32_t(v);
  p.pos.para = o.getNum("para", v) && v >= 0 && v <= 0xFFFFFFF ? uint32_t(v) : 0;
  p.pos.offset = o.getNum("offset", v) && v >= 0 && v <= 0xFFFFFFF ? uint32_t(v) : 0;
  p.chapterCount = o.getNum("chapters", v) && v >= 0 ? uint32_t(v) : 0;
  p.percentX100 = o.getNum("pct", v) && v >= 0 && v <= 10000 ? uint32_t(v) : 0;
  p.timestamp = o.getNum("ts", v) && v >= 0 ? uint32_t(v) : 0;
  return true;
}

}  // namespace rc
