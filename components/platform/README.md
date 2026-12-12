The `plat::` interface (`include/platform/platform.hpp`) and its implementation for the board:
`device/` calls the HAL and board manager and runs the radio users (weather, hotspot, Wi-Fi transfer, Ask AI);
`net/` is the Wi-Fi, file server and captive DNS code; `fonts/` holds the embedded TTF files.
The PC simulator implements the same interface in `sim/` at the repository root.
