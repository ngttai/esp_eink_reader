# Nguồn mã Metalio

Thư mục này chứa component dùng chung của board `boards/metalio/metalio_eink4_plus/`:

- `brookesia_hal_metalio`: dọn dẹp khi boot, bus I2C1, TCA9555 (Apache-2.0, viết mới cho esp_reader).

Tham khảo (chỉ đọc, không chép nguyên file):
- Firmware hãng `Metalio-E-INK4-Plus` v2.0.83 (MIT): `main/boards/metalio-e-ink4-plus/config.h` (chân), `bus/metalio_i2c1.c` (timeout khoá bỏ qua thời gian ghi flash), `display/pca9555.c` (đọc thanh ghi kiểu STOP), `display/epd_board_metalio_eink4_plus.c` (`boot_release_holds`: xoá ngắt GPIO còn sót, reset UHCI, nhả hold), `MetalioSd_ReleaseHold()`.
- Datasheet TI TCA9555 (bản đồ thanh ghi 0x00–0x07).
- Spike `wt/input-light/spikes/input-light/components/metalio_input/` (driver TCA9555 tự viết của esp_reader).
- Light (`src/board/light*.c`): firmware hãng `periph/frontlight.cc`, `input/metalio_vibe.cc`, `periph/metalio_accel.cc`, `common/sensor/sc7a20h.cc`, `book_reader_orient.cc`, `power_policy/power_hw.cc` (thứ tự khi ngủ); spike `wt/input-light/spikes/input-light/components/metalio_input/frontlight.c`. Viết lại, không chép file.

Power (`src/board/power_*.c`, nhánh `task/bm-power`): xem mục Power trong `../../boards/metalio/metalio_eink4_plus/SOURCE.md`. Tham khảo thêm: TI BQ27220 TRM (SLUUBD4), datasheet NXP PCF8563, mã hãng `main/boards/common/power/{bq27220_gauge,cx25601n}.cc` và `power_policy/power_hw.cc` (MIT, chỉ đọc).

Sửa sau review bản gộp (`task/board-mgr`):
- `storage.c` `revive_usj()`: port `ReviveUsjAfterSdRestore()` (`power_policy/power_hw.cc:143-160`, MIT): bật lại clock bus, PHY mặc định và pad của USB-Serial/JTAG sau khi trả pad SD, chờ host ≤ 800 ms. Dùng `usb_serial_jtag_ll_*` của IDF 6.2 (`esp_hal_usb`).
- `panel.c` che P06/P15 lúc ngủ: theo `ioexp_mask_for_sleep`/`ioexp_restore_keys` (`display/epd_board_metalio_eink4_plus.c:523-588`, MIT).
- `power_sleep.c` `esp_metalio_power_off()`: tắt PA và đèn nền trước xung P13 như `PwrOffTask` (`power_hw.cc:390-405`, MIT).
