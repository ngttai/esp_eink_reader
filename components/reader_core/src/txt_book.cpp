#include <cstring>
#include <vector>

#include "book_internal.hpp"

namespace rc {

bool isTxtHeading(const std::string& line) {
  if (line.empty() || line.size() > 90) return false;
  std::string low = toLowerAscii(line.substr(0, 12));
  static const char* kWords[] = {"chapter ", "ch\xc6\xb0\xc6\xa1ng ", "chuong ", "prologue", "epilogue"};
  for (const char* w : kWords) {
    size_t n = std::strlen(w);
    if (low.compare(0, n, w) == 0) {
      if (w[n - 1] != ' ') return line.size() <= n + 40;
      // the keyword must be followed by a number or a Roman numeral
      char c = line.size() > n ? line[n] : 0;
      return (c >= '0' && c <= '9') || c == 'I' || c == 'V' || c == 'X' || c == 'L' || c == 'i' || c == 'v' ||
             c == 'x';
    }
  }
  return false;
}

namespace {

struct Seg {
  uint32_t start, end;
};

class TxtBook : public Book {
 public:
  bool open(const std::string& path, const BookLimits& lim) {
    lim_ = lim;
    path_ = path;
    File f;
    if (!f.open(path, "rb")) return fail("không mở được file");
    int64_t sz = f.size();
    if (sz < 0 || sz > 0x7FFFFFFF) return fail("kích thước file không hợp lệ");
    size_ = uint32_t(sz);
    bookId_ = fnv1a(path.data(), path.size()) ^ size_;

    // Buffer on the heap: ESP task stacks are only a few KB.
    std::vector<uint8_t> sample(16384);
    size_t n = f.read(sample.data(), sample.size());
    size_t bom = 0;
    enc_ = detectEncoding(sample.data(), n, bom);
    sample = std::vector<uint8_t>();
    if (enc_ == Encoding::Utf16Le || enc_ == Encoding::Utf16Be) return fail("UTF-16 chưa hỗ trợ");
    meta_.format = "txt";
    meta_.encoding = encodingName(enc_);
    size_t slash = path.find_last_of('/');
    std::string base = slash == std::string::npos ? path : path.substr(slash + 1);
    if (base.size() > 4) base.resize(base.size() - 4);
    meta_.title = utf8Sanitize(base.data(), base.size());  // file name on FAT (UTF-8 API)
    return scan(f, uint32_t(bom));
  }

  bool loadChapter(size_t i, Chapter& out) override {
    out = Chapter();
    if (i >= segs_.size()) return fail("chương ngoài phạm vi");
    out.title = titles_[i];
    const Seg& s = segs_[i];
    uint32_t len = s.end - s.start;
    if (len > 4 * lim_.txtSegmentBytes + 4096) return fail("đoạn TXT quá lớn");
    std::string raw(len, '\0');
    File f;
    if (!f.open(path_, "rb") || (len && !f.readAt(s.start, &raw[0], len))) return fail("lỗi đọc");
    std::string text = decode(raw);
    raw.clear();
    raw.shrink_to_fit();
    ParagraphBuilder pb(out, lim_);
    size_t pos = 0;
    while (pos < text.size()) {
      size_t nl = text.find('\n', pos);
      if (nl == std::string::npos) nl = text.size();
      std::string line = trimLine(text.data() + pos, nl - pos);
      pos = nl + 1;
      if (line.empty()) continue;
      if (isTxtHeading(line)) pb.begin(ParaKind::Heading, 2);
      else pb.begin(ParaKind::Body);
      pb.append(line.data(), line.size(), kStyleNone, false);
      pb.end();
      if (pb.full()) break;
    }
    out.truncated = pb.full();
    return true;
  }

 private:
  bool fail(const char* m) {
    err_ = m;
    return false;
  }

  // trim ASCII space/tab and U+3000, U+00A0 at both ends
  static std::string trimLine(const char* s, size_t len) {
    size_t b = 0, e = len;
    for (;;) {
      if (b < e && (s[b] == ' ' || s[b] == '\t')) ++b;
      else if (e - b >= 3 && std::memcmp(s + b, "\xE3\x80\x80", 3) == 0) b += 3;
      else if (e - b >= 2 && std::memcmp(s + b, "\xC2\xA0", 2) == 0) b += 2;
      else break;
    }
    for (;;) {
      if (e > b && (s[e - 1] == ' ' || s[e - 1] == '\t')) --e;
      else if (e - b >= 3 && std::memcmp(s + e - 3, "\xE3\x80\x80", 3) == 0) e -= 3;
      else if (e - b >= 2 && std::memcmp(s + e - 2, "\xC2\xA0", 2) == 0) e -= 2;
      else break;
    }
    return std::string(s + b, e - b);
  }

  std::string decode(const std::string& raw) const {
    if (enc_ == Encoding::Latin1) return cp1252ToUtf8(raw.data(), raw.size());
    return utf8Sanitize(raw.data(), raw.size());
  }

  std::string decodeLine(const std::string& raw) const {
    std::string u = decode(raw);
    return trimLine(u.data(), u.size());
  }

  void addSeg(uint32_t start, uint32_t end, const std::string& heading) {
    if (end <= start) return;
    segs_.push_back(Seg{start, end});
    if (!heading.empty()) {
      titles_.push_back(heading);
      lastHeading_ = heading;
      part_ = 1;
    } else if (!lastHeading_.empty()) {
      titles_.push_back(lastHeading_ + " (" + std::to_string(++part_) + ")");
    } else {
      titles_.push_back("#" + std::to_string(segs_.size()));
    }
  }

  bool scan(File& f, uint32_t bom) {
    if (!f.seek(bom)) return fail("lỗi seek");
    const uint32_t segBytes = uint32_t(lim_.txtSegmentBytes);
    uint32_t segStart = bom, lineStart = bom, pos = bom;
    std::string segHeading;  // heading of the currently open segment
    std::string line;
    bool lineLong = false;
    std::vector<uint8_t> buf(4096);
    for (;;) {
      size_t n = f.read(buf.data(), buf.size());
      if (n == 0) break;
      for (size_t k = 0; k < n; ++k, ++pos) {
        uint8_t b = buf[k];
        bool boundary = enc_ == Encoding::Latin1 ? true : (b & 0xC0) != 0x80;
        // overlong line: cut at a character boundary; a long corrupt byte run (no boundary) is hard-cut
        if ((pos - segStart >= 2 * segBytes && boundary) || pos - segStart >= 2 * segBytes + 4) {
          addSeg(segStart, pos, segHeading);
          segHeading.clear();
          segStart = lineStart = pos;
          lineLong = true;
        }
        if (b == '\n') {
          uint32_t lineEnd = pos + 1;
          bool cut = false;
          if (!lineLong) {
            std::string u = decodeLine(line);
            if (isTxtHeading(u)) {
              if (lineStart > segStart) addSeg(segStart, lineStart, segHeading);
              segStart = lineStart;
              segHeading = u;
              cut = true;
            }
          }
          if (!cut && lineEnd - segStart >= segBytes) {
            addSeg(segStart, lineEnd, segHeading);
            segHeading.clear();
            segStart = lineEnd;
          }
          lineStart = lineEnd;
          line.clear();
          lineLong = false;
        } else if (!lineLong) {
          if (line.size() < 120) line.push_back(char(b));
          else lineLong = true;
        }
      }
    }
    if (!lineLong && !line.empty()) {
      std::string u = decodeLine(line);
      if (isTxtHeading(u) && lineStart > segStart) {
        addSeg(segStart, lineStart, segHeading);
        segStart = lineStart;
        segHeading = u;
      }
    }
    addSeg(segStart, pos, segHeading);
    if (segs_.empty()) {
      segs_.push_back(Seg{bom, bom});
      titles_.push_back(meta_.title);
    }
    return true;
  }

  std::string path_;
  uint32_t size_ = 0;
  Encoding enc_ = Encoding::Utf8;
  std::vector<Seg> segs_;
  std::string lastHeading_;
  int part_ = 1;
};

}  // namespace

std::unique_ptr<Book> openTxt(const std::string& path, std::string& err, const BookLimits& lim) {
  std::unique_ptr<TxtBook> b(new TxtBook());
  if (!b->open(path, lim)) {
    err = b->lastError();
    return nullptr;
  }
  return b;
}

}  // namespace rc
