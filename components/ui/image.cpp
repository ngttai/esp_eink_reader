#include "ui/image.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "lvgl.h"
#define LODEPNG_NO_COMPILE_CPP
extern "C" {
#include "src/libs/lodepng/lodepng.h"
}
#include "src/libs/tjpgd/tjpgd.h"

namespace images {
namespace {

constexpr size_t MAX_PIXELS = 6 * 1000 * 1000;

Gray shrink(const Gray &in, int max_w, int max_h)
{
    if (in.empty() || (in.w <= max_w && in.h <= max_h)) {
        return in;
    }
    Gray out;
    const double scale = std::min(static_cast<double>(max_w) / in.w, static_cast<double>(max_h) / in.h);
    out.w = std::max(1, static_cast<int>(in.w * scale));
    out.h = std::max(1, static_cast<int>(in.h * scale));
    out.pixels.resize(static_cast<size_t>(out.w) * out.h);
    for (int y = 0; y < out.h; ++y) {
        const int y0 = y * in.h / out.h, y1 = std::max(y0 + 1, (y + 1) * in.h / out.h);
        for (int x = 0; x < out.w; ++x) {
            const int x0 = x * in.w / out.w, x1 = std::max(x0 + 1, (x + 1) * in.w / out.w);
            uint32_t sum = 0;
            for (int j = y0; j < y1; ++j) {
                for (int i = x0; i < x1; ++i) {
                    sum += in.pixels[static_cast<size_t>(j) * in.w + i];
                }
            }
            out.pixels[static_cast<size_t>(y) * out.w + x] = static_cast<uint8_t>(sum / ((y1 - y0) * (x1 - x0)));
        }
    }
    return out;
}

Gray png(const std::string &bytes)
{
    Gray out;
    const auto *data = reinterpret_cast<const unsigned char *>(bytes.data());
    if (bytes.size() < 24) {
        return out;
    }
    // Size first: a huge picture must not be allocated.
    const uint32_t pw = (data[16] << 24) | (data[17] << 16) | (data[18] << 8) | data[19];
    const uint32_t ph = (data[20] << 24) | (data[21] << 16) | (data[22] << 8) | data[23];
    if (pw == 0 || ph == 0 || static_cast<size_t>(pw) * ph > MAX_PIXELS / 2) {
        return out;
    }
    // LVGL's build of lodepng returns a draw buffer.
    unsigned char *result = nullptr;
    unsigned w = 0, h = 0;
    if (lodepng_decode32(&result, &w, &h, data, bytes.size()) != 0 || result == nullptr) {
        // Some failures (bad scanlines, an unsupported conversion) leave the decoded buffer allocated.
        if (result != nullptr) {
            lv_draw_buf_destroy(reinterpret_cast<lv_draw_buf_t *>(result));
        }
        return out;
    }
    lv_draw_buf_t *buf = reinterpret_cast<lv_draw_buf_t *>(result);
    out.w = static_cast<int>(w);
    out.h = static_cast<int>(h);
    out.pixels.resize(static_cast<size_t>(w) * h);
    for (unsigned y = 0; y < h; ++y) {
        const unsigned char *p = buf->data + static_cast<size_t>(y) * buf->header.stride;
        for (unsigned x = 0; x < w; ++x, p += 4) {
            const int gray = (p[0] * 30 + p[1] * 59 + p[2] * 11) / 100;
            out.pixels[static_cast<size_t>(y) * w + x] =
                static_cast<uint8_t>((gray * p[3] + 255 * (255 - p[3])) / 255); // on white
        }
    }
    lv_draw_buf_destroy(buf);
    return out;
}

struct Jpeg {
    const std::string *bytes;
    size_t at;
    Gray *out;
};

size_t jpeg_in(JDEC *jd, uint8_t *buf, size_t n)
{
    Jpeg *j = static_cast<Jpeg *>(jd->device);
    n = std::min(n, j->bytes->size() - j->at);
    if (buf != nullptr) {
        std::memcpy(buf, j->bytes->data() + j->at, n);
    }
    j->at += n;
    return n;
}

int jpeg_out(JDEC *jd, void *bitmap, JRECT *rect)
{
    Jpeg *j = static_cast<Jpeg *>(jd->device);
    const uint8_t *p = static_cast<const uint8_t *>(bitmap);
    for (int y = rect->top; y <= rect->bottom; ++y) {
        for (int x = rect->left; x <= rect->right; ++x, p += 3) {
            if (x < j->out->w && y < j->out->h) {
                j->out->pixels[static_cast<size_t>(y) * j->out->w + x] =
                    static_cast<uint8_t>((p[0] + 2 * p[1] + p[2]) / 4);
            }
        }
    }
    return 1;
}

Gray jpeg(const std::string &bytes)
{
    Gray out;
    Jpeg source{&bytes, 0, &out};
    std::vector<uint8_t> pool(8192);
    JDEC jd;
    if (jd_prepare(&jd, jpeg_in, pool.data(), pool.size(), &source) != JDR_OK ||
            static_cast<size_t>(jd.width) * jd.height > MAX_PIXELS) {
        return out;
    }
    out.w = jd.width;
    out.h = jd.height;
    out.pixels.assign(static_cast<size_t>(out.w) * out.h, 255);
    if (jd_decomp(&jd, jpeg_out, 0) != JDR_OK) {
        return Gray{};
    }
    return out;
}

} // namespace

Gray decode(const std::string &bytes, int max_w, int max_h)
{
    if (bytes.size() > 8 && std::memcmp(bytes.data(), "\x89PNG", 4) == 0) {
        return shrink(png(bytes), max_w, max_h);
    }
    if (bytes.size() > 4 && static_cast<uint8_t>(bytes[0]) == 0xFF && static_cast<uint8_t>(bytes[1]) == 0xD8) {
        return shrink(jpeg(bytes), max_w, max_h);
    }
    return Gray{};
}

bool read_file(const std::string &path, std::string &out, size_t max_bytes)
{
    FILE *f = std::fopen(path.c_str(), "rb");
    if (f == nullptr) {
        return false;
    }
    out.clear();
    char buf[4096];
    size_t n = 0;
    while ((n = std::fread(buf, 1, sizeof(buf), f)) > 0 && out.size() <= max_bytes) {
        out.append(buf, n);
    }
    std::fclose(f);
    return !out.empty() && out.size() <= max_bytes;
}

} // namespace images
