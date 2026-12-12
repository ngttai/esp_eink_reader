#!/usr/bin/env python3
"""Drive the firmware over its serial console and record the log. Opens the port once, DTR/RTS low.

Usage: device_check.py [log file]
Touch coordinates are those of the Black-border theme in Vietnamese or English (same positions).
"""
import sys
import time

import serial

PORT = "/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_1C:29:04:D3:C6:16-if00"
# (command, seconds to wait). Home tiles: columns x = 140 / 342 / 545, rows y = 730 / 1000.
STEPS = [
    ("stat", 3), ("key next", 4), ("key home", 4),
    ("tap 545 730", 6), ("key next", 4), ("key prev", 4),     # Library
    ("tap 342 215", 8), ("key next", 3), ("key next", 3), ("key prev", 3),  # second book
    ("tap 342 600", 4), ("tap 342 600", 4), ("key home", 4),
    # Transfer three times: Wi-Fi on, then off; free memory must come back.
    ("tap 342 1000", 12), ("stat", 3), ("key home", 6), ("stat", 3),
    ("tap 342 1000", 12), ("stat", 3), ("key home", 6), ("stat", 3),
    ("tap 342 1000", 12), ("stat", 3), ("key home", 6),
    ("tap 545 1000", 5), ("key home", 4),                     # Settings
    ("stat", 3),
]


def main():
    log = open(sys.argv[1] if len(sys.argv) > 1 else "device_check.log", "wb")
    port = serial.Serial()
    port.port, port.baudrate, port.timeout = PORT, 115200, 0.2
    port.dtr = port.rts = False
    port.open()

    def listen(seconds):
        end = time.time() + seconds
        while time.time() < end:
            data = port.read(4096)
            if data:
                log.write(data)
                sys.stdout.write(data.decode("utf-8", "replace"))

    listen(10)
    for command, wait in STEPS:
        mark = f"\n>>> {command}\n"
        log.write(mark.encode())
        sys.stdout.write(mark)
        port.write((command + "\n").encode())
        listen(wait)
    port.close()
    log.close()


main()
