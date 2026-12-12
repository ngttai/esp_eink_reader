# esp_reader

E-reader firmware for the Metalio E-Ink 4 Plus (ESP32-S31, ESP-IDF 6.2). English and Vietnamese.

![Home, Books, Reader, Reading settings, Ask AI, Settings](images/screens.png)

Screens from the PC simulator.

## Features
- **Home:** five styles, clock, weather by IP location.
- **Books:** TXT and EPUB (italics, pictures, covers), reading statistics.
- **Reader:** fonts, bookmarks, rotation, automatic and shake page turn.
- **Ask AI:** Xiaozhi voice chat.
- **Transfer:** hotspot, Wi-Fi, USB drive.
- **Also:** Tasks, Wallpapers, Bluetooth audio, front light, standby, update from the card, keyboard with Telex.

Not working yet (notice pages only): page turner, cloud sync, the "From app" tab of Transfer, App Store programs.
Not built: dictionary, notes. The USER key is not used.

## Build
```
source ~/.espressif/tools/activate_idf_v6.2.sh
idf.py gen-bmgr-config -b metalio_eink4_plus   # once
idf.py build
tools/flash.sh                                 # only the allowed board
```

## Simulator
`sim/run.sh` renders every screen to PNG and checks the behaviour. Run it after a firmware build (it uses the LVGL
in `managed_components/`), in a shell without the ESP-IDF environment.

## Layout
A standard ESP-IDF project. Each component may use only the ones listed; its `REQUIRES` enforces this.

| Path | Content | May use |
|---|---|---|
| `main` | `app_main`, UI loop, serial console (off by default: `ESP_READER_CONSOLE` in `idf.py menuconfig`) | everything |
| `components/screens` | One folder per screen | `ui`, `services`, `reader_core`, `platform` |
| `components/ui` | Screen stack, keys, gestures, widgets, strings, LVGL fonts and icons | `platform`, LVGL |
| `components/services` | Books, weather, Telex input (no drawing) | `reader_core` |
| `components/reader_core` | EPUB and TXT parsing, pagination | |
| `components/platform` | The `plat::` interface: hardware, Wi-Fi, file server, TTF fonts | HAL, ESP-IDF |
| `components/esp_xiaozhi` | Xiaozhi client (from esp-iot-solution) | |
| `brookesia` | Vendored ESP-Brookesia HAL and utils ([source](brookesia/SOURCE.md)) | |
| `sim` | The `plat::` interface on a PC | |
| `test_apps/board_test` | Console test of the board devices | |
| `tools` | Flash, device check, screenshots, sample books, user guide (the ones that drive a device need the console) | |

## License
Apache-2.0 ([LICENSE](LICENSE)) for the code written for this project. Copied parts keep their own licences:
- `brookesia/`: Apache-2.0; the epdiy driver inside is LGPL-3.0 ([details](brookesia/hal/brookesia_hal_epdiy/LICENSE)).
- `components/esp_xiaozhi`: Apache-2.0.
- Fonts and icons: see [components/ui/assets/SOURCE.md](components/ui/assets/SOURCE.md).
