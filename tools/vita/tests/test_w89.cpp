// Wave 89 Mac test: the game's own MPEG-1 decoder (translated code, 0x80144000-0x8015A000) decodes a
// real cutscene stream, once as it is and once with the new native kernels. Every guest byte outside
// the dead stack must match after every picture.
// Run tools/vita/tests/run_w89.sh (needs orig/main.dol, build/gen_vita and an MPEG-1 video stream).
#define DRAW_TEST_OWN_PSQ 1
#include "draw_test_host.h"

#include <algorithm>
#include <map>
#include <chrono>

namespace rt {
// Full quantizer, as src/runtime/cpu.cpp.
static float scaleOf(u32 s) { return std::ldexp(1.f, -int((s & 0x20u) ? int(s) - 64 : int(s))); }
static float deq(u32 ea, u32 t, u32 s, u32& size) {
    const float sc = scaleOf(s);
    switch (t) {
    case 4: size = 1; return float(rd8_m(g_mem, ea)) * sc;
    case 5: size = 2; return float(rd16_m(g_mem, ea)) * sc;
    case 6: size = 1; return float(s8(rd8_m(g_mem, ea))) * sc;
    case 7: size = 2; return float(s16(rd16_m(g_mem, ea))) * sc;
    default: size = 4; return rdf32f_m(g_mem, ea);
    }
}
static void quant(u32 ea, u32 t, u32 s, float v, u32& size) {
    const float x = v / scaleOf(s);
    auto cl = [](float a, float lo, float hi) { return a < lo ? lo : (a > hi ? hi : a); };
    switch (t) {
    case 4: size = 1; wr8_m(g_mem, ea, u32(s32(cl(x, 0.f, 255.f)))); return;
    case 5: size = 2; wr16_m(g_mem, ea, u32(s32(cl(x, 0.f, 65535.f)))); return;
    case 6: size = 1; wr8_m(g_mem, ea, u32(s32(cl(x, -128.f, 127.f)))); return;
    case 7: size = 2; wr16_m(g_mem, ea, u32(s32(cl(x, -32768.f, 32767.f)))); return;
    default: size = 4; wrf32f_m(g_mem, ea, v); return;
    }
}
void Ctx::psqLoad(int d, u32 ea, bool w, int i) {
    const u32 g = gqr[i], t = (g >> 16) & 7u, s = (g >> 24) & 0x3Fu;
    u32 size;
    f[d] = double(deq(ea, t, s, size));
    ps1[d] = w ? 1.0f : deq(ea + size, t, s, size);
}
void Ctx::psqStore(int r, u32 ea, bool w, int i) {
    const u32 g = gqr[i], t = g & 7u, s = (g >> 8) & 0x3Fu;
    u32 size;
    quant(ea, t, s, float(f[r]), size);
    if (!w) quant(ea + size, t, s, float(ps1[r]), size);
}
u32 Ctx::mfspr(u32) { return 0x10000000u; }  // HID2: locked cache on, as on the console
u32 Ctx::timebaseLo() { return 0; }
u32 Ctx::timebaseHi() { return 0; }
void Ctx::mtmsr(u32 v) { msr = v; }
}  // namespace rt

#include "gen.inc"
#include "gen_table.inc"
#include "vita/vita_mpeg_mb.h"

static std::map<u32, GuestFn> s_fns;
static std::map<u32, u32> s_calls;
static u32 s_firstSlices;  // as the Vita counts pictures (vita_mpeg_fast.cpp)
void rt::Ctx::call(u32 a) {
    s_calls[a]++;
    if ((a == 0x80149054u || a == 0x80148C58u || a == 0x80148638u) && rd32_m(g_mem, r[3] + 0x29Cu) == 0xFFFFFFFFu) s_firstSlices++;
    auto it = s_fns.find(a);
    if (it == s_fns.end()) { std::printf("no function %08X\n", a); std::exit(1); }
    it->second(*this);
}

constexpr u32 kStack = 0x807F0000u, kWork = 0x80800000u, kParam = 0x80850000u, kFrames = 0x80900000u,
              kFrameBytes = 0x80000u, kStream = 0x80B00000u;
constexpr u32 kW = 640, kH = 480;

struct Player {
    Ctx c{};
    u8* mem;
    u32 dec = 0, pos = 0, len = 0, cur = 0, older = 1, newer = 2, shown = 0;
    u32 count[5] = {};
    void call(GuestFn f, u32 a, u32 b = 0, u32 d = 0, u32 e = 0) {
        g_mem = mem;
        c.r[1] = kStack; c.r[2] = kR2; c.r[13] = kR13;
        c.r[3] = a; c.r[4] = b; c.r[5] = d; c.r[6] = e;
        f(c);
    }
    void start(const std::vector<u8>& s) {
        mem = static_cast<u8*>(std::calloc(1, (32u << 20) + 4096u));
        loadDol(mem);
        len = u32(std::min<size_t>(s.size(), 0x1400000u));
        std::memcpy(mem + (kStream & 0x01FFFFFFu), s.data(), len);
        call(f_8014B8F4, 8, kWork);
        if (c.r[3]) { std::printf("init failed %08X\n", c.r[3]); std::exit(1); }
        call(f_8014B680, 0);
        dec = c.r[3];
        for (u32 n = 1; n <= 5; n++) call(f_8014B448, dec, n, 0);
        call(f_8014B448, dec, 6, 3);  // output mode 3: the paired-single kernels, as in the game
    }
    void planes(u32 at, u32 buf) {
        const u32 y = kFrames + buf * kFrameBytes;
        S32(at + 8, y); S32(at + 0, y + kW * kH); S32(at + 4, y + kW * kH + kW / 2 * kH / 2);
        S16(at + 0xC, kW / 2); S16(at + 0xE, kW);
    }
    // Decodes one picture; returns its type (1 I, 2 P, 3 B) or 0 at the end.
    u32 next() {
        g_mem = mem;
        S32(kParam, kStream + pos); S32(kParam + 4, len - pos);
        call(f_8014B2EC, dec, kParam, kParam + 0x10);
        if (c.r[3]) return 0;
        pos += rd32_m(g_mem, kParam + 0x10);
        const u32 type = rd32_m(g_mem, dec + 0x1A0);
        if (type < 1 || type > 3) { std::printf("type %u?\n", type); return 0; }
        if (type != 3) { std::swap(older, newer); shown = newer; } else shown = 0;
        const u32 p = kParam + 0x40;
        planes(p, older + 0); planes(p + 0x10, newer);
        S32(p + 0x20, kFrames + shown * kFrameBytes); S32(p + 0x24, kParam + 0x80);
        S32(kParam, kStream + pos); S32(kParam + 4, len - pos);
        call(f_80149B6C, dec, kParam, kParam + 0x10, p);
        const u32 err = c.r[3];
        pos += rd32_m(g_mem, kParam + 0x10);
        if (err) std::printf("picture error %08X pos %u/%u\n", err, pos, len);
        count[type]++;
        return len - pos > 16 ? type : 0;
    }
    void ppm(const char* path) {
        const u8* y = mem + ((kFrames + shown * kFrameBytes) & 0x01FFFFFFu);
        const u8 *cb = y + kW * kH, *cr = cb + kW * kH / 4;
        FILE* f = std::fopen(path, "wb");
        std::fprintf(f, "P6\n%u %u\n255\n", kW, kH);
        for (u32 j = 0; j < kH; j++)
            for (u32 i = 0; i < kW; i++) {
                const float Y = 1.164f * (y[j * kW + i] - 16), U = cb[j / 2 * kW / 2 + i / 2] - 128.f, V = cr[j / 2 * kW / 2 + i / 2] - 128.f;
                auto q = [](float v) { return u8(v < 0 ? 0 : v > 255 ? 255 : v); };
                const u8 px[3] = {q(Y + 1.596f * V), q(Y - 0.391f * U - 0.813f * V), q(Y + 2.018f * U)};
                std::fwrite(px, 1, 3, f);
            }
        std::fclose(f);
    }
};

static u32 s_native;
static bool quantOk(Ctx& c) {
    if (!mpegmb::quantizersOk(c.gqr)) { std::printf("GQR %08X %08X %08X\n", c.gqr[3], c.gqr[4], c.gqr[5]); std::exit(1); }
    s_native++;
    return true;
}
static void nBoth(Ctx& c) { quantOk(c); mpegmb::both(g_mem, c.r[3]); }
static void nFwd(Ctx& c) { quantOk(c); mpegmb::one(g_mem, c.r[3], c.r[3] + mpegmb::kRefA, c.r[3] + mpegmb::kMvFwd); }
static void nBwd(Ctx& c) { quantOk(c); mpegmb::one(g_mem, c.r[3], c.r[3] + mpegmb::kRefB, c.r[3] + mpegmb::kMvBwd); }
static void nIntra(Ctx& c) { quantOk(c); mpegmb::intra(g_mem, c.r[3]); }
static void useNative(bool on) {
    s_fns[0x80150298u] = on ? nBoth : f_80150298;
    s_fns[0x80150424u] = on ? nFwd : f_80150424;
    s_fns[0x80150370u] = on ? nBwd : f_80150370;
    s_fns[0x801509E4u] = on ? nIntra : f_801509E4;
}
// Everything but the dead stack. The output picture is compared row by row like the rest.
static int firstDiff(const u8* a, const u8* b) {
    const u32 lo = (kStack & 0x01FFFFFFu) - 0x4000u, hi = kStack & 0x01FFFFFFu, end = kStream & 0x01FFFFFFu;
    if (std::memcmp(a, b, lo) == 0 && std::memcmp(a + hi, b + hi, end - hi) == 0) return -1;
    for (u32 i = 0; i < end; i++)
        if ((i < lo || i >= hi) && a[i] != b[i]) return int(i);
    return -1;
}

int main(int argc, char** argv) {
    for (auto& e : kTable) s_fns[e.addr] = e.fn;
    FILE* f = std::fopen(argv[1], "rb");
    if (!f) { std::perror(argv[1]); return 1; }
    std::vector<u8> s(80 << 20);
    s.resize(std::fread(s.data(), 1, s.size(), f));
    std::fclose(f);
    const u32 maxPics = argc > 2 ? u32(std::atoi(argv[2])) : 100000u;
    const u32 dump = argc > 3 ? u32(std::atoi(argv[3])) : 0u;
    const u32 skipTo = argc > 4 ? u32(std::atoi(argv[4])) : 0u;  // start at the sequence header after this byte
    if (skipTo) {
        size_t p = skipTo;
        while (p + 4 < s.size() && !(s[p] == 0 && s[p + 1] == 0 && s[p + 2] == 1 && s[p + 3] == 0xB3)) p++;
        s.erase(s.begin(), s.begin() + long(p));
    }
    static Player a, b;
    a.start(s);
    b.start(s);
    double us[2][4] = {};
    using Clock = std::chrono::steady_clock;
    const u32 fast = argc > 5 ? u32(std::atoi(argv[5])) : 0u;
    for (Player* p : {&a, &b}) if (fast) p->call(f_8014B448, p->dec, 3, 1);
    for (u32 i = 0; i < maxPics; i++) {
        useNative(false);
        auto t0 = Clock::now();
        const u32 t = a.next();
        auto t1 = Clock::now();
        useNative(true);
        const u32 u = b.next();
        auto t2 = Clock::now();
        us[0][t] += std::chrono::duration<double, std::micro>(t1 - t0).count();
        us[1][u] += std::chrono::duration<double, std::micro>(t2 - t1).count();
        if (const int d = firstDiff(a.mem, b.mem); d >= 0 || t != u || a.pos != b.pos) {
            std::printf("FAIL picture %u (type %u/%u, pos %u/%u): first difference at %08X: %02X / %02X\n", i, t, u, a.pos,
                        b.pos, 0x80000000u + u32(d), a.mem[d], b.mem[d]);
            return 1;
        }
        if (dump && i == dump) b.ppm("build/w89_test/frame.ppm");
        if (!t) break;
    }
    std::printf("pictures: I %u P %u B %u, %u/%u bytes, %u native macroblocks: all memory identical\n", a.count[1],
                a.count[2], a.count[3], a.pos, a.len, s_native);
    for (u32 t = 1; t < 4; t++)
        if (a.count[t]) std::printf("  type %u: game %.0f us, native %.0f us per picture (Mac)\n", t, us[0][t] / a.count[t], us[1][t] / a.count[t]);
    const u32 pics = 2u * (a.count[1] + a.count[2] + a.count[3]);
    if (s_firstSlices != pics) { std::printf("FAIL: %u pictures counted, %u decoded\n", s_firstSlices, pics); return 1; }
    if (!s_native || !a.count[3]) { std::printf("FAIL: nothing tested\n"); return 1; }
}
