// Wave 91 test on the Mac: random GX frames (display lists, Chunk meshes, strips, matrices, light,
// blending, lists rewritten in place) through the real vita_gx.cpp (Core 2 side). One line per frame:
// hash of the vertices, indices and commands. run_w91.sh compares the lines of several builds / modes.
//   test_w91 FRAMES SEED MODE   MODE 0 = no helper, 1 = helper thread, 2 = helper that stalls at random
#include VITA_GX_SRC
namespace rt { __attribute__((weak)) bool g_vitaEventShadowFix = true; }

#include <random>

namespace rt {
u8* g_mem;
std::atomic<bool> g_relLinked[256]{};
u32 (*g_relBasePtr)[32] = nullptr;
void log(const char*, ...) {}

namespace {
std::mt19937 rng;
u32 rnd(u32 n) { return rng() % n; }
float rf(float a, float b) { return a + (b - a) * (float(rnd(100001)) / 100000.f); }

struct Stream {
    std::vector<u8> b;
    void u8_(u32 v) { b.push_back(u8(v)); }
    void u16_(u32 v) { u8_(v >> 8); u8_(v); }
    void u32_(u32 v) { u16_(v >> 16); u16_(v); }
    void f32_(float f) { u32 v; std::memcpy(&v, &f, 4); u32_(v); }
    void bp(u32 reg, u32 v) { u8_(0x61); u32_((reg << 24) | (v & 0xFFFFFFu)); }
    void cp(u32 reg, u32 v) { u8_(0x08); u8_(reg); u32_(v); }
    void xf(u32 addr, std::initializer_list<u32> v) {
        u8_(0x10); u16_(u32(v.size()) - 1u); u16_(addr);
        for (u32 x : v) u32_(x);
    }
    void xff(u32 addr, std::initializer_list<float> v) {
        u8_(0x10); u16_(u32(v.size()) - 1u); u16_(addr);
        for (float x : v) f32_(x);
    }
};

constexpr u32 kTexAddr = 0x00100000u, kDlAddr = 0x00200000u, kDlStride = 0x4000u, kLists = 120u;
constexpr u32 kDim = 32;
bool g_nrm = false;

void layout(Stream& s, bool nrm) {
    g_nrm = nrm;
    s.cp(0x50, (1u << 9) | (nrm ? (1u << 11) : (1u << 13)));  // direct position, then normal or colour 0
    s.cp(0x60, 1u);
    s.cp(0x70, 1u | (4u << 1) | (4u << 10) | (1u << 13) | (5u << 14) | (1u << 21) | (4u << 22));
    // colour from the vertices, or 2 lights on the material
    const u32 c = nrm ? (2u | (3u << 2) | (2u << 7)) : 1u, a = nrm ? 0u : 1u;
    s.xf(0x100E, {c, c, a, a});
}
void matrix(Stream& s) {
    const float a = rf(0, 6.28f), c = std::cos(a), d = std::sin(a), k = rf(0.5f, 2.f);
    s.xff(0, {c * k, 0, d * k, rf(-50, 50), 0, k, 0, rf(-50, 50), -d * k, 0, c * k, rf(-300, -10)});
    if (g_nrm) s.xff(0x400, {c, 0, d, 0, 1, 0, -d, 0, c});
}
void setup(Stream& s) {
    layout(s, false);
    s.xf(0x1018, {60u << 6});
    s.cp(0x30, 60u << 6);
    s.xff(0x101A, {320.f, -240.f, 16777215.f, 662.f, 582.f, 16777215.f});
    s.xff(0x1020, {1.2f, 0.f, 1.6f, 0.f, -0.001f, -1.f});
    s.xf(0x1026, {0u});
    s.xf(0x1009, {1u});
    s.xf(0x100A, {0x202020FFu, 0x202020FFu, 0xC0D0E0FFu, 0xC0D0E0FFu});
    s.xf(0x103F, {1u});
    s.xf(0x1040, {5u << 7});
    for (u32 l = 0; l < 2; l++) {
        s.xf(0x603 + l * 16, {0x8090A0FFu});
        s.xff(0x604 + l * 16, {1, 0, 0, 1, 0, 0, l ? 100.f : -80.f, 90.f, 20.f, 0, 0, 1});
    }
    s.bp(0x00, 1u | (1u << 4));
    s.bp(0xC0, (15u << 12) | (8u << 8) | (10u << 4) | 15u);
    s.bp(0xC1, (7u << 13) | (4u << 10) | (5u << 7) | (7u << 4));
    s.bp(0x30, kDim - 1); s.bp(0x31, kDim - 1);
    s.bp(0x40, 0x17u); s.bp(0x41, 0x18u);
    matrix(s);
}
void texture(Stream& s) {
    const u32 t = rnd(6), wrap = rnd(3);
    s.bp(0x80, wrap | (wrap << 2) | 0x10u | (4u << 5));
    s.bp(0x88, (kDim - 1u) | ((kDim - 1u) << 10) | (4u << 20));
    s.bp(0x94, (kTexAddr + t * 0x1000u) >> 5);
    s.bp(0x28, (1u << 6) | (1u << 7));
}
void prim(Stream& s, u32 op, u32 n) {
    s.u8_(op); s.u16_(n);
    for (u32 i = 0; i < n; i++) {
        for (int k = 0; k < 3; k++) s.f32_(rf(-20, 20));
        if (g_nrm) for (int k = 0; k < 3; k++) s.f32_(rf(-1, 1));
        else s.u32_(rng());
        s.f32_(rf(-2, 2)); s.f32_(rf(-2, 2));
    }
}
u32 g_len[kLists];
bool g_listNrm[kLists];
void writeList(u32 i) {  // the game rewrites a list in place: the cached vertices are replaced
    const bool keep = g_nrm;
    g_nrm = g_listNrm[i] = (i % 4u) == 0u;
    Stream s;
    const u32 prims = 1u + rnd(5);
    for (u32 p = 0; p < prims; p++) {
        const u32 op = rnd(3) ? 0x98u : 0x90u;
        prim(s, op, op == 0x90u ? 3u * (1u + rnd(12)) : 4u + rnd(rnd(8) ? 30 : 60));
    }
    while (s.b.size() & 31u) s.u8_(0);
    if (s.b.size() > kDlStride) std::abort();
    std::memset(g_mem + kDlAddr + i * kDlStride, 0, kDlStride);
    std::memcpy(g_mem + kDlAddr + i * kDlStride, s.b.data(), s.b.size());
    g_len[i] = u32(s.b.size());
    g_nrm = keep;
}

u32 g_tag[40], g_nextTag = 1;
void chunk(Stream& s, bool fresh) {
    const u32 slot = rnd(40);
    u8 h[24]{};
    const u16 sl = u16(slot);
    if (!fresh && g_tag[slot]) {
        h[0] = 0xFD;
        std::memcpy(h + 2, &sl, 2); std::memcpy(h + 4, &g_tag[slot], 4);
        s.b.insert(s.b.end(), h, h + 12);
        return;
    }
    g_tag[slot] = g_nextTag++;
    const u32 mode = g_nrm ? 2u : 4u;
    const u16 uniq = u16(8 + rnd(40)), strips = u16(1 + rnd(4));
    Stream v, st;
    for (u32 i = 0; i < uniq; i++) {
        for (int k = 0; k < 3; k++) v.f32_(rf(-20, 20));
        if (mode == 2u) for (int k = 0; k < 3; k++) v.f32_(rf(-1, 1));
        else v.u32_(rng());
    }
    u16 total = 0;
    for (u32 i = 0; i < strips; i++) {
        const u32 n = 3 + rnd(25);
        total = u16(total + n);
        st.u16_(rnd(2) ? n : u32(-int(n)));
        for (u32 k = 0; k < n; k++) { st.u16_(rnd(uniq)); st.u16_(rnd(512)); st.u16_(rnd(512)); }
    }
    const u32 bytes = u32(st.b.size());
    h[0] = 0xFE; h[1] = u8(mode);
    std::memcpy(h + 4, &bytes, 4); std::memcpy(h + 8, &strips, 2);
    std::memcpy(h + 12, &uniq, 2); std::memcpy(h + 14, &total, 2);
    std::memcpy(h + 16, &sl, 2); std::memcpy(h + 20, &g_tag[slot], 4);
    s.b.insert(s.b.end(), h, h + 24);
    s.b.insert(s.b.end(), v.b.begin(), v.b.end());
    s.b.insert(s.b.end(), st.b.begin(), st.b.end());
}

u64 g_h;
void mix(const void* p, size_t n) {
    const u8* b = static_cast<const u8*>(p);
    for (size_t i = 0; i < n; i++) g_h = (g_h ^ b[i]) * 1099511628211ull;
}
template <class T> void mixv(const T& v) { mix(&v, sizeof(v)); }

u64 hashFrame(const PreparedFrame& f) {
    g_h = 14695981039346656037ull;
    mix(f.verts.data(), f.verts.size() * sizeof(BatchVertex));
    mix(f.indices.data(), f.indices.size() * 2u);
    for (const FrameCmd& c : f.cmds) {
        mixv(c.type); mixv(c.slot);
        if (c.type != FrameCmd::Draw) continue;
        mixv(c.mode); mixv(c.firstVert); mixv(c.realFirstVert); mixv(c.vertCount); mixv(c.firstIndex); mixv(c.indexCount);
        const GlPipelineState& t = c.state;
        mixv(t.textured); mixv(t.texId); mixv(t.blendEnable); mixv(t.depthMask); mixv(t.hasMv); mixv(t.gpuLit);
        mixv(t.proj); mixv(t.colScale); mixv(t.colBias); mixv(t.uvScaleS);
        if (t.hasMv) mixv(t.mv);
        if (t.gpuLit) { mixv(t.lightDir); mixv(t.lightCol); mixv(t.matCol); }
    }
    return g_h;
}

#ifdef SA2B_WAVE96_GX
// Wave 96: what the GPU would draw, triangle by triangle, after the vertex shaders (kCgVertFlatSrc /
// kCgVertLitSrc, in eye space). compare_w96.py checks the same frames drawn with merge_lit = 0 and 1.
void dumpPicture(const PreparedFrame& f, FILE* out) {
    struct Rec { u32 seg, tex, flags; float v[3][9]; };
    u32 seg = 0, n = 0;
    std::vector<Rec> recs;
    for (const FrameCmd& c : f.cmds) {
        if (c.type != FrameCmd::Draw) continue;
        const GlPipelineState& t = c.state;
        const bool opaque = isOpaque3DState(t);
        auto vert = [&](u32 i, float* o) {
            const BatchVertex& v = f.verts.data()[c.firstVert + i];
            const float* m = t.mv;
            if (t.hasMv) for (int r = 0; r < 3; r++) o[r] = m[r] * v.x + m[4 + r] * v.y + m[8 + r] * v.z + m[12 + r];
            else { o[0] = v.x; o[1] = v.y; o[2] = v.z; }
            o[3] = v.u * t.uvScaleS; o[4] = v.v * t.uvScaleT;
            const u8 rgba[4] = {v.r, v.g, v.b, v.a};
            auto sat = [](float x) { return std::clamp(x, 0.f, 1.f); };
            if (!t.gpuLit) {
                for (int k = 0; k < 4; k++) o[5 + k] = sat(float(rgba[k]) / 255.f * t.colScale[k] + t.colBias[k]);
                return;
            }
            float nr[3] = {float(s8(v.r)) / 127.f, float(s8(v.g)) / 127.f, float(s8(v.b)) / 127.f};
            const float n2 = nr[0] * nr[0] + nr[1] * nr[1] + nr[2] * nr[2];
            if (n2 > 1e-6f) for (float& x : nr) x /= std::sqrt(n2);
            else { nr[0] = nr[1] = 0.f; nr[2] = 1.f; }
            float d[2];
            for (int l = 0; l < 2; l++) {
                d[l] = nr[0] * t.lightDir[l][0] + nr[1] * t.lightDir[l][1] + nr[2] * t.lightDir[l][2];
                if (t.diffFn == 0u) d[l] = 1.f;
                else if (t.diffFn == 2u) d[l] = std::max(0.f, d[l]);
            }
            for (int k = 0; k < 3; k++)
                o[5 + k] = sat(sat(t.ambRgb[k] + t.lightCol[0][k] * d[0] + t.lightCol[1][k] * d[1]) * t.matCol[k] * t.tevMul[k] + t.tevAdd[k]);
            o[8] = sat(t.matCol[3]);
        };
        std::vector<u32> tri;
        auto idx = [&](u32 k) { return c.indexCount ? u32(f.indices.data()[c.firstIndex + k]) : k; };
        const u32 cnt = c.indexCount ? c.indexCount : c.vertCount;
        if (c.mode != GL_TRIANGLES) std::abort();
        for (u32 k = 0; k + 2 < cnt; k += 3) {
            Rec r{};
            r.seg = seg; r.tex = t.textured ? u32(t.texId) : 0u;
            r.flags = u32(opaque) | (u32(t.blendEnable) << 1) | (u32(t.alphaTestEnable) << 2) | (u32(t.depthMask) << 3) |
                      (u32(t.cullEnable) << 4) | (u32(t.cullFace & 0xFu) << 5);
            for (int q = 0; q < 3; q++) vert(idx(k + q), r.v[q]);
            recs.push_back(r);
            n++;
            if (!opaque) seg++;
        }
    }
    std::fwrite(&n, 4, 1, out);
    std::fwrite(recs.data(), sizeof(Rec), recs.size(), out);
}
#endif

void frame(PreparedFrame& f) {
    f.reset();
    s_curPrep = &f;
    s_batchStartVert = s_batchVertCount = s_batchFirstIdx = s_batchIdxCount = 0;
    s_batchIndexed = false;
    s_batchStateGen = 0; s_batchStateNonMtxGen = 0; s_batchStateDlKind = 0;
    s_prevDrawInfo = {};
#ifdef SA2B_WAVE91_GX
    s_prevWholeDl = nullptr;
#endif
    s_fsc.kind = 0; s_dlFsc.kind = 0;
    s_ren.drawStateGen++; s_ren.nonMtxGen++;
    s_ren.pendingClear = false;
    std::memset(s_ren.texMapValid, 0, sizeof(s_ren.texMapValid));
    drainPendingFullTextures();
    executeClear(true);
    Stream s;
    setup(s);
    texture(s);
    const u32 start = rnd(kLists);
    for (u32 k = 0, n = 50 + rnd(300); k < n; k++) {
        switch (rnd(16)) {
        case 0: texture(s); break;
        case 1: s.bp(0x41, rnd(3) ? 0x18u : (0x19u | (5u << 5) | (4u << 8))); break;  // blending
        case 2: layout(s, rnd(3) == 0u); matrix(s); break;
        case 3: prim(s, 0x98u, 3 + rnd(60)); break;
        case 4: for (u32 q = rnd(5); q < 6; q++) prim(s, 0x98u, 3 + rnd(8)); break;
        case 5: chunk(s, true); break;
        case 6: case 7: chunk(s, false); break;
        case 8: case 9: case 10: matrix(s); break;
        case 15: {  // the same list again with another texgen: its cached vertices are rewritten in mid-frame
            const u32 i = rnd(kLists);
            if (g_listNrm[i] != g_nrm) layout(s, g_listNrm[i]);
            for (u32 row : {5u, 0u, 5u}) {
                s.xf(0x1040, {row << 7});
                s.u8_(0x40); s.u32_(0x80000000u | (kDlAddr + i * kDlStride)); s.u32_(g_len[i]);
            }
            break;
        }
        default: {
            const u32 i = rnd(4) ? (start + k) % kLists : rnd(kLists);
            if (g_listNrm[i] != g_nrm) layout(s, g_listNrm[i]);
            s.u8_(0x40); s.u32_(0x80000000u | (kDlAddr + i * kDlStride)); s.u32_(g_len[i]);
        }
        }
    }
    replayStream(s.b.data(), s.b.size(), true, true, 0);
    flushBatch();
    coalesceOpaqueDraws();
    s_curPrep = nullptr;
}
}  // namespace

int run(int frames, int seed, int mode) {
    rng.seed(u32(seed));
    g_mem = static_cast<u8*>(std::calloc(1, kHostMemSize + 0x10000));
    for (u32 i = kMaxTexCacheEntries; i >= 1u; i--) s_freeTexSlots.push_back(u16(i));
    s_tex16Bit = true; s_cgReady = true; s_fastLighting = true;
#ifdef SA2B_WAVE96_GX
    if (const char* e = std::getenv("W96_LIT")) g_vitaMergeLit = *e != '0';
#endif
    for (u32 i = 0; i < 6u * 0x1000u; i++) g_mem[kTexAddr + i] = u8(rng());
    for (u32 i = 0; i < kLists; i++) writeList(i);
#ifdef SA2B_WAVE91_GX
    std::atomic<bool> stop{false};
    static std::mutex mu;
    static std::condition_variable cv;
    static int tokens = 0;
    static std::atomic<u32> joinsSeen{0};
    static bool stall = false;
    std::thread th;
    stall = mode == 2;
    if (mode) {
        s_copyJobs.run = [](const CopyJobs<BatchVertex>::Job& j) {
            if (stall && (j.count & 7u) == 1u) std::this_thread::sleep_for(std::chrono::microseconds(j.count));
            runCopyJob(j);
        };
        s_copyJobs.wake = [] { { std::lock_guard<std::mutex> l(mu); tokens++; } cv.notify_one(); };
        s_copyJobs.relax = [](u32) { std::this_thread::yield(); };
        s_copyJobs.on = true;
        th = std::thread([&] {
            for (;;) {
                { std::unique_lock<std::mutex> l(mu); cv.wait(l, [&] { return stop || tokens > 0; }); if (stop) return; tokens--; }
                s_copyJobs.help();
            }
        });
    }
#endif
    auto keep = std::make_unique<PreparedFrame>();
    u64 verts = 0, draws = 0, miss = 0;
    for (int i = 0; i < frames; i++) {
        for (u32 k = rnd(4); k > 0; k--) writeList(rnd(kLists));
        auto fresh = std::make_unique<PreparedFrame>();  // buffers that grow (and move) during the frame
        PreparedFrame& f = rnd(2) ? *keep : *fresh;
        frame(f);
        std::printf("%d %016llx\n", i, (unsigned long long)hashFrame(f));
#ifdef SA2B_WAVE96_GX
        static FILE* const pic = std::getenv("W96_PIC") ? std::fopen(std::getenv("W96_PIC"), "wb") : nullptr;
        if (pic) { dumpPicture(f, pic); std::fflush(pic); }
#endif
        verts += f.verts.size(); draws += f.drawCount; miss += f.dlMisses;
    }
    std::fprintf(stderr, "mode %d: %d frames, %.0f vertices, %.0f draws, %.1f cache misses a frame", mode, frames,
                 double(verts) / frames, double(draws) / frames, double(miss) / frames);
#ifdef SA2B_WAVE91_GX
    if (mode) {
        std::fprintf(stderr, ", %.0f copies a frame, helper %.0f%%", double(s_copyJobs.total.load()) / frames,
                     100.0 * s_copyJobs.helped.load() / std::max(1u, s_copyJobs.total.load()));
        { std::lock_guard<std::mutex> l(mu); stop = true; }
        cv.notify_all();
        th.join();
    }
    // The video that stretches the 3D: only the boot intro's.
    static u32 base[256][32]{};
    g_relBasePtr = base; base[80][6] = 0x80BEB560u; g_relLinked[80] = true;
    u8* const ev = g_mem + 0xBEB560u;
    auto want = [&](const char* name, bool playing, bool expect) {
        std::memset(ev + 0x3B8, 0, 32); std::memcpy(ev + 0x3B8, name, std::strlen(name));
        ev[0x33B] = playing;
        if (isMovieStretchActiveCore1() != expect) { std::fprintf(stderr, "\nstretch WRONG for %s", name); std::exit(1); }
    };
    want("op360jp.m1v", true, true); want("op360us.m1v", true, true); want("op360jp.m1v", false, false);
    want("e015mva.m1v", true, false); want("e0409_m.sfd", true, false); want("", true, false);
    g_relLinked[80] = false; want("op360jp.m1v", true, false);
    s_movieLatest = 5; g_relLinked[80] = true; want("op360jp.m1v", false, true); want("e015mva.m1v", true, false);
    std::fprintf(stderr, ", stretch ok");
#endif
    std::fprintf(stderr, "\n");
    std::fflush(stdout);
    std::_Exit(0);
}
}  // namespace rt

int main(int argc, char** argv) { return rt::run(argc > 1 ? std::atoi(argv[1]) : 300, argc > 2 ? std::atoi(argv[2]) : 1, argc > 3 ? std::atoi(argv[3]) : 0); }
