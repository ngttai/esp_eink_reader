// Per-book notes / highlights / bookmarks: append-only JSONL file on SD.
// Line 1: {"op":"book",...}; then "add" / "edit" / "del". Opening the file = replay.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "reader_core/book.hpp"

namespace rc {

enum class NoteType : uint8_t { Highlight, Note, Bookmark };

struct Annotation {
  uint32_t id = 0;
  NoteType type = NoteType::Highlight;
  Position start, end;      // [start, end) in the book
  std::string chapterTitle;
  std::string excerpt;      // excerpt (<= kMaxExcerpt)
  std::string note;         // user note (<= kMaxNote)
  uint8_t color = 0;
  uint32_t created = 0, updated = 0;  // epoch seconds (supplied by caller)
};

class NoteStore {
 public:
  static constexpr size_t kMaxExcerpt = 4096;
  static constexpr size_t kMaxNote = 8192;
  static constexpr size_t kMaxItems = 4096;
  static constexpr size_t kMaxLine = 32768;
  static constexpr size_t kMaxBytes = 4u << 20;  // RAM cap during replay

  // Open/create the file. bookTitle/author are written only on creation.
  bool open(const std::string& path, const std::string& bookTitle, const std::string& author);
  const std::vector<Annotation>& items() const { return items_; }
  const Annotation* get(uint32_t id) const;
  // Add; returns id (>0) or 0 on error/full.
  uint32_t add(Annotation a, uint32_t now);
  bool editNote(uint32_t id, const std::string& note, uint32_t now);
  bool remove(uint32_t id);
  // Rewrite the file with only the current state (atomic).
  bool compact();
  // Number of garbage lines (edit/del/corrupt lines) - used to decide on compaction.
  size_t garbage() const { return garbage_; }
  std::string toMarkdown() const;
  bool exportMarkdown(const std::string& path) const;
  const std::string& bookTitle() const { return title_; }
  // true if open hit an SD read error: all writes are refused to avoid data loss.
  bool readOnly() const { return readOnly_; }

 private:
  bool appendLine(const std::string& line);
  void applyLine(const char* s, size_t len);
  static std::string encodeAdd(const Annotation& a);
  std::string headerLine() const;
  std::string path_, title_, author_;
  std::vector<Annotation> items_;
  uint32_t nextId_ = 1;
  size_t garbage_ = 0;
  bool needNewline_ = false;
  bool readOnly_ = false;
  size_t bytes_ = 0;
};

}  // namespace rc
