#pragma once
// Host side shared by the Mac draw tests (Waves 73-74): guest memory, a FIFO that is either the fast
// buffer or the slow byte path, paired-single loads/stores, DOL image, random numbers.
#define SA2B_GAME_DLL 1
#define SA2B_VITA_BUILD 1
#define SA2B_VITA_REL 1
#include "runtime/vita_abi.h"
#include "vita/vita_w50_kernels.h"

#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <random>
#include <vector>

namespace rt {
u8* g_mem;
volatile u32 g_irqPending = 0;
bool g_traceOn = false;
u32 g_relBase[256][32];
u32 g_profCurFn;
u8* g_gxFastCur;
u8* g_gxFastEnd;
const VitaHostApi* g_vita;

static std::vector<u8> s_fifo(1 << 20);
static bool s_slowFifo = false;  // no fast buffer: bytes go through gxWrite / gxWriteRawBytes
static u8* s_slowCur;

void gxWrite(u32 v, int size) {
    u8*& p = s_slowFifo ? s_slowCur : g_gxFastCur;
    for (int i = size - 1; i >= 0; i--) *p++ = u8(v >> (8 * i));
}
u8* gxReserveFast(size_t) {
    if (!s_slowFifo) std::abort();  // the test buffer never runs out
    return nullptr;
}
void gxWriteRawBytes(const u8* s, size_t n) {
    u8*& p = s_slowFifo ? s_slowCur : g_gxFastCur;
    std::memcpy(p, s, n);
    p += n;
}
u32 mmio_rd(u32, int) { std::abort(); }
void mmio_wr(u32, u32, int) { std::abort(); }
void service_irq(Ctx&) {}

inline u32 loadBe32(const u8* p) { u32 v; std::memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline void storeBe32(u8* p, u32 v) { v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }
inline u16 loadBe16(const u8* p) { u16 v; std::memcpy(&v, p, 2); return __builtin_bswap16(v); }
inline void storeBe16(u8* p, u16 v) { v = __builtin_bswap16(v); std::memcpy(p, &v, 2); }
inline float loadF32(const u8* p) { return __builtin_bit_cast(float, loadBe32(p)); }

static u32 hashBytes(const u8* p, size_t n) {
    u32 h = 2166136261u;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 16777619u;
    return h;
}
#ifndef DRAW_TEST_OWN_PSQ
// As src/runtime/cpu.cpp, for the two formats this code uses: floats, and u8 with scale 8 (colours).
void Ctx::psqLoad(int d, u32 ea, bool w, int i) {
    const u32 t = (gqr[i] >> 16) & 7u;
    if (t == 4u) {
        f[d] = double(float(rd8_m(g_mem, ea)) * (1.f / 256.f));
        ps1[d] = w ? 1.0f : float(rd8_m(g_mem, ea + 1)) * (1.f / 256.f);
        return;
    }
    if (t) std::abort();
    f[d] = double(rdf32f_m(g_mem, ea));
    ps1[d] = w ? 1.0f : rdf32f_m(g_mem, ea + 4);
}
void Ctx::psqStore(int s, u32 ea, bool w, int i) {
    const u32 t = gqr[i] & 7u;
    if (t == 4u) {
        auto q = [](float v) { v *= 256.f; return u32(s32(v < 0.f ? 0.f : (v > 255.f ? 255.f : v))); };
        wr8_m(g_mem, ea, q(float(f[s])));
        if (!w) wr8_m(g_mem, ea + 1, q(ps1[s]));
        return;
    }
    if (t) std::abort();
    wrf32f_m(g_mem, ea, float(f[s]));
    if (!w) wrf32f_m(g_mem, ea + 4, float(ps1[s]));
}
#endif
}  // namespace rt

using namespace rt;

static std::mt19937 rng(73);
static u32 urand() { return rng(); }
static bool chance(u32 n) { return urand() % n == 0u; }
static float frand(float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); }
static void S32(u32 a, u32 v) { wr32_m(g_mem, a, v); }
static void S16(u32 a, u32 v) { wr16_m(g_mem, a, v); }
static void SF(u32 a, float v) { wrf32f_m(g_mem, a, v); }

constexpr u32 kR2 = 0x803B6520u, kR13 = 0x803B52C0u;

static void loadDol(u8* mem) {
    FILE* f = std::fopen("orig/main.dol", "rb");
    if (!f) { std::perror("main.dol"); std::exit(1); }
    std::vector<u8> d(8 << 20);
    (void)std::fread(d.data(), 1, d.size(), f);
    std::fclose(f);
    auto be = [&](u32 o) { return loadBe32(d.data() + o); };
    for (int i = 0; i < 18; i++) {
        const u32 off = be(4 * i), addr = be(72 + 4 * i), size = be(144 + 4 * i);
        if (addr && size) std::memcpy(mem + (addr & 0x01FFFFFFu), d.data() + off, size);
    }
}
