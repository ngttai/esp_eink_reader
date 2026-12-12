// Book model: chapter -> paragraph -> styled runs (span). All text is valid UTF-8.
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "reader_core/encoding.hpp"
#include "reader_core/zip.hpp"

namespace rc {

enum Style : uint8_t {
  kStyleNone = 0,
  kStyleBold = 1,
  kStyleItalic = 2,
  kStyleMono = 4,
};

enum class ParaKind : uint8_t { Body, Heading, Quote, ListItem, Pre, Image };

struct Span {
  uint32_t start;  // byte trong Paragraph::text
  uint32_t len;
  uint8_t style;
};

struct Paragraph {
  std::string text;
  std::vector<Span> spans;  // cover the whole text contiguously, in order
  ParaKind kind = ParaKind::Body;
  uint8_t level = 0;  // heading level 1..6
  std::string src;    // ParaKind::Image: image path in the EPUB; text = alt
  uint8_t styleAt(uint32_t byte) const;
};

struct Chapter {
  std::string title;
  std::vector<Paragraph> paras;
  bool truncated = false;  // hit RAM/paragraph-count cap: the rest was dropped (UI should say so)
  size_t textBytes() const;
};

struct BookMeta {
  std::string title;
  std::string author;
  std::string language;
  std::string identifier;
  std::string format;  // "txt" | "epub"
  std::string encoding;
};

// Stable position, independent of layout.
struct Position {
  uint32_t chapter = 0;
  uint32_t para = 0;
  uint32_t offset = 0;  // byte in the paragraph (always at a character start)
  bool operator<(const Position& o) const {
    if (chapter != o.chapter) return chapter < o.chapter;
    if (para != o.para) return para < o.para;
    return offset < o.offset;
  }
  bool operator==(const Position& o) const {
    return chapter == o.chapter && para == o.para && offset == o.offset;
  }
  bool operator<=(const Position& o) const { return !(o < *this); }
};

struct BookLimits {
  size_t maxChapterBytes = 4u << 20;  // text cap for 1 chapter
  size_t maxParaBytes = 16u << 10;    // longer paragraphs are split
  size_t txtSegmentBytes = 48u << 10; // TXT: cut a "chapter" about this size
  size_t maxOpfBytes = 512u << 10;
  size_t maxParas = 20000;            // cap on paragraphs/chapter (blocks OOM from repeated <p></p>)
  size_t maxChapterRawBytes = 32u << 20;  // cap on decompressed XHTML/chapter (blocks zip bomb CPU)
  size_t maxSpine = 4096;
};

class Book {
 public:
  virtual ~Book() = default;
  const BookMeta& meta() const { return meta_; }
  size_t chapterCount() const { return titles_.size(); }
  const std::string& chapterTitle(size_t i) const { return titles_.at(i); }
  // Load and build chapter i. false on error (out stays valid, may be empty).
  virtual bool loadChapter(size_t i, Chapter& out) = 0;
  const std::string& lastError() const { return err_; }
  // Stable identifier for cache/progress (fnv of path + size).
  uint32_t bookId() const { return bookId_; }

 protected:
  BookMeta meta_;
  std::vector<std::string> titles_;
  std::string err_;
  uint32_t bookId_ = 0;
  BookLimits lim_;
};

std::unique_ptr<Book> openBook(const std::string& path, std::string& err, const BookLimits& lim = {});

// Paragraph building helper (shared by TXT/EPUB, public for tests).
class ParagraphBuilder {
 public:
  explicit ParagraphBuilder(Chapter& ch, const BookLimits& lim) : ch_(ch), lim_(lim) {}
  void begin(ParaKind kind, uint8_t level = 0);
  // Append UTF-8 text (already sanitized). collapseWs: collapse whitespace HTML-style.
  void append(const char* s, size_t len, uint8_t style, bool collapseWs);
  void lineBreak();
  // Image paragraph: alt (sanitized UTF-8) + image path.
  void image(const std::string& alt, const std::string& src);
  void end();  // end the current paragraph (dropped if empty)
  bool full() const { return full_; }

 private:
  void push(const char* s, size_t len, uint8_t style);
  static constexpr size_t kMaxSpansPerPara = 1024;
  Chapter& ch_;
  const BookLimits& lim_;
  Paragraph cur_;
  bool open_ = false;
  bool lastSpace_ = true;
  bool full_ = false;
  size_t total_ = 0;
};

}  // namespace rc
