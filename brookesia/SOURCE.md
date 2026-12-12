# Source of the HAL

Copied from a local fork of ESP-Brookesia (https://github.com/espressif/esp-brookesia), commit `833730bb`
(branch `dev/system`), after the board bring-up. Test directories, Chinese READMEs and other boards were left out.

| Path | Content | License |
|---|---|---|
| `brookesia/hal/brookesia_hal_interface` | Interfaces, extended for e-paper (gray pixel formats, `EPD` bus, `set_refresh_mode()`, `commit()`) | Apache-2.0 |
| `brookesia/hal/brookesia_hal_adaptor` | Board manager adaptor | Apache-2.0 |
| `brookesia/hal/brookesia_hal_boards` | Metalio E-Ink 4 Plus board configuration and chip drivers only | Apache-2.0 |
| `brookesia/hal/brookesia_hal_epdiy` | E-paper panel driver on epdiy | LGPL-3.0 (`epdiy/`, `board/`), Apache-2.0 (`src/`, `include/`) |
| `brookesia/utils/brookesia_lib_utils` | Utility library required by the interfaces | Apache-2.0 |
| `test_apps/board_test` | Console test of the board devices (was `examples/hal/metalio_board_test`) | |

`hal/` and `utils/` must stay side by side inside `brookesia/`: the components find each other by relative path (`override_path`).
The camera, video and LCD-touch sources of the adaptor are kept as copied; this board's configuration does not
compile them.

Build check (ESP-IDF 6.2): `idf.py gen-bmgr-config -b metalio_eink4_plus` then `idf.py build` in
`test_apps/board_test`.
