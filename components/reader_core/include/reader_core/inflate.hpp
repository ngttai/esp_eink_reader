// Streaming raw deflate decompression (raw, no zlib header).
// Backend: READER_INFLATE_TINFL (ROM tinfl on ESP, miniz on host) or zlib.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>

namespace rc {

class Inflater {
 public:
  enum class Result {
    Ok,         // out is full, more data may remain
    NeedInput,  // all input consumed, out not full
    End,        // reached end of deflate stream, fully flushed
    Error,
  };

  Inflater();
  ~Inflater();
  Inflater(const Inflater&) = delete;
  Inflater& operator=(const Inflater&) = delete;

  // Allocate state (~43 KB with tinfl). false if out of RAM.
  bool reset();
  // Decompress: reads at most inLen bytes, writes at most outCap bytes.
  Result run(const uint8_t* in, size_t inLen, size_t& inUsed, uint8_t* out, size_t outCap, size_t& outLen);

  // Decompress one independent block into a fixed buffer (used for dictzip chunks, no BFINAL).
  // Returns bytes output, -1 on error. Stops when out is full or input runs out.
  static long inflateBlock(const uint8_t* in, size_t inLen, uint8_t* out, size_t outCap);

  struct Impl;

 private:
  std::unique_ptr<Impl> impl_;
};

}  // namespace rc
