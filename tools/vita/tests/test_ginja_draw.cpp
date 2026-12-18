// Wave 74 Mac self-test: the game's translated Ginja model draw (80121BDC and everything under it, GX
// library included) against w74::drawObject. Both runs start from the same memory; the FIFO bytes,
// every guest byte outside the dead stack, and the saved registers must match.
// Run tools/vita/tests/run_ginja_draw.sh (needs orig/main.dol and build/gen_vita).
#include "draw_test_host.h"
#include <arm_neon.h>

namespace rt {
static u32 s_lists, s_cbs, s_originals, s_rare[4];

// Logged by both runs in place of GXCallDisplayList (unchanged by this wave).
static void displayListLog(Ctx& c, u32 addr, u32 size) {
    s_lists++;
    u8* const gx = hostp(rd32_mem(g_mem, c.r[13] - 0x7C80u));
    gxWrite(0x40u, 1);
    gxWrite(addr, 4);
    gxWrite(size, 4);
    gxWrite(hashBytes(gx, 0x500), 4);                        // GXData as the display list finds it
    gxWrite(hashBytes(hostp(c.r[13] - 0x7300u), 0x400), 4);  // engine globals
    storeBe32(gx + 0x4F0u, 0u);  // what the real call leaves behind
    if (loadBe32(gx) == 0u) storeBe16(gx + 2u, 1u);
}
void f_80105494(Ctx& c) { displayListLog(c, c.r[3], c.r[4]); }

// The Vita's PSMTXInverse and PSMTXConcat hooks (vita_hle_fast.cpp), scalar: that is the path the
// native code replaces. The game's own ones use an estimate refined once.
void f_800ED484(Ctx& c) {
    float s[3][4], o[3][4];
    for (int i = 0; i < 12; i++) s[i / 4][i % 4] = loadF32(hostp(c.r[3]) + 4 * i);
    const float c00 = s[1][1] * s[2][2] - s[2][1] * s[1][2];
    const float c01 = s[2][1] * s[0][2] - s[0][1] * s[2][2];
    const float c02 = s[0][1] * s[1][2] - s[1][1] * s[0][2];
    const float det = s[0][0] * c00 + s[1][0] * c01 + s[2][0] * c02;
    if (det == 0.f) { c.r[3] = 0u; return; }
    const float k = 1.f / det;
    o[0][0] = c00 * k; o[0][1] = c01 * k; o[0][2] = c02 * k;
    o[1][0] = (s[2][0] * s[1][2] - s[1][0] * s[2][2]) * k;
    o[1][1] = (s[0][0] * s[2][2] - s[2][0] * s[0][2]) * k;
    o[1][2] = (s[1][0] * s[0][2] - s[0][0] * s[1][2]) * k;
    o[2][0] = (s[1][0] * s[2][1] - s[2][0] * s[1][1]) * k;
    o[2][1] = (s[2][0] * s[0][1] - s[0][0] * s[2][1]) * k;
    o[2][2] = (s[0][0] * s[1][1] - s[1][0] * s[0][1]) * k;
    for (int r = 0; r < 3; r++) o[r][3] = -(o[r][0] * s[0][3] + o[r][1] * s[1][3] + o[r][2] * s[2][3]);
    for (int i = 0; i < 12; i++) wrf32f_m(g_mem, c.r[4] + 4u * i, o[i / 4][i % 4]);
    c.r[3] = 1u;
}
void f_800ED368(Ctx& c) {
    float a[12], b[12], o[12];
    for (int i = 0; i < 12; i++) a[i] = loadF32(hostp(c.r[3]) + 4 * i), b[i] = loadF32(hostp(c.r[4]) + 4 * i);
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 4; k++)
            o[r * 4 + k] = ((b[k] * a[r * 4] + b[4 + k] * a[r * 4 + 1]) + b[8 + k] * a[r * 4 + 2]) + (k == 3 ? 1.f : 0.f) * a[r * 4 + 3];
    for (int i = 0; i < 12; i++) wrf32f_m(g_mem, c.r[5] + 4u * i, o[i]);
}

#include "gen.inc"

constexpr u32 kFakeCb = 0x80001100u, kFakeTlutCb = 0x80001200u, kFakeRegionCb = 0x80001300u;
void Ctx::call(u32 a) {
    switch (a) {
    case 0x800FF010u: f_800FF010(*this); return;
    case 0x8012232Cu: f_8012232C(*this); return;
    case 0x80121D24u: f_80121D24(*this); return;
    case 0x80121E78u: f_80121E78(*this); return;
    case 0x801222E8u: f_801222E8(*this); return;
    case 0x8012213Cu: f_8012213C(*this); return;
    case 0x80122268u: f_80122268(*this); return;
    case 0x801222A8u: f_801222A8(*this); return;
    case 0x801223A8u: f_801223A8(*this); return;
    case 0x801223E8u: f_801223E8(*this); return;
    case 0x801224E0u: f_801224E0(*this); return;
    case kFakeCb: s_cbs++; gxWrite(0xEAu, 1); gxWrite(r[3], 4); return;
    case kFakeTlutCb: s_cbs++; gxWrite(0xE9u, 1); gxWrite(r[3], 4); r[3] = 0x81300100u; return;
    case kFakeRegionCb: s_cbs++; gxWrite(0xEBu, 1); gxWrite(r[3], 4); gxWrite(r[4], 4); r[3] = 0x81300000u + (r[4] & 7u) * 16u; return;
    }
    std::printf("unexpected call %08X, from %08X\n", a, lr);
    std::abort();
}

#include "vita/vita_w73_kernels.h"
#include "vita/vita_w74_kernels.h"

struct TestOps {
    static void guest(Ctx& c, u32 addr) { c.call(addr); }
    static void prof(u32) {}
    static bool clip(u32 model) {
        float m[12];
        const u8* mp = hostp(rd32_mem(g_mem, 0x803AE0C4u));
        for (int i = 0; i < 12; i++) m[i] = loadF32(mp + 4 * i);
        return w50::modelClip(m, hostp(model), hostp(0x803578C0u), hostp(0x803578E8u)) != 0u;
    }
    static void original(Ctx& c) { s_originals++; f_80121BDC_orig(c); }
    static void displayList(Ctx& c, u32 addr, u32 size) { displayListLog(c, addr, size); }
    static void setArray(Ctx& c) { s_rare[0]++; f_8010113C(c); }
    static void vtxAttrFmt(Ctx& c) { s_rare[1]++; f_80100D44(c); }
    static void texGen(Ctx& c) { s_rare[2]++; f_801011D8(c); }
    static void setTexture(Ctx& c) { s_rare[3]++; f_8011C03C(c); }
};
}  // namespace rt

constexpr u32 kSp = 0x81700000u, kDeadStack = 0x4000u;
constexpr u32 kGxd = 0x81200000u, kModel = 0x81000000u, kArrays = 0x81000100u, kMeshes = 0x81000400u;
constexpr u32 kPar = 0x81001000u, kCol = 0x81010000u, kTex = 0x81020000u, kMstack = 0x81600000u;
constexpr u32 kMem = 0x01800000u;

static u32 s_types[16], s_singular, s_trans;

static u32 param(u32 a, u32 type) {
    u32 v = 0;
    switch (type) {
    case 0: {
        static const u32 kA[8] = {1, 2, 3, 5, 5, 5, 4, 6};
        const u32 at = chance(20) ? 1u + urand() % 12u : kA[urand() % 8u];
        v = (at << 16) | ((urand() % 9u) << 12) | ((urand() % 11u) << 8) | (urand() % 32u);
        break;
    }
    case 1: v = urand() & 0xFFFFu; break;
    case 2: v = (urand() & 0xF1CF0u) | (chance(12) ? 0u : 1u + (chance(6) ? 1u : 0u)) | ((urand() & 1u) << 9);
            if (chance(2)) v = 0x10B11u; break;
    case 4: v = urand() & 0xFF0Fu; break;
    case 8: v = (urand() % 8u) | (urand() & 0xFE000u); break;
    case 9: v = ((chance(8) ? urand() % 16u : 0u) << 12) | ((urand() % 9u) << 8) | ((urand() % 9u) << 4) | (urand() % 9u); break;
    case 10: v = ((chance(8) ? urand() % 8u : 0u) << 16) | ((chance(8) ? urand() % 11u : urand() % 2u) << 12) |
                 ((chance(8) ? urand() % 21u : urand() % 12u) << 4) | (urand() % 11u); break;
    default: v = urand(); break;
    }
    static u32 s_last[16];
    if (chance(4)) v = s_last[type];  // unchanged: must be skipped
    s_last[type] = v;
    S32(a, (type << 24) | (chance(8) ? urand() & 0xFFFFFFu : 0u));
    S32(a + 4u, v);
    s_types[type]++;
    return a + 8u;
}

static void buildScene() {
    for (u32 o = 0; o < 0x500u; o += 4u) S32(kGxd + o, urand());
    S32(kR13 - 0x7C80u, kGxd);
    if (chance(2)) S32(kGxd, 0u);
    S32(kGxd + 0x410u, chance(12) ? kFakeRegionCb : 0x800FF010u);
    S32(kGxd + 0x414u, kFakeTlutCb);
    for (u32 o = 0; o < 0x200u; o += 4u) S32(0x81300000u + o, urand());
    for (u32 o = 0; o < 56u; o++) g_mem[(kR13 - 0x7C68u + o) & 0x01FFFFFFu] = u8(0x80u + o);
    for (u32 o = 0; o < 0xA0u; o += 4u) S32(0x80357F90u + o, urand());
    for (u32 o = 0; o < 0x80u; o += 4u) S32(0x80358148u + o, urand());
    for (u32 o = 0x70u; o < 0x80u; o++) g_mem[0x00358148u + o] = u8(urand() % 4u);  // stage / coord offsets of the callback mode
    S32(kR13 - 0x7BA8u, urand() % 3u);
    S32(kR13 - 0x7BA4u, urand() % 3u);
    u32 ctrl = urand() & 0x00100600u;
    if (chance(2)) ctrl |= 0x100u;
    if (chance(6)) ctrl |= 0x10u;
    if (chance(6)) ctrl |= 0x20u;
    if (chance(15)) ctrl |= 0x80000u;
    S32(kR13 - 0x71D8u, ctrl);
    for (u32 o : {0x7140u, 0x7138u, 0x713Cu, 0x7134u, 0x7130u, 0x712Cu, 0x7128u, 0x7124u, 0x7120u})
        S32(kR13 - o, chance(2) ? kFakeCb : 0u);
    S32(kR13 - 0x71D0u, urand() & 0xFFu);
    S32(kR13 - 0x711Cu, urand());
    S32(kR13 - 0x7118u, urand());
    S32(kR13 - 0x7114u, 1u + urand() % 3u);
    S32(kR13 - 0x7174u, chance(8) ? 0u : kTex + 0x404u);
    S32(kR13 - 0x716Cu, urand() % 3u);
    g_mem[(kR13 - 0x7117u) & 0x01FFFFFFu] = chance(6) ? 1u : u8(urand() % 3u == 0u ? 0xFFu : 0u);
    for (u32 i = 0; i < 4u; i++) SF(0x803578B0u + 4u * i, frand(-0.5f, 1.5f));
    const u32 cur = kMstack + 0x30u * (urand() % 4u);
    S32(kR13 - 0x71FCu, cur);
    for (u32 i = 0; i < 12u; i++) SF(cur + 4u * i, chance(8) ? 0.f : frand(-2.f, 2.f));
    if (chance(40)) {  // no inverse
        s_singular++;
        for (u32 i = 0; i < 4u; i++) SF(cur + 16u + 4u * i, 0.f);
    }
    SF(0x803578C0u, 400.f); SF(0x803578C4u, 1.f);
    SF(0x803578C8u, 160.f); SF(0x803578CCu, -160.f); SF(0x803578D0u, 120.f); SF(0x803578D4u, -120.f);
    SF(0x803578E8u, 200.f); SF(0x803578ECu, 200.f);
    S32(kR13 - 0x7228u, kTex);
    S32(kTex + 0x20u, kTex + 0x40u);
    S32(kTex + 0x40u, kTex + 0x80u);
    static const u32 kFmts[12] = {0, 1, 2, 3, 4, 5, 6, 14, 14, 14, 14, 5};
    for (u32 i = 0; i < 8u; i++) {
        const u32 ent = kTex + 0x200u + i * 0x20u, hd = kTex + 0x400u + i * 0x40u;
        const bool ci = chance(12);
        S32(kTex + 0x80u + i * 12u + 8u, ent);
        S32(ent + 8u, urand());
        S32(ent + 0xCu, hd);
        S32(hd + 4u + 0x0u, ci ? 8u + urand() % 3u : kFmts[urand() % 12u]);
        S32(hd + 4u + 0xCu, 1u << (urand() % 11u));
        S32(hd + 4u + 0x10u, 1u << (urand() % 11u));
        S32(hd + 4u + 0x18u, (urand() & 0xFFFF7FFFu) | (ci ? 0x8000u : 0u));
        S32(hd + 4u + 0x1Cu, 0x80000000u | (urand() & 0x017FFFE0u));
    }
    // model: vertex arrays
    u32 a = kArrays;
    const u32 na = urand() % 6u;
    for (u32 i = 0; i < na; i++) {
        const u32 type = chance(3) ? 3u : chance(30) ? 13u : 1u + urand() % 12u;
        S32(a, (type << 24) | ((urand() & 0xFFu) << 16) | (urand() % 200u));
        S32(a + 4u, (urand() & 0xFFFFFCFFu) | (chance(3) ? 0x100u | (urand() & 0x200u) : 0u));
        S32(a + 8u, type == 3u ? kCol + 0x400u * i : urand() | 0x80000000u);
        S32(a + 12u, urand());
        if (type == 3u)
            for (u32 k = 0; k < 64u; k++) S32(kCol + 0x400u * i + 4u * k, chance(40) ? urand() : urand() | 0xFFu);
        a += 16u;
    }
    S32(a, 0xFF000000u);
    S32(kModel + 0u, chance(8) ? 0u : kArrays);
    S32(kModel + 4u, urand());
    const u32 n0 = urand() % 5u, n1 = urand() % 4u;
    S32(kModel + 8u, kMeshes);
    S32(kModel + 12u, kMeshes + 16u * n0);
    S32(kModel + 16u, (n0 << 16) | n1);
    for (u32 i = 0; i < 3u; i++) SF(kModel + 0x14u + 4u * i, frand(-150.f, 150.f));
    SF(kModel + 0x20u, chance(6) ? 0.f : frand(1.f, 300.f));
    u32 q = kPar;
    for (u32 i = 0; i < n0 + n1; i++) {
        const u32 p0 = q;
        u32 np = 0;
        if (i == 0u && chance(2)) {  // the order of the real models
            for (u32 t : {0u, 0u, 0u, 1u, 0u, 4u, 2u, 5u, 8u, 9u, 10u}) q = param(q, t), np++;
        } else {
            np = urand() % 8u;
            static const u32 kT[10] = {0, 1, 2, 4, 5, 6, 7, 8, 9, 10};
            for (u32 k = 0; k < np; k++) q = param(q, kT[urand() % 10u]);
        }
        S32(kMeshes + 16u * i, p0);
        S32(kMeshes + 16u * i + 4u, chance(30) ? 0xFFFFFFFFu : np);
        S32(kMeshes + 16u * i + 8u, urand());
        S32(kMeshes + 16u * i + 12u, urand());
    }
    s_trans += n1;
}

int main(int argc, char** argv) {
    const int runs = argc > 1 ? std::atoi(argv[1]) : 50000;
    std::vector<u8> base(0x02010000u), ref(0x02010000u), mine(0x02010000u);
    loadDol(base.data());
    std::vector<u8> refFifo;
    int bad = 0, clipped = 0, slow = 0;
    size_t bytes = 0;
    for (int r = 0; r < runs && bad < 5; r++) {
        g_mem = base.data();
        buildScene();
        Ctx c0{};
        for (int i = 0; i < 32; i++) c0.r[i] = urand();
        for (int i = 0; i < 8; i++) c0.gqr[i] = 0u;
        c0.r[1] = kSp; c0.r[2] = kR2; c0.r[13] = kR13; c0.r[3] = kModel;
        c0.lr = 0x80024100u;
        s_slowFifo = chance(20);
        slow += s_slowFifo;
        static const u32 kRegions[][2] = {{0x001D0000u, 0x8000u}, {0x00350000u, 0x70000u}, {0x01000000u, 0x24000u}, {0x01200000u, 0x1000u},
                                          {0x01300000u, 0x1000u}, {0x01600000u, 0x1000u}, {0x016F8000u, 0x9000u}};
        if (r == 0) ref = base, mine = base;
        for (auto* mem : {&ref, &mine})
            for (auto& g : kRegions) std::memcpy(mem->data() + g[0], base.data() + g[0], g[1]);
        auto run = [&](std::vector<u8>& mem, bool native, Ctx& c) {
            g_mem = mem.data();
            s_slowCur = s_fifo.data();
            g_gxFastCur = s_slowFifo ? nullptr : s_fifo.data();
            g_gxFastEnd = s_slowFifo ? nullptr : s_fifo.data() + s_fifo.size();
            c = c0;
            if (native) w74::drawObject<TestOps>(c);
            else f_80121BDC_orig(c);
            return size_t((s_slowFifo ? s_slowCur : g_gxFastCur) - s_fifo.data());
        };
        Ctx a, b;
        const size_t na = run(ref, false, a);
        refFifo.assign(s_fifo.begin(), s_fifo.begin() + na);
        const size_t nb = run(mine, true, b);
        bytes += na;
        if (a.r[3] != 0u) clipped++;
        const char* why = nullptr;
        u32 where = 0;
        if (na != nb || std::memcmp(refFifo.data(), s_fifo.data(), na) != 0) {
            why = "fifo";
            while (where < na && where < nb && refFifo[where] == s_fifo[where]) where++;
        }
        for (int i : {1, 2, 13, 14, 15, 16, 17, 18, 19, 20, 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31})
            if (!why && a.r[i] != b.r[i]) { why = "saved register"; where = u32(i); }
        if (!why && ((a.r[3] != 0u) != (b.r[3] != 0u))) { why = "result"; where = a.r[3]; }
        // Dead stack: below the caller's frame, plus the LR slot a callee owns in it (clipped models skip it).
        auto cmp = [&](u32 lo, u32 n) {
            if (why || std::memcmp(ref.data() + lo, mine.data() + lo, n) == 0) return;
            for (u32 o = lo; o < lo + n; o++)
                if (ref[o] != mine[o] && !(o >= (kSp & 0x01FFFFFFu) - kDeadStack && o < (kSp & 0x01FFFFFFu) + 8u)) { why = "memory"; where = 0x80000000u | o; return; }
        };
        for (auto& g : kRegions) cmp(g[0], g[1]);
        if (r % 500 == 0 || r == runs - 1) cmp(0u, kMem);
        if (why) {
            bad++;
            std::printf("run %d: %s differs at %08X (fifo %zu / %zu bytes)%s\n", r, why, where, na, nb, s_slowFifo ? " [slow fifo]" : "");
            if (std::strcmp(why, "memory") == 0) std::printf("   ref %08X mine %08X\n", loadBe32(ref.data() + (where & 0x01FFFFFCu)), loadBe32(mine.data() + (where & 0x01FFFFFCu)));
            else if (std::strcmp(why, "fifo") == 0) {
                for (u32 o = where > 12u ? where - 12u : 0u; o < where + 16u; o++) std::printf("%s%02X/%02X", o == where ? " >" : " ", refFifo.size() > o ? refFifo[o] : 0, s_fifo[o]);
                std::printf("\n");
            }
        }
    }
    std::printf("%s: %d runs, %d mismatches | %zu FIFO bytes, %d clipped, %d slow-FIFO runs, %u without inverse | native run: %u through the game's code | logged (both runs): display lists %u, callbacks %u | rare calls: array %u, format %u, texgen %u, palette %u\n",
                bad ? "FAIL" : "OK", runs, bad, bytes, clipped, slow, s_singular, s_originals, s_lists, s_cbs, s_rare[0], s_rare[1], s_rare[2], s_rare[3]);
    std::printf("parameters seen:");
    for (int i = 0; i < 16; i++) if (s_types[i]) std::printf(" %d:%u", i, s_types[i]);
    std::printf("\n");
    return bad ? 1 : 0;
}
