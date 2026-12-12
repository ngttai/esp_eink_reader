// PNG / JPEG to 8-bit gray (decoders shipped with LVGL). No LVGL objects.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace images {

struct Gray {
    int w = 0;
    int h = 0;
    std::vector<uint8_t> pixels;
    bool empty() const { return pixels.empty(); }
};

// Decode and shrink to fit in max_w x max_h (aspect kept, never enlarged). Empty on failure: progressive JPEG and
// very large pictures are not handled.
Gray decode(const std::string &bytes, int max_w, int max_h);
bool read_file(const std::string &path, std::string &out, size_t max_bytes);

} // namespace images
