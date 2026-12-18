// Wave 75 self-test on the Mac: the light_loops paths against the loops they replace, taken as they are
// in src/vita/vita_hle_fast.cpp (run_loops.sh cuts the functions out), switch off against switch on.
#include "draw_test_host.h"
#include <algorithm>
#include <arm_neon.h>

namespace rt {
bool g_vitaLightLoops = false;
bool g_perfLoopAb = false;
enum { PERF_LOOP_COLLISIONS = 0, PERF_LOOP_LOGIC };
struct PerfLoopTimer { explicit PerfLoopTimer(u32) {} };

inline void storeF32(u8* p, float v) { storeBe32(p, __builtin_bit_cast(u32, v)); }
#include "vita/vita_w75_kernels.h"

// What the loops call, written down in order.
static std::vector<u32> s_calls;
static void note(std::initializer_list<u32> v) { s_calls.insert(s_calls.end(), v); }
static void colPairHitNative(Ctx&, u32 oa, u32 ob, u32 ta, u32 tb, u32 ca, u32 cb, float d2, bool in) {
    note({1u, oa, ob, ta, tb, ca, cb, __builtin_bit_cast(u32, d2), u32(in)});
}
static GuestFn originalOf(const char*) { return [](Ctx&) { note({2u}); }; }
static void callOrigKeepProf(GuestFn f, Ctx& c) { f(c); }
static void fnDisp(Ctx& c) { note({3u, c.r[3], c.lr}); }
static void fnChild(Ctx& c) { note({4u, c.r[3]}); }
static GuestFn dispatchLookup(u32) { return fnChild; }
static void callDirectKeepProf(GuestFn f, Ctx& c) { f(c); }
#define HLE(name) static void name(Ctx& c)
#define call(x) lr = (x), fnDisp(c)
#include "loops.inc"
#undef call
}  // namespace rt
using namespace rt;

static u32 rnd(u32 n) { return u32(rng() % n); }
static float rndStep(float a, float b) { return a + (b - a) * float(rng() % 100001) / 100000.f; }

int main(int argc, char** argv) {
    const u32 runs = argc > 1 ? u32(std::atoi(argv[1])) : 20000u;
    rng.seed(75);
    constexpr size_t kMem = 0x02800000;
    g_mem = static_cast<u8*>(std::calloc(1, kMem));
    std::vector<u8> before(0x01800000), off(0x01800000);
    const u32 kObj = 0x80900000u, kTw = 0x80A00000u, kCol = 0x80B00000u, kArr = 0x80C00000u;
    const u32 r13 = kR13;
    const u32 kColBase = 0x801DE600u;
    static const u32 listOff[10] = {0x0, 0x40, 0x240, 0x640, 0x840, 0xA40, 0xC40, 0x1040, 0x49B0, 0x4BB0};
    static const u32 listCap[10] = {16, 128, 256, 128, 128, 128, 256, 16, 128, 128};
    static const u32 cntOff[10] = {0xFFFF84E0, 0xFFFF84E2, 0xFFFF84E4, 0xFFFF84E6, 0xFFFF84E8,
                                   0xFFFF84EA, 0xFFFF84EC, 0xFFFF84EE, 0xFFFF8500, 0xFFFF8502};
    u64 bad = 0, calls = 0, hits = 0, sorted = 0;
    for (u32 run = 0; run < runs; run++) {
        const u32 what = run % 3u;
        const u32 nObj = 1u + rnd(300u);
        const float spread = rnd(4u) == 0u ? 60.f : rnd(2u) ? 400.f : 3000.f;
        for (u32 i = 0; i < nObj; i++) {
            const u32 o = kObj + i * 0x60u, t = kTw + i * 0x40u, k = kCol + i * 0xC0u;
            for (u32 b = 0; b < 0x60u; b += 4u) wr32_m(g_mem, o + b, rng());
            for (u32 b = 0; b < 0x40u; b += 4u) wr32_m(g_mem, t + b, rng());
            for (u32 b = 0; b < 0xC0u; b += 4u) wr32_m(g_mem, k + b, rng());
            wr32_m(g_mem, o + 0x0u, kObj + ((i + 1u) % nObj) * 0x60u);
            wr32_m(g_mem, o + 0x34u, (what == 1u && rnd(8u) == 0u) ? 0u : t);
            wr32_m(g_mem, o + 0x20u, rnd(5u) ? 0x80070000u + rnd(256u) * 4u : 0u);
            wr32_m(g_mem, o + 0xCu, rnd(4u) ? 0u : 1u);
            wr32_m(g_mem, t + 0x2Cu, k);
            for (u32 a = 0; a < 3u; a++) {
                // Coarse steps: equal distances and equal depths must come up too.
                const float v = rnd(3u) ? rndStep(-spread, spread) : float(s32(rnd(9u)) - 4) * 25.f;
                storeF32(hostp(t + 0x14u + 4u * a), rnd(400u) ? v : __builtin_nanf(""));
            }
            storeF32(hostp(k + 8u), rnd(5u) ? rndStep(1.f, 40.f) : 0.f);
            wr16_m(g_mem, k, rnd(6u) ? 1u + rnd(5u) : 0u);
            if (run % 2u) wr16_m(g_mem, k + 4u, rnd(40u) ? 0x0005u : 0x0045u);  // homing targets are rare
            wr16_m(g_mem, k + 6u, rnd(5u));  // collision spheres of the block
            wr32_m(g_mem, k + 0xCu, kArr + i * 0x100u);
            for (u32 b = 0; b < 0x100u; b += 4u) wr32_m(g_mem, kArr + i * 0x100u + b, rng());
        }
        Ctx c0{};
        c0.r[13] = r13;
        c0.r[1] = 0x80700000u;
        c0.r[3] = what == 2u ? kObj + rnd(nObj) * 0x60u : rnd(8u);
        wr32_m(g_mem, 0x801FCEB8u + c0.r[3] * 4u, kObj);
        // Matrix stack (its pointer is reached both through r13 and by address).
        const u32 mtx = 0x80680000u;
        wr32_mem(g_mem, r13 + 0xFFFF8E04u, mtx);
        wr32_mem(g_mem, r13 + 0xFFFF8E00u, mtx - 0x300u);
        for (u32 i = 0; i < 12u; i++) storeF32(hostp(mtx + 4u * i), rndStep(-2.f, 2.f));
        for (u32 l = 0; l < 10u; l++) {
            u32 n = rnd(4u) == 0u ? 0u : rnd(std::min(listCap[l], 70u) + 1u);
            if (rnd(200u) == 0u) n = 257u;  // too many: the game's own function
            wr16_mem(g_mem, r13 + cntOff[l], n);
            for (u32 i = 0; i < std::min(n, listCap[l]); i++) wr32_m(g_mem, kColBase + listOff[l] + 4u * i, kObj + rnd(nObj) * 0x60u);
        }
        if (what != 1u) {
            for (u32 i = 0; i < nObj; i++) wr32_m(g_mem, kObj + i * 0x60u + 0x34u, kTw + i * 0x40u);
        }
        std::memcpy(before.data(), g_mem, before.size() > 0xD00000 ? 0xD00000 : before.size());
        std::vector<u32> callsOff;
        Ctx cOff{};
        for (int side = 0; side < 2; side++) {
            g_vitaLightLoops = side != 0;
            if (side) std::memcpy(g_mem, before.data(), 0xD00000);
            Ctx c = c0;
            s_calls.clear();
            if (what == 0u) sa2bColRunAll(c);
            else if (what == 1u) sa2bDisplaySortedObjects(c);
            else sa2bResetCollisionInfo(c);
            if (!side) {
                callsOff = s_calls;
                cOff = c;
                std::memcpy(off.data(), g_mem, 0xD00000);
            } else {
                const bool same = callsOff == s_calls && !std::memcmp(off.data(), g_mem, 0xD00000) &&
                                  !std::memcmp(cOff.r, c.r, sizeof(c.r)) && cOff.lr == c.lr;
                if (!same && bad++ < 5u) {
                    std::printf("run %u (%s): calls %zu / %zu\n", run,
                                what == 0u ? "collisions" : what == 1u ? "sorted list" : "reset", callsOff.size(), s_calls.size());
                }
                calls += s_calls.size();
                if (what == 0u) hits += s_calls.size() / 9u;
                if (what == 1u) sorted += s_calls.size();
            }
        }
    }
    std::printf("%u runs: %llu mismatches (%llu collision pairs, %llu words of sorted display calls)\n", runs,
                (unsigned long long)bad, (unsigned long long)hits, (unsigned long long)sorted);
    return bad != 0;
}
