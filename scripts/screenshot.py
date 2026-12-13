#!/usr/bin/env python3
"""Grab the NM-CYD-C5 screen over USB and save it as a PNG.

usage: screenshot.py [home|chat|ask|status] [out.png] [--port /dev/ttyACM0]
Needs pyserial (the ESP-IDF Python environment has it). Uses only the
standard library to write the PNG.
"""
import argparse, base64, struct, sys, time, zlib
import serial


def png(path, w, h, rgb):
    raw = b"".join(b"\x00" + rgb[y * w * 3:(y + 1) * w * 3] for y in range(h))
    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d) & 0xFFFFFFFF)
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0))
                + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tab", nargs="?", default="")
    ap.add_argument("out", nargs="?", default="screen.png")
    ap.add_argument("--port", default="/dev/ttyACM0")
    a = ap.parse_args()
    s = serial.Serial()
    s.port, s.baudrate, s.timeout, s.dtr, s.rts = a.port, 115200, 0.3, False, False
    s.open()                                   # may reset the board: wait for boot
    buf, t0 = b"", time.time()
    while time.time() - t0 < 25:
        buf += s.read(8192)
        if b"MimiClaw ready" in buf:
            break
    time.sleep(3)
    s.write(b"\n"); time.sleep(0.5); s.read(65536)
    s.write(f"screenshot {a.tab}\n".encode())
    out, t0 = b"", time.time()
    while b"SHOT_END" not in out and time.time() - t0 < 30:
        out += s.read(65536)
    text = out.decode(errors="replace")
    if "SHOT_BEGIN" not in text or "SHOT_END" not in text:
        sys.exit("no screenshot received")
    body = text.split("SHOT_BEGIN", 1)[1]
    head, body = body.split("\n", 1)
    w, h = map(int, head.split())
    b64 = "".join(l.strip() for l in body.split("SHOT_END")[0].splitlines()
                  if l.strip() and not l.startswith(("I (", "W (", "E (")))
    data = base64.b64decode(b64)
    rgb = bytearray()
    for i in range(0, w * h * 2, 2):
        v = (data[i] << 8) | data[i + 1]           # panel order is big-endian RGB565
        r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
        rgb += bytes(((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2)))
    png(a.out, w, h, bytes(rgb))
    print(f"saved {a.out} ({w}x{h})")


if __name__ == "__main__":
    main()
