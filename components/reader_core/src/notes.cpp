#include "reader_core/notes.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <memory>

#include "reader_core/json.hpp"

namespace rc {

namespace {
std::string clip(const std::string& s, size_t max) {
  std::string c = utf8Sanitize(s.data(), s.size());
  if (c.size() > max) c.resize(utf8SafePrefix(c.data(), c.size(), max));
  return c;
}
const char* typeName(NoteType t) {
  switch (t) {
    case NoteType::Highlight: return "highlight";
    case NoteType::Note: return "note";
    case NoteType::Bookmark: return "bookmark";
  }
  return "highlight";
}
NoteType typeFrom(const std::string& s) {
  if (s == "note") return NoteType::Note;
  if (s == "bookmark") return NoteType::Bookmark;
  return NoteType::Highlight;
}
bool getU32(const JsonObject& o, const char* k, uint32_t& out) {
  int64_t v;
  if (!o.getNum(k, v) || v < 0 || v > 0xFFFFFFFFll) return false;
  out = uint32_t(v);
  return true;
}
}  // namespace

std::string NoteStore::headerLine() const {
  JsonWriter w;
  w.str("op", "book");
  w.num("v", 1);
  w.str("title", title_);
  w.str("author", author_);
  w.num("next", nextId_);  // keep the id counter across compact (deleted ids are not reused)
  return w.finish();
}

std::string NoteStore::encodeAdd(const Annotation& a) {
  JsonWriter w;
  w.str("op", "add");
  w.num("id", a.id);
  w.str("type", typeName(a.type));
  w.num("sc", a.start.chapter);
  w.num("sp", a.start.para);
  w.num("so", a.start.offset);
  w.num("ec", a.end.chapter);
  w.num("ep", a.end.para);
  w.num("eo", a.end.offset);
  w.num("color", a.color);
  w.num("created", a.created);
  w.num("updated", a.updated);
  w.str("chapter", a.chapterTitle);
  w.str("text", a.excerpt);
  w.str("note", a.note);
  return w.finish();
}

void NoteStore::applyLine(const char* s, size_t len) {
  JsonObject o;
  std::string op;
  if (!o.parse(s, len) || !o.getStr("op", op)) {
    ++garbage_;
    return;
  }
  if (op == "book") {
    o.getStr("title", title_);
    o.getStr("author", author_);
    uint32_t nx;
    if (getU32(o, "next", nx) && nx > nextId_ && nx < 0xFFFFFF00u) nextId_ = nx;
    return;
  }
  uint32_t id;
  if (!getU32(o, "id", id) || id == 0) {
    ++garbage_;
    return;
  }
  auto it = std::find_if(items_.begin(), items_.end(), [&](const Annotation& a) { return a.id == id; });
  if (op == "add") {
    Annotation a;
    a.id = id;
    std::string t;
    o.getStr("type", t);
    a.type = typeFrom(t);
    getU32(o, "sc", a.start.chapter);
    getU32(o, "sp", a.start.para);
    getU32(o, "so", a.start.offset);
    getU32(o, "ec", a.end.chapter);
    getU32(o, "ep", a.end.para);
    getU32(o, "eo", a.end.offset);
    uint32_t c = 0;
    getU32(o, "color", c);
    a.color = uint8_t(c);
    getU32(o, "created", a.created);
    getU32(o, "updated", a.updated);
    o.getStr("chapter", a.chapterTitle);
    o.getStr("text", a.excerpt);
    o.getStr("note", a.note);
    a.chapterTitle = clip(a.chapterTitle, 256);
    a.excerpt = clip(a.excerpt, kMaxExcerpt);
    a.note = clip(a.note, kMaxNote);
    if (id >= nextId_) nextId_ = id + 1;
    size_t cost = a.excerpt.size() + a.note.size() + a.chapterTitle.size() + 128;
    if (it == items_.end() && bytes_ + cost > kMaxBytes) {
      ++garbage_;
      readOnly_ = true;  // not fully loaded: forbid writes so the unloaded part is not lost
      return;
    }
    if (it == items_.end()) bytes_ += cost;
    if (it != items_.end()) {
      *it = std::move(a);  // duplicate id: later record wins
      ++garbage_;
    } else if (items_.size() < kMaxItems) {
      items_.push_back(std::move(a));
    }
  } else if (op == "edit") {
    ++garbage_;
    if (it != items_.end()) {
      std::string n;
      if (o.getStr("note", n)) it->note = clip(n, kMaxNote);
      getU32(o, "updated", it->updated);
    }
  } else if (op == "del") {
    ++garbage_;
    if (it != items_.end()) {
      items_.erase(it);
      ++garbage_;  // its add record also becomes garbage
    }
  } else {
    ++garbage_;
  }
}

bool NoteStore::open(const std::string& path, const std::string& bookTitle, const std::string& author) {
  path_ = path;
  items_.clear();
  nextId_ = 1;
  garbage_ = 0;
  needNewline_ = false;
  readOnly_ = false;
  bytes_ = 0;
  title_ = clip(bookTitle, 512);
  restoreAtomic(path);
  author_ = clip(author, 512);
  File f;
  errno = 0;
  if (!f.open(path, "rb")) {
    if (errno != ENOENT) {
      // EMFILE / SD error: must not be treated as an empty file (a later compact would delete old notes)
      readOnly_ = true;
      return false;
    }
    return appendLine(headerLine());  // create new with the header line
  }
  std::unique_ptr<char[]> buf(new (std::nothrow) char[4096]);
  if (!buf) return false;
  std::string line;
  bool skipping = false;  // skipping an overlong line
  char last = '\n';
  for (;;) {
    size_t n = f.read(buf.get(), 4096);
    if (n == 0) {
      if (f.error()) readOnly_ = true;  // I/O error, not EOF
      break;
    }
    last = buf[n - 1];
    for (size_t i = 0; i < n; ++i) {
      char c = buf[i];
      if (c == '\n') {
        if (!skipping && !line.empty()) applyLine(line.data(), line.size());
        if (skipping) ++garbage_;
        line.clear();
        skipping = false;
      } else if (!skipping) {
        if (line.size() >= kMaxLine) {
          skipping = true;
          line.clear();
        } else {
          line.push_back(c);
        }
      }
    }
  }
  // Last line without '\n' = partial write from power loss: drop it, the next write starts a new line.
  if (last != '\n') {
    needNewline_ = true;
    ++garbage_;
  }
  return true;
}

bool NoteStore::appendLine(const std::string& line) {
  if (readOnly_) return false;
  File f;
  if (!f.open(path_, "ab")) return false;
  std::string out;
  if (needNewline_) out.push_back('\n');
  out += line;
  out.push_back('\n');
  if (!f.write(out.data(), out.size()) || !f.sync()) return false;
  needNewline_ = false;
  return true;
}

const Annotation* NoteStore::get(uint32_t id) const {
  for (const auto& a : items_)
    if (a.id == id) return &a;
  return nullptr;
}

uint32_t NoteStore::add(Annotation a, uint32_t now) {
  if (items_.size() >= kMaxItems || nextId_ == 0) return 0;
  a.id = nextId_;
  a.created = a.updated = now;
  a.chapterTitle = clip(a.chapterTitle, 256);
  a.excerpt = clip(a.excerpt, kMaxExcerpt);
  a.note = clip(a.note, kMaxNote);
  if (a.end < a.start) a.end = a.start;
  size_t cost = a.excerpt.size() + a.note.size() + a.chapterTitle.size() + 128;
  if (bytes_ + cost > kMaxBytes) return 0;
  if (!appendLine(encodeAdd(a))) return 0;
  bytes_ += cost;
  ++nextId_;
  items_.push_back(std::move(a));
  return items_.back().id;
}

bool NoteStore::editNote(uint32_t id, const std::string& note, uint32_t now) {
  auto it = std::find_if(items_.begin(), items_.end(), [&](const Annotation& a) { return a.id == id; });
  if (it == items_.end()) return false;
  std::string n = clip(note, kMaxNote);
  JsonWriter w;
  w.str("op", "edit");
  w.num("id", id);
  w.num("updated", now);
  w.str("note", n);
  if (!appendLine(w.finish())) return false;
  it->note = std::move(n);
  it->updated = now;
  ++garbage_;
  return true;
}

bool NoteStore::remove(uint32_t id) {
  auto it = std::find_if(items_.begin(), items_.end(), [&](const Annotation& a) { return a.id == id; });
  if (it == items_.end()) return false;
  JsonWriter w;
  w.str("op", "del");
  w.num("id", id);
  if (!appendLine(w.finish())) return false;
  items_.erase(it);
  garbage_ += 2;
  return true;
}

bool NoteStore::compact() {
  if (readOnly_) return false;
  std::string all = headerLine() + "\n";
  for (const auto& a : items_) all += encodeAdd(a) + "\n";
  if (!writeFileAtomic(path_, all.data(), all.size())) return false;
  garbage_ = 0;
  needNewline_ = false;
  return true;
}

std::string NoteStore::toMarkdown() const {
  std::vector<const Annotation*> v;
  for (const auto& a : items_) v.push_back(&a);
  std::stable_sort(v.begin(), v.end(), [](const Annotation* x, const Annotation* y) { return x->start < y->start; });
  auto oneLine = [](const std::string& s) {
    std::string r;
    for (char c : s) r.push_back(c == '\n' ? ' ' : c);
    return r;
  };
  std::string md = "# " + (title_.empty() ? std::string("(không tên)") : oneLine(title_)) + "\n\n";
  if (!author_.empty()) md += "*" + oneLine(author_) + "*\n\n";
  std::string lastChapter;
  bool firstChapter = true;
  for (const Annotation* a : v) {
    if (firstChapter || a->chapterTitle != lastChapter) {
      md += "## " + (a->chapterTitle.empty() ? std::string("—") : oneLine(a->chapterTitle)) + "\n\n";
      lastChapter = a->chapterTitle;
      firstChapter = false;
    }
    if (a->type == NoteType::Bookmark) {
      md += "- 🔖 Đánh dấu (chương " + std::to_string(a->start.chapter + 1) + ", đoạn " +
            std::to_string(a->start.para + 1) + ")\n";
    } else if (!a->excerpt.empty()) {
      // multi-line quote: one "> " per line
      std::string q = "> ";
      for (char c : a->excerpt) {
        q.push_back(c);
        if (c == '\n') q += "> ";
      }
      md += q + "\n";
    }
    if (!a->note.empty()) md += "\n**Ghi chú:** " + a->note + "\n";
    md += "\n";
  }
  return md;
}

bool NoteStore::exportMarkdown(const std::string& path) const {
  std::string md = toMarkdown();
  return writeFileAtomic(path, md.data(), md.size());
}

}  // namespace rc
