#include "installer/art.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <unordered_map>

namespace installer {

using launcher::Bytes;
using launcher::Image;

std::vector<uint8_t> zlibCompress(const std::vector<uint8_t>& d) {
    std::vector<uint8_t> out{0x78, 0x9C};
    uint32_t acc = 0;
    int bits = 0;
    auto put = [&](uint32_t v, int n) {  // least significant bit first
        acc |= v << bits, bits += n;
        while (bits >= 8) out.push_back(uint8_t(acc)), acc >>= 8, bits -= 8;
    };
    auto code = [&](uint32_t v, int n) {  // Huffman codes go most significant bit first
        uint32_t r = 0;
        for (int i = 0; i < n; i++) r |= (v >> i & 1) << (n - 1 - i);
        put(r, n);
    };
    auto symbol = [&](int s) {
        if (s < 144) code(uint32_t(0x30 + s), 8);
        else if (s < 256) code(uint32_t(0x190 + s - 144), 9);
        else if (s < 280) code(uint32_t(s - 256), 7);
        else code(uint32_t(0xC0 + s - 280), 8);
    };
    static const int lenBase[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
    static const int lenBits[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
    static const int distBase[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
    static const int distBits[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};
    put(1, 1), put(1, 2);  // one last block, fixed codes
    std::vector<int> head(1 << 15, -1), prev(d.size(), -1);
    auto hash = [&](size_t i) { return ((d[i] << 10) ^ (d[i + 1] << 5) ^ d[i + 2]) & 0x7FFF; };
    for (size_t i = 0; i < d.size();) {
        int best = 0, dist = 0;
        if (i + 3 <= d.size()) {
            const int limit = int(std::min<size_t>(258, d.size() - i));
            int tries = 64;
            for (int j = head[size_t(hash(i))]; j >= 0 && int(i) - j <= 32768 && tries--; j = prev[size_t(j)]) {
                int n = 0;
                while (n < limit && d[size_t(j + n)] == d[i + size_t(n)]) n++;
                if (n > best) best = n, dist = int(i) - j;
            }
        }
        const size_t step = best >= 3 ? size_t(best) : 1;
        if (best >= 3) {
            int l = 28;
            while (lenBase[l] > best) l--;
            symbol(257 + l), put(uint32_t(best - lenBase[l]), lenBits[l]);
            int k = 29;
            while (distBase[k] > dist) k--;
            code(uint32_t(k), 5), put(uint32_t(dist - distBase[k]), distBits[k]);
        } else {
            symbol(d[i]);
        }
        for (size_t e = i + step; i < e; i++)
            if (i + 3 <= d.size()) prev[i] = head[size_t(hash(i))], head[size_t(hash(i))] = int(i);
    }
    symbol(256);
    if (bits) put(0, 8 - bits);
    uint32_t a = 1, b = 0;
    for (uint8_t c : d) a = (a + c) % 65521, b = (b + a) % 65521;
    for (uint32_t v : {b >> 8, b, a >> 8, a}) out.push_back(uint8_t(v));
    return out;
}

namespace {

struct Px {
    uint8_t c[4] = {0, 0, 0, 255};
};
struct Pic {
    int w = 0, h = 0;
    std::vector<Px> px;
    Pic() = default;
    Pic(int w_, int h_, Px fill = {}) : w(w_), h(h_), px(size_t(w_) * h_, fill) {}
    Px& at(int x, int y) { return px[size_t(y) * w + x]; }
    const Px& at(int x, int y) const { return px[size_t(y) * w + x]; }
};
Pic fromImage(const Image& i) {
    Pic p(i.w, i.h);
    std::memcpy(p.px.data(), i.rgba.data(), i.rgba.size());
    return p;
}

// Box filter when shrinking, bilinear when growing.
Pic resize(const Pic& s, int w, int h) {
    Pic out(w, h);
    const double fx = double(s.w) / w, fy = double(s.h) / h;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            if (fx <= 1 && fy <= 1) {
                const double sx = std::clamp((x + 0.5) * fx - 0.5, 0.0, s.w - 1.0), sy = std::clamp((y + 0.5) * fy - 0.5, 0.0, s.h - 1.0);
                const int ix = int(sx), iy = int(sy), jx = std::min(ix + 1, s.w - 1), jy = std::min(iy + 1, s.h - 1);
                const double tx = sx - ix, ty = sy - iy;
                for (int k = 0; k < 4; k++)
                    out.at(x, y).c[k] = uint8_t((s.at(ix, iy).c[k] * (1 - tx) + s.at(jx, iy).c[k] * tx) * (1 - ty) +
                                                (s.at(ix, jy).c[k] * (1 - tx) + s.at(jx, jy).c[k] * tx) * ty + 0.5);
            } else {
                const int x0 = int(x * fx), y0 = int(y * fy);
                const int x1 = std::max(x0 + 1, int(std::ceil((x + 1) * fx))), y1 = std::max(y0 + 1, int(std::ceil((y + 1) * fy)));
                double acc[4] = {};
                int n = 0;
                for (int yy = y0; yy < y1; yy++)
                    for (int xx = x0; xx < x1; xx++, n++)
                        for (int k = 0; k < 4; k++) acc[k] += s.at(std::min(xx, s.w - 1), std::min(yy, s.h - 1)).c[k];
                for (int k = 0; k < 4; k++) out.at(x, y).c[k] = uint8_t(acc[k] / n + 0.5);
            }
        }
    return out;
}
Pic crop(const Pic& s, int x, int y, int w, int h) {
    Pic out(w, h);
    for (int j = 0; j < h; j++)
        for (int i = 0; i < w; i++) out.at(i, j) = s.at(x + i, y + j);
    return out;
}
void over(Pic& dst, const Pic& src, int ox, int oy) {
    for (int y = 0; y < src.h; y++)
        for (int x = 0; x < src.w; x++) {
            const int dx = ox + x, dy = oy + y;
            const Px& p = src.at(x, y);
            if (dx < 0 || dy < 0 || dx >= dst.w || dy >= dst.h || !p.c[3]) continue;
            const double a = p.c[3] / 255.0;
            Px& q = dst.at(dx, dy);
            for (int k = 0; k < 3; k++) q.c[k] = uint8_t(p.c[k] * a + q.c[k] * (1 - a) + 0.5);
            q.c[3] = 255;
        }
}
Pic cover(const Pic& s, int w, int h) {  // scaled to cover w x h, centred
    const double k = std::max(double(w) / s.w, double(h) / s.h);
    const int nw = std::max(w, int(s.w * k + 0.5)), nh = std::max(h, int(s.h * k + 0.5));
    return crop(resize(s, nw, nh), (nw - w) / 2, (nh - h) / 2, w, h);
}

bool writePng8(const std::filesystem::path& path, const Pic& img) {
    std::map<uint32_t, int> hist;
    for (const Px& p : img.px) hist[uint32_t(p.c[0] >> 3 << 10 | p.c[1] >> 3 << 5 | p.c[2] >> 3)]++;
    std::vector<std::pair<int, uint32_t>> order;
    for (auto& [k, n] : hist) order.push_back({-n, k});
    std::sort(order.begin(), order.end());
    if (order.size() > 256) order.resize(256);
    std::vector<std::array<uint8_t, 3>> pal;
    for (auto& [n, k] : order) {
        const uint32_t r = k >> 10 & 31, g = k >> 5 & 31, b = k & 31;
        pal.push_back({uint8_t(r << 3 | r >> 2), uint8_t(g << 3 | g >> 2), uint8_t(b << 3 | b >> 2)});
    }
    std::unordered_map<uint32_t, uint8_t> cache;
    std::vector<uint8_t> raw;
    raw.reserve(size_t(img.w + 1) * img.h);
    for (int y = 0; y < img.h; y++) {
        raw.push_back(0);
        for (int x = 0; x < img.w; x++) {
            const Px& p = img.at(x, y);
            const uint32_t key = uint32_t(p.c[0] << 16 | p.c[1] << 8 | p.c[2]);
            auto it = cache.find(key);
            if (it == cache.end()) {
                int best = 0, bd = 1 << 30;
                for (size_t j = 0; j < pal.size(); j++) {
                    const int dr = pal[j][0] - p.c[0], dg = pal[j][1] - p.c[1], db = pal[j][2] - p.c[2], dd = dr * dr + dg * dg + db * db;
                    if (dd < bd) bd = dd, best = int(j);
                }
                it = cache.emplace(key, uint8_t(best)).first;
            }
            raw.push_back(it->second);
        }
    }
    std::vector<uint8_t> f{0x89, 'P', 'N', 'G', '\r', '\n', 0x1A, '\n'};
    auto be32 = [](std::vector<uint8_t>& v, uint32_t x) {
        for (int s = 24; s >= 0; s -= 8) v.push_back(uint8_t(x >> s));
    };
    auto chunk = [&](const char* tag, const std::vector<uint8_t>& body) {
        be32(f, uint32_t(body.size()));
        const size_t at = f.size();
        f.insert(f.end(), tag, tag + 4);
        f.insert(f.end(), body.begin(), body.end());
        uint32_t c = 0xFFFFFFFF;
        for (size_t i = at; i < f.size(); i++) {
            c ^= f[i];
            for (int k = 0; k < 8; k++) c = c & 1 ? c >> 1 ^ 0xEDB88320 : c >> 1;
        }
        be32(f, ~c);
    };
    std::vector<uint8_t> ihdr;
    be32(ihdr, uint32_t(img.w)), be32(ihdr, uint32_t(img.h));
    for (uint8_t v : {8, 3, 0, 0, 0}) ihdr.push_back(v);
    std::vector<uint8_t> plte;
    for (auto& c : pal) plte.insert(plte.end(), c.begin(), c.end());
    chunk("IHDR", ihdr), chunk("PLTE", plte), chunk("IDAT", zlibCompress(raw)), chunk("IEND", {});
    std::ofstream o(path, std::ios::binary);
    o.write(reinterpret_cast<const char*>(f.data()), std::streamsize(f.size()));
    return bool(o);
}

}  // namespace

bool makeBubbleArt(launcher::Disc& disc, const std::filesystem::path& dir, std::string& error) {
    Bytes raw, icon;
    if (!disc.read("alphaTitle_e.prs", raw) || !disc.read("zanki_sonic.gvr", icon)) return error = "title art not found on the disc", false;
    std::vector<const Image*> big;
    const std::vector<Image> tex = launcher::gvrTextures(launcher::prsDecompress(raw)), it = launcher::gvrTextures(icon);
    for (const Image& i : tex)
        if (i.w == 512 && i.h == 512) big.push_back(&i);
    if (big.size() < 3 || it.empty() || it[0].w <= 0) return error = "unexpected title art on the disc", false;
    // the first 512x512 is the title logo, the next two are the character backdrops
    Pic logo = fromImage(*big[0]);
    const Pic left = fromImage(*big[1]), right = fromImage(*big[2]);
    Pic back(1024, 512);
    for (int y = 0; y < 512; y++)
        for (int x = 0; x < 512; x++) back.at(x, y) = left.at(x, y), back.at(512 + x, y) = right.at(x, y);
    int x0 = logo.w, y0 = logo.h, x1 = -1, y1 = -1;
    for (int y = 0; y < logo.h; y++)
        for (int x = 0; x < logo.w; x++)
            if (logo.at(x, y).c[3] > 8) x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
    if (x1 < x0) return error = "empty title logo", false;
    logo = crop(logo, x0, y0, x1 - x0 + 1, y1 - y0 + 1);
    auto compose = [&](int w, int h, int logoW) {
        Pic img = cover(back, w, h);
        const int lh = int(double(logo.h) * logoW / logo.w + 0.5);
        over(img, resize(logo, logoW, lh), (w - logoW) / 2, (h - lh) / 2);
        return img;
    };
    const Pic small = fromImage(it[0]);
    Px blue;
    blue.c[0] = 8, blue.c[1] = 20, blue.c[2] = 56;
    Pic ic(128, 128, blue), bigIcon(small.w * (128 / small.h), small.h * (128 / small.h));
    const int k = 128 / small.h;
    for (int y = 0; y < bigIcon.h; y++)
        for (int x = 0; x < bigIcon.w; x++) bigIcon.at(x, y) = small.at(x / k, y / k);
    over(ic, bigIcon, 0, 0);
    if (!writePng8(dir / "bg.png", compose(840, 500, 560)) || !writePng8(dir / "startup.png", compose(280, 158, 200)) || !writePng8(dir / "icon0.png", ic))
        return error = "can't write the bubble pictures", false;
    return true;
}

}  // namespace installer
