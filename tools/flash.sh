#!/bin/sh
# Flash bootloader, partition table and app to the one allowed board. nvs and model are not written.
# Usage (after activating ESP-IDF): tools/flash.sh
set -e
PORT=/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_1C:29:04:D3:C6:16-if00
[ -e "$PORT" ] || { echo "Board 1C:29:04:D3:C6:16 is not connected; nothing flashed."; exit 1; }
cd "$(dirname "$0")/../build"
python -m esptool --chip esp32s31 --port "$PORT" -b 921600 --before default-reset --after hard-reset write-flash "@flash_args"
