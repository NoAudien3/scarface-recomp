# icon.py <out.png>: the home screen's 512 x 512 icon, a sun over water in plain shapes
import struct, sys, zlib

N = 512
rows = bytearray()
for y in range(N):
    rows.append(0)
    for x in range(N):
        t = y / N
        c = [40 + 200 * t, 20 + 60 * t, 90 + 30 * t]  # dusk
        if (x - 256) ** 2 + (y - 270) ** 2 < 130 ** 2 and not (y > 270 and (y // 12) % 3 == 0):
            c = [255, 200 - (y - 140) * 0.45, 80]
        if y > 380:
            c = [18, 10, 40] if (y // 10 + (abs(x - 256) > 150)) % 2 else [90, 30, 70]
        rows += bytes(int(max(0, min(255, v))) for v in c)


def chunk(kind, data):
    return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))


with open(sys.argv[1], "wb") as f:
    f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", N, N, 8, 2, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(bytes(rows), 9)) + chunk(b"IEND", b""))
