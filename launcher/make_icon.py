"""Draws the launcher's icon (a pink frosted doughnut with sprinkles) and writes launcher/SimpsonsLauncher.ico.

Our own drawing, nothing taken from the game. Standard library only: the images are PNG entries in the .ico.
Run again only to change the icon: the .ico is committed.
"""
import math
import random
import struct
import zlib
from pathlib import Path

SS = 4  # supersampling per axis


def draw(size):
    big = size * SS
    c = (big - 1) / 2
    r_out, r_in = big * 0.47, big * 0.17
    rng = random.Random(7)
    sprinkles = []
    for _ in range(26):
        a = rng.uniform(0, 2 * math.pi)
        d = rng.uniform(r_in + big * 0.07, r_out - big * 0.10)
        angle = rng.uniform(0, math.pi)
        color = rng.choice([(255, 255, 255), (255, 217, 15), (63, 155, 233), (126, 217, 87), (242, 106, 46)])
        sprinkles.append((c + d * math.cos(a), c + d * math.sin(a), angle, color))
    sl, sw = big * 0.055, big * 0.017  # sprinkle half length, half width

    def colour(x, y):
        dx, dy = x - c, y - c
        d = math.hypot(dx, dy)
        if d > r_out or d < r_in:
            return None
        # Frosting: a wavy ring inside the dough.
        wave = big * 0.025 * math.sin(math.atan2(dy, dx) * 9)
        if r_in + big * 0.03 < d < r_out - big * 0.07 + wave:
            for sx, sy, ang, col in sprinkles:
                px, py = x - sx, y - sy
                u = px * math.cos(ang) + py * math.sin(ang)
                v = -px * math.sin(ang) + py * math.cos(ang)
                if abs(u) < sl and abs(v) < sw:
                    return col
            shade = 1.0 - 0.18 * (dx + dy) / (2 * r_out)  # light from the top left
            return tuple(min(255, int(k * shade)) for k in (247, 120, 182))
        edge = 1.0 - 0.35 * abs(d - (r_in + r_out) / 2) / ((r_out - r_in) / 2)
        return tuple(int(k * edge) for k in (226, 160, 82))

    rows = []
    for y in range(size):
        row = bytearray([0])  # PNG filter: none
        for x in range(size):
            acc = [0, 0, 0, 0]
            for j in range(SS):
                for i in range(SS):
                    col = colour(x * SS + i + 0.5, y * SS + j + 0.5)
                    if col:
                        acc[0] += col[0]; acc[1] += col[1]; acc[2] += col[2]; acc[3] += 255
            n = acc[3] // 255
            if n:
                row += bytes([acc[0] // n, acc[1] // n, acc[2] // n, acc[3] // (SS * SS)])
            else:
                row += bytes(4)
        rows.append(bytes(row))
    return png(size, b"".join(rows))


def png(size, raw):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", size, size, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def main():
    sizes = [256, 48, 32, 16]
    images = [draw(s) for s in sizes]
    out = struct.pack("<HHH", 0, 1, len(sizes))
    offset = 6 + 16 * len(sizes)
    for s, img in zip(sizes, images):
        out += struct.pack("<BBBBHHII", s % 256, s % 256, 0, 0, 1, 32, len(img), offset)
        offset += len(img)
    out += b"".join(images)
    path = Path(__file__).with_name("SimpsonsLauncher.ico")
    path.write_bytes(out)
    print(f"wrote {path} ({len(out)} bytes)")


if __name__ == "__main__":
    main()
