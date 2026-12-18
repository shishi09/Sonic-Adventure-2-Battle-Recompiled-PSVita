// Mac self-test for src/vita/vita_audio_kernels.h: the translated bodies of 0x8013C6A4 (envelope),
// 0x8013C9F8 (volume), 0x8013C988 (pitch) and their callees 0x8013D890 / 0x800F9F3C / 0x8010AF3C,
// compiled as-is with a mock Ctx, against the native kernels, on random voices.
//
// Build and run from the worktree root (main.dol and build/gen_vita come from the main checkout):
//   python3 tools/vita/tests/extract_gen.py <repo>/build/gen_vita build/audio_test/gen.inc \
//       f_8013C6A4 f_8013C9F8 f_8013C988 f_8013D890 f_800F9F3C f_8010AF3C_orig
//   clang++ -std=gnu++20 -O2 -ffp-contract=off -Isrc -Ibuild/audio_test \
//       tools/vita/tests/test_audio_voice.cpp -o build/audio_test/t && build/audio_test/t <repo>/orig/main.dol
// -ffp-contract=off matters: clang would fuse a*b+c into FMA on AArch64, the Cortex-A9 cannot.
#define SA2B_GAME_DLL 1
#define SA2B_VITA_BUILD 1
#define SA2B_VITA_REL 1
#include "runtime/vita_abi.h"
#include "vita/vita_audio_kernels.h"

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
void gxWrite(u32, int) { std::abort(); }
u32 mmio_rd(u32, int) { std::abort(); }
void mmio_wr(u32, u32, int) { std::abort(); }
void service_irq(Ctx&) {}
void Ctx::call(u32) { std::abort(); }
void Ctx::psqLoad(int, u32, bool, int) { std::abort(); }
void Ctx::psqStore(int, u32, bool, int) { std::abort(); }

// ---- production HLEs of the callees (copied from vita_hle_fast.cpp / hle_os.cpp) ----
static audk::TableCache s_refTable;  // same logic as HLE(sa2bAudioTableLookup)
void f_8013B7E0(Ctx& c) {
    const float r = s_refTable.lookup(g_mem, c.r[2], c.f[1]);
    c.f[1] = double(r);
    c.ps1[1] = r;
}
void f_800F9A94(Ctx& c) { audk::setVoiceMix(g_mem, c.r[13], c.r[3], c.r[4]); }  // AXSetVoiceMix HLE
constexpr u32 kEE = 0x8000u;
void f_800E78AC(Ctx& c) {  // OSDisableInterrupts
    const u32 old = (c.msr & kEE) ? 1 : 0;
    c.msr &= ~kEE;
    c.r[3] = old;
}
void f_800E78D4(Ctx& c) {  // OSRestoreInterrupts
    const u32 old = (c.msr & kEE) ? 1 : 0;
    if (c.r[3]) c.msr |= kEE;
    else c.msr &= ~kEE;
    c.r[3] = old;
    if (c.msr & kEE) c.poll();
}
void f_8010AF3C_orig(Ctx& c);
void f_8010AF3C(Ctx& c) { f_8010AF3C_orig(c); }
void f_8013C6A4(Ctx& c); void f_8013C9F8(Ctx& c); void f_8013C988(Ctx& c);
void f_8013D890(Ctx& c); void f_800F9F3C(Ctx& c);
#include "gen.inc"
}  // namespace rt

using namespace rt;

static std::mt19937 rng(0xA0D10u);
static u32 urand() { return rng(); }
static float frand(float a, float b) { return std::uniform_real_distribution<float>(a, b)(rng); }

constexpr u32 kR2 = 0x803B6520u, kR13 = 0x803B52C0u;
constexpr u32 kStackTop = 0x81700000u;
constexpr u32 kV = 0x81000000u, kS = 0x81001000u, kTr = 0x81002000u, kVpb = 0x81003000u, kDrv = 0x81100000u;

static void st32(u8* m, u32 a, u32 v) { wr32_mem(m, a, v); }
static void stf(u8* m, u32 a, float v) { wr32_mem(m, a, bits32(v)); }

static void loadDol(u8* mem, const char* path) {
    FILE* f = std::fopen(path, "rb");
    if (!f) { std::perror(path); std::exit(1); }
    std::vector<u8> d(8 << 20);
    const size_t n = std::fread(d.data(), 1, d.size(), f);
    std::fclose(f);
    (void)n;
    auto ld = [&](u32 o) { u32 v; std::memcpy(&v, d.data() + o, 4); return __builtin_bswap32(v); };
    for (int i = 0; i < 18; i++) {
        const u32 off = ld(4 * i), addr = ld(72 + 4 * i), size = ld(144 + 4 * i);
        if (addr && size) std::memcpy(mem + (addr & kHostMemMask), d.data() + off, size);
    }
}

// A float that is usually in range, sometimes an edge value.
static float edgy(float lo, float hi) {
    switch (urand() % 40u) {
    case 0: return 0.f;
    case 1: return -0.f;
    case 2: return lo;
    case 3: return hi;
    case 4: return NAN;
    case 5: return INFINITY;
    case 6: return frand(hi, hi * 4.f + 1.f);
    default: return frand(lo, hi);
    }
}

static void buildVoice(u8* m) {
    const u32 chIdx = urand() % 16u;
    st32(m, kV + 0x0u, urand() % 4u);
    st32(m, kV + 0xD8u, u32(s32(urand() % 9u) - 1));
    for (u32 o : {0xA8u, 0xACu, 0xB0u, 0xC4u, 0xC8u, 0xCCu, 0xD0u, 0xD4u}) stf(m, kV + o, edgy(-0.2f, 1.2f));
    if (urand() % 3u == 0u) stf(m, kV + 0xB0u, rd32_mem(m, kV + 0xC4u) ? flt(rd32_mem(m, kV + 0xC4u)) : 0.f);
    st32(m, kV + 0x108u, kTr);
    m[(kTr + 2u) & kHostMemMask] = u8(chIdx);
    const u32 ch = kS + chIdx * 0x44u;
    st32(m, ch + 0xB4u, urand() % 140u);
    st32(m, ch + 0xB8u, urand() % 140u);
    st32(m, ch + 0xBCu, urand() % 140u);
    st32(m, ch + 0xCCu, u32(s32(urand() % 100000u) - 50000));
    st32(m, kV + 0x100u, urand() % 140u);
    st32(m, kV + 0x28u, urand() % 300u);
    st32(m, kV + 0x20u, u32(s32(urand() % 30u) - 5));
    st32(m, kV + 0xE0u, u32(s32(urand() % 30u) - 5));
    st32(m, kV + 0x24u, urand() % 140u);
    st32(m, kV + 0xDCu, urand() % 3u);
    st32(m, kV + 0x18u, urand() % 3u);
    st32(m, kV + 0x1Cu, urand() % 3u);
    stf(m, kV + 0x10u, edgy(0.f, 1.f));
    stf(m, kV + 0x14u, edgy(0.5f, 2.f));
    st32(m, kV + 0x34u, kVpb);
    st32(m, kS + 0x0u, urand() % 8u == 0u ? 0u : 1u);
    stf(m, kS + 0x8u, edgy(0.f, 2.f));
    stf(m, kS + 0x24u, edgy(0.5f, 2.f));
    stf(m, kS + 0x3Cu, edgy(-0.5f, 1.f));
    for (u32 o = 0; o < 0x200u; o += 4u) st32(m, kVpb + o, urand());
    st32(m, kR13 + 0xFFFF90E4u, kDrv);
    st32(m, kR13 + 0xFFFF8C44u, urand() % 2u ? 4u : urand() % 8u);
    stf(m, kDrv + 0x2Cu, edgy(-0.5f, 0.5f));
    m[(kDrv + 0x10000u - 0x406u) & kHostMemMask] = u8(urand() % 3u == 0u ? 1u : 0u);
    m[(kDrv + 0x10000u + 0x383Cu) & kHostMemMask] = u8(urand() % 3u == 0u ? 1u : 0u);
    stf(m, kDrv + 0x10000u + 0x3840u, edgy(0.f, 1.f));
}

static u32 refRun(u32 pitch, float mul, u32 msr) {
    Ctx c{};
    c.r[1] = kStackTop;
    c.r[2] = kR2;
    c.r[13] = kR13;
    c.msr = msr;
    c.lr = 0x80000000u;
    c.r[3] = kV;
    f_8013C6A4(c);
    c.r[3] = kV;
    c.r[4] = kS;
    f_8013C9F8(c);
    c.r[3] = kV;
    c.r[4] = pitch;
    c.f[1] = double(mul);
    f_8013C988(c);
    if (c.r[1] != kStackTop) { std::printf("stack not restored\n"); std::exit(1); }
    return c.msr;
}

static u32 natRun(u32 pitch, float mul, u32 msr) {
    static audk::TableCache tc;
    Ctx c{};
    c.msr = msr;
    u8* m = g_mem;
    audk::voiceEnv(m, kV, kR2);
    audk::voiceVolume(m, kV, kS, kR2, kR13, tc);
    audk::voicePitch(c, m, kV, pitch, mul, kR2);
    return c.msr;
}

int main(int argc, char** argv) {
    const char* dol = argc > 1 ? argv[1] : "orig/main.dol";
    const int iters = argc > 2 ? std::atoi(argv[2]) : 200000;
    std::vector<u8> base(kHostMemSize), a, b;
    loadDol(base.data(), dol);

    // 1. pitchRatio alone over the whole pitch range (incl. INT_MIN), bit for bit.
    int badPow = 0;
    for (int i = 0; i < 400000; i++) {
        u32 x;
        switch (i % 8) {
        case 0: x = urand(); break;
        case 1: x = u32(s32(urand() % 2000000u) - 1000000); break;
        case 2: x = u32(i / 8) * 64u; break;
        case 3: x = 0x80000000u + u32(i % 7); break;
        default: x = u32(s32(urand() % 200000u) - 100000); break;
        }
        g_mem = base.data();
        Ctx c{};
        c.r[2] = kR2;
        c.r[3] = x;
        f_8013D890(c);
        const double n = audk::pitchRatio(base.data(), x, kR2);
        if (bits64(n) != bits64(c.f[1])) {
            if (badPow < 5) std::printf("POW MISMATCH x=%08X ref=%a nat=%a\n", x, c.f[1], n);
            badPow++;
        }
    }
    std::printf("pitchRatio: 400000 values, %d mismatches\n", badPow);

    // 2. full voice update: memory after env + volume + pitch. Each voice only touches these
    // windows; the whole 32 MiB is compared every 4096 voices as well.
    struct Win { u32 a, n; };
    const Win wins[] = {{kV, 0x1000u}, {kS, 0x1000u}, {kTr, 0x10u}, {kVpb, 0x400u}, {kDrv, 0x40u},
                        {kDrv + 0xFBF0u, 0x10u}, {kDrv + 0x13830u, 0x20u}, {0x803AD000u, 0x2000u}};
    a = base;
    b = base;
    int bad = 0, active = 0;
    for (int it = 0; it < iters; it++) {
        g_mem = base.data();
        buildVoice(base.data());
        const u32 pitch = (it % 4 == 0) ? u32(s32(urand() % 200000u) - 100000) : rd32_mem(base.data(), kS + (base[(kTr + 2u) & kHostMemMask] * 0x44u) + 0xCCu);
        const float mul = flt(rd32_mem(base.data(), kS + 0x24u));
        const u32 msr = (it & 1) ? kEE : 0u;
        if ((rd32_mem(base.data(), kV) & 1u) == 0u && rd32_mem(base.data(), kS) != 0u) active++;
        for (const Win& w : wins) {
            std::memcpy(a.data() + (w.a & kHostMemMask), base.data() + (w.a & kHostMemMask), w.n);
            std::memcpy(b.data() + (w.a & kHostMemMask), base.data() + (w.a & kHostMemMask), w.n);
        }
        g_mem = a.data();
        const u32 msrA = refRun(pitch, mul, msr);
        g_mem = b.data();
        const u32 msrB = natRun(pitch, mul, msr);
        bool ok = msrA == msrB;
        size_t diff = 0;
        auto cmp = [&](size_t lo, size_t hi) {
            const size_t stLo = (kStackTop - 0x400u) & kHostMemMask, stHi = (kStackTop + 8u) & kHostMemMask;
            for (size_t i = lo; ok && i < hi; i++) {
                if (i >= stLo && i < stHi) continue;
                if (a[i] != b[i]) { ok = false; diff = i; }
            }
        };
        if ((it & 4095) == 4095) cmp(0, kHostMemSize);
        else for (const Win& w : wins) cmp(w.a & kHostMemMask, (w.a & kHostMemMask) + w.n);
        if (!ok) {
            if (bad < 10)
                std::printf("MISMATCH it=%d diff@%08zX (V+%zX) ref=%02X nat=%02X state=%d msr %X/%X\n", it,
                            diff | 0x80000000u, (diff | 0x80000000u) - kV, a[diff], b[diff],
                            s32(rd32_mem(base.data(), kV + 0xD8u)), msrA, msrB);
            bad++;
        }
    }
    std::printf("voice update: %d voices (%d with the envelope running), %d mismatches\n", iters, active, bad);
    return (bad || badPow) ? 1 : 0;
}
