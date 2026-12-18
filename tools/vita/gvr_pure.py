# GameCube GVR texture decoding and PNG writing in plain Python (no NumPy / Pillow), so the Vita
# build needs nothing but Python 3. Same decoding as tools/launcher/gvr.py, for the formats the
# Vita bubble images use: RGB5A3 (5) and CMPR (14).
import struct
import zlib


def _rgb565(v):
    r, g, b = (v >> 11) & 31, (v >> 5) & 63, v & 31
    return ((r << 3) | (r >> 2), (g << 2) | (g >> 4), (b << 3) | (b >> 2))


def decode_rgb5a3(data, w, h):
    """Returns rows of (r, g, b, a) tuples, 4x4 tiles."""
    img = [[(0, 0, 0, 0)] * w for _ in range(h)]
    th, tw = (h + 3) // 4, (w + 3) // 4
    p = 0
    for ty in range(th):
        for tx in range(tw):
            for y in range(4):
                for x in range(4):
                    v = struct.unpack_from('>H', data, p)[0]
                    p += 2
                    if v & 0x8000:
                        r5, g5, b5 = (v >> 10) & 31, (v >> 5) & 31, v & 31
                        px = ((r5 << 3) | (r5 >> 2), (g5 << 3) | (g5 >> 2), (b5 << 3) | (b5 >> 2), 255)
                    else:
                        a3 = (v >> 12) & 7
                        px = (((v >> 8) & 15) * 17, ((v >> 4) & 15) * 17, (v & 15) * 17,
                              (a3 << 5) | (a3 << 2) | (a3 >> 1))
                    yy, xx = ty * 4 + y, tx * 4 + x
                    if yy < h and xx < w:
                        img[yy][xx] = px
    return img


def decode_cmpr(data, w, h):
    img = [[(0, 0, 0, 0)] * w for _ in range(h)]
    th, tw = (h + 7) // 8, (w + 7) // 8
    p = 0
    for ty in range(th):
        for tx in range(tw):
            for sub in range(4):
                c0, c1, idx = struct.unpack_from('>HHI', data, p)
                p += 8
                p0, p1 = _rgb565(c0), _rgb565(c1)
                if c0 > c1:
                    pal = [p0 + (255,), p1 + (255,),
                           tuple((2 * a + b) // 3 for a, b in zip(p0, p1)) + (255,),
                           tuple((a + 2 * b) // 3 for a, b in zip(p0, p1)) + (255,)]
                else:
                    pal = [p0 + (255,), p1 + (255,),
                           tuple((a + b) // 2 for a, b in zip(p0, p1)) + (255,), (0, 0, 0, 0)]
                bx, by = tx * 8 + (sub & 1) * 4, ty * 8 + (sub >> 1) * 4
                for k in range(16):
                    yy, xx = by + k // 4, bx + k % 4
                    if yy < h and xx < w:
                        img[yy][xx] = pal[(idx >> (30 - 2 * k)) & 3]
    return img


def textures(blob):
    """Yields (offset, format, width, height, image or None) for every GVR in a blob."""
    i = blob.find(b'GVRT')
    while i >= 0 and i + 16 <= len(blob):
        fmt = blob[i + 11]
        w, h = struct.unpack('>HH', blob[i + 12:i + 16])
        img = None
        if 0 < w <= 1024 and 0 < h <= 1024:
            try:
                if fmt == 5:
                    img = decode_rgb5a3(blob[i + 16:], w, h)
                elif fmt == 14:
                    img = decode_cmpr(blob[i + 16:], w, h)
            except struct.error:
                img = None
        yield i, fmt, w, h, img
        i = blob.find(b'GVRT', i + 4)


def write_png(path, img):
    """img: rows of (r, g, b, a). 8-bit RGBA PNG."""
    h, w = len(img), len(img[0])
    raw = bytearray()
    for row in img:
        raw.append(0)
        for px in row:
            raw.extend(px)

    def chunk(tag, body):
        return struct.pack('>I', len(body)) + tag + body + struct.pack('>I', zlib.crc32(tag + body) & 0xFFFFFFFF)

    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n')
        f.write(chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 6, 0, 0, 0)))
        f.write(chunk(b'IDAT', zlib.compress(bytes(raw), 9)))
        f.write(chunk(b'IEND', b''))
