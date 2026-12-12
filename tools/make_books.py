#!/usr/bin/env python3
"""Write the sample books (original text, written for this project) into a folder. Usage: make_books.py <dir>"""
import pathlib
import sys
import zipfile
from xml.sax.saxutils import escape

FERRY = [
    ("Chương 1: Bến đò buổi sớm", [
        "Trời chưa sáng hẳn thì ông Tư đã ra bến. Sương còn nằm thấp trên mặt sông, trắng như một lớp khói mỏng, và con đò gỗ cột ở gốc gạo khẽ nhịp lên nhịp xuống theo con nước.",
        "Ông không vội. Hơn ba mươi năm chèo đò, ông biết khách sớm nhất bao giờ cũng là bà bán xôi, rồi đến mấy đứa học trò, sau cùng mới là người đi chợ huyện.",
        "Hôm nay lại khác. Đứng chờ sẵn ở đầu cầu là một người lạ, vai đeo chiếc túi vải cũ, tay cầm một cuốn sổ đã quăn mép.",
        "- Bác cho cháu qua bên kia sông - người ấy nói. - Cháu không vội, bác chèo chậm cũng được.",
        "Ông Tư gật đầu, tháo dây. Mái chèo khua nhẹ, mặt nước mở ra rồi khép lại phía sau, không để lại dấu gì.",
    ]),
    ("Chương 2: Cuốn sổ của người khách", [
        "Giữa sông, gió nổi lên một chút. Người khách mở sổ, đọc thầm vài dòng rồi nhìn rất lâu về phía rặng tre bờ bên kia.",
        "- Hồi trước ở đó có một ngôi nhà mái lá, trước sân trồng hai cây cau. Bác còn nhớ không?",
        "Ông Tư nhớ chứ. Nhà ấy của bà giáo Hiền. Chiều nào bà cũng thắp một ngọn đèn dầu đặt nơi cửa sổ, để ai qua sông muộn còn biết đường vào bến.",
        "Người khách nghe xong thì cúi đầu ghi mấy chữ. Nét bút run, không phải vì đò lắc.",
        "- Cháu là cháu ngoại của bà - người ấy nói. - Mẹ cháu dặn khi nào làm được điều gì tử tế thì về thắp lại ngọn đèn.",
    ]),
    ("Chương 3: Ngọn đèn", [
        "Ngôi nhà không còn mái lá. Hai cây cau còn một. Nhưng khung cửa sổ quay ra sông vẫn ở đó, sơn đã bong, bản lề kêu khẽ khi mở.",
        "Người khách lau bụi trên chiếc đèn dầu tìm được trong góc bếp, rót dầu, khêu bấc. Ngọn lửa nhỏ, vàng và đứng yên.",
        "Tối hôm ấy ông Tư neo đò muộn hơn mọi ngày. Từ giữa sông, ông thấy đốm sáng nơi cửa sổ cũ và bất giác chèo chậm lại.",
        "Có những thứ không cần ai bảo phải giữ, người ta vẫn giữ. Ông nghĩ vậy, rồi cho mũi đò hướng về phía ánh đèn.",
    ]),
    ("Chương 4: Mùa nước lên", [
        "Tháng chín, nước dâng sát chân cầu. Xóm nhỏ thay nhau ra bến giúp ông Tư cột lại dây, kê cao mấy tấm ván.",
        "Người khách năm nào giờ là cô giáo mới của trường xã. Sau giờ dạy, cô ngồi ở bậc cửa chấm bài, đèn đã thắp từ lúc trời còn nhá nhem.",
        "- Đèn điện sáng rồi, cô còn thắp đèn dầu làm chi? - một đứa nhỏ hỏi.",
        "- Đèn điện để mình đọc - cô cười. - Còn đèn này để người ta biết ở đây có người đang đợi.",
    ]),
]

LAMPS = [
    ("Người giữ lửa", [
        "Xóm Rạch có một nghề không ai trả công: mỗi tối, một nhà nhận phần thắp đèn ở đầu cầu khỉ. Hết lượt thì treo chiếc khăn đỏ trước ngõ nhà kế bên.",
        "Lệ ấy có từ hồi chưa có điện, và vẫn còn tới khi điện về đã lâu.",
        "Đêm mưa, người già nhất xóm đội nón đi một vòng, xem đèn có tắt không. Cụ bảo đèn tắt thì <b>người đi đêm sẽ hụt chân</b>, mà lòng người trong xóm cũng hụt theo.",
    ]),
    ("Đêm mất điện", [
        "Năm bão lớn, cả xã tối om bốn đêm liền. Chỉ đầu cầu Rạch còn một chấm sáng.",
        "Người từ xóm dưới chạy lên tránh nước cứ nhắm chấm sáng ấy mà đi. Sáng ra đếm lại, đủ cả.",
        "Từ đó không ai còn hỏi thắp đèn để làm gì.",
    ]),
    ("Tấm khăn đỏ", [
        "Tấm khăn đã bạc màu, vá hai chỗ. Đến lượt nhà ai, trẻ con trong nhà ấy tranh nhau cầm hộp quẹt.",
        "Người lớn đứng sau, che gió bằng bàn tay, không nói gì. <b>Bài học</b> trong xóm phần nhiều được dạy theo cách đó.",
    ]),
]

GUIDE = """Chương 1: Lật trang

Chạm vào phần ba bên phải để sang trang sau, phần ba bên trái để về trang trước. Hai phím dưới kính và hai phím âm lượng cũng lật trang được.

Chạm vào giữa màn hình để mở menu đọc.

Chương 2: Menu đọc

Menu có bốn mục: Mục lục, Font, Dấu trang và Cài đặt. Trong mục Font, bạn đổi cỡ chữ, chọn chữ có chân hay không chân và thêm dấu trang.

Chương 3: Thử tiếng Việt

Đủ dấu: ắ ằ ẳ ẵ ặ ấ ầ ẩ ẫ ậ ế ề ể ễ ệ ố ồ ổ ỗ ộ ớ ờ ở ỡ ợ ứ ừ ử ữ ự ý ỳ ỷ ỹ ỵ đ Đ.

Câu dài để xem ngắt dòng: Nghiêng nghiêng mái lá ven sông, những người thợ khuya vẫn lặng lẽ khâu lại từng mảnh buồm cũ trước khi con nước lớn kịp tràn qua bậc thềm.
"""


def write_txt(path, chapters):
    text = "".join(title + "\n\n" + "\n\n".join(paras) + "\n\n" for title, paras in chapters)
    path.write_text(text, encoding="utf-8")


def write_epub(path, title, chapters):
    manifest = "".join(f'<item id="c{i}" href="c{i}.xhtml" media-type="application/xhtml+xml"/>' for i in range(len(chapters)))
    spine = "".join(f'<itemref idref="c{i}"/>' for i in range(len(chapters)))
    nav = "".join(f'<li><a href="c{i}.xhtml">{escape(t)}</a></li>' for i, (t, _) in enumerate(chapters))
    with zipfile.ZipFile(path, "w") as z:
        z.writestr("mimetype", "application/epub+zip")
        z.writestr("META-INF/container.xml", '<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>')
        z.writestr("content.opf", f'<?xml version="1.0" encoding="utf-8"?><package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="i"><metadata xmlns:dc="http://purl.org/dc/elements/1.1/"><dc:identifier id="i">esp-reader-sample</dc:identifier><dc:title>{escape(title)}</dc:title><dc:language>vi</dc:language></metadata><manifest><item id="nav" href="nav.xhtml" media-type="application/xhtml+xml" properties="nav"/>{manifest}</manifest><spine>{spine}</spine></package>', compress_type=zipfile.ZIP_DEFLATED)
        z.writestr("nav.xhtml", f'<?xml version="1.0" encoding="utf-8"?><html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops"><head><title>Mục lục</title></head><body><nav epub:type="toc"><ol>{nav}</ol></nav></body></html>', compress_type=zipfile.ZIP_DEFLATED)
        for i, (chapter, paras) in enumerate(chapters):
            body = "".join(f"<p>{p}</p>" for p in paras)
            z.writestr(f"c{i}.xhtml", f'<?xml version="1.0" encoding="utf-8"?><html xmlns="http://www.w3.org/1999/xhtml"><head><title>{escape(chapter)}</title></head><body><h1>{escape(chapter)}</h1>{body}</body></html>', compress_type=zipfile.ZIP_DEFLATED)


def main():
    out = pathlib.Path(sys.argv[1])
    out.mkdir(parents=True, exist_ok=True)
    write_txt(out / "Bến đò cuối làng.txt", FERRY)
    write_epub(out / "Những ngọn đèn bên sông và người giữ lửa của xóm nhỏ.epub",
               "Những ngọn đèn bên sông và người giữ lửa của xóm nhỏ", LAMPS)
    (out / "Sổ tay đọc thử.txt").write_text(GUIDE, encoding="utf-8")


main()
