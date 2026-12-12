# Metalio HAL (brookesia_hal_metalio)

Mã board của Metalio E-Ink 4 Plus, theo bố cục Mosaico (`../../mosaico/brookesia_hal_custom`). `boards/metalio/metalio_eink4_plus/board_devices*.cpp` đăng ký các device `type: custom` và đổi config sinh ra thành tham số tường minh.

Tên component giữ `brookesia_hal_metalio`, không dùng `brookesia_hal_custom`: Mosaico đã có component cùng tên và cùng namespace include `brookesia/hal_custom/`.

Component này không phụ thuộc driver màn. `brookesia_hal_epdiy` phụ thuộc nó và dùng bus/TCA qua API dưới đây.

## Bố cục

| Vị trí | Nội dung |
| --- | --- |
| `include/brookesia/hal_metalio/board/` | Tham số và vòng đời device, API cho phần cứng không có interface chuẩn |
| `src/board/board_boot.c` | `board_boot`: nhả hold deep-sleep (I2C, đèn, SD), xoá ngắt GPIO còn sót, reset UHCI |
| `src/board/i2c_bus.c` | Bus I2C1 dùng chung (`i2c_master`): khoá đệ quy, cache device handle |
| `src/board/io_expander.c` | TCA9555 (`io_expander`): shadow thanh ghi, ghi theo mask, task INT trên GPIO2 |
| `src/board/shared_pins.c` | Nguồn P14 đếm tham chiếu, xung reset chung P12 |
| `src/board/panel.c` | Điểm vào ngủ/VCOM/refresh guard của màn; driver màn (epdiy) đăng ký `esp_metalio_panel_ops_t` |

Feature thêm file vào `src/board/` và `include/brookesia/hal_metalio/board/`; `CMakeLists.txt` dùng `SRC_DIRS`, không cần sửa.

## API cho feature

| Header | Hàm | Dùng cho |
| --- | --- | --- |
| `i2c_bus.h` | `esp_metalio_i2c_bus_lock/unlock/lock_for_flash`, `_get_handle`, `_get_device`, `_probe`, `_write_reg`, `_read_reg` | Chip trên I2C1 (custom device) |
| `io_expander.h` | `esp_metalio_io_expander_read_inputs/read_port/get_level`, `_write_outputs/set_level/set_direction`, `_get_state` | Chân TCA của feature |
| `io_expander.h` | `_add_int_callback/remove_int_callback` (gọi trong task INT, kèm `levels`, `changed`; chỉ khi `changed != 0`), `_add_int_callback_ex(..., ESP_METALIO_IO_EXPANDER_INT_ON_LINE)` (gọi cả khi đường INT thấp mà không chân TCA nào đổi, `changed == 0`: SC7A20H), `_int_line_level`, `_enable_wakeup` (light sleep), `_enable_deep_wakeup` (EXT1 ANY_LOW) | Phím, RTC, gia tốc kế, power |
| `shared_pins.h` | `esp_metalio_power_rail_acquire/release/drop_boot_ref/release_for_deep_sleep/cycle/set_default_discharge/get_refs(ESP_METALIO_POWER_RAIL_P14)`, `ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS`/`_BT_DISCHARGE_MS` (3000) | BT audio, 4G, PA (P14) |
| `shared_pins.h` | `esp_metalio_board_pulse_shared_reset()` | Reset FT6336U (cũng reset 4G, camera) |
| `panel.h` | `esp_metalio_panel_prepare_sleep/resume`, `_block_refresh(bool)`, `_set_vcom_mv/get_vcom_mv` (1000..3000, bội số 10), `_add/remove_refresh_guard` (tối đa 4) | Power (ngủ), audio (VCOM từ chip BT), storage (chặn ghi flash khi quét) |
| `input_keys.h` | Phím VOL+/VOL−/POWER (TCA P10/P11/P17) và USER (GPIO61): sự kiện DOWN/UP/HOLD (nhánh input; có khi gộp) | input |
| `input_touch.h` | FT6336U: reset qua P12, phím ảo HOME/PREV/NEXT (nhánh input; có khi gộp) | input |
| `power*.h` | BQ27220, bộ sạc, PCF8563, ngủ/đánh thức, wrap light sleep S31 `power_s31_sleep.c` (nhánh power; có khi gộp) | power |
| `storage.h` | Thẻ SD SDMMC 4-bit, khoá sở hữu thẻ (reader / MSC / Wi-Fi) (nhánh storage; có khi gộp) | storage |
| `audio.h` | Chip BT audio BH1098G (UART1), VCOM slot 470, PA P04 (nhánh audio; có khi gộp) | audio |
| `light*.h` | Đèn nền LEDC lạnh/ấm, SC7A20H, motor P03 và hàm xả cho `power_rail_cycle` (nhánh light; có khi gộp) | light |

## Interface

- Màn: `PanelIface` do `brookesia_hal_epdiy` đăng ký (plugin); panel init device `io_expander` qua `brookesia_hal_adaptor` khi được acquire lần đầu.
- Các header trên là API riêng, vì `brookesia_hal_interface` không có interface cho bus dùng chung, chân IO expander và nguồn chung.

## Quy tắc

- `board_boot` chạy trước `app_main` (handler pre-app-main trong `board_devices.cpp`), trước mọi device. Mọi device của feature khai báo `depends_on: [board_boot]`; device dùng I2C1 hoặc đường INT khai báo `depends_on: [io_expander]` (đã phụ thuộc `board_boot`).
- Một mutex đệ quy cho các hàm `esp_metalio_i2c_bus_*` và `esp_metalio_io_expander_*` (tự lấy khoá). Gộp nhiều giao dịch: giữ `esp_metalio_i2c_bus_lock()` bên ngoài, ngắn (< 20 ms), không gọi panel, `shared_pins` hay HAL khác khi giữ.
- Device chuẩn của Board Manager trên I2C1 (ví dụ `lcd_touch_i2c`) không lấy mutex này; mỗi giao dịch của chúng chỉ được driver IDF tuần tự hoá.
- INT GPIO2 (TCA9555 + SC7A20H INT1): chỉ `io_expander` cấu hình chân, ISR và task. Subscriber chạy trong task (không phải ISR), sau khi cả hai cổng đã được đọc (INT được nhả); lần đầu nhận trạng thái hiện tại với `changed = 0xFFFF`. Không gọi `gpio_reset_pin`/`gpio_isr_handler_add` trên GPIO2.
- Trước khi ngủ, mỗi chủ chân tự che chân của mình (ghi latch rồi chuyển thành ra), chỉ để chân đánh thức là vào: input ghi latch P10/P11 = 1 rồi chuyển ra (như hãng, để khi trở lại vào không giả lập nhấn phím), để P17 là vào; power che P16 nếu không dùng RTC để đánh thức (giữ mức đọc được: P16 tích cực mức cao trên máy người dùng); `esp_metalio_panel_prepare_sleep()` che P07, và core che P06/P15 (không có chủ: latch 0 rồi ra, resume trả về vào, như `ioexp_mask_for_sleep` của hãng).
- P14 theo mã hãng (v2.0.83, `epd_board_metalio_eink4_plus.c`: init đặt `TP_RST | BT_PA_PWR`): mặc định `io_expander` bật P14 = ra, mức 1 lúc boot, không power-cycle ("Do not reset P14 at boot"). Vì vậy API rail luôn bắt đầu với một boot ref; power, hoặc audio sau khi đã giữ ref của mình, thả nó bằng `esp_metalio_power_rail_drop_boot_ref()`. **P14 cũng cấp nguồn cho TPS65185** (đo trên máy 2026-11-28: P14 thấp thì TPS không trả lời I2C, lần vẽ sau `esp_restart`). Như hãng, P14 không tắt khi chip đang chạy: thả ref cuối (hoặc boot ref) vẫn giữ P14 bật. P14 chỉ thấp trong `cycle` (refresh bị chặn) và trong `esp_metalio_power_rail_release_for_deep_sleep()` (deep sleep `drop_p14_boot_ref`, panel đã park). Sau mỗi lần tắt, rail phải thấp ít nhất 1 s rồi mới bật lại. Reset BT: tắt PA (P04) trước, rồi gọi `esp_metalio_power_rail_cycle(P14, ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS /* 3000 */, discharge_cb, ctx)`. `discharge_cb` do light cung cấp, bật motor P03 trong `ESP_METALIO_POWER_RAIL_BT_DISCHARGE_MS` (3000 ms); core không ghi P03. Trong lúc `cycle`, refresh màn bị chặn (`esp_metalio_panel_block_refresh`, như `EpdFlashGuard` của hãng).
- Mỗi chân TCA có một chủ: epdiy P00–P02, P05 (đọc P07); core P12 (`pulse_shared_reset`), P06/P15 (chỉ che lúc ngủ); light P03; audio P04; P14 qua `power_rail` (ai cần thì acquire); power P13, P16; input P10, P11, P17. Mặc định chỉ áp dụng lần init đầu sau boot: ra `0x1C3F` mức `0x1420` (**P05 = 1** như hãng), vào `0xE3C0`.

Nguồn: [../SOURCE.md](../SOURCE.md).

## Quy ước cho feature input
Nếu touch dùng `lcd_touch_i2c` (ft5x06): khai `dependencies: espressif/esp_lcd_touch_ft5x06` ngay trong khối YAML của device touch, và tạo `setup_device.c` (factory touch, file mới của input) trong thư mục board. Không sửa `idf_component.yml` chung.

## Phát hiện trên máy (2026-11-28)
- **P05 = 0 khi chip đang chạy làm rớt USB-Serial/JTAG** (< 1–2 s; về lại khi P05 = 1). Chỉ panel park (ngay trước khi ngủ) được hạ P05. TCA giữ thanh ghi qua reset/deep sleep, nên `board_boot` (trước `app_main`, bus I2C riêng rồi xoá) đặt lại P05 = 1 nếu thấy P05 là output mức 0.
- Sau deep sleep, `board_boot` chỉ trả P05; các chân che lúc ngủ khác (P07, P06/P15 mức 0, P10/P11 mức 1, P16) giữ nguyên tới lần init `io_expander` đầu tiên, nên app nên init `io_expander` sớm.
- **P16 tích cực mức cao** trên máy người dùng (rảnh 0, cờ RTC → 1). Driver RTC xử lý mọi cạnh và để CTRL2 quyết định.
- `esp_metalio_board_gpio_isr_service_ensure()`: io_expander, keys, touch dùng chung một lần cài ISR service.
- Tắt máy chỉ bằng xung P13 (như hãng). BATFET (REG0x18 = 0x01) chỉ dùng cho **bảo vệ pin cạn** (`power_battery_guard.h`, như `charger_vreg_task` của hãng): task do `charger` khởi động khi YAML `battery_guard: 1`; cắt khi ≤ `battery_guard_low_mv` (3100) hoặc 0 % ba lần liền, và không có nguồn vào (VBUS_STAT = 0, CHG_STAT = 0, dòng ≤ +5 mA; đọc lỗi coi như có nguồn). Trước khi cắt gọi callback PENDING cho ứng dụng (vẽ màn pin yếu, lưu, unmount SD), chờ `notice_done()` hoặc `battery_guard_notice_ms` (5000), kiểm lại nguồn (CANCELLED nếu vừa cắm sạc), rồi cắt và gửi xung P13. Không chạy khi chip ngủ. Cần `fuel_gauge` + `charger` (cả hai `init_skip`).
- Sau khi cắt BATFET (hoặc xung P13), cắm sạc **không** tự bật máy: giữ POWER khoảng 2 s.
- Chi tiết đo: `research/hw/HW_NOTES.md` (repo research).

## Thứ tự ngủ / thức
- `esp_metalio_power_off()` không lấy mutex của power: không gọi song song với light/deep sleep.
- Ngủ: hook theo thứ tự đăng ký (light ở handler pre-app-main 910 nên chạy đầu; storage, audio, input đăng ký lúc device init), lúc này mọi chip còn nguồn → che P16 → **panel park (cắt P05, che P07, P06/P15) ở cuối** (giống ý `CutStandbyRails` của hãng; khác hãng: cắt P05 trước bước chờ INT, để bước chờ bắt được INT do cắt nguồn gây ra) → chờ INT → nguồn đánh thức.
- Thức, hoặc huỷ ngủ ở bất kỳ bước nào: hoàn tác ngược lại: tắt nguồn đánh thức → **panel resume (bật lại P05)** → P16 → hook theo thứ tự ngược (input bỏ pause touch khi P05 đã có; light chạy cuối: bật lại đèn, sampling / motion INT nếu trước đó đang bật).
- `esp_metalio_power_off()`: tắt PA, đèn nền (hold), motor, rồi park panel; không gọi hook. Nếu hàm trả về (bị từ chối / lỗi): panel và đèn nền được trả lại, PA bật lại nếu trước đó đang bật, motor không bật lại.

## Thứ tự khoá
panel (`block_refresh`, refresh) → power rail → bus I2C. Guard callback không gọi `esp_metalio_panel_*` hay `esp_metalio_power_rail_*`. Subscriber INT và `discharge_cb` không gọi API có chờ (rail, `pulse_shared_reset`, panel).

## Reset BT (audio + light)
Light đăng ký hàm xả motor bằng `esp_metalio_power_rail_set_default_discharge(P14, fn, ctx)` (`esp_metalio_discharge_fn_t`). Audio tắt P04, rồi gọi `esp_metalio_power_rail_cycle(P14, ESP_METALIO_POWER_RAIL_BT_RESET_LOW_MS, NULL, NULL)`. Nếu chưa có hàm đăng ký, cycle chạy không có bước xả.

## Provider interface chuẩn (Touch/Backlight/Battery/Codec)
CMake của `brookesia_hal_metalio` chỉ build `src/board/` và không require `brookesia_hal_interface`, vì component này chỉ chứa mã C cho vòng đời device. Provider C++ cho interface chuẩn đặt ở `board_devices_<feature>.cpp` trong thư mục board (được build bằng `SRC_DIRS` của `gen_bmgr_codes`). Khối YAML của device đó khai `dependencies:` gồm `brookesia_hal_interface` và `brookesia_hal_adaptor` (cùng `override_path` như các board khác).

## Wrap light sleep ESP32-S31
Kconfig `ESP_METALIO_POWER_S31_SLEEP_FIX` (mặc định y, chỉ cho S31) thêm `-Wl,--wrap=pmu_sleep_start` và `-Wl,--wrap=rtc_clk_mpll_configure` (theo `s31_sleep.cc` / `s31_sleep_sdk.cmake` của hãng). Nhánh power hiện thực hai wrapper trong `src/board/power_s31_sleep.c`. Khi file đó chưa có, CMake build stub chuyển tiếp `src/stub/power_s31_sleep_stub.c` (weak, IRAM); khi đã có thì stub không được build. Đã kiểm bằng build cả hai trường hợp.
