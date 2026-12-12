#!/usr/bin/env python3
"""Drive the device over its serial console and save screen shots as PNG.

Usage: grab_shots.py <port> <out dir> <step> [<step> ...]
Steps:
  key:<name>[:long]   press a key (power volup voldown user home prev next)
  tap:<x>,<y>         tap the screen
  wait:<ms>           wait
  shot:<name>         save <out dir>/<name>.png (what LVGL last drew)
The port is opened once with DTR/RTS low, so the device is not reset between steps.
"""
import base64
import pathlib
import sys
import time

import serial
from PIL import Image


def send(port, line):
    port.write((line + "\r\n").encode())
    port.flush()


def read_until(port, marker, timeout):
    data = b""
    end = time.time() + timeout
    while time.time() < end:
        chunk = port.read(65536)
        if chunk:
            data += chunk
            if marker in data:
                return data
    raise TimeoutError(f"no {marker!r} within {timeout} s")


def grab(port, path):
    port.reset_input_buffer()
    send(port, "shot")
    data = read_until(port, b"SHOT END", 60).decode(errors="replace")
    head = data[data.index("SHOT "):].splitlines()[0].split()
    if head[1] == "none":
        raise RuntimeError("nothing drawn yet")
    w, h = int(head[1]), int(head[2])
    raw = bytearray()
    for line in data.splitlines():
        line = line.strip()
        if line.startswith("S:"):
            raw += base64.b64decode(line[2:])
    px = bytearray()
    for i in range(0, len(raw) - 1, 2):
        px += bytes([raw[i + 1]]) * raw[i]
    if len(px) != w * h:
        raise RuntimeError(f"{path.name}: got {len(px)} pixels, want {w * h}")
    Image.frombytes("L", (w, h), bytes(px)).save(path)
    print("saved", path)


def main():
    if len(sys.argv) < 4:
        sys.exit(__doc__)
    out = pathlib.Path(sys.argv[2])
    out.mkdir(parents=True, exist_ok=True)
    port = serial.Serial()
    port.port = sys.argv[1]
    port.baudrate = 115200
    port.timeout = 0.2
    port.dtr = False
    port.rts = False
    port.open()
    time.sleep(0.5)
    port.reset_input_buffer()
    try:
        for step in sys.argv[3:]:
            kind, _, arg = step.partition(":")
            if kind == "key":
                name, _, kind2 = arg.partition(":")
                send(port, f"key {name} {kind2}".strip())
                time.sleep(1.5)
            elif kind == "tap":
                x, y = arg.split(",")
                send(port, f"tap {x} {y}")
                time.sleep(1.5)
            elif kind == "wait":
                time.sleep(int(arg) / 1000)
            elif kind == "shot":
                grab(port, out / f"{arg}.png")
            else:
                raise ValueError(step)
    finally:
        port.close()


if __name__ == "__main__":
    main()
