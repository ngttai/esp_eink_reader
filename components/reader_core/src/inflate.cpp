#include "reader_core/inflate.hpp"

#include <cstring>
#include <new>

#if defined(READER_INFLATE_TINFL)
// ESP: <esp_rom/include/miniz.h> matches the tinfl layout in the esp32s31 ROM.
// Host: shim pointing to CrossPoint's copy of miniz (functions renamed).
#include "miniz.h"
#else
#include <zlib.h>
#endif

namespace rc {

#if defined(READER_INFLATE_TINFL)

struct Inflater::Impl {
  tinfl_decompressor decomp;
  uint8_t dict[TINFL_LZ_DICT_SIZE];
  size_t dictOfs = 0;
  size_t pendStart = 0;
  size_t pendLen = 0;
  bool done = false;
  bool failed = false;
};

Inflater::Inflater() = default;
Inflater::~Inflater() = default;

bool Inflater::reset() {
  if (!impl_) {
    impl_.reset(new (std::nothrow) Impl());
    if (!impl_) return false;
  }
  tinfl_init(&impl_->decomp);
  impl_->dictOfs = impl_->pendStart = impl_->pendLen = 0;
  impl_->done = impl_->failed = false;
  return true;
}

Inflater::Result Inflater::run(const uint8_t* in, size_t inLen, size_t& inUsed, uint8_t* out, size_t outCap,
                               size_t& outLen) {
  inUsed = 0;
  outLen = 0;
  if (!impl_ || impl_->failed) return Result::Error;
  Impl& s = *impl_;
  for (;;) {
    if (s.pendLen) {
      size_t n = s.pendLen < outCap - outLen ? s.pendLen : outCap - outLen;
      std::memcpy(out + outLen, s.dict + s.pendStart, n);
      outLen += n;
      s.pendStart += n;
      s.pendLen -= n;
      if (outLen == outCap) return (s.pendLen == 0 && s.done) ? Result::End : Result::Ok;
    }
    if (s.done) return Result::End;
    size_t inBytes = inLen - inUsed;
    size_t outBytes = TINFL_LZ_DICT_SIZE - s.dictOfs;
    tinfl_status st = tinfl_decompress(&s.decomp, in + inUsed, &inBytes, s.dict, s.dict + s.dictOfs, &outBytes,
                                       TINFL_FLAG_HAS_MORE_INPUT);
    inUsed += inBytes;
    s.pendStart = s.dictOfs;
    s.pendLen = outBytes;
    s.dictOfs = (s.dictOfs + outBytes) & (TINFL_LZ_DICT_SIZE - 1);
    if (st < 0) {
      s.failed = true;
      return Result::Error;
    }
    if (st == TINFL_STATUS_DONE) {
      s.done = true;
      continue;
    }
    if (st == TINFL_STATUS_NEEDS_MORE_INPUT && outBytes == 0 && inUsed >= inLen) return Result::NeedInput;
    if (st == TINFL_STATUS_NEEDS_MORE_INPUT && outBytes == 0 && inBytes == 0) {
      // no progress although input remains: corrupt stream
      s.failed = true;
      return Result::Error;
    }
  }
}

long Inflater::inflateBlock(const uint8_t* in, size_t inLen, uint8_t* out, size_t outCap) {
  std::unique_ptr<tinfl_decompressor> d(new (std::nothrow) tinfl_decompressor);
  if (!d) return -1;
  tinfl_init(d.get());
  size_t inBytes = inLen;
  size_t outBytes = outCap;
  // Non-wrapping output buffer: large enough for the whole chunk.
  tinfl_status st = tinfl_decompress(d.get(), in, &inBytes, out, out, &outBytes,
                                     TINFL_FLAG_HAS_MORE_INPUT | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
  if (st < 0) return -1;
  return long(outBytes);
}

#else  // zlib

struct Inflater::Impl {
  z_stream zs;
  bool inited = false;
  bool done = false;
  bool failed = false;
  ~Impl() {
    if (inited) inflateEnd(&zs);
  }
};

Inflater::Inflater() = default;
Inflater::~Inflater() = default;

bool Inflater::reset() {
  if (!impl_) {
    impl_.reset(new (std::nothrow) Impl());
    if (!impl_) return false;
  }
  Impl& s = *impl_;
  if (s.inited) {
    inflateEnd(&s.zs);
    s.inited = false;
  }
  std::memset(&s.zs, 0, sizeof(s.zs));
  if (inflateInit2(&s.zs, -15) != Z_OK) return false;
  s.inited = true;
  s.done = s.failed = false;
  return true;
}

Inflater::Result Inflater::run(const uint8_t* in, size_t inLen, size_t& inUsed, uint8_t* out, size_t outCap,
                               size_t& outLen) {
  inUsed = 0;
  outLen = 0;
  if (!impl_ || !impl_->inited || impl_->failed) return Result::Error;
  Impl& s = *impl_;
  if (s.done) return Result::End;
  s.zs.next_in = const_cast<Bytef*>(in);
  s.zs.avail_in = uInt(inLen);
  s.zs.next_out = out;
  s.zs.avail_out = uInt(outCap);
  int r = inflate(&s.zs, Z_SYNC_FLUSH);
  inUsed = inLen - s.zs.avail_in;
  outLen = outCap - s.zs.avail_out;
  if (r == Z_STREAM_END) {
    s.done = true;
    return Result::End;
  }
  if (r == Z_OK || r == Z_BUF_ERROR) {
    if (outLen == outCap) return Result::Ok;
    if (inUsed >= inLen) return Result::NeedInput;
    if (r == Z_BUF_ERROR) {
      s.failed = true;
      return Result::Error;
    }
    return Result::Ok;
  }
  s.failed = true;
  return Result::Error;
}

long Inflater::inflateBlock(const uint8_t* in, size_t inLen, uint8_t* out, size_t outCap) {
  z_stream zs;
  std::memset(&zs, 0, sizeof(zs));
  if (inflateInit2(&zs, -15) != Z_OK) return -1;
  zs.next_in = const_cast<Bytef*>(in);
  zs.avail_in = uInt(inLen);
  zs.next_out = out;
  zs.avail_out = uInt(outCap);
  int r = inflate(&zs, Z_SYNC_FLUSH);
  long n = long(outCap - zs.avail_out);
  inflateEnd(&zs);
  if (r != Z_OK && r != Z_STREAM_END && r != Z_BUF_ERROR) return -1;
  return n;
}

#endif

}  // namespace rc
