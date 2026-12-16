"""把串口日志里的 framebuffer 转成 PNG（M1 起就在用的台架取证手段）。

固件端的 fb_dump_once(tag) 会把整屏 1bpp（400x300 = 15000 字节）按 32 字节一行
打成十六进制日志：

    I (5725) main: FBDUMP 15000
    I (5731) main: FB 0000 ffffff...
    ...
    I (9474) main: FBEND

本脚本把这些行还原成图片。用法：

    python fb_dump_to_png.py boot.log FB out.png                 # 整屏
    python fb_dump_to_png.py boot.log FB out.png --crop 8,44,142,178 --scale 3

    python fb_dump_to_png.py boot.log FS0,FS1,FS2 out.png --crop 8,44,142,178
                                                                  # 多帧横向拼接

注意：日志必须以 115200 抓到完整 FBEND，否则帧会被截断（脚本会报错退出）。
"""
import argparse
import re
import struct
import sys
import zlib

FB_W, FB_H, FB_ROW = 400, 300, 50  # 400/8 = 50 字节一行


def load_frame(log_path, tag):
    data = bytearray()
    active = False
    pat = re.compile(rf"main:\s+{tag}\s+([0-9a-f]{{4}})\s+([0-9a-f]+)")
    with open(log_path, "r", encoding="utf-8", errors="ignore") as fh:
        for line in fh:
            if f"main: {tag}DUMP" in line:
                active = True
                continue
            if f"main: {tag}END" in line:
                active = False
                break
            if not active:
                continue
            m = pat.search(line)
            if m:
                data.extend(bytes.fromhex(m.group(2)))
    return bytes(data)


def to_rows(fb, crop=None, scale=1):
    x0, y0, x1, y1 = crop or (0, 0, FB_W, FB_H)
    rows = []
    for y in range(y0, y1):
        line = fb[y * FB_ROW:(y + 1) * FB_ROW]
        row = bytearray()
        for x in range(x0, x1):
            bit = (line[x >> 3] >> (7 - (x & 7))) & 1
            row.extend((255 if bit else 0,) * scale)
        for _ in range(scale):
            rows.append(row)
    return rows


def write_png(path, rows):
    raw = bytearray()
    for row in rows:
        raw.append(0)
        raw.extend(row)

    def chunk(tag, payload):
        return (
            struct.pack(">I", len(payload))
            + tag
            + payload
            + struct.pack(">I", zlib.crc32(tag + payload) & 0xFFFFFFFF)
        )

    ihdr = struct.pack(">IIBBBBB", len(rows[0]), len(rows), 8, 0, 0, 0, 0)
    with open(path, "wb") as fh:
        fh.write(
            b"\x89PNG\r\n\x1a\n"
            + chunk(b"IHDR", ihdr)
            + chunk(b"IDAT", zlib.compress(bytes(raw), 9))
            + chunk(b"IEND", b"")
        )


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("log")
    ap.add_argument("tags", help="单帧 tag 或多帧逗号分隔，如 FS0,FS1,FS2")
    ap.add_argument("out")
    ap.add_argument("--crop", help="x0,y0,x1,y1")
    ap.add_argument("--scale", type=int, default=1)
    ap.add_argument("--gap", type=int, default=6, help="多帧之间的间隔像素")
    args = ap.parse_args()

    crop = tuple(int(v) for v in args.crop.split(",")) if args.crop else None
    tags = [t.strip() for t in args.tags.split(",") if t.strip()]

    frames = []
    for tag in tags:
        fb = load_frame(args.log, tag)
        if len(fb) < FB_ROW * FB_H:
            sys.exit(f"{tag} 帧不完整：{len(fb)}/{FB_ROW * FB_H} 字节（日志没抓完？）")
        frames.append(to_rows(fb, crop, args.scale))

    if len(frames) == 1:
        write_png(args.out, frames[0])
    else:
        cell_w = len(frames[0][0])
        total_w = len(frames) * cell_w + (len(frames) - 1) * args.gap
        sheet = [bytearray([200] * total_w) for _ in range(len(frames[0]))]
        for i, rows in enumerate(frames):
            x = i * (cell_w + args.gap)
            for y, row in enumerate(rows):
                sheet[y][x:x + cell_w] = row
        write_png(args.out, sheet)

    sys.stderr.write(f"wrote {args.out}: {len(tags)} 帧\n")


if __name__ == "__main__":
    main()
