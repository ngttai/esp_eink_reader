#!/usr/bin/env python3
"""Make the Home clock digits (0-9 and ':') as an LVGL bitmap font from Be Vietnam Pro Regular.

Usage: tools/make_clock_font.py        (writes components/ui/assets/font_clock_160_2.c)
The digit "0" is drawn 124 px tall, 2 bits per pixel, bits packed without row padding."""
import pathlib
from PIL import Image, ImageDraw, ImageFont

ROOT = pathlib.Path(__file__).resolve().parent.parent
TTF = ROOT / "components/platform/fonts/BeVietnamPro-Regular.ttf"
OUT = ROOT / "components/ui/assets/font_clock_160_2.c"
NAME = "font_clock_160_2"
ZERO_H, LINE_HEIGHT, BASE_LINE = 124, 214, 46
CHARS = "0123456789:"


def pick_size():
    for size in range(100, 260):
        box = ImageFont.truetype(str(TTF), size).getbbox("0", anchor="ls")
        if box[3] - box[1] >= ZERO_H:
            return size
    raise SystemExit("no size fits")


def main():
    size = pick_size()
    font = ImageFont.truetype(str(TTF), size)
    bitmap, glyphs = bytearray(), []
    for ch in CHARS:
        l0, t0, r0, b0 = font.getbbox(ch, anchor="ls")  # relative to the pen on the baseline
        canvas = Image.new("L", (r0 - l0 + 8, b0 - t0 + 8), 0)
        ImageDraw.Draw(canvas).text((4 - l0, 4 - t0), ch, font=font, fill=255, anchor="ls")
        ink = canvas.getbbox()  # the drawn pixels only
        img = canvas.crop(ink)
        w, h = img.size
        left, bottom = ink[0] - 4 + l0, ink[3] - 4 + t0
        bits = "".join(format((v * 3 + 127) // 255, "02b") for v in img.getdata())
        bits += "0" * (-len(bits) % 8)
        glyphs.append((len(bitmap), round(font.getlength(ch) * 16), w, h, left, -bottom))
        bitmap += int(bits, 2).to_bytes(len(bits) // 8, "big")
    rows = [", ".join(f"0x{b:02x}" for b in bitmap[i:i + 16]) for i in range(0, len(bitmap), 16)]
    dsc = "\n".join(f"    {{.bitmap_index = {i}, .adv_w = {a}, .box_w = {w}, .box_h = {h}, .ofs_x = {x}, .ofs_y = {y}}},"
                    for i, a, w, h, x, y in glyphs)
    OUT.write_text(f"""// Home clock digits "0123456789:", Be Vietnam Pro Regular at {size} px, 2 bpp. Made by tools/make_clock_font.py.
// Be Vietnam Pro: SIL Open Font License 1.1 (components/platform/fonts/OFL-BeVietnamPro.txt).
#ifdef LV_LVGL_H_INCLUDE_SIMPLE
#include "lvgl.h"
#else
#include "lvgl/lvgl.h"
#endif

static LV_ATTRIBUTE_LARGE_CONST const uint8_t glyph_bitmap[] = {{
    {(",\n    ").join(rows)}
}};

static const lv_font_fmt_txt_glyph_dsc_t glyph_dsc[] = {{
    {{.bitmap_index = 0, .adv_w = 0, .box_w = 0, .box_h = 0, .ofs_x = 0, .ofs_y = 0}},
{dsc}
}};

static const lv_font_fmt_txt_cmap_t cmaps[] = {{
    {{.range_start = 48, .range_length = {len(CHARS)}, .glyph_id_start = 1, .unicode_list = NULL,
     .glyph_id_ofs_list = NULL, .list_length = 0, .type = LV_FONT_FMT_TXT_CMAP_FORMAT0_TINY}},
}};

static const lv_font_fmt_txt_dsc_t font_dsc = {{
    .glyph_bitmap = glyph_bitmap,
    .glyph_dsc = glyph_dsc,
    .cmaps = cmaps,
    .kern_dsc = NULL,
    .kern_scale = 0,
    .cmap_num = 1,
    .bpp = 2,
    .kern_classes = 0,
    .bitmap_format = 0,
}};

const lv_font_t {NAME} = {{
    .get_glyph_dsc = lv_font_get_glyph_dsc_fmt_txt,
    .get_glyph_bitmap = lv_font_get_bitmap_fmt_txt,
    .line_height = {LINE_HEIGHT},
    .base_line = {BASE_LINE},
    .subpx = LV_FONT_SUBPX_NONE,
    .underline_position = -1,
    .underline_thickness = 1,
    .dsc = &font_dsc,
    .fallback = NULL,
    .user_data = NULL,
}};
""")
    width = sum(g[1] for g in glyphs[:1]) * 4 // 16 + glyphs[-1][1] // 16
    print(f"{OUT.name}: {size} px, {len(bitmap)} bytes, '00:00' is {width} px wide")
    for ch, g in zip(CHARS, glyphs):
        print(ch, g[1:])


main()
