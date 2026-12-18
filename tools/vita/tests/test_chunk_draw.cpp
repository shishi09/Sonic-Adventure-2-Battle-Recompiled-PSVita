// Wave 73 Mac self-test: the game's translated Chunk model draw (8011D4EC and everything under it,
// GX library included) against w73::drawModelClipEnv. Both runs start from the same memory; the FIFO
// bytes, every guest byte outside the dead stack, and the saved registers must match.
// Run tools/vita/tests/run_chunk_draw.sh (needs orig/main.dol and build/gen_vita).
#include "draw_test_host.h"

namespace rt {
// ---- what both runs log in place of the strip emitters and the vertex code (unchanged by Wave 73) ----
static u32 s_strips, s_skins, s_multi, s_cbs;
static u8* gxData(Ctx& c) { return hostp(rd32_mem(g_mem, c.r[13] - 0x7C80u)); }
static void logState(Ctx& c) {
    gxWrite(hashBytes(gxData(c), 0x500), 4);                 // GXData as the emitter finds it
    gxWrite(hashBytes(hostp(c.r[13] - 0x7300u), 0x400), 4);  // Chunk globals
}
static void stripLog(Ctx& c, int mode, u32 strip, u32 vtx, u32 packed, u32 uv) {
    s_strips++;
    gxWrite(0xEEu, 1);
    gxWrite(u32(mode), 1);
    gxWrite(strip, 4);
    gxWrite(vtx, 4);
    gxWrite(packed, 4);
    if (mode == 2 || mode == 4) gxWrite(uv, 4);
    logState(c);
    u8* const gx = gxData(c);  // what the emitter leaves behind
    storeBe32(gx + 0x4F0u, 0u);
    storeBe32(gx + 0x14u, 0xA00u);
    storeBe16(gx + 2u, 1u);
}
static void multiLog(Ctx& c) {
    s_multi++;
    gxWrite(0xEDu, 1);
    for (u32 i = 0; i <= c.r[7]; i++) {
        gxWrite(rd32_m(g_mem, c.r[3] + 4u * i), 4);
        gxWrite(rd32_m(g_mem, c.r[6] + 4u * i), 4);
    }
    gxWrite(c.r[4], 4);
    gxWrite(c.r[5], 4);
    logState(c);
}
static void skinLog(u32 type, u32 dst, u32 count, u32 src, const u32* g) {
    s_skins++;
    gxWrite(0xECu, 1);
    gxWrite(type, 1);
    gxWrite(dst, 4);
    gxWrite(count, 4);
    gxWrite(src, 4);
    for (int i = 0; i < 12; i++) gxWrite(g[i], 4);
}
static void skinFromRegs(Ctx& c, u32 type, u32 extra) {
    const u32 count = rd32_m(g_mem, c.r[3] + 8u);
    if (count == 0u && (type == 0x23u || type == 0x29u)) return;  // the vertex code returns at once
    u32 g[12];
    for (u32 r = 0; r < 3; r++)
        for (u32 k = 0; k < 4; k++) g[r * 4 + k] = rd32_m(g_mem, c.r[4] + 4u * (k * 3 + r));  // column-major
    skinLog(type, rd32_m(g_mem, c.r[3]), count, rd32_m(g_mem, c.r[3] + 4u), g);
    gxWrite(extra, 4);
}
void f_8011D594(Ctx& c) { stripLog(c, 0, c.r[3], c.r[4], c.r[5], 0); }
void f_8011D6A4(Ctx& c) { stripLog(c, 0, c.r[3], c.r[4], c.r[5], 0); }
void f_8011D91C(Ctx& c) { stripLog(c, 1, c.r[3], c.r[4], c.r[5], 0); }
void f_8011D7B4(Ctx& c) { stripLog(c, 2, c.r[3], c.r[4], c.r[5], c.r[6]); }
void f_8011FEF4(Ctx& c) { stripLog(c, 3, c.r[3], c.r[4], c.r[5], 0); }
void f_8011FFF4(Ctx& c) { stripLog(c, 4, c.r[3], c.r[4], c.r[5], c.r[6]); }
void f_80120158(Ctx& c) { multiLog(c); }
void f_8011DA30(Ctx& c) { skinFromRegs(c, 0x23u, 0); }
void f_8011DAF0(Ctx& c) { skinFromRegs(c, 0x29u, 0); }
void f_8011DC10(Ctx& c) { skinFromRegs(c, 0x2Au, 0); }
void f_8011DC98(Ctx& c) { skinFromRegs(c, 0x2Cu, c.r[5]); }

#include "gen.inc"

constexpr u32 kFakeRegionCb = 0x80001100u, kFakeLightCb = 0x80001200u;
void Ctx::call(u32 a) {
    switch (a) {
    case 0x800FF010u: f_800FF010(*this); return;
    case 0x8011C9F8u: f_8011C9F8(*this); return;
    case 0x8011D1ACu: f_8011D1AC(*this); return;
    case kFakeRegionCb: s_cbs++; gxWrite(0xEBu, 1); gxWrite(r[3], 4); gxWrite(r[4], 4); r[3] = 0x81300000u + r[4] * 16u; return;
    case kFakeLightCb:
        s_cbs++;
        gxWrite(0xEAu, 1);
        gxWrite(r[3], 4);
        wr32_mem(g_mem, r[13] - 0x717Cu, 0x80u);  // the real callback may set the forced word
        return;
    }
    std::printf("unexpected call %08X\n", a);
    std::abort();
}
#include "vita/vita_w73_kernels.h"

struct TestOps {
    template <int Mode>
    static void strips(Ctx& c, u32 strip, u32 vtx, u32 packed, u32 uv) { stripLog(c, Mode, strip, vtx, packed, uv); }
    static void stripsMulti(Ctx& c) { multiLog(c); }
    static void guest(Ctx& c, u32 addr) { c.call(addr); }
    static void skin(u32 type, u32 dst, u32 count, u32 src, const float* g) {
        u32 b[12];
        std::memcpy(b, g, 48);
        skinLog(type, dst, count, src, b);
        gxWrite(0, 4);
    }
    static void skinWeighted(Ctx& c) { skinFromRegs(c, 0x2Cu, c.r[5]); }
    static void skinVnD8(Ctx& c) { skinFromRegs(c, 0x2Au, 0); }
    static void prof(u32) {}
    static void prefetchStrip(u32, u32, u32, u32, u32, u32) {}
    static bool clip(u32 model) {
        float m[12];
        const u8* mp = hostp(rd32_mem(g_mem, 0x803AE0C4u));
        for (int i = 0; i < 12; i++) m[i] = loadF32(mp + 4 * i);
        return w50::modelClip(m, hostp(model), hostp(0x803578C0u), hostp(0x803578E8u)) != 0u;
    }
    static void envFull(Ctx& c) { f_8011D2F4_orig(c); }
};
}  // namespace rt

constexpr u32 kSp = 0x81700000u, kDeadStack = 0x4000u;
constexpr u32 kGxd = 0x81200000u, kModel = 0x81000000u, kVl = 0x81001000u, kPl = 0x81002000u, kPl2 = 0x81010000u;
constexpr u32 kTex = 0x81020000u, kMstack = 0x81600000u, kVbuf = 0x81400000u;
constexpr u32 kMem = 0x01800000u;

static u32 s_types[256];
// Random polygon list. multi: may hold two-texture strip sets. Returns the end address.
static u32 buildPlist(u32 a, bool allowCached, u32 n) {
    auto h = [&](u32 v) { S16(a, v & 0xFFFFu); a += 2; };
    auto strip = [&](u32 type, u32 user) {
        const u32 size = 1u + urand() % 20u;
        h(type | (urand() & 0xFF00u));
        h(size);
        h((user << 14) | (1u + urand() % 9u));
        for (u32 k = 1; k < size; k++) h(urand());
        s_types[type]++;
    };
    for (u32 i = 0; i < n; i++) {
        const u32 k = urand() % 20u;
        if (k == 0u) { h(0x01u | (urand() & 0xFF00u)); s_types[1]++; }
        else if (k == 1u) { const u32 t = "\0\2\3\6\7"[urand() % 5u]; h(t | (urand() & 0xFF00u)); s_types[t]++; }
        else if (k <= 6u) { const u32 t = 8u + urand() % 2u; h(t | (urand() & 0xFF00u)); h(urand() % 8u | (urand() & 0xE000u)); s_types[t]++; }
        else if (k <= 10u) {
            const u32 t = 0x10u + (chance(8) ? urand() % 0x30u : urand() % 8u);
            const u32 words = 2u * (1u + urand() % 3u);
            h(t | (urand() & 0xFF00u));
            h(words);
            for (u32 j = 0; j < words; j++) h(urand());
            s_types[t]++;
        } else if (k == 11u && allowCached) {
            h(0x05u | (3u << 8));
            s_types[5]++;
        } else if (k == 12u) {  // two-texture set: the first strips hold the count, a texture follows
            const u32 t0 = 0x40u + urand() % 3u;
            strip(t0, 1u);
            h(0x08u | (urand() & 0xFF00u));
            h(urand() % 8u);
            strip(0x40u + urand() % 3u, urand() & 1u);
        } else if (k == 13u) {
            strip(0x43u + urand() % 0x20u, 0u);
        } else {
            strip(0x40u + urand() % 3u, 0u);
        }
    }
    return a;
}

static void buildScene(int seed) {
    (void)seed;
    for (u32 o = 0; o < 0x500u; o += 4u) S32(kGxd + o, urand());
    S32(kR13 - 0x7C80u, kGxd);
    S32(kGxd + 0x410u, chance(12) ? kFakeRegionCb : 0x800FF010u);
    for (u32 o = 0; o < 0x80u; o += 4u) S32(0x81300000u + o, urand());
    for (u32 o = 0; o < 48u; o++) g_mem[(kR13 - 0x7C68u + o) & 0x01FFFFFFu] = u8(0x80u + o);
    for (u32 o = 0; o < 0x100u; o += 4u) S32(0x80357FB0u + o, urand());
    // Chunk globals
    S32(kR13 - 0x7BA8u, urand() % 3u);
    S32(kR13 - 0x7BA4u, urand() % 3u);
    u32 ctrl = urand() & 0x00000600u;
    if (chance(2)) ctrl |= 0x100u;
    if (!chance(6)) ctrl |= 0x100000u;
    if (chance(5)) ctrl |= 0x800u;
    if (chance(6)) ctrl |= 0x8000u;
    if (chance(6)) ctrl |= 0x10u;
    if (chance(6)) ctrl |= 0x20u;
    if (chance(6)) ctrl |= 0x80000u;
    S32(kR13 - 0x71D8u, ctrl);
    S32(kR13 - 0x7140u, chance(2) ? kFakeLightCb : 0u);
    S32(kR13 - 0x71E4u, urand() & 0x3F00u);
    S32(kR13 - 0x71E0u, urand() & 0xFF00u);
    S32(kR13 - 0x71DCu, urand());
    S32(kR13 - 0x71D0u, urand() & 0xFFu);
    S32(kR13 - 0x71CCu, urand() % 4u);
    S32(kR13 - 0x7180u, urand());
    S32(kR13 - 0x717Cu, urand());
    S32(kR13 - 0x7178u, urand() % 4u);
    S32(kR13 - 0x7174u, urand());
    g_mem[(kR13 - 0x7170u) & 0x01FFFFFFu] = chance(6) ? u8(urand()) : 0u;
    S32(kR13 - 0x716Cu, urand() % 3u);
    g_mem[(kR13 - 0x7117u) & 0x01FFFFFFu] = chance(6) ? 1u : u8(urand() % 3u == 0u ? 0xFFu : 0u);
    S32(kR13 - 0x7164u, kVbuf);
    for (u32 i = 0; i < 4u; i++) SF(0x803578B0u + 4u * i, frand(-0.5f, 1.5f));
    // matrices
    const u32 cur = kMstack + 0x30u * (urand() % 4u);
    S32(kR13 - 0x7200u, chance(10) ? cur + 0x30u : kMstack);
    S32(kR13 - 0x71FCu, cur);
    for (u32 i = 0; i < 12u; i++) SF(cur + 4u * i, frand(-2.f, 2.f));
    for (u32 i = 0; i < 12u; i++) SF(0x80357880u + 4u * i, frand(-2.f, 2.f));
    // clip: bounds around the model so both outcomes happen
    SF(0x803578C0u, 400.f); SF(0x803578C4u, 1.f);
    SF(0x803578C8u, 160.f); SF(0x803578CCu, -160.f); SF(0x803578D0u, 120.f); SF(0x803578D4u, -120.f);
    SF(0x803578E8u, 200.f); SF(0x803578ECu, 200.f);
    // textures: ctx -> +0x20 -> list -> 12-byte entries -> +0xC header - 4
    S32(kR13 - 0x7228u, kTex);
    S32(kTex + 0x20u, kTex + 0x40u);
    S32(kTex + 0x40u, kTex + 0x80u);
    static const u32 kFmts[12] = {0, 1, 2, 3, 4, 5, 6, 14, 14, 8, 9, 10};
    for (u32 i = 0; i < 8u; i++) {
        const u32 ent = kTex + 0x200u + i * 0x20u, hd = kTex + 0x400u + i * 0x40u;
        S32(kTex + 0x80u + i * 12u + 8u, ent);
        S32(ent + 0xCu, hd);
        S32(hd + 4u + 0x0u, kFmts[urand() % 12u]);
        S32(hd + 4u + 0xCu, 1u << (urand() % 11u));
        S32(hd + 4u + 0x10u, 1u << (urand() % 11u));
        S32(hd + 4u + 0x18u, urand());
        S32(hd + 4u + 0x1Cu, 0x80000000u | (urand() & 0x017FFFE0u));
    }
    // model
    const bool noV = chance(8), noP = chance(12);
    S32(kModel + 0u, noV ? 0u : kVl);
    S32(kModel + 4u, noP ? 0u : kPl);
    SF(kModel + 8u, frand(-150.f, 150.f)); SF(kModel + 12u, frand(-150.f, 150.f)); SF(kModel + 16u, frand(-150.f, 150.f));
    SF(kModel + 0x14u, chance(6) ? 0.f : frand(1.f, 200.f));
    u32 a = kVl;
    const u32 nv = 1u + urand() % 3u;
    for (u32 i = 0; i < nv; i++) {
        static const u32 kT[7] = {0x29, 0x29, 0x23, 0x2A, 0x2C, 0x2C, 0x25};
        const u32 t = kT[urand() % 7u], words = 2u + urand() % 12u;
        s_types[t]++;
        S32(a, (words << 16) | ((urand() & 0xFFu) << 8) | t);
        S32(a + 4u, ((urand() % 5u) << 16) | (urand() % 300u));
        for (u32 j = 1; j < words; j++) S32(a + 4u + 4u * j, urand());
        a += 4u + words * 4u;
    }
    S32(a, 0xFFu);
    // kept list 3 for type 5, then the main list (sometimes ended by type 4)
    u32 e = buildPlist(kPl2, false, urand() % 5u);
    S16(e, 0xFFu);
    for (u32 i = 0; i < 16u; i++) S32(0x80357A58u + 4u * i, kPl2);
    e = buildPlist(kPl, true, 1u + urand() % 14u);
    if (chance(6)) { S16(e, 0x04u | (2u << 8)); s_types[4]++; e += 2u; }
    S16(e, 0xFFu);
}

int main(int argc, char** argv) {
    const int runs = argc > 1 ? std::atoi(argv[1]) : 50000;
    std::vector<u8> base(0x02010000u), ref(0x02010000u), mine(0x02010000u);
    loadDol(base.data());
    for (u32 i = 0; i < 8u * 1024u; i++) base[0x01400000u + i] = u8(urand());
    std::vector<u8> refFifo;
    int bad = 0, clipped = 0, slow = 0;
    size_t bytes = 0;
    for (int r = 0; r < runs && bad < 5; r++) {
        g_mem = base.data();
        buildScene(r);
        Ctx c0{};
        for (int i = 0; i < 32; i++) c0.r[i] = urand();
        for (int i = 0; i < 8; i++) c0.gqr[i] = 0u;
        c0.r[1] = kSp; c0.r[2] = kR2; c0.r[13] = kR13; c0.r[3] = kModel;
        c0.lr = 0x8011DF34u;
        s_slowFifo = chance(20);
        slow += s_slowFifo;
        auto run = [&](std::vector<u8>& mem, bool native, Ctx& c) {
            std::memcpy(mem.data(), base.data(), r == 0 ? base.size() : 0);
            g_mem = mem.data();
            s_slowCur = s_fifo.data();
            g_gxFastCur = s_slowFifo ? nullptr : s_fifo.data();
            g_gxFastEnd = s_slowFifo ? nullptr : s_fifo.data() + s_fifo.size();
            c = c0;
            if (native) w73::drawModelClipEnv<TestOps>(c);
            else f_8011D4EC_orig(c);
            return size_t((s_slowFifo ? s_slowCur : g_gxFastCur) - s_fifo.data());
        };
        // only the regions a scene can touch are copied between runs (whole memory every 500th)
        static const u32 kRegions[][2] = {{0x00350000u, 0x70000u}, {0x01000000u, 0x24000u}, {0x01200000u, 0x1000u},
                                          {0x01300000u, 0x1000u}, {0x01600000u, 0x1000u}, {0x016F8000u, 0x9000u}};
        for (auto* mem : {&ref, &mine})
            if (r) for (auto& g : kRegions) std::memcpy(mem->data() + g[0], base.data() + g[0], g[1]);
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
        }
    }
    std::printf("%s: %d runs, %d mismatches | %zu FIFO bytes, %d clipped, %d slow-FIFO runs | logged (both runs): strips %u, skins %u, two-texture %u, callbacks %u\n",
                bad ? "FAIL" : "OK", runs, bad, bytes, clipped, slow, s_strips, s_skins, s_multi, s_cbs);
    std::printf("chunk types seen:");
    for (int i = 0; i < 256; i++) if (s_types[i] && (i < 0x18 || (i >= 0x23 && i <= 0x2C) || (i >= 0x40 && i <= 0x44))) std::printf(" %02X:%u", i, s_types[i]);
    std::printf("\n");
    return bad ? 1 : 0;
}
