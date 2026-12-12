# Sample SD card: Vietnamese TXT books and one small EPUB.
import pathlib, shutil, sys, zipfile

# Two card fonts (copies of the built-in assets under other names) for Settings > Reading > Font and the reader.
fonts = pathlib.Path(sys.argv[1]) / "fonts"
fonts.mkdir(parents=True, exist_ok=True)
assets = pathlib.Path(__file__).resolve().parents[1] / "components" / "platform" / "fonts"
shutil.copy(assets / "NotoSerif-Italic.ttf", fonts / "Noto Serif Italic.ttf")
shutil.copy(assets / "BeVietnamPro-SemiBold.ttf", fonts / "Interface SemiBold.ttf")

root = pathlib.Path(sys.argv[1]) / "books"
root.mkdir(parents=True, exist_ok=True)
para = ("Buổi sáng hôm ấy trời trong và gió nhẹ. Người lái đò đứng ở đầu bến, nhìn sang bờ bên kia, nơi những "
        "rặng tre nghiêng mình soi bóng xuống dòng nước. Đã nhiều năm nay ông vẫn đưa khách qua sông, từ lúc "
        "mặt trời chưa lên cho đến khi đêm xuống.")
text = "".join(f"Chương {c}\n\n" + "\n\n".join(para for _ in range(14)) + "\n\n" for c in range(1, 15))
(root / "Truyen ngan.txt").write_text(text, encoding="utf-8")
for i in range(1, 14):
    (root / f"Tuyen tap {i:02d}.txt").write_text(text[:4000], encoding="utf-8")
body = "".join(f"<p>{para} <b>Chữ đậm ở đây.</b></p>" for _ in range(8))
with zipfile.ZipFile(root / "Sach epub.epub", "w") as z:
    z.writestr("mimetype", "application/epub+zip")
    z.writestr("META-INF/container.xml", '<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>')
    z.writestr("content.opf", '<?xml version="1.0"?><package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="i"><metadata xmlns:dc="http://purl.org/dc/elements/1.1/"><dc:identifier id="i">x</dc:identifier><dc:title>Sách thử</dc:title></metadata><manifest><item id="c" href="c.xhtml" media-type="application/xhtml+xml"/></manifest><spine><itemref idref="c"/></spine></package>')
    z.writestr("c.xhtml", f'<?xml version="1.0" encoding="utf-8"?><html xmlns="http://www.w3.org/1999/xhtml"><head><title>Một</title></head><body><h1>Chương một</h1>{body}</body></html>')

# A folder, and an EPUB with a cover, a picture and italic text.
import struct, zlib
def png(w, h, f):
    raw = b"".join(b"\x00" + bytes(f(x, y) for x in range(w)) for y in range(h))
    chunk = lambda t, d: struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))
    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 0, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw)) + chunk(b"IEND", b"")
cover = png(300, 420, lambda x, y: 0 if (x - 150) ** 2 + (y - 150) ** 2 < 6400 else (85 if y > 300 else 221))
plate = png(500, 260, lambda x, y: 0 if abs(y - 130 - 60 * ((x // 50) % 2)) < 8 else 238)
(root / "Truyen tranh").mkdir(exist_ok=True)
(root / "Truyen tranh" / "Cuon trong thu muc.txt").write_text(text[:3000], encoding="utf-8")
with zipfile.ZipFile(root / "Bia va hinh.epub", "w") as z:
    z.writestr("mimetype", "application/epub+zip")
    z.writestr("META-INF/container.xml", '<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>')
    z.writestr("content.opf", '<?xml version="1.0"?><package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="i"><metadata xmlns:dc="http://purl.org/dc/elements/1.1/"><dc:identifier id="i">y</dc:identifier><dc:title>Bia</dc:title></metadata><manifest><item id="cv" href="cover.png" media-type="image/png" properties="cover-image"/><item id="p" href="plate.png" media-type="image/png"/><item id="c" href="c.xhtml" media-type="application/xhtml+xml"/></manifest><spine><itemref idref="c"/></spine></package>')
    z.writestr("cover.png", cover)
    z.writestr("plate.png", plate)
    z.writestr("c.xhtml", f'<?xml version="1.0" encoding="utf-8"?><html xmlns="http://www.w3.org/1999/xhtml"><head><title>Hình</title></head><body><h1>Trang có hình</h1><p>{para} <i>Đoạn chữ nghiêng nằm ở đây.</i></p><p><img src="plate.png" alt="hinh"/></p><p>{para}</p></body></html>')

# Standby pictures, a to-do list and two app folders.
card = pathlib.Path(sys.argv[1])
(card / "wallpaper").mkdir(exist_ok=True)
(card / "wallpaper" / "nui.png").write_bytes(png(342, 608, lambda x, y: 0 if y > 420 - abs((x % 220) - 110) else (170 if (x - 250) ** 2 + (y - 130) ** 2 < 2500 else 255)))
(card / "wallpaper" / "song.png").write_bytes(png(342, 608, lambda x, y: 85 if (y + (x // 30 % 2) * 10) % 60 < 14 and y > 300 else 255))
(card / "esp_reader").mkdir(exist_ok=True)
(card / "esp_reader" / "tasks.txt").write_text("1|Trả sách thư viện\n0|Đọc hết chương ba trước tối thứ sáu, ghi lại những đoạn muốn bàn với nhóm đọc sách\n0|Mua pin dự phòng\n", encoding="utf-8")
for name in ("Lich", "May tinh"):
    (card / "metalio" / "e-ink" / "apps" / name).mkdir(parents=True, exist_ok=True)
