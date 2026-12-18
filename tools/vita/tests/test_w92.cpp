// Wave 92 test on the Mac. 1) Circle never starts Sonic's Light Dash in modern controls, R does.
// 2) A display list overwritten before Core 2 reads it: the frame is given up quickly, the next one is intact.
#include VITA_GX_SRC
#include "vita/vita_controls.h"
namespace rt { __attribute__((weak)) bool g_vitaEventShadowFix = true; }
#include <random>
namespace rt {
u8* g_mem;
std::atomic<bool> g_relLinked[256]{};
u32 (*g_relBasePtr)[32] = nullptr;
void log(const char*, ...) {}
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

// What the game's window function gets for this pad state: 0 = nothing, else the action that starts.
u8 fired(VitaGameContext ctx, u32 btns, int preset = 1) {
    VitaControlsConfig cfg; cfg.controlPreset = preset;
    VitaControlsState st;
    const VitaPadOut p = evaluateVitaControls(btns, 128, 128, 128, 128, true, (btns & kVitaL) != 0, cfg, ctx, st);
    if (!(p.gcButtons & kGcB)) return 0;
    if (p.wantSelectWindow) ctx.windowSelected = p.selectWindowId;
    u8 sel = 0;
    if (!filterActionWindowDispatch(packVitaActionGate(p.actionGateMode, p.actionGateId), ctx.windowItems, ctx.windowCount, sel)) return 0;
    if (sel) ctx.windowSelected = sel;
    for (u8 i = 0; i < ctx.windowCount; i++) if (ctx.windowItems[i] == ctx.windowSelected) return ctx.windowSelected;
    return ctx.windowItems[0];
}
void controls() {
    std::mt19937 rng(7);
    const u8 ids[] = {0x3B, 0x3C, 0x13, 0x14, 0x2B, 0x4A, 0x53, 0x0A};
    u32 dash = 0;
    for (int n = 0; n < 200000; n++) {
        VitaGameContext c;
        c.inActiveStage = true;
        c.charId = rng() & 1;
        c.action = u8(rng() % 0x60);
        c.status = u16(rng() & 0x1203);
        c.windowCount = u8(1 + rng() % 4);
        bool ring = false;
        for (u8 i = 0; i < c.windowCount; i++) { c.windowItems[i] = ids[rng() % 8]; ring |= c.windowItems[i] == 0x3B; }
        c.windowSelected = ids[rng() % 8];
        CHECK(fired(c, kVitaCircle) == 0);
        CHECK(fired(c, kVitaSquare) != 0x3B && fired(c, kVitaTriangle) != 0x3B && fired(c, kVitaCross) == 0);
        CHECK(fired(c, kVitaR) == (ring ? 0x3B : 0));
        dash += ring;
        CHECK(fired(c, kVitaCircle, 0) != 0);  // classic controls: B keeps every action
    }
    CHECK(dash > 1000);
    CHECK(vitaActionGateUpdates(true, 1, kGcB) && !vitaActionGateUpdates(true, 1, kGcA));
    CHECK(vitaActionGateUpdates(false, 1, 0) && vitaActionGateUpdates(true, 0, 0));
    std::printf("controls ok (%u ring windows)\n", dash);
}

struct Stream {
    std::vector<u8> b;
    void u8_(u32 v) { b.push_back(u8(v)); }
    void u16_(u32 v) { u8_(v >> 8); u8_(v); }
    void u32_(u32 v) { u16_(v >> 16); u16_(v); }
    void f(float x) { u32 v; std::memcpy(&v, &x, 4); u32_(v); }
    void cp(u32 r, u32 v) { u8_(8); u8_(r); u32_(v); }
};
void one(PreparedFrame& f, const Stream& s) {
    f.reset();
    s_curPrep = &f;
    s_batchStartVert = s_batchVertCount = s_batchFirstIdx = s_batchIdxCount = 0;
    s_batchIndexed = false; s_batchStateGen = s_batchStateNonMtxGen = 0; s_batchStateDlKind = 0;
    s_prevDrawInfo = {}; s_prevWholeDl = nullptr; s_fsc.kind = s_dlFsc.kind = 0;
    s_ren.drawStateGen++; s_ren.nonMtxGen++;
    replayStream(s.b.data(), s.b.size(), true, true, 0);
    flushBatch();
    coalesceOpaqueDraws();
    s_curPrep = nullptr;
}
void prim(Stream& s, u32 n) {
    s.u8_(0x98); s.u16_(n);
    for (u32 i = 0; i < n; i++) { s.f(float(i % 7)); s.f(float(i % 5)); s.f(-20.f); s.u32_(0x80808080u); }
}
int run() {
    controls();
    g_mem = static_cast<u8*>(std::calloc(1, kHostMemSize + 0x10000));
    for (u32 i = kMaxTexCacheEntries; i >= 1u; i--) s_freeTexSlots.push_back(u16(i));
    s_tex16Bit = true; s_cgReady = true; s_fastLighting = true;
    Stream head;
    head.cp(0x50, (1u << 9) | (1u << 13));
    head.cp(0x70, 1u | (4u << 1) | (1u << 13) | (5u << 14));
    Stream good = head;
    prim(good, 300);
    auto f = std::make_unique<PreparedFrame>();
    one(*f, good);
    const size_t want = f->verts.size();
    CHECK(want > 0 && !f->verts.failed);
    // The list's memory now holds something else: 2 MB of it happen to be draw commands.
    Stream junk;
    while (junk.b.size() < (12u << 20)) prim(junk, 4000);
    std::memcpy(g_mem + 0x200000, junk.b.data(), junk.b.size());
    Stream bad = head;
    for (int k = 0; k < 20; k++) { bad.u8_(0x40); bad.u32_(0x80200000u); bad.u32_(u32(junk.b.size())); }
    const auto t0 = std::chrono::steady_clock::now();
    one(*f, bad);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    CHECK(f->verts.failed);
    CHECK(f->verts.size() < kMaxFrameVerts + 20000u);
    f->verts.shrinkFree(); f->indices.shrinkFree();  // what vitaGxRenderFrame does
    one(*f, good);
    CHECK(!f->verts.failed && f->verts.size() == want);
    std::printf("junk frame given up after %.0f ms, next frame intact (%zu vertices)\nW92 ALL OK\n", ms, want);
    std::fflush(stdout);
    std::_Exit(0);
}
}  // namespace rt
int main() { return rt::run(); }
