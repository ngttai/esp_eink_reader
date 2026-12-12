// Pagination with a pluggable text-measuring engine; page position cache; reading progress.
#pragma once

#include <cstdint>
#include <map>
#include <string>
#include <vector>

#include "reader_core/book.hpp"

namespace rc {

// Text-measuring engine supplied by the UI (real font on device, fake font in tests).
class TextMeasurer {
 public:
  virtual ~TextMeasurer() = default;
  // Width (px) of UTF-8 text (contains no '\n').
  virtual int measure(const char* s, size_t len, uint8_t style) = 0;
  // Height of 1 line (px) for the paragraph kind.
  virtual int lineHeight(ParaKind kind, uint8_t level) = 0;
  // Font/size identifier: changing this value invalidates the page cache.
  virtual uint32_t signature() const = 0;
};

struct LayoutParams {
  int width = 480;
  int height = 800;
  int paraSpacing = 8;   // px between paragraphs
  int indent = 0;        // first-line indent of Body paragraphs
  int imageHeight = 200; // image block height (image + caption are not clipped)
};

struct Line {
  uint32_t para = 0;
  uint32_t start = 0, end = 0;  // bytes [start,end) in the paragraph
  int x = 0, y = 0, height = 0;
  bool image = false;           // image block (draws image Paragraph::src)
};

struct Page {
  Position start;
  Position next;  // start position of the next page (== end of chapter if para == paras.size())
  std::vector<Line> lines;
};

class Paginator {
 public:
  Paginator(TextMeasurer& m, const LayoutParams& p) : m_(m), p_(p) {}
  // Lay out 1 page starting at start (start.chapter = chapterIndex). Always advances at least 1 line.
  Page layoutPage(const Chapter& ch, uint32_t chapterIndex, Position start);
  // Start positions of every page in the chapter.
  std::vector<Position> paginate(const Chapter& ch, uint32_t chapterIndex);
  // Layout signature (parameters + font + algorithm version).
  uint32_t signature() const;

  struct Break {
    uint32_t end, next;
    int width;
  };
  // Break 1 line of the paragraph from offset, max width maxW. Public for tests.
  Break breakLine(const Paragraph& para, uint32_t offset, int maxW);

 private:
  int spaceWidth(uint8_t style);
  TextMeasurer& m_;
  LayoutParams p_;
  int spaceW_[8] = {-1, -1, -1, -1, -1, -1, -1, -1};
};

// Find the page number containing pos in the list of page starts (sorted).
size_t pageIndexFor(const std::vector<Position>& starts, const Position& pos);

// Page position cache: 1 file/book/layout signature, append-only records with CRC.
class PageCache {
 public:
  bool open(const std::string& dir, uint32_t bookId, uint32_t layoutSig);
  const std::vector<Position>* get(uint32_t chapter) const;
  bool put(uint32_t chapter, const std::vector<Position>& starts);
  const std::string& path() const { return path_; }
  size_t size() const { return map_.size(); }

 private:
  static void encode(uint32_t chapter, const std::vector<Position>& starts, std::vector<uint8_t>& rec);
  bool rewrite();
  std::string path_;
  std::map<uint32_t, std::vector<Position>> map_;
  bool needRewrite_ = false;
};

struct ReadingProgress {
  Position pos;
  uint32_t chapterCount = 0;
  uint32_t percentX100 = 0;  // 0..10000
  uint32_t timestamp = 0;
};

bool saveProgress(const std::string& path, const ReadingProgress& p);
bool loadProgress(const std::string& path, ReadingProgress& p);
uint32_t progressPercentX100(uint32_t chapter, uint32_t chapterCount, size_t page, size_t pages);

}  // namespace rc
