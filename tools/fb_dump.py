"""Capture the firmware's hex framebuffer log dump and write a PNG.

Usage: python fb_dump.py COM3 out.png [invert]
"""
import re
import struct
import sys
import time
import zlib

import serial

W, H = 400, 300
SIZE = W * H // 8
LINE = re.compile(rb"FB ([0-9a-fA-F]{4}) ([0-9a-fA-F]+)")


def write_png(path, pixels):
    raw = bytearray()
    for y in range(H):
        raw.append(0)
        raw.extend(pixels[y * W:(y + 1) * W])

    def chunk(tag, data):
        return (struct.pack(">I", len(data)) + tag + data +
                struct.pack(">I", zlib.crc32(tag + data) & 0xFFFFFFFF))

    png = b"\x89PNG\r\n\x1a\n"
    png += chunk(b"IHDR", struct.pack(">IIBBBBB", W, H, 8, 0, 0, 0, 0))
    png += chunk(b"IDAT", zlib.compress(bytes(raw), 9))
    png += chunk(b"IEND", b"")
    with open(path, "wb") as f:
        f.write(png)


def main():
    port = sys.argv[1] if len(sys.argv) > 1 else "COM3"
    out = sys.argv[2] if len(sys.argv) > 2 else "fb.png"
    invert = len(sys.argv) > 3 and sys.argv[3] == "invert"
    ser = serial.Serial(port, 115200, timeout=0.2)
    ser.reset_input_buffer()
    buf = bytearray()
    chunks = {}
    deadline = time.time() + 30
    while time.time() < deadline:
        buf.extend(ser.read(8192))
        while b"\n" in buf:
            line, _, rest = buf.partition(b"\n")
            buf = bytearray(rest)
            m = LINE.search(line)
            if m:
                chunks[int(m.group(1), 16)] = bytes.fromhex(m.group(2).decode())
            elif b"FBEND" in line:
                data = b"".join(chunks[k] for k in sorted(chunks))
                if len(data) != SIZE:
                    raise SystemExit(f"bad dump: {len(data)}/{SIZE}, blocks={len(chunks)}")
                bits = []
                for byte in data:
                    for bit in range(7, -1, -1):
                        v = (byte >> bit) & 1
                        if invert:
                            v ^= 1
                        bits.append(0 if v else 255)
                write_png(out, bits)
                print(f"wrote {out} from {len(data)} bytes")
                return
    raise SystemExit("FBEND not found")


if __name__ == "__main__":
    main()