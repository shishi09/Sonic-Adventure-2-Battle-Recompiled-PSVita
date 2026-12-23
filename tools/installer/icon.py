#!/usr/bin/env python3
"""The installer's icon, drawn from scratch (a glowing ring, a console, an arrow): nothing of the game.

    icon.py <out folder>     icon.ico (Windows), icon.icns (macOS), icon.png (Linux, 256x256)

Standard library only."""
import math, os, struct, sys, zlib


def box(x, y, cx, cy, hw, hh, r):
    dx, dy = abs(x - cx) - hw + r, abs(y - cy) - hh + r
    return math.hypot(max(dx, 0), max(dy, 0)) + min(max(dx, dy), 0) - r


def draw(n):
    s = 256 / n
    rows = []
    shapes = [  # distance, colour top, colour bottom, opacity
        (lambda x, y: box(x, y, 128, 128, 122, 122, 54), (18, 46, 128), (6, 12, 48), 1),
        (lambda x, y: abs(math.hypot(x - 128, y - 128) - 92) - 9, (70, 235, 255), (90, 90, 235), 1),
        (lambda x, y: box(x, y, 128, 150, 76, 38, 36), (225, 232, 250), (150, 165, 205), 1),
        (lambda x, y: box(x, y, 128, 150, 43, 27, 4), (10, 22, 70), (10, 22, 70), 1),
        (lambda x, y: math.hypot(x - 69, y - 150) - 7, (10, 22, 70), (10, 22, 70), 1),
        (lambda x, y: math.hypot(x - 187, y - 150) - 7, (10, 22, 70), (10, 22, 70), 1),
        (lambda x, y: min(box(x, y, 128, 76, 13, 34, 3), max(abs(x - 128) - (138 - y) * 0.92, 102 - y)), (255, 214, 80), (255, 140, 30), 1),
    ]
    for j in range(n):
        row = bytearray([0])
        for i in range(n):
            x, y = (i + 0.5) * s, (j + 0.5) * s
            r = g = b = a = 0.0
            for dist, top, bot, op in shapes:
                c = max(0.0, min(1.0, 0.5 - dist(x, y) / s)) * op
                if c <= 0:
                    continue
                t = y / 256
                col = [top[k] * (1 - t) + bot[k] * t for k in range(3)]
                na = c + a * (1 - c)
                r, g, b = [(col[k] * c + v * a * (1 - c)) / na for k, v in enumerate((r, g, b))]
                a = na
            row += bytes((int(r + 0.5), int(g + 0.5), int(b + 0.5), int(a * 255 + 0.5)))
        rows.append(bytes(row))
    raw = b"".join(rows)

    def chunk(t, d):
        return struct.pack(">I", len(d)) + t + d + struct.pack(">I", zlib.crc32(t + d))

    return b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", n, n, 8, 6, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b"")


out = sys.argv[1]
os.makedirs(out, exist_ok=True)
png = {n: draw(n) for n in (16, 32, 48, 64, 128, 256, 512)}
open(os.path.join(out, "icon.png"), "wb").write(png[256])
sizes = (16, 32, 48, 64, 128, 256)
head, body, at = struct.pack("<HHH", 0, 1, len(sizes)), b"", 6 + 16 * len(sizes)
for n in sizes:
    head += struct.pack("<BBBBHHII", n % 256, n % 256, 0, 0, 1, 32, len(png[n]), at + len(body))
    body += png[n]
open(os.path.join(out, "icon.ico"), "wb").write(head + body)
kinds = {b"icp4": 16, b"icp5": 32, b"icp6": 64, b"ic07": 128, b"ic08": 256, b"ic09": 512, b"ic11": 32, b"ic12": 64, b"ic13": 256, b"ic14": 512}
data = b"".join(k + struct.pack(">I", 8 + len(png[n])) + png[n] for k, n in kinds.items())
open(os.path.join(out, "icon.icns"), "wb").write(b"icns" + struct.pack(">I", 8 + len(data)) + data)
