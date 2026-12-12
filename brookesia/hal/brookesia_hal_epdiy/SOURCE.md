# Nguồn và thay đổi

## Nguồn
Firmware hãng `Metalio-E-INK4-Plus` v2.0.83 (commit `91462a6`), thư mục `main/boards/metalio-e-ink4-plus/`:
- `display/*.c|h`, `display/output_common`, `display/output_lcd`, `display/waveforms` → `epdiy/`. Đây là epdiy (vroland/epdiy, LGPL-3.0, dòng 2.1.x) đã được hãng vá cho ESP32-S31. Chi tiết bản vá: `research/vendor-epdiy-patches.md`.
- `display/epd_board_metalio_eink4_plus.c|h`, `bus/*` → `board/metalio_eink4_plus/`.

Không lấy: `font.c`, `epd_img1.h`, `metalio_epd.c`, `metalio_touch*`, `metalio_display_setup.*`, `firmware/`, `output_common/lut.S` (hãng cũng không biên dịch file này).

## Thay đổi so với bản hãng
1. `epdiy/output_lcd/lcd_driver.c`, IDF 6.2:
   - `esp_clk_tree_enable_src(src, true)` → `esp_clk_tree_acquire_src(src, NULL)` (2 chỗ: RMT và LCD), chỉ gọi một lần mỗi lần boot vì đường khôi phục sau ngủ chạy lại hàm init mà không release.
   - `lcd_ll_select_clk_src(dev, …)`, `lcd_ll_set_group_clock_coeff(dev, …)` → tham số đầu là group id `0` (nhánh S31).
2. `board/.../epd_board_metalio_eink4_plus.c|h`:
   - Bỏ `#include "metalio_sd.h"` và lời gọi `MetalioSd_ReleaseHold()`; (task `epd-hal` thay bằng hook; task `bm-core` chuyển sang device `board_boot` của board).
   - `config.h` của hãng → `metalio_eink4_plus_config.h` (tự viết, chỉ các macro cần; VCOM lấy từ Kconfig).

## Mã mới (Apache-2.0)
`src/panel_impl.*` (`PanelIface` + chính sách refresh viết lại theo `epd_refresh.cc` của hãng), `src/device.cpp` (plugin singleton), `include/`, `Kconfig`, `CMakeLists.txt`.

## Thay đổi khi chuyển sang Board Manager (task `bm-core`)
Component phụ thuộc `brookesia_hal_metalio` (bus I2C1, TCA9555) và `brookesia_hal_adaptor`.
- `src/device.cpp`: trước khi tạo panel, init device Board Manager `CONFIG_BROOKESIA_HAL_EPDIY_BOARD_DEVICE_NAME` (mặc định `io_expander`) qua `brookesia_hal_adaptor` và giữ handle. Bỏ hook nhả hold SD và `brookesia_hal_epdiy_boot_cleanup()`: device `board_boot` của board làm việc đó.
- `board/.../metalio_i2c1.c|h`: không tạo bus; khoá, cache device, probe gọi `esp_metalio_i2c_bus_*`. Bỏ `metalio_i2c1_deinit()`, `metalio_i2c1_lock_for_flash()` (thay bằng `esp_metalio_i2c_bus_lock_for_flash()`).
- `board/.../pca9555.c|h`: adapter tới `esp_metalio_io_expander_*`; chỉ còn ghi theo mask (`pca9555_set_value_masked()`, `pca9555_set_config_masked()`), `pca9555_get_output_latch()`.
- `epd_board_metalio_eink4_plus.c|h`: chỉ ghi chân của driver màn (P00–P02, P05; đọc P07), latch trước hướng. Bỏ: quét 8 địa chỉ TCA, shadow/khoá output riêng, helper motor/PA/BT reset/camera/reset cảm ứng/xung tắt máy/công tắc analog, mặt nạ TCA khi ngủ và khôi phục phím, ISR GPIO2, dọn ngắt GPIO/UHCI và hold SD/I2C/đèn khi boot. `poweroff`: nếu ghi VCOM/PWRUP lỗi vẫn thử kéo cả ba chân TPS xuống. Không xoá bus khi deinit.
- `src/panel_impl.*`, `src/device.cpp`: đăng ký `esp_metalio_panel_ops_t` (brookesia_hal_metalio) cho ngủ (bọc `tps_enter_sleep`, `bus_hold_low`, che P07, `sleep_cut_rails`, `bus_latch_for_sleep` / ngược lại, theo `power_policy/power_hw.cc` hãng) và VCOM. Trạng thái ngủ, mutex phần cứng, VCOM là static cấp file, dùng chung với `commit()`, không phụ thuộc đối tượng panel. Đổi VCOM thì lần commit sau là full. Refresh guard chạy qua `esp_metalio_panel_run_refresh_guards()`. Bỏ `include/brookesia/hal_epdiy/board_hooks.h`.
- `poweroff`: ghi TPS lỗi thì thử lại 3 lần, mỗi lần giữ khoá bus tới 1 s. `deinit` giữ P00–P02 là ra, mức 0.

## Chính sách refresh theo stock (2026-11-29)
- `src/private/epd_prepare.h`: chép nguyên từ `main/display/epd_prepare.h` của hãng (MIT).
- `src/panel_impl.cpp`: chuyển màn đẩy trắng bằng waveform wipe của hãng (`brookesia_hal_epdiy_request_screen_change()`); GC16 định kỳ cần đủ số lần partial **và** cách lần full trước ít nhất 60 s.
