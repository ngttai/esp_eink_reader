#!/usr/bin/env python3
"""Copy every file of a folder to /sdcard/books over the serial console (`put`). Usage: push_books.py <dir>"""
import base64
import pathlib
import sys
import time

import serial

PORT = "/dev/serial/by-id/usb-Espressif_USB_JTAG_serial_debug_unit_1C:29:04:D3:C6:16-if00"


def main():
    port = serial.Serial()
    port.port, port.baudrate, port.timeout = PORT, 115200, 0.1
    port.dtr = port.rts = False
    port.open()

    def read_until(words, seconds):
        out, end = "", time.time() + seconds
        while time.time() < end:
            out += port.read(4096).decode("utf-8", "replace")
            if any(w in out for w in words):
                break
        return out

    read_until(["\0"], 9)  # opening the port resets the board: let it boot and finish its first refresh

    def send(path):
        data = path.read_bytes()
        name = base64.b64encode(path.name.encode()).decode()
        mode = "new"
        for at in range(0, len(data), 300):
            line = f"put {name} {mode} {base64.b64encode(data[at:at + 300]).decode()}\n".encode()
            port.reset_input_buffer()
            # Small writes: the console reads the line from a small USB buffer.
            for i in range(0, len(line), 48):
                port.write(line[i:i + 48])
                time.sleep(0.01)
            if "PUT ok" not in read_until(["PUT ok", "PUT error", "Unrecognized"], 4):
                port.write(b"\n")  # end a half-received line
                read_until(["reader>"], 2)
                return False
            mode = "add"
        print(f"{path.name}: {len(data)} bytes")
        return True

    for path in sorted(pathlib.Path(sys.argv[1]).iterdir()):
        for attempt in range(4):
            if send(path):
                break
            print(f"{path.name}: lost a line, sending again")
        else:
            sys.exit(f"failed: {path.name}")
    port.close()


main()
