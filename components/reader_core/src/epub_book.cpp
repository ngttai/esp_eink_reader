#include <cstring>
#include <map>

#include "book_internal.hpp"
#include "reader_core/xml.hpp"

namespace rc {

namespace {

const char* attr(const XmlAttr* a, size_t n, const char* name) {
  for (size_t i = 0; i < n; ++i)
    if (std::strcmp(a[i].name, name) == 0) return a[i].value;
  return nullptr;
}

std::string stripFragment(const std::string& href) {
  size_t h = href.find('#');
  return h == std::string::npos ? href : href.substr(0, h);
}

// Accumulates UTF-8 text across onText calls (may be cut mid-character).
class Utf8Carry {
 public:
  // Returns the completed part (sanitized), keeps the tail that lacks bytes.
  std::string take(const char* s, size_t len) {
    std::string in;
    in.reserve(carry_.size() + len);
    in += carry_;
    in.append(s, len);
    carry_.clear();
    // find the last lead byte, check whether enough bytes follow
    size_t n = in.size();
    for (size_t back = 1; back <= 3 && back <= n; ++back) {
      uint8_t c = uint8_t(in[n - back]);
      if ((c & 0xC0) == 0x80) continue;
      size_t need = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : c >= 0xC0 ? 2 : 1;
      if (need > back) {
        carry_ = in.substr(n - back);
        in.resize(n - back);
      }
      break;
    }
    return utf8Sanitize(in.data(), in.size());
  }
  // At a tag boundary: a leftover tail is an error -> U+FFFD.
  std::string flush() {
    if (carry_.empty()) return std::string();
    carry_.clear();
    std::string r;
    utf8Append(r, kReplacementChar);
    return r;
  }

 private:
  std::string carry_;
};

// ---- container.xml ----
struct ContainerHandler : XmlHandler {
  std::string rootfile;
  void onStart(const char* name, const XmlAttr* a, size_t n, bool) override {
    if (rootfile.empty() && std::strcmp(name, "rootfile") == 0) {
      const char* p = attr(a, n, "full-path");
      if (p) rootfile = p;
    }
  }
  void onEnd(const char*) override {}
  void onText(const char*, size_t) override {}
};

// ---- OPF ----
struct OpfHandler : XmlHandler {
  struct Item {
    std::string href, type, props;
  };
  std::map<std::string, Item> manifest;
  std::vector<std::string> spine;  // idref
  std::string tocId;
  std::string title, author, language, identifier;
  std::string* capture = nullptr;
  std::string buf;
  bool inMeta = false;

  void onStart(const char* name, const XmlAttr* a, size_t n, bool) override {
    if (std::strcmp(name, "metadata") == 0) inMeta = true;
    if (inMeta) {
      std::string* dst = nullptr;
      if (!std::strcmp(name, "title") && title.empty()) dst = &title;
      else if (!std::strcmp(name, "creator") && author.empty()) dst = &author;
      else if (!std::strcmp(name, "language") && language.empty()) dst = &language;
      else if (!std::strcmp(name, "identifier") && identifier.empty()) dst = &identifier;
      if (dst) {
        capture = dst;
        buf.clear();
      }
    }
    if (!std::strcmp(name, "item") && manifest.size() < 8192) {
      const char* id = attr(a, n, "id");
      const char* href = attr(a, n, "href");
      if (id && href) {
        Item it;
        it.href = href;
        const char* t = attr(a, n, "media-type");
        const char* p = attr(a, n, "properties");
        if (t) it.type = t;
        if (p) it.props = p;
        manifest[id] = std::move(it);
      }
    } else if (!std::strcmp(name, "itemref") && spine.size() < 8192) {
      const char* id = attr(a, n, "idref");
      if (id) spine.push_back(id);
    } else if (!std::strcmp(name, "spine")) {
      const char* t = attr(a, n, "toc");
      if (t) tocId = t;
    }
  }
  void onEnd(const char* name) override {
    if (!std::strcmp(name, "metadata")) inMeta = false;
    if (capture) {
      *capture = trim(utf8Sanitize(buf.data(), buf.size()));
      if (capture->size() > 512) capture->resize(utf8SafePrefix(capture->data(), capture->size(), 512));
      capture = nullptr;
    }
  }
  void onText(const char* s, size_t len) override {
    if (capture && buf.size() < 2048) buf.append(s, len < 2048 - buf.size() ? len : 2048 - buf.size());
  }
};

// ---- NCX (EPUB2) and nav (EPUB3) ----
struct TocHandler : XmlHandler {
  std::string base;  // path of the TOC file (to resolve src)
  std::map<std::string, std::string> firstLabel;  // file -> first label
  std::string label;
  bool inText = false;  // NCX <text> or nav <a>
  bool nav = false;
  int navDepth = 0;  // inside <nav epub:type="toc">
  std::string pendingHref;
  size_t bytes = 0;
  static constexpr size_t kMaxBytes = 256u << 10;  // cap on total TOC label bytes

  void onStart(const char* name, const XmlAttr* a, size_t n, bool) override {
    if (!nav) {
      if (!std::strcmp(name, "text")) {
        inText = true;
        label.clear();
      } else if (!std::strcmp(name, "content")) {
        const char* src = attr(a, n, "src");
        if (src) put(src);
      }
    } else {
      if (!std::strcmp(name, "nav")) {
        const char* t = attr(a, n, "type");
        if (navDepth > 0 || (t && std::strstr(t, "toc"))) ++navDepth;
      } else if (navDepth > 0 && !std::strcmp(name, "a")) {
        const char* href = attr(a, n, "href");
        pendingHref = href ? href : "";
        inText = true;
        label.clear();
      }
    }
  }
  void onEnd(const char* name) override {
    if (!nav) {
      if (!std::strcmp(name, "text")) inText = false;
    } else {
      if (!std::strcmp(name, "nav") && navDepth > 0) --navDepth;
      if (!std::strcmp(name, "a") && inText) {
        inText = false;
        if (!pendingHref.empty()) put(pendingHref.c_str());
      }
    }
  }
  void onText(const char* s, size_t len) override {
    if (inText && label.size() < 512) label.append(s, len < 512 - label.size() ? len : 512 - label.size());
  }
  void put(const char* src) {
    std::string file = resolveRelPath(base, percentDecode(stripFragment(src)));
    std::string l = trim(utf8Sanitize(label.data(), label.size()));
    // collapse whitespace
    std::string c;
    for (char ch : l) {
      if (ch == '\n' || ch == '\t') ch = ' ';
      if (ch == ' ' && !c.empty() && c.back() == ' ') continue;
      c.push_back(ch);
    }
    if (!c.empty() && !firstLabel.count(file) && firstLabel.size() < 8192 && bytes + c.size() + file.size() < kMaxBytes) {
      bytes += c.size() + file.size();
      firstLabel[file] = c;
    }
  }
};

// ---- XHTML -> Chapter ----
class XhtmlHandler : public XmlHandler {
 public:
  XhtmlHandler(Chapter& ch, const BookLimits& lim, const std::string& base) : pb_(ch, lim), ch_(ch), base_(base) {}

  void onStart(const char* name, const XmlAttr* a, size_t n, bool) override {
    flushCarry();
    if (isSkip(name)) {
      ++skip_;
      return;
    }
    if (!std::strcmp(name, "title") && skip_ > 0) {  // only <title> in <head>, skip <svg><title>
      inTitle_ = true;
      return;
    }
    if (skip_) return;
    int h = headingLevel(name);
    if (h) {
      heading_ = h;
      pb_.begin(ParaKind::Heading, uint8_t(h));
      headText_.clear();
    } else if (!std::strcmp(name, "blockquote")) {
      ++quote_;
      pb_.begin(kind());
    } else if (!std::strcmp(name, "pre")) {
      ++pre_;
      pb_.begin(ParaKind::Pre);
    } else if (!std::strcmp(name, "li") || !std::strcmp(name, "dt") || !std::strcmp(name, "dd")) {
      pb_.begin(ParaKind::ListItem);
    } else if (!std::strcmp(name, "br")) {
      pb_.lineBreak();
    } else if (!std::strcmp(name, "hr")) {
      pb_.end();
    } else if (!std::strcmp(name, "img") || !std::strcmp(name, "image")) {
      const char* src = attr(a, n, "src");
      if (!src) src = attr(a, n, "href");  // svg <image xlink:href>
      const char* alt = attr(a, n, "alt");
      std::string altText = alt ? utf8Sanitize(alt, std::strlen(alt)) : std::string();
      if (altText.size() > 512) altText.resize(utf8SafePrefix(altText.data(), altText.size(), 512));
      pb_.image(altText, src ? resolveRelPath(base_, percentDecode(src)) : std::string());
    } else if (isBlock(name)) {
      pb_.begin(kind());
    } else if (!std::strcmp(name, "b") || !std::strcmp(name, "strong")) {
      ++bold_;
    } else if (!std::strcmp(name, "i") || !std::strcmp(name, "em") || !std::strcmp(name, "cite") ||
               !std::strcmp(name, "dfn")) {
      ++italic_;
    } else if (!std::strcmp(name, "code") || !std::strcmp(name, "tt") || !std::strcmp(name, "kbd") ||
               !std::strcmp(name, "samp")) {
      ++mono_;
    }
  }

  void onEnd(const char* name) override {
    flushCarry();
    if (isSkip(name)) {
      if (skip_) --skip_;
      return;
    }
    if (!std::strcmp(name, "title") && inTitle_) {
      inTitle_ = false;
      return;
    }
    if (skip_) return;
    int h = headingLevel(name);
    if (h) {
      pb_.end();
      heading_ = 0;
      if (firstHeading_.empty()) firstHeading_ = trim(headText_);
    } else if (!std::strcmp(name, "blockquote")) {
      pb_.end();
      if (quote_) --quote_;
    } else if (!std::strcmp(name, "pre")) {
      pb_.end();
      if (pre_) --pre_;
    } else if (!std::strcmp(name, "li") || !std::strcmp(name, "dt") || !std::strcmp(name, "dd") || isBlock(name)) {
      pb_.end();
    } else if (!std::strcmp(name, "b") || !std::strcmp(name, "strong")) {
      if (bold_) --bold_;
    } else if (!std::strcmp(name, "i") || !std::strcmp(name, "em") || !std::strcmp(name, "cite") ||
               !std::strcmp(name, "dfn")) {
      if (italic_) --italic_;
    } else if (!std::strcmp(name, "code") || !std::strcmp(name, "tt") || !std::strcmp(name, "kbd") ||
               !std::strcmp(name, "samp")) {
      if (mono_) --mono_;
    }
  }

  void onText(const char* s, size_t len) override {
    if (inTitle_) {  // <title> is inside <head> (being skipped)
      if (title_.size() < 512) title_.append(s, len < 512 - title_.size() ? len : 512 - title_.size());
      return;
    }
    if (skip_) return;
    std::string t = carry_.take(s, len);
    emit(t);
  }

  void finish() {
    flushCarry();
    pb_.end();
  }
  bool full() const { return pb_.full(); }
  std::string bestTitle() const {
    if (!firstHeading_.empty()) return collapse(firstHeading_);
    return collapse(trim(utf8Sanitize(title_.data(), title_.size())));
  }

 private:
  void flushCarry() {
    std::string t = carry_.flush();
    if (!t.empty() && !skip_ && !inTitle_) emit(t);
  }
  void emit(const std::string& t) {
    if (t.empty()) return;
    // Text outside a block in the middle of body: still accepted (append opens a paragraph itself).
    uint8_t st = (bold_ ? kStyleBold : 0) | (italic_ ? kStyleItalic : 0) | (mono_ ? kStyleMono : 0);
    if (heading_ && headText_.size() < 256) headText_ += t;
    pb_.append(t.data(), t.size(), st, pre_ == 0);
  }
  ParaKind kind() const {
    if (heading_) return ParaKind::Heading;
    if (pre_) return ParaKind::Pre;
    if (quote_) return ParaKind::Quote;
    return ParaKind::Body;
  }
  static std::string collapse(const std::string& s) {
    std::string c;
    for (char ch : s) {
      if (ch == '\n' || ch == '\t') ch = ' ';
      if (ch == ' ' && (c.empty() || c.back() == ' ')) continue;
      c.push_back(ch);
    }
    while (!c.empty() && c.back() == ' ') c.pop_back();
    return c;
  }
  static int headingLevel(const char* n) {
    if (n[0] == 'h' && n[1] >= '1' && n[1] <= '6' && n[2] == '\0') return n[1] - '0';
    return 0;
  }
  static bool isSkip(const char* n) {
    return !std::strcmp(n, "head") || !std::strcmp(n, "script") || !std::strcmp(n, "style") ||
           !std::strcmp(n, "noscript");
  }
  static bool isBlock(const char* n) {
    static const char* k[] = {"p",      "div",    "section", "article", "aside", "header", "footer",
                              "figure", "figcaption", "tr",  "table",   "ul",    "ol",     "dl",
                              "body",   "center", "address", "main",    "nav"};
    for (const char* b : k)
      if (!std::strcmp(n, b)) return true;
    return false;
  }

  ParagraphBuilder pb_;
  Chapter& ch_;
  std::string base_;
  Utf8Carry carry_;
  int skip_ = 0, bold_ = 0, italic_ = 0, mono_ = 0, quote_ = 0, pre_ = 0, heading_ = 0;
  bool inTitle_ = false;
  std::string title_, firstHeading_, headText_;
};

class EpubBook : public Book {
 public:
  bool open(const std::string& path, const BookLimits& lim) {
    lim_ = lim;
    if (!zip_.open(path)) return fail("ZIP hỏng hoặc không hỗ trợ");
    int64_t sz = fileSize(path);
    bookId_ = fnv1a(path.data(), path.size()) ^ uint32_t(sz);
    meta_.format = "epub";
    meta_.encoding = "UTF-8";

    std::string xml;
    int ci = zip_.find("META-INF/container.xml");
    if (ci < 0 || !zip_.readEntry(ci, xml, 64 * 1024)) return fail("thiếu META-INF/container.xml");
    ContainerHandler ch;
    {
      std::unique_ptr<XmlParser> p(new XmlParser(ch));
      p->feed(xml.data(), xml.size());
      p->finish();
    }
    if (ch.rootfile.empty()) return fail("container.xml không có rootfile");
    opfPath_ = resolveRelPath("", percentDecode(ch.rootfile));
    int oi = zip_.find(opfPath_);
    if (oi < 0 || !zip_.readEntry(oi, xml, lim_.maxOpfBytes)) return fail("không đọc được OPF");
    OpfHandler oh;
    {
      std::unique_ptr<XmlParser> p(new XmlParser(oh));
      p->feed(xml.data(), xml.size());
      p->finish();
    }
    xml.clear();
    xml.shrink_to_fit();
    meta_.title = oh.title;
    meta_.author = oh.author;
    meta_.language = oh.language;
    meta_.identifier = oh.identifier;

    // Drop duplicate items, limit item count and total path bytes (malicious OPF repeating itemref).
    size_t pathBytes = 0;
    std::map<std::string, bool> seen;
    for (const auto& id : oh.spine) {
      if (spine_.size() >= lim_.maxSpine) break;
      auto it = oh.manifest.find(id);
      if (it == oh.manifest.end()) continue;
      const std::string& t = it->second.type;
      if (!t.empty() && t.find("html") == std::string::npos) continue;  // XHTML/HTML only
      std::string path = resolveRelPath(opfPath_, percentDecode(stripFragment(it->second.href)));
      if (path.empty() || path.size() > ZipArchive::kMaxNameLen || seen.count(path)) continue;
      if (pathBytes + path.size() > (512u << 10)) break;
      pathBytes += path.size();
      seen[path] = true;
      spine_.push_back(std::move(path));
    }
    if (spine_.empty()) return fail("spine rỗng");

    // TOC: prefer nav (EPUB3), then NCX.
    std::string tocHref;
    bool nav = false;
    for (const auto& kv : oh.manifest)
      if (kv.second.props.find("nav") != std::string::npos) {
        tocHref = kv.second.href;
        nav = true;
        break;
      }
    if (tocHref.empty() && !oh.tocId.empty()) {
      auto it = oh.manifest.find(oh.tocId);
      if (it != oh.manifest.end()) tocHref = it->second.href;
    }
    std::map<std::string, std::string> labels;
    if (!tocHref.empty()) {
      TocHandler th;
      th.nav = nav;
      th.base = resolveRelPath(opfPath_, percentDecode(tocHref));
      int ti = zip_.find(th.base);
      if (ti >= 0 && zip_.readEntry(ti, xml, 1u << 20)) {
        std::unique_ptr<XmlParser> p(new XmlParser(th));
        p->feed(xml.data(), xml.size());
        p->finish();
        labels.swap(th.firstLabel);
      }
    }
    for (const auto& s : spine_) {
      auto it = labels.find(s);
      titles_.push_back(it != labels.end() ? it->second : std::string());
    }
    return true;
  }

  bool loadChapter(size_t i, Chapter& out) override {
    out = Chapter();
    if (i >= spine_.size()) return fail("chương ngoài phạm vi");
    int zi = zip_.find(spine_[i]);
    if (zi < 0) return fail("thiếu file chương trong ZIP");
    if (zip_.entries()[zi].size > lim_.maxChapterRawBytes) return fail("chương quá lớn");
    std::unique_ptr<ZipArchive::Stream> st(new (std::nothrow) ZipArchive::Stream);
    if (!st || !zip_.openStream(zi, *st)) return fail("không mở được chương");
    std::unique_ptr<XhtmlHandler> h(new XhtmlHandler(out, lim_, spine_[i]));
    std::unique_ptr<XmlParser> p(new XmlParser(*h));
    std::unique_ptr<uint8_t[]> buf(new (std::nothrow) uint8_t[4096]);
    if (!buf) return fail("hết RAM");
    bool ok = true;
    for (;;) {
      long n = st->read(buf.get(), 4096);
      if (n < 0) {
        ok = false;
        err_ = "chương hỏng (inflate/CRC)";
        break;
      }
      if (n == 0) break;
      p->feed(reinterpret_cast<const char*>(buf.get()), size_t(n));
      if (h->full()) break;
    }
    p->finish();
    h->finish();
    out.truncated = h->full();
    out.title = !titles_[i].empty() ? titles_[i] : h->bestTitle();
    if (titles_[i].empty()) titles_[i] = out.title;
    return ok;
  }

  const std::vector<std::string>& spine() const { return spine_; }

 private:
  bool fail(const char* m) {
    err_ = m;
    return false;
  }
  ZipArchive zip_;
  std::string opfPath_;
  std::vector<std::string> spine_;
};

}  // namespace

std::unique_ptr<Book> openEpub(const std::string& path, std::string& err, const BookLimits& lim) {
  std::unique_ptr<EpubBook> b(new EpubBook());
  if (!b->open(path, lim)) {
    err = b->lastError();
    return nullptr;
  }
  return b;
}

}  // namespace rc
