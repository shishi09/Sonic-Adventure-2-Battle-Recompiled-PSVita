# The PS Vita bubble images (icon0.png, LiveArea bg.png and startup.png) into build/livearea/.
#   --disc orig/disc: made from the game's own art on the player's disc, as tools/extract.py
#     extracted it (title logo and character backdrop of alphaTitle_e.prs, Sonic's lives icon
#     zanki_sonic.GVR). Never committed: the images stay on the player's computer.
#   no --disc: our own artwork, drawn here (a gold ring over a blue/red split).
# The Vita wants 8-bit palette PNGs. Plain Python 3, nothing to install.
#   python3 tools/vita/mklivearea.py [--disc orig/disc]
import math
import os
import struct
import sys
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, '..', '..')
sys.path.insert(0, HERE)
sys.path.insert(0, os.path.join(ROOT, 'tools'))
import gvr_pure  # noqa: E402

OUT = os.path.join(ROOT, 'build', 'livearea')
BG_W, BG_H = 840, 500
SU_W, SU_H = 280, 158
ICON = 128


# ---- small image helpers: an image is a list of rows of (r, g, b, a) ----
def blank(w, h, px=(0, 0, 0, 255)):
    return [[px] * w for _ in range(h)]


def resize(img, w, h):
    """Box filter when shrinking, bilinear when growing."""
    sh, sw = len(img), len(img[0])
    out = blank(w, h)
    fx, fy = sw / w, sh / h
    for y in range(h):
        y0, y1 = y * fy, (y + 1) * fy
        for x in range(w):
            x0, x1 = x * fx, (x + 1) * fx
            if fx <= 1 and fy <= 1:
                sx, sy = min(sw - 1.0, max(0.0, (x + 0.5) * fx - 0.5)), min(sh - 1.0, max(0.0, (y + 0.5) * fy - 0.5))
                ix, iy = int(sx), int(sy)
                tx, ty = sx - ix, sy - iy
                jx, jy = min(ix + 1, sw - 1), min(iy + 1, sh - 1)
                a, b, c, d = img[iy][ix], img[iy][jx], img[jy][ix], img[jy][jx]
                out[y][x] = tuple(int((a[k] * (1 - tx) + b[k] * tx) * (1 - ty) + (c[k] * (1 - tx) + d[k] * tx) * ty + 0.5)
                                  for k in range(4))
            else:
                acc = [0.0] * 4
                n = 0
                for yy in range(int(y0), max(int(y0) + 1, int(math.ceil(y1)))):
                    for xx in range(int(x0), max(int(x0) + 1, int(math.ceil(x1)))):
                        p = img[min(yy, sh - 1)][min(xx, sw - 1)]
                        for k in range(4):
                            acc[k] += p[k]
                        n += 1
                out[y][x] = tuple(int(v / n + 0.5) for v in acc)
    return out


def crop(img, x, y, w, h):
    return [row[x:x + w] for row in img[y:y + h]]


def over(dst, src, ox, oy):
    """src alpha-blended onto opaque dst at (ox, oy)."""
    for y, row in enumerate(src):
        dy = oy + y
        if not 0 <= dy < len(dst):
            continue
        drow = dst[dy]
        for x, p in enumerate(row):
            dx = ox + x
            if 0 <= dx < len(drow) and p[3]:
                a = p[3] / 255.0
                q = drow[dx]
                drow[dx] = (int(p[0] * a + q[0] * (1 - a) + 0.5), int(p[1] * a + q[1] * (1 - a) + 0.5),
                            int(p[2] * a + q[2] * (1 - a) + 0.5), 255)


def alpha_bbox(img):
    ys = [y for y, row in enumerate(img) if any(p[3] > 8 for p in row)]
    xs = [x for x in range(len(img[0])) if any(row[x][3] > 8 for row in img)]
    return min(xs), min(ys), max(xs) - min(xs) + 1, max(ys) - min(ys) + 1


def cover(img, w, h):
    """Scaled to cover w x h, centered crop."""
    sh, sw = len(img), len(img[0])
    s = max(w / sw, h / sh)
    nw, nh = max(w, int(sw * s + 0.5)), max(h, int(sh * s + 0.5))
    big = resize(img, nw, nh)
    return crop(big, (nw - w) // 2, (nh - h) // 2, w, h)


# ---- 8-bit palette PNG ----
def write_png8(path, img):
    h, w = len(img), len(img[0])
    hist = {}
    for row in img:
        for p in row:
            k = (p[0] >> 3, p[1] >> 3, p[2] >> 3)
            hist[k] = hist.get(k, 0) + 1
    keys = sorted(hist, key=hist.get, reverse=True)[:256]
    pal = [((r << 3) | (r >> 2), (g << 3) | (g >> 2), (b << 3) | (b >> 2)) for r, g, b in keys]
    cache = {}

    def nearest(p):
        k = (p[0], p[1], p[2])
        i = cache.get(k)
        if i is None:
            i = min(range(len(pal)), key=lambda j: (pal[j][0] - k[0]) ** 2 + (pal[j][1] - k[1]) ** 2 + (pal[j][2] - k[2]) ** 2)
            cache[k] = i
        return i

    raw = bytearray()
    for row in img:
        raw.append(0)
        raw.extend(nearest(p) for p in row)

    def chunk(tag, body):
        return struct.pack('>I', len(body)) + tag + body + struct.pack('>I', zlib.crc32(tag + body) & 0xFFFFFFFF)

    with open(path, 'wb') as f:
        f.write(b'\x89PNG\r\n\x1a\n')
        f.write(chunk(b'IHDR', struct.pack('>IIBBBBB', w, h, 8, 3, 0, 0, 0)))
        f.write(chunk(b'PLTE', b''.join(bytes(c) for c in pal)))
        f.write(chunk(b'IDAT', zlib.compress(bytes(raw), 9)))
        f.write(chunk(b'IEND', b''))


# ---- our own artwork (no disc) ----
def own_art(w, h):
    img = blank(w, h)
    cx, cy, m = w / 2, h / 2, min(w, h)
    rad, thick = 0.30 * m, 0.075 * m
    for y in range(h):
        for x in range(w):
            u, v = (x + 0.5 - cx) / m, (y + 0.5 - cy) / m
            d = (u - v) / math.sqrt(2)
            t = min(1, max(0, 0.5 + d * 6))
            shade = 0.55 + 0.45 * min(1, max(0, 1.2 - math.hypot(u + 0.15, v + 0.2) * 1.6))
            col = [((0.05 * (1 - t) + 0.80 * t) * shade + math.exp(-(d * 40) ** 2) * 0.35),
                   ((0.28 * (1 - t) + 0.08 * t) * shade + math.exp(-(d * 40) ** 2) * 0.35),
                   ((0.85 * (1 - t) + 0.12 * t) * shade + math.exp(-(d * 40) ** 2) * 0.35)]
            dist = math.hypot(x + 0.5 - cx, y + 0.5 - cy)
            outline = min(1, max(0, (thick + 0.016 * m - abs(dist - rad)) / 1.5))
            col = [c * (1 - outline * 0.85) for c in col]
            ring = min(1, max(0, (thick - abs(dist - rad)) / 1.5))
            if ring > 0:
                nr = min(1, max(-1, (dist - rad) / thick))
                light = 0.22 + 0.9 * max(0, 0.6 - 0.5 * nr) + (1 - abs(nr)) ** 8 * 0.6
                gold = [min(1, 1.0 * light), min(1, 0.72 * light), min(1, 0.12 * light + (1 - abs(nr)) ** 8 * 0.5)]
                col = [c * (1 - ring) + g * ring for c, g in zip(col, gold)]
            img[y][x] = tuple(int(min(1, max(0, c)) * 255 + 0.5) for c in col) + (255,)
    return img


# ---- from the player's disc ----
def find(disc, name):
    for f in os.listdir(disc):
        if f.lower() == name.lower():
            return os.path.join(disc, f)
    sys.exit('mklivearea: %s not found in %s (run tools/extract.py first)' % (name, disc))


def disc_art(disc):
    import prs
    blob = bytes(prs.decompress(open(find(disc, 'alphaTitle_e.prs'), 'rb').read()))
    tex = {(w, h, off): img for off, fmt, w, h, img in gvr_pure.textures(blob) if img}
    big = sorted(k for k in tex if k[0] == 512 and k[1] == 512)
    if len(big) < 3:
        sys.exit('mklivearea: unexpected alphaTitle_e.prs (is this the USA disc?)')
    logo = tex[big[0]]                    # the first 512x512 (RGB5A3) is the title logo
    left, right = tex[big[1]], tex[big[2]]  # the two character backdrops
    back = [l + r for l, r in zip(left, right)]
    lx, ly, lw, lh = alpha_bbox(logo)
    logo = crop(logo, lx, ly, lw, lh)

    def compose(w, h, logo_w):
        img = cover(back, w, h)
        lh2 = int(lh * logo_w / lw + 0.5)
        over(img, resize(logo, logo_w, lh2), (w - logo_w) // 2, (h - lh2) // 2)
        return img

    icon_tex = next(img for off, fmt, w, h, img in
                    gvr_pure.textures(open(find(disc, 'zanki_sonic.gvr'), 'rb').read()) if img)
    icon = blank(ICON, ICON, (8, 20, 56, 255))
    k = ICON // len(icon_tex)
    over(icon, [[p for p in row for _ in range(k)] for row in icon_tex for _ in range(k)], 0, 0)
    return compose(BG_W, BG_H, 560), compose(SU_W, SU_H, 200), icon


def main():
    os.makedirs(OUT, exist_ok=True)
    if '--disc' in sys.argv:
        bg, su, icon = disc_art(sys.argv[sys.argv.index('--disc') + 1])
        src = 'your disc'
    else:
        bg, su, icon = own_art(BG_W, BG_H), own_art(SU_W, SU_H), own_art(ICON, ICON)
        src = 'our own artwork'
    write_png8(os.path.join(OUT, 'bg.png'), bg)
    write_png8(os.path.join(OUT, 'startup.png'), su)
    write_png8(os.path.join(OUT, 'icon0.png'), icon)
    print('build/livearea/: icon0.png, bg.png, startup.png (from %s)' % src)


if __name__ == '__main__':
    main()
