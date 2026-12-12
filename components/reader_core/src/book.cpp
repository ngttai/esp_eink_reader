#include "reader_core/book.hpp"

#include <cstring>

#include "book_internal.hpp"

namespace rc {

uint8_t Paragraph::styleAt(uint32_t byte) const {
  // spans are ordered: binary search
  size_t lo = 0, hi = spans.size();
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (spans[mid].start + spans[mid].len <= byte)
      lo = mid + 1;
    else
      hi = mid;
  }
  return lo < spans.size() ? spans[lo].style : uint8_t(kStyleNone);
}

size_t Chapter::textBytes() const {
  size_t n = 0;
  for (const auto& p : paras) n += p.text.size();
  return n;
}

// ---------------- ParagraphBuilder ----------------
void ParagraphBuilder::begin(ParaKind kind, uint8_t level) {
  if (open_) end();
  cur_ = Paragraph();
  cur_.kind = kind;
  cur_.level = level;
  open_ = true;
  lastSpace_ = true;
}

void ParagraphBuilder::push(const char* s, size_t len, uint8_t style) {
  while (len > 0) {
    if (full_) return;
    if (total_ + len > lim_.maxChapterBytes) {
      full_ = true;
      return;
    }
    size_t room = lim_.maxParaBytes > cur_.text.size() ? lim_.maxParaBytes - cur_.text.size() : 0;
    size_t take = utf8SafePrefix(s, len, room);
    if (take == 0) {
      if (cur_.text.empty()) {
        // a single character larger than maxParaBytes: cannot happen with sane limits
        full_ = true;
        return;
      }
      ParaKind k = cur_.kind;
      uint8_t lv = cur_.level;
      end();
      begin(k, lv);
      continue;
    }
    uint32_t start = uint32_t(cur_.text.size());
    cur_.text.append(s, take);
    total_ += take;
    bool merge = !cur_.spans.empty() && cur_.spans.back().start + cur_.spans.back().len == start &&
                 (cur_.spans.back().style == style || cur_.spans.size() >= kMaxSpansPerPara);
    if (merge) {
      // too many spans (style changes every character): merge into previous span, lose style, not text
      cur_.spans.back().len += uint32_t(take);
    } else {
      cur_.spans.push_back(Span{start, uint32_t(take), style});
      total_ += sizeof(Span);  // spans also count toward the RAM cap
    }
    s += take;
    len -= take;
  }
}

void ParagraphBuilder::append(const char* s, size_t len, uint8_t style, bool collapseWs) {
  if (!open_) begin(ParaKind::Body);
  if (!collapseWs) {
    push(s, len, style);
    if (len) lastSpace_ = s[len - 1] == ' ' || s[len - 1] == '\n';
    return;
  }
  size_t runStart = 0;
  for (size_t i = 0; i <= len; ++i) {
    bool ws = i < len && (s[i] == ' ' || s[i] == '\t' || s[i] == '\n' || s[i] == '\r');
    if (i == len || ws) {
      if (i > runStart) {
        push(s + runStart, i - runStart, style);
        lastSpace_ = false;
      }
      if (ws && !lastSpace_) {
        push(" ", 1, style);
        lastSpace_ = true;
      }
      runStart = i + 1;
    }
  }
}

void ParagraphBuilder::lineBreak() {
  if (!open_) begin(ParaKind::Body);
  // drop trailing whitespace before the line break
  if (!cur_.text.empty() && cur_.text.back() == ' ') {
    cur_.text.pop_back();
    --total_;
    if (--cur_.spans.back().len == 0) cur_.spans.pop_back();
  }
  if (cur_.text.empty()) return;  // do not start a paragraph with a line break
  push("\n", 1, cur_.spans.empty() ? uint8_t(kStyleNone) : cur_.spans.back().style);
  lastSpace_ = true;
}

void ParagraphBuilder::end() {
  if (!open_) return;
  open_ = false;
  while (!cur_.text.empty() && (cur_.text.back() == ' ' || cur_.text.back() == '\n')) {
    cur_.text.pop_back();
    --total_;
    if (--cur_.spans.back().len == 0) cur_.spans.pop_back();
  }
  if (cur_.text.empty() && cur_.kind != ParaKind::Image) return;
  // Each paragraph costs ~64 B extra (string, vector, src): count it toward the cap to prevent OOM.
  // Once full_, the partial paragraph is still kept (already within the cap); cap exceeded by at most 64 B + src.
  constexpr size_t kParaOverhead = 64;
  size_t cost = kParaOverhead + cur_.src.size();
  if (ch_.paras.size() >= lim_.maxParas || (!full_ && total_ + cost > lim_.maxChapterBytes) ||
      (full_ && cur_.text.empty())) {
    full_ = true;
    cur_ = Paragraph();
    return;
  }
  total_ += cost;
  ch_.paras.push_back(std::move(cur_));
  cur_ = Paragraph();
}

void ParagraphBuilder::image(const std::string& alt, const std::string& src) {
  end();
  begin(ParaKind::Image);
  cur_.src = src.size() > 1024 ? std::string() : src;
  if (!alt.empty()) append(alt.data(), alt.size(), kStyleItalic, true);
  end();
}

// ---------------- openBook ----------------
std::unique_ptr<Book> openBook(const std::string& path, std::string& err, const BookLimits& lim) {
  std::string lower = toLowerAscii(path);
  bool isEpub = lower.size() > 5 && lower.compare(lower.size() - 5, 5, ".epub") == 0;
  bool isTxt = lower.size() > 4 && lower.compare(lower.size() - 4, 4, ".txt") == 0;
  if (!isEpub && !isTxt) {
    File f;
    char sig[2] = {0, 0};
    if (f.open(path, "rb") && f.read(sig, 2) == 2 && sig[0] == 'P' && sig[1] == 'K') isEpub = true;
    else isTxt = true;
  }
  std::unique_ptr<Book> b;
  if (isEpub)
    b = openEpub(path, err, lim);
  else
    b = openTxt(path, err, lim);
  return b;
}

}  // namespace rc
