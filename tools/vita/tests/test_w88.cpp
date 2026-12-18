// Wave 88: see run_w88.sh.
#include "vita/vita_event_fix.h"
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>
using namespace rt;
using Bytes = std::vector<uint8_t>;
static int s_fail = 0;
static void check(bool ok, const char* what) { std::printf("%-78s %s\n", what, ok ? "OK" : "FAIL"); s_fail += !ok; }
static Bytes load(const std::string& p) {
    std::ifstream f(p, std::ios::binary);
    return Bytes(std::istreambuf_iterator<char>(f), {});
}
struct Tex { uint32_t fmt, w, h, shadow, len; const uint8_t* d; };
static std::vector<Tex> texs(const Bytes& b) {
    std::vector<Tex> r;
    for (size_t o = 0; o + 20 <= b.size();) {
        Tex t; std::memcpy(&t, &b[o], 20); t.d = &b[o + 20]; r.push_back(t); o += 20 + t.len;
    }
    return r;
}
struct Chunk { uint32_t type, flags, tex; Bytes raw; };
static std::vector<Chunk> chunks(const uint8_t* p, uint32_t size) {
    std::vector<Chunk> r; uint32_t tex = ~0u;
    for (uint32_t o = 0; o < size;) {
        const uint32_t ty = p[o + 1];
        const uint32_t n = ty < 8 ? 2 : ty < 16 ? 4 : 4 + 2 * (p[o + 2] << 8 | p[o + 3]);
        if (ty >= 8 && ty < 16) tex = (p[o + 2] << 8 | p[o + 3]) & 0x1FFF;
        r.push_back({ty, p[o], tex, Bytes(p + o, p + o + n)}); o += n;
    }
    return r;
}
static bool isShadow(const Chunk& k) { return k.tex == kEvent15ShadowTex || k.tex == kEvent15TreeTex; }
int main(int, char** a) {
    const std::string d = a[1];
    const Bytes t14 = load(d + "/tex0014.bin"), t15 = load(d + "/tex0015.bin"), ev = load(d + "/e0015.bin");
    int hit = 0, wrong = 0; bool opaque = true;
    for (const Tex& t : texs(t15)) if (isEvent15Shadow(t.d, t.len, t.fmt, t.w, t.h)) { hit++; wrong += t.shadow != 1; }
    int hitTree = 0;
    uint32_t tree[4096] = {};
    for (const Tex& t : texs(t15)) if (isEvent15TreeShadow(t.d, t.len, t.fmt, t.w, t.h)) { hitTree++; wrong += t.shadow != 2; fillEvent15TreeShadow(t.d, tree);
        std::ofstream(d + "/tree.cmpr", std::ios::binary).write(reinterpret_cast<const char*>(t.d), 2048); }
    for (const Tex& t : texs(t14)) opaque &= !isEvent15Shadow(t.d, t.len, t.fmt, t.w, t.h) && !isEvent15TreeShadow(t.d, t.len, t.fmt, t.w, t.h);
    check(hit == 1 && hitTree == 1 && wrong == 0, "texture: only scity_kage32 and miu64_ce001 of event 0015 are recognised");
    check(opaque, "texture: none of event 0014 is touched");
    uint32_t px[1024]; fillEvent15Shadow(px);
    int worst = 0, rgb = 0;
    for (const Tex& t : texs(t14)) if (t.shadow == 1) {
        int sum[32] = {};
        for (int i = 0; i < 1024; i++) {  // RGB5A3, 4x4 tiles
            const int tile = i / 16, y = tile / 8 * 4 + i % 16 / 4;
            sum[y] += (t.d[2 * i] >> 4) & 7;
        }
        for (int y = 0; y < 32; y++) worst = std::max(worst, std::abs(int(px[y * 32] >> 24) - int(sum[y] * 255.0 / 7 / 32)));
    }
    for (uint32_t p : px) rgb |= p & 0xFFFFFF;
    check(worst <= 2 && rgb == 0, "texture: black, alpha of each row as in event 0014");

    double err = 0; int over = 0, seenTree = 0; rgb = 0; long mean = 0, mean14 = 0;
    for (const Tex& t : texs(t14)) if (t.shadow == 2) {
        seenTree++;
        for (int i = 0; i < 4096; i++) {
            const int x = i / 16 % 16 * 4 + i % 4, y = i / 256 * 4 + i % 16 / 4;
            const int good = ((t.d[2 * i] >> 4) & 7) * 255 / 7, got = int(tree[y * 64 + x] >> 24);
            err += (good - got) * (good - got); mean += got; mean14 += good;
            over += (good == 182 && got < 145) || (good < 145 && got > 145);
            rgb |= int(tree[y * 64 + x] & 0xFFFFFF);
        }
    }
    std::printf("   trees: rms error %.1f of 255, mean alpha %ld (0014: %ld)\n", std::sqrt(err / 4096), mean / 4096, mean14 / 4096);
    check(seenTree == 1 && std::sqrt(err / 4096) < 30 && over == 0 && rgb == 0 && std::labs(mean - mean14) < 4096 * 8, "texture: tree shadow close to the one of event 0014");

    std::ofstream(d + "/tree.raw", std::ios::binary).write(reinterpret_cast<const char*>(tree), sizeof tree);
    Bytes tmp(kEvent15MaxList);
    for (const Event15List& l : kEvent15Lists) {
        Bytes g(ev.begin() + (l.addr - 0x8125FE60u), ev.begin() + (l.addr - 0x8125FE60u) + l.size);  // own block: ASan sees overruns
        check(fnv1a32(g.data(), l.size) == l.fnv, "list: the disc's bytes are recognised");
        const auto before = chunks(g.data(), l.size);
        const int n = moveEvent15ShadowsLast(g.data(), l.size, tmp.data());
        const auto after = chunks(g.data(), l.size);
        // Each strip keeps its texture, its flags and its bytes; the others keep their order.
        auto strips = [](const std::vector<Chunk>& c, int which) {
            std::vector<Bytes> r;
            for (const Chunk& k : c) if (k.type >= 64 && (which == 2 || int(isShadow(k)) == which)) {
                Bytes b = k.raw; b.push_back(uint8_t(k.tex)); b.push_back(uint8_t(k.tex >> 8)); r.push_back(b);
            }
            return r;
        };
        std::printf("   %zu chunks, %d shadows moved\n", after.size(), n);
        check(n > 0 && size_t(n) == strips(before, 1).size() && strips(before, 0) == strips(after, 0) &&
              strips(before, 1) == strips(after, 1) && before.size() == after.size(), "list: same strips with the same textures");
        bool last = true, seen = false, blended = true;
        for (const Chunk& k : after) if (k.type >= 64) {
            const bool s = isShadow(k);
            if (seen && !s) last = false;
            seen |= s;
            if (s && !(k.flags & 8)) blended = false;
        }
        check(last && blended, "list: the shadows come last and are drawn blended");
        // Material in force (colours, blend) for the shadows: unchanged.
        auto mat = [](const std::vector<Chunk>& c) {
            std::vector<Bytes> r; Bytes m;
            for (const Chunk& k : c) { if (k.type >= 16 && k.type < 32) m = k.raw; if (k.type >= 64 && isShadow(k)) r.push_back(m); }
            return r;
        };
        check(mat(before) == mat(after), "list: the shadows keep their material");
        const Bytes once = g;
        check(fnv1a32(g.data(), l.size) != l.fnv, "list: not changed a second time");
        Bytes bad(once.begin(), once.begin() + l.size - 6);
        const Bytes ref = bad;
        check(moveEvent15ShadowsLast(bad.data(), uint32_t(bad.size()), tmp.data()) == -1 && bad == ref, "list: a cut list is refused and left as it was");
    }
    std::printf(s_fail ? "W88: %d FAILED\n" : "W88 ALL OK\n", s_fail);
    return s_fail != 0;
}
