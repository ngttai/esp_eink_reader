// Push-style XML/XHTML parser, byte-by-byte state machine, fixed buffers.
// Tolerates broken input: overlong tags are skipped, unknown entities are kept as-is.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace rc {

struct XmlAttr {
  const char* name;   // local name, lowercase, namespace prefix stripped
  const char* value;  // entities decoded
};

class XmlHandler {
 public:
  virtual ~XmlHandler() = default;
  virtual void onStart(const char* name, const XmlAttr* attrs, size_t nAttrs, bool selfClosing) = 0;
  virtual void onEnd(const char* name) = 0;
  // Text run (entities decoded, CDATA comes through here). May be split across multiple calls.
  virtual void onText(const char* s, size_t len) = 0;
};

class XmlParser {
 public:
  static constexpr size_t kTagMax = 2048;
  static constexpr size_t kMaxAttrs = 24;

  explicit XmlParser(XmlHandler& h) : h_(h) {}
  void feed(const char* data, size_t len);
  void finish();
  // Number of tags dropped for being too long (for tests/logging).
  size_t droppedTags() const { return dropped_; }

  // Decode entities in a string (shared with attributes).
  static void decodeEntities(const char* s, size_t len, std::string& out);
  // Decode 1 entity (without & and ;). false if unknown.
  static bool decodeEntity(const char* name, size_t len, std::string& out);

 private:
  enum class St : uint8_t { Text, Entity, Tag, Comment, CData, Skip };
  void flushText();
  void emitTag();
  void textByte(char c);

  XmlHandler& h_;
  St st_ = St::Text;
  char text_[512];
  size_t textLen_ = 0;
  char ent_[12];
  size_t entLen_ = 0;
  char tag_[kTagMax + 1];
  size_t tagLen_ = 0;
  bool tagOverflow_ = false;
  char quote_ = 0;
  int bracket_ = 0;   // [ ] depth inside <!DOCTYPE
  uint8_t tail_ = 0;  // counts terminator characters (-- or ]]) in comment/CDATA
  size_t dropped_ = 0;
  std::string vals_[kMaxAttrs];  // keeps capacity between tags
};

}  // namespace rc
