#!/usr/bin/env python3
"""Build the user guide EPUB (Vietnamese or English) with a drawn cover and cropped simulator screenshots.

Usage: make_guide.py <sim shots dir> <out.epub> vi|en
The shots come from sim/run.sh (<build dir>/shots). Needs Pillow and the Noto fonts in FONT_DIR.
The reader gives a picture at most 440 px including its caption and prints the alt text as the caption,
so CROPS keeps only the part of each screen the text talks about. Rerun after UI changes and check the crops.
"""
import io
import pathlib
import sys
import zipfile
from xml.sax.saxutils import escape

from PIL import Image, ImageDraw, ImageFont

SHOTS = pathlib.Path(sys.argv[1])
OUT = pathlib.Path(sys.argv[2])
LANG = sys.argv[3]
FONT_DIR = "/usr/share/fonts/truetype/noto/"
TEXT = {
    "vi": dict(title="Hướng dẫn sử dụng Metalio E-Ink 4 Plus", top=("HƯỚNG DẪN", "SỬ DỤNG"),
               tag="Đọc sách · Gửi tệp · Hỏi AI · Cài đặt", toc="Mục lục", cover="Bìa", home="vi_home0"),
    "en": dict(title="Metalio E-Ink 4 Plus User Guide", top=("USER", "GUIDE"),
               tag="Reading · Transfer · Ask AI · Settings", toc="Contents", cover="Cover", home="en_g_home"),
}[LANG]

# Each chapter: (title, [blocks]); a block is ("p", html) | ("h", text) | ("img", shot, caption) | ("ul", [items])
VI = [
    ("1. Làm quen với máy", [
        ("p", "Cuốn sổ tay này giới thiệu mọi chức năng của máy đọc sách Metalio E-Ink 4 Plus chạy firmware esp_reader. Đọc lần lượt hoặc mở <b>Mục lục</b> để nhảy tới phần cần xem."),
        ("h", "Phím cạnh phải (từ trên xuống)"),
        ("ul", [
            "<b>Phím trên cùng (Wake AI)</b>: hiện chưa dùng.",
            "<b>Âm lượng + / −</b>: trong khi đọc dùng để lật trang (+ về trang trước, − sang trang sau); ở trang Hỏi AI và Bluetooth dùng để chỉnh âm lượng.",
            "<b>Nguồn</b>: bấm nhanh để cho máy vào chế độ <b>Chờ</b>; giữ lâu để <b>tắt máy</b>. Khi máy đang chờ, bấm Nguồn để đánh thức.",
        ]),
        ("h", "Ba phím cảm ứng dưới màn hình"),
        ("ul", [
            "<b>Menu</b> (bên trái): quay lại màn hình trước; giữ lâu để về thẳng Trang chủ.",
            "<b>‹</b> và <b>›</b> (bên phải): về trang trước / sang trang sau. Giữ để lật nhanh, mỗi giây một trang.",
        ]),
        ("h", "Thao tác trên màn hình"),
        ("ul", [
            "<b>Chạm</b> để chọn. Sau khi đèn và màn hình đã nghỉ, lần chạm đầu chỉ đánh thức đèn.",
            "<b>Vuốt xuống</b> từ bất kỳ đâu để mở bảng chỉnh nhanh.",
            "<b>Vuốt lên</b> để đóng bảng đang mở; khi đang đọc sách, vuốt lên để mở menu đọc.",
        ]),
        ("p", "Màn hình e-ink giữ hình ảnh mà không tốn điện, nên trang sách vẫn hiện cả khi máy đang chờ. Mỗi lần đổi trang màn có thể chớp nhẹ: đó là cách màn xoá vết cũ."),
    ]),
    ("2. Trang chủ", [
        ("p", "Trang chủ cho biết giờ, ngày, thời tiết nơi bạn ở và các ô chức năng. Trang chủ có hai trang; dùng phím ‹ › hoặc âm lượng để chuyển."),
        ("img", "vi_home0", "Trang chủ."),
        ("ul", [
            "<b>Việc làm</b>: danh sách việc cần làm.",
            "<b>Hỏi AI</b>: trò chuyện bằng giọng nói với trợ lý AI.",
            "<b>Sách</b>: thư viện và sách đang đọc.",
            "<b>Hình nền</b>: chọn ảnh cho màn chờ và màn tắt máy.",
            "<b>Gửi tệp</b>: chép sách, ảnh vào máy qua Wi-Fi hoặc cáp USB.",
            "<b>Cài đặt</b>: mọi tuỳ chọn của máy.",
        ]),
        ("p", "Biểu tượng góc trên cho biết Wi-Fi (gạch chéo khi tắt), giờ và phần trăm pin. Kiểu Trang chủ đổi được trong Cài đặt › Màn hình."),
        ("h", "Bảng chỉnh nhanh"),
        ("p", "Vuốt xuống để mở. Ở đây bạn bật hay tắt đèn, chọn nhanh mức đèn <i>Phòng sáng</i>, <i>Buổi tối</i>, <i>Trước khi ngủ</i>, chỉnh độ sáng và màu ấm, mở Wi-Fi, làm sạch màn hình hoặc vào Cài đặt."),
        ("img", "vi_g_quick", "Bảng chỉnh nhanh."),
    ]),
    ("3. Đưa sách vào máy", [
        ("p", "Máy đọc sách <b>EPUB</b> và <b>TXT</b>. Sách đặt trong thư mục <b>books</b> trên thẻ nhớ (có thể chia thư mục con, sâu tối đa ba cấp). Sách TXT nên lưu dạng UTF-8 để hiện đúng tiếng Việt."),
        ("p", "Có ba cách chép sách, đều nằm trong <b>Gửi tệp</b> (xem chương 5): qua trang web khi điện thoại hay máy tính nối vào điểm phát của máy, qua mạng Wi-Fi nhà bạn, hoặc cắm cáp USB để máy tính thấy thẻ nhớ như một ổ đĩa."),
        ("p", "Sách EPUB có ảnh bìa sẽ hiện bìa trên giá sách. Ảnh trong sách (PNG, JPEG) hiện theo thang xám."),
    ]),
    ("4. Đọc sách", [
        ("h", "Thư viện"),
        ("p", "Chạm <b>Sách</b> trên Trang chủ. Ô trên cùng cho biết cuốn đang đọc đã được bao nhiêu phần trăm; chạm <b>Đọc tiếp</b> để mở lại đúng trang. Bên cạnh là thời gian đọc trong tuần, tổng giờ đọc và số cuốn đã đọc xong. Mục <b>Gần đây</b> giữ những cuốn vừa mở."),
        ("img", "vi_library_after", "Thư viện."),
        ("p", "Chạm <b>Giá sách của tôi</b> để xem mọi cuốn trên thẻ, dạng bìa sách hoặc danh sách."),
        ("img", "vi_shelf", "Giá sách dạng bìa."),
        ("h", "Lật trang"),
        ("ul", [
            "Chạm phần ba bên phải màn hình để sang trang sau, phần ba bên trái để về trang trước.",
            "Phím ‹ › dưới kính và hai phím âm lượng cũng lật trang.",
            "Chạm giữa màn hình hoặc vuốt lên để mở menu đọc.",
        ]),
        ("p", "Dòng cuối trang cho biết phần trăm đã đọc, số trang trong chương, pin và giờ."),
        ("h", "Menu đọc"),
        ("p", "Menu có bốn thẻ ở đáy: <b>Mục lục</b>, <b>Font</b>, <b>Dấu trang</b>, <b>Cài đặt</b>. Phím Menu hoặc chạm vào phần trang sách phía trên để đóng."),
        ("img", "vi_menu_toc", "Mục lục: chạm một chương để nhảy tới."),
        ("p", "<b>Font</b>: tăng giảm cỡ chữ, chọn chữ có chân hay không chân, chọn phông khác (nếu có trên thẻ) và nút <b>Đánh dấu</b> để thêm dấu trang ở trang đang đọc."),
        ("img", "vi_menu_font", "Thẻ Font."),
        ("p", "<b>Dấu trang</b>: danh sách các trang đã đánh dấu; chạm để mở lại."),
        ("p", "<b>Cài đặt đọc</b>: xoay màn (dọc, ngang, tự động), chân trang, vùng chạm, nền giấy (tắt, kẻ ô, chấm), gạch chân, tự động lật trang, giãn dòng, lề và độ sáng đèn. Chạm một ô để đổi giá trị."),
        ("img", "vi_menu_settings", "Thẻ Cài đặt trong menu đọc."),
    ]),
    ("5. Gửi tệp", [
        ("p", "Trang <b>Gửi tệp</b> có các thẻ trên cùng: <b>Điểm phát</b>, <b>Wi-Fi</b> và <b>USB</b>. (Thẻ <i>Gửi từ app</i> hiện chưa dùng.) Rời trang hay đổi thẻ là ngừng truyền."),
        ("h", "Điểm phát"),
        ("p", "Máy tự phát một mạng Wi-Fi riêng. <b>Bước 1</b>: trên điện thoại hoặc máy tính, nối vào mạng có tên và mật khẩu hiện trên màn (hoặc quét mã QR đầu). <b>Bước 2</b>: mở trình duyệt vào địa chỉ <b>http://192.168.4.1/</b> (hoặc quét mã QR dưới). Trang web cho phép xem, tải lên, tải về và xoá tệp trên thẻ nhớ. Không cần mạng nhà."),
        ("img", "vi_transfer", "Thẻ Điểm phát (tên mạng và mật khẩu trên máy bạn sẽ khác)."),
        ("p", "Nút <b>Đổi mật khẩu</b> tạo mật khẩu mới cho điểm phát."),
        ("h", "Wi-Fi"),
        ("p", "Máy nối vào mạng Wi-Fi nhà bạn (tự chọn mạng đã lưu nếu có). Điện thoại hoặc máy tính ở cùng mạng mở địa chỉ hiện trên màn để vào cùng trang web quản lý tệp. Mạng mới thì chọn trong danh sách và nhập mật khẩu."),
        ("h", "USB"),
        ("p", "Cắm cáp USB vào máy tính rồi chạm <b>Bật ổ đĩa USB</b>. Máy tính sẽ thấy thẻ nhớ như một ổ USB; chép sách vào thư mục <b>books</b>. Xong thì bấm <i>Eject</i> (Đẩy ra) trên máy tính: máy tự tắt ổ USB và quét lại sách."),
        ("img", "vi_transfer_usb_on", "Thẻ USB khi ổ đang bật."),
    ]),
    ("6. Hỏi AI", [
        ("p", "Trợ lý AI trả lời bằng giọng nói qua loa của máy, đồng thời hiện chữ câu bạn nói và câu trả lời. Cần một mạng Wi-Fi đã lưu ở gần."),
        ("p", "<b>Lần đầu</b>, màn hình hiện một mã 6 số. Đăng nhập trang xiaozhi.me, chọn thêm thiết bị và nhập mã này; trang trên máy tự tiếp tục khi xong."),
        ("img", "vi_g_assistant_chat", "Trò chuyện với AI."),
        ("ul", [
            "Chạm nút micro rồi nói. Máy nghe, trả lời, rồi tự nghe tiếp cho tới khi bạn chạm nút lần nữa.",
            "Phím âm lượng chỉnh to nhỏ; phím ‹ › xem lại các câu cũ.",
            "Nếu báo <i>Không kết nối được</i>: kiểm tra Wi-Fi trong Cài đặt › Kết nối › Wi-Fi rồi chạm <b>Thử lại</b>.",
        ]),
    ]),
    ("7. Bluetooth và âm thanh", [
        ("p", "Vào Cài đặt › Kết nối › Bluetooth. Ở đây có tên Bluetooth của máy, âm lượng và bốn chế độ:"),
        ("ul", [
            "<b>Âm thanh tại máy</b>: dùng micro và loa tích hợp (mặc định, Hỏi AI dùng chế độ này).",
            "<b>Bluetooth phát</b>: đưa âm thanh của máy sang tai nghe hay loa Bluetooth.",
            "<b>Bluetooth nhận</b>: máy thành loa Bluetooth cho điện thoại. Trên điện thoại, nối với tên Bluetooth của máy rồi phát nhạc.",
            "<b>Bàn phím &amp; giọng nói</b>: chế độ dành cho bàn phím và giọng nói Bluetooth.",
        ]),
        ("img", "vi_g_bluetooth", "Trang Bluetooth."),
        ("p", "Khi đang ở chế độ Bluetooth nhận, máy không vào chế độ Chờ để khỏi ngắt nhạc."),
    ]),
    ("8. Việc làm và Hình nền", [
        ("h", "Việc làm"),
        ("p", "Chạm <b>Thêm việc</b> để gõ một việc mới bằng bàn phím trên màn. Chạm một việc để đánh dấu xong; giữ lâu để xoá. Danh sách việc còn lại cũng hiện trên màn Chờ."),
        ("img", "vi_g_tasks", "Danh sách việc."),
        ("h", "Hình nền"),
        ("p", "Ảnh PNG hoặc JPEG đặt trong thư mục <b>wallpaper</b> trên thẻ nhớ sẽ hiện ở đây. Chạm một ảnh để xem, rồi chọn dùng cho <b>Màn chờ</b> hay <b>Màn tắt máy</b>, hoặc xoá ảnh."),
        ("img", "vi_g_wallpapers", "Trang Hình nền."),
    ]),
    ("9. Cài đặt", [
        ("p", "Cài đặt chia thành năm thẻ ở đáy màn: <b>Màn hình</b>, <b>Đọc</b>, <b>Đèn</b>, <b>Kết nối</b>, <b>Máy</b>."),
        ("h", "Màn hình"),
        ("p", "Kiểu Trang chủ (Trắng, Xám, Viền, Chéo, Pixel), ngôn ngữ (Tiếng Việt, English), độ đậm màu đen, nút <b>Làm sạch màn hình</b> khi thấy vết mờ, và rung khi chạm cùng độ rung."),
        ("img", "vi_settings", "Thẻ Màn hình."),
        ("h", "Đọc"),
        ("p", "Cỡ chữ, phông chữ, giãn dòng, lề, kiểu lật trang, xoay màn và chân trang mặc định cho mọi sách."),
        ("h", "Đèn"),
        ("p", "Bật tắt đèn nền, ba mức nhanh (giữ lâu một mức để lưu đèn đang dùng vào đó), độ sáng, màu ấm và <b>Tắt đèn sau</b> bao nhiêu phút không chạm."),
        ("img", "vi_settings_light", "Thẻ Đèn."),
        ("h", "Kết nối"),
        ("p", "Wi-Fi (mạng đã lưu và mạng ở gần), Bluetooth, đồng hồ (giờ mạng hoặc chỉnh tay, múi giờ), thời tiết trên Trang chủ và chu kỳ cập nhật thời tiết. Mỗi lần cập nhật thời tiết máy bật Wi-Fi vài giây."),
        ("img", "vi_g_settings_connect", "Thẻ Kết nối."),
        ("h", "Máy"),
        ("p", "Dung lượng thẻ nhớ, <b>Pin và sạc</b>, ngày giờ, cập nhật firmware, nhật ký, giới thiệu, <b>Chờ sau</b> bao nhiêu phút không dùng, và nút <b>Tắt máy</b>."),
        ("img", "vi_settings_system", "Thẻ Máy."),
    ]),
    ("10. Pin, Chờ và tắt máy", [
        ("p", "Trang <b>Pin và sạc</b> cho biết phần trăm pin, trạng thái sạc, điện áp và dòng điện. Bạn chọn dòng sạc (0,5 A, 1 A, 1,5 A) và thời gian <b>Tự tắt máy</b>."),
        ("img", "vi_g_power_choices", "Trang Pin và sạc."),
        ("h", "Chế độ Chờ"),
        ("p", "Bấm nhanh phím Nguồn, hoặc để máy tự chờ sau thời gian chọn ở <b>Chờ sau</b>. Màn Chờ hiện ngày, thời tiết, việc cần làm và hình nền. Bấm phím Nguồn để đánh thức; sách đang mở vẫn ở đúng trang."),
        ("img", "vi_standby", "Màn Chờ."),
        ("p", "Nếu máy ở chế độ Chờ lâu hơn thời gian <b>Tự tắt máy</b>, máy tự tắt hẳn để giữ pin. Khi đó bấm phím Nguồn là khởi động lại."),
        ("h", "Tắt máy"),
        ("p", "Giữ phím Nguồn, hoặc vào Cài đặt › Máy › <b>Tắt máy</b>. Màn tắt máy hiện ảnh bạn chọn trong Hình nền."),
    ]),
    ("11. Cập nhật và mẹo nhỏ", [
        ("h", "Cập nhật firmware"),
        ("p", "Chép tệp <b>esp_reader.bin</b> của bản mới vào thư mục <b>update</b> trên thẻ nhớ, rồi mở Cài đặt › Máy › Cập nhật."),
        ("h", "Mẹo"),
        ("ul", [
            "Màn có vết mờ: Cài đặt › Màn hình › <b>Làm sạch màn hình</b>, hoặc nút Làm sạch trong bảng chỉnh nhanh.",
            "Chữ quá nhạt: tăng <b>Độ đậm màu đen</b> (mức cao hơn có thể làm giảm tuổi thọ màn).",
            "Tiết kiệm pin: hạ độ sáng đèn, đặt <b>Tắt đèn sau</b> ngắn, cập nhật thời tiết thưa hơn.",
            "Không thấy sách mới: kiểm tra sách nằm trong thư mục <b>books</b> và có đuôi .epub hoặc .txt.",
            "Máy không phản hồi khi chạm: bấm một phím bất kỳ để đánh thức đèn và màn hình.",
        ]),
        ("p", "Chúc bạn đọc vui!"),
    ]),
]

EN = [
    ("1. Getting to know the device", [
        ("p", "This guide covers every feature of the Metalio E-Ink 4 Plus running the esp_reader firmware. Read it in order, or open <b>Contents</b> to jump to a part."),
        ("h", "Keys on the right edge (top to bottom)"),
        ("ul", [
            "<b>Top key (Wake AI)</b>: not used yet.",
            "<b>Volume + / −</b>: turn pages while reading (+ goes back, − goes forward); set the volume on the Ask AI and Bluetooth pages.",
            "<b>Power</b>: press to put the device in <b>standby</b>; hold to <b>power off</b>. In standby, press Power to wake it.",
        ]),
        ("h", "Three touch keys below the screen"),
        ("ul", [
            "<b>Menu</b> (left): go back one screen; hold to go straight Home.",
            "<b>‹</b> and <b>›</b> (right): previous / next page. Hold to turn quickly, one page a second.",
        ]),
        ("h", "On the screen"),
        ("ul", [
            "<b>Tap</b> to choose. Once the light and screen have rested, the first tap only wakes the light.",
            "<b>Swipe down</b> anywhere to open the quick panel.",
            "<b>Swipe up</b> to close a panel; while reading, swipe up to open the reading menu.",
        ]),
        ("p", "An e-ink screen keeps its picture without using power, so the page stays visible even in standby. The screen may flash briefly when it changes: that is how it clears the old image."),
    ]),
    ("2. Home", [
        ("p", "Home shows the time, the date, the weather where you are and the app tiles. It has two pages; use ‹ › or the volume keys to switch."),
        ("img", "en_g_home", "Home."),
        ("ul", [
            "<b>Tasks</b>: your to-do list.",
            "<b>Ask AI</b>: talk to an AI assistant by voice.",
            "<b>Books</b>: the library and the book you are reading.",
            "<b>Wallpapers</b>: pictures for the standby and power-off screens.",
            "<b>Transfer</b>: copy books and pictures over Wi-Fi or a USB cable.",
            "<b>Settings</b>: every option of the device.",
        ]),
        ("p", "The top bar shows Wi-Fi (crossed out when off), the time and the battery level. The Home style is set in Settings › Display."),
        ("h", "Quick panel"),
        ("p", "Swipe down to open it. Turn the front light on or off, pick a quick level (<i>Bright room</i>, <i>Evening</i>, <i>Bedtime</i>), set brightness and warmth, open Wi-Fi, clean the screen or go to Settings."),
        ("img", "en_g_quick", "The quick panel."),
    ]),
    ("3. Adding books", [
        ("p", "The device reads <b>EPUB</b> and <b>TXT</b> books. Put them in the <b>books</b> folder on the memory card (subfolders up to three levels deep are fine). Save TXT books as UTF-8 so accented letters show correctly."),
        ("p", "There are three ways to copy books, all under <b>Transfer</b> (see chapter 5): a web page reached through the device's own hotspot, your home Wi-Fi network, or a USB cable that shows the card to your computer as a drive."),
        ("p", "EPUB books with a cover show it on the bookshelf. Pictures inside books (PNG, JPEG) are shown in grayscale."),
    ]),
    ("4. Reading", [
        ("h", "Library"),
        ("p", "Tap <b>Books</b> on Home. The top card shows how far you are in the current book; tap <b>Continue</b> to open it at the same page. Next to it: reading time this week, total reading time and books finished. <b>Recent</b> keeps the books you opened last."),
        ("img", "en_g_library", "The library."),
        ("p", "Tap <b>My bookshelf</b> to see every book on the card, as covers or as a list."),
        ("h", "Turning pages"),
        ("ul", [
            "Tap the right third of the screen for the next page, the left third for the previous page.",
            "The ‹ › keys below the glass and the two volume keys turn pages too.",
            "Tap the middle of the screen, or swipe up, to open the reading menu.",
        ]),
        ("p", "The footer shows how much you have read, the page within the chapter, the battery and the time."),
        ("h", "Reading menu"),
        ("p", "The menu has four tabs at the bottom: <b>Contents</b>, <b>Font</b>, <b>Bookmarks</b>, <b>Settings</b>. Press Menu or tap the page above to close it."),
        ("p", "<b>Contents</b>: tap a chapter to jump to it. <b>Font</b>: text size, serif or sans, other fonts (if on the card) and a <b>Bookmark</b> button that bookmarks the current page."),
        ("img", "en_g_reader_font", "The Font tab."),
        ("p", "<b>Bookmarks</b>: the pages you bookmarked; tap one to open it."),
        ("p", "<b>Reading settings</b>: orientation (portrait, landscape, automatic), footer, tap zones, paper background (off, grid, dots), underline, automatic page turning, line spacing, margins and front light. Tap a tile to change it."),
        ("img", "en_g_reader_menu", "Reading settings in the menu."),
    ]),
    ("5. Transfer", [
        ("p", "The <b>Transfer</b> page has tabs at the top: <b>Hotspot</b>, <b>Wi-Fi</b> and <b>USB</b>. (<i>From app</i> is not used yet.) Leaving the page or changing tabs stops the transfer."),
        ("h", "Hotspot"),
        ("p", "The device starts its own Wi-Fi network. <b>Step 1</b>: on your phone or computer, join the network shown on the screen with its password (or scan the first QR code). <b>Step 2</b>: open <b>http://192.168.4.1/</b> in a browser (or scan the second code). The web page lists, uploads, downloads and deletes files on the card. No home network needed."),
        ("img", "en_g_transfer", "The Hotspot tab (your network name and password will differ)."),
        ("p", "<b>Change password</b> makes a new hotspot password."),
        ("h", "Wi-Fi"),
        ("p", "The device joins your home Wi-Fi (a saved network is picked by itself). A phone or computer on the same network opens the address shown on the screen to reach the same web page. For a new network, pick it from the list and type its password."),
        ("h", "USB"),
        ("p", "Plug a USB cable into your computer, then tap <b>Turn on USB drive</b>. The computer sees the card as a USB drive; copy books into the <b>books</b> folder. When done, <i>Eject</i> the drive on the computer: the device turns the drive off and looks for new books."),
    ]),
    ("6. Ask AI", [
        ("p", "The AI assistant answers out loud through the speaker and also shows what you said and its reply as text. It needs a saved Wi-Fi network nearby."),
        ("p", "<b>The first time</b>, the screen shows a 6-digit code. Sign in at xiaozhi.me, add a device and enter the code; the page on the device carries on by itself once it is added."),
        ("img", "en_g_assistant_chat", "Talking to the AI."),
        ("ul", [
            "Tap the microphone and speak. The device listens, answers, then listens again until you tap the button once more.",
            "The volume keys set the volume; ‹ › show older messages.",
            "If it says <i>Could not connect</i>: check Wi-Fi in Settings › Connect › Wi-Fi, then tap <b>Retry</b>.",
        ]),
    ]),
    ("7. Bluetooth and sound", [
        ("p", "Go to Settings › Connect › Bluetooth. It shows the device's Bluetooth name, the volume and four modes:"),
        ("ul", [
            "<b>Local audio</b>: the built-in microphone and speaker (default; Ask AI uses this).",
            "<b>Bluetooth transmit</b>: send the device's sound to Bluetooth headphones or a speaker.",
            "<b>Bluetooth receive</b>: the device becomes a Bluetooth speaker for your phone. On the phone, connect to the device's Bluetooth name and play music.",
            "<b>Keyboard &amp; voice</b>: a mode for a Bluetooth keyboard and voice.",
        ]),
        ("img", "en_g_bluetooth", "The Bluetooth page."),
        ("p", "In Bluetooth receive mode the device does not go to standby, so the music is not cut."),
    ]),
    ("8. Tasks and wallpapers", [
        ("h", "Tasks"),
        ("p", "Tap <b>Add task</b> to type a new task on the on-screen keyboard. Tap a task to mark it done; hold to delete it. Open tasks also show on the standby screen."),
        ("img", "en_g_tasks", "The to-do list."),
        ("h", "Wallpapers"),
        ("p", "PNG or JPEG pictures in the <b>wallpaper</b> folder on the card show here. Tap one to preview it, then use it for the <b>Standby</b> or <b>Power-off</b> screen, or delete it."),
        ("img", "en_g_wallpapers", "The Wallpapers page."),
    ]),
    ("9. Settings", [
        ("p", "Settings has five tabs at the bottom: <b>Display</b>, <b>Reading</b>, <b>Light</b>, <b>Connect</b>, <b>Device</b>."),
        ("h", "Display"),
        ("p", "Home style (White, Gray, Border, Slash, Pixel), language (Tiếng Việt, English), black depth, <b>Clean the screen</b> when you see ghosting, and vibration on touch with its strength."),
        ("img", "en_g_settings_Display", "The Display tab."),
        ("h", "Reading"),
        ("p", "Text size, font, line spacing, margins, page turning, orientation and footer used for every book."),
        ("h", "Light"),
        ("p", "Front light on or off, three quick levels (hold a level to save the current light into it), brightness, warmth and <b>Light off after</b> so many minutes without a touch."),
        ("img", "en_g_settings_Light", "The Light tab."),
        ("h", "Connect"),
        ("p", "Wi-Fi (saved and nearby networks), Bluetooth, the clock (network time or set by hand, time zone), weather on Home and how often it updates. Each weather update turns Wi-Fi on for a few seconds."),
        ("img", "en_g_settings_Connect", "The Connect tab."),
        ("h", "Device"),
        ("p", "Card storage, <b>Battery and charging</b>, date and time, firmware update, logs, about, <b>Standby after</b> so many minutes unused, and <b>Power off</b>."),
        ("img", "en_g_settings_Device", "The Device tab."),
    ]),
    ("10. Battery, standby and power off", [
        ("p", "<b>Battery and charging</b> shows the battery level, charging state, voltage and current. Choose the charge current (0.5 A, 1 A, 1.5 A) and the <b>Auto power off</b> time."),
        ("img", "en_g_power", "Battery and charging."),
        ("h", "Standby"),
        ("p", "Press Power, or let the device go to standby by itself after the <b>Standby after</b> time. The standby screen shows the date, the weather, your tasks and a wallpaper. Press Power to wake it; an open book stays at its page."),
        ("p", "If the device stays in standby longer than the <b>Auto power off</b> time, it powers off to save the battery. Pressing Power then starts it again."),
        ("h", "Power off"),
        ("p", "Hold Power, or go to Settings › Device › <b>Power off</b>. The power-off screen shows the picture chosen in Wallpapers."),
    ]),
    ("11. Updates and tips", [
        ("h", "Firmware update"),
        ("p", "Copy the new <b>esp_reader.bin</b> into the <b>update</b> folder on the card, then open Settings › Device › Update."),
        ("h", "Tips"),
        ("ul", [
            "Ghosting on the screen: Settings › Display › <b>Clean the screen</b>, or Clean screen in the quick panel.",
            "Text too light: raise the <b>Black depth</b> (higher levels may shorten the screen's life).",
            "Saving battery: lower the front light, set a short <b>Light off after</b>, update the weather less often.",
            "A new book is missing: check that it is in the <b>books</b> folder and ends in .epub or .txt.",
            "Taps do nothing: press any key to wake the light and the screen.",
        ]),
        ("p", "Happy reading!"),
    ]),
]
CHAPTERS = {"vi": VI, "en": EN}[LANG]


def font(name, size):
    return ImageFont.truetype(FONT_DIR + name, size)


CROPS = {  # (x0, y0, x1, y1) of the 684x1216 screen: only the part the text talks about
    "vi_home0": (0, 325, 684, 1110), "en_g_home": (0, 325, 684, 1110),
    "vi_g_quick": (0, 318, 684, 940), "en_g_quick": (0, 318, 684, 940),
    "vi_library_after": (0, 40, 684, 590), "en_g_library": (0, 40, 684, 590),
    "vi_shelf": (0, 90, 684, 860),
    "vi_menu_toc": (0, 60, 684, 450),
    "vi_menu_font": (0, 470, 684, 1216), "en_g_reader_font": (0, 470, 684, 1216),
    "vi_menu_settings": (0, 570, 684, 1216), "en_g_reader_menu": (0, 570, 684, 1216),
    "vi_transfer": (0, 40, 684, 710), "en_g_transfer": (0, 40, 684, 710),
    "vi_transfer_usb_on": (0, 40, 684, 560),
    "vi_g_assistant_chat": (0, 60, 684, 800), "en_g_assistant_chat": (0, 60, 684, 800),
    "vi_g_bluetooth": (0, 170, 684, 810), "en_g_bluetooth": (0, 170, 684, 810),
    "vi_g_tasks": (0, 90, 684, 640), "en_g_tasks": (0, 90, 684, 640),
    "vi_g_wallpapers": (0, 90, 684, 500), "en_g_wallpapers": (0, 90, 684, 500),
    "vi_standby": (0, 440, 684, 1216),
    "vi_g_power_choices": (0, 735, 684, 1090), "en_g_power": (0, 735, 684, 1090),
    "vi_settings": (0, 60, 684, 740), "en_g_settings_Display": (0, 60, 684, 740),
    "vi_settings_light": (0, 60, 684, 700), "en_g_settings_Light": (0, 60, 684, 700),
    "vi_g_settings_connect": (0, 60, 684, 765), "en_g_settings_Connect": (0, 60, 684, 765),
    "vi_settings_system": (0, 60, 684, 840), "en_g_settings_Device": (0, 60, 684, 840),
}


def picture(name):
    """Sim screenshot cut to the part that matters (the reader gives a picture at most 440 px), framed."""
    im = Image.open(SHOTS / f"{name}.png").convert("L").crop(CROPS[name])
    framed = Image.new("L", (im.width + 6, im.height + 6), 0)
    framed.paste(im, (3, 3))
    buf = io.BytesIO()
    framed.save(buf, "PNG", optimize=True)
    return buf.getvalue()


def cover():
    W, H = 684, 1216
    im = Image.new("L", (W, H), 255)
    d = ImageDraw.Draw(im)
    d.rectangle([0, 0, W, 300], fill=20)
    d.text((W // 2, 110), TEXT["top"][0], font=font("NotoSans-Bold.ttf", 64), fill=255, anchor="mm")
    d.text((W // 2, 190), TEXT["top"][1], font=font("NotoSans-Bold.ttf", 64), fill=255, anchor="mm")
    d.text((W // 2, 262), "esp_reader", font=font("NotoSans-Regular.ttf", 30), fill=200, anchor="mm")
    # The device: body, screen with the Home screen, glass keys
    bx, by, bw, bh = 162, 360, 360, 640
    d.rounded_rectangle([bx + 10, by + 12, bx + bw + 10, by + bh + 12], 36, fill=170)
    d.rounded_rectangle([bx, by, bx + bw, by + bh], 36, fill=40)
    sx, sy, sw, sh = bx + 22, by + 26, bw - 44, bh - 92
    home = Image.open(SHOTS / f"{TEXT['home']}.png").convert("L").resize((sw, sh), Image.LANCZOS)
    im.paste(home, (sx, sy))
    ky = by + bh - 34
    d.rectangle([bx + 34, ky - 9, bx + 52, ky + 9], outline=150, width=2)
    d.text((bx + bw - 80, ky), "‹", font=font("NotoSans-Bold.ttf", 30), fill=150, anchor="mm")
    d.text((bx + bw - 44, ky), "›", font=font("NotoSans-Bold.ttf", 30), fill=150, anchor="mm")
    for i, (y0, y1) in enumerate([(90, 150), (180, 230), (245, 295), (330, 390)]):
        d.rounded_rectangle([bx + bw - 2, by + y0, bx + bw + 6, by + y1], 3, fill=90)
    d.text((W // 2, 1080), "Metalio E-Ink 4 Plus", font=font("NotoSerif-Bold.ttf", 44), fill=20, anchor="mm")
    d.text((W // 2, 1140), TEXT["tag"], font=font("NotoSans-Regular.ttf", 26), fill=80, anchor="mm")
    buf = io.BytesIO()
    im.save(buf, "PNG", optimize=True)
    return buf.getvalue()


def xhtml(title, body):
    return ('<?xml version="1.0" encoding="utf-8"?><html xmlns="http://www.w3.org/1999/xhtml">'
            f'<head><title>{escape(title)}</title></head><body>{body}</body></html>')


def main():
    images = {"cover.png": cover()}
    pages = []
    for i, (title, blocks) in enumerate(CHAPTERS):
        body = [f"<h1>{escape(title)}</h1>"]
        for b in blocks:
            if b[0] == "p":
                body.append(f"<p>{b[1]}</p>")
            elif b[0] == "h":
                body.append(f"<h2>{escape(b[1])}</h2>")
            elif b[0] == "ul":
                body.append("<ul>" + "".join(f"<li>{x}</li>" for x in b[1]) + "</ul>")
            elif b[0] == "img":
                name = f"{b[1]}.png"
                images.setdefault(name, picture(b[1]))
                body.append(f'<p><img src="img/{name}" alt="{escape(b[2])}"/></p>')  # the reader prints alt as the caption
        pages.append((f"c{i}.xhtml", title, "".join(body)))

    manifest = ['<item id="nav" href="nav.xhtml" media-type="application/xhtml+xml" properties="nav"/>',
                '<item id="cover" href="cover.xhtml" media-type="application/xhtml+xml"/>']
    for n in images:
        props = ' properties="cover-image"' if n == "cover.png" else ""
        iid = "cover-image" if n == "cover.png" else "i_" + n[:-4]
        manifest.append(f'<item id="{iid}" href="img/{n}" media-type="image/png"{props}/>')
    manifest += [f'<item id="c{i}" href="{f}" media-type="application/xhtml+xml"/>' for i, (f, _, _) in enumerate(pages)]
    spine = "".join(f'<itemref idref="c{i}"/>' for i in range(len(pages)))
    nav = "".join(f'<li><a href="{f}">{escape(t)}</a></li>' for f, t, _ in pages)
    opf = ('<?xml version="1.0" encoding="utf-8"?><package xmlns="http://www.idpf.org/2007/opf" version="3.0" unique-identifier="i">'
           f'<metadata xmlns:dc="http://purl.org/dc/elements/1.1/"><dc:identifier id="i">esp-reader-guide-{LANG}</dc:identifier>'
           f'<dc:title>{escape(TEXT["title"])}</dc:title><dc:creator>esp_reader</dc:creator><dc:language>{LANG}</dc:language>'
           '<meta name="cover" content="cover-image"/></metadata>'
           f'<manifest>{"".join(manifest)}</manifest><spine>{spine}</spine></package>')
    with zipfile.ZipFile(OUT, "w") as z:
        z.writestr("mimetype", "application/epub+zip", compress_type=zipfile.ZIP_STORED)
        z.writestr("META-INF/container.xml", '<?xml version="1.0"?><container version="1.0" xmlns="urn:oasis:names:tc:opendocument:xmlns:container"><rootfiles><rootfile full-path="content.opf" media-type="application/oebps-package+xml"/></rootfiles></container>', compress_type=zipfile.ZIP_DEFLATED)
        z.writestr("content.opf", opf, compress_type=zipfile.ZIP_DEFLATED)
        z.writestr("nav.xhtml", f'<?xml version="1.0" encoding="utf-8"?><html xmlns="http://www.w3.org/1999/xhtml" xmlns:epub="http://www.idpf.org/2007/ops"><head><title>{TEXT["toc"]}</title></head><body>'
                   f'<nav epub:type="toc"><ol>{nav}</ol></nav></body></html>', compress_type=zipfile.ZIP_DEFLATED)
        z.writestr("cover.xhtml", xhtml(TEXT["title"], f'<p><img src="img/cover.png" alt="{TEXT["cover"]}"/></p>'), compress_type=zipfile.ZIP_DEFLATED)
        for n, data in images.items():
            z.writestr(f"img/{n}", data, compress_type=zipfile.ZIP_STORED)
        for f, t, body in pages:
            z.writestr(f, xhtml(t, body), compress_type=zipfile.ZIP_DEFLATED)
    print(OUT, OUT.stat().st_size, "bytes,", len(images), "pictures")


main()
