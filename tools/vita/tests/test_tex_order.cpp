// Wave 77 test on the Mac: the real renderer (vita_gx.cpp, Core 2 side) is fed GX streams and the
// command list it makes for the GPU is executed on a model of the GL texture objects.
//  1. One texture used with several wrap modes: every quad must be drawn with its own texture, the
//     texels it had at that point of the stream, and its own wrap modes.
//  2. Chao message box in widescreen: the window (matrix of 80119FD8, y up) and the text (8011F57C,
//     y down) must land at the same place on the screen; real 3D matrices must never count as 2D.
// VITA_GX_SRC is the source under test (run_tex_order.sh can take an older one).
#include VITA_GX_SRC
// Wave 88 setting, defined in vita_event_fix.cpp (weak: older sources do not have it).
namespace rt { __attribute__((weak)) bool g_vitaEventShadowFix = true; }

#include <map>
#include <random>

namespace rt {
u8* g_mem;
std::atomic<bool> g_relLinked[256]{};
u32 (*g_relBasePtr)[32] = nullptr;
void log(const char*, ...) {}

namespace {
std::mt19937 rng(77);
u32 rnd(u32 n) { return rng() % n; }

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
    void vert(float x, float y, float z, float s, float t) {
        f32_(x); f32_(y); f32_(z); u32_(0xFFFFFFFFu); f32_(s); f32_(t);
    }
};

constexpr u32 kTexAddr = 0x00100000u, kDlAddr = 0x00200000u;
constexpr int kTex = 4, kDim = 32;
constexpr u32 kTexBytes = kDim * kDim * 2u;

void paint(int tex, u32 version) {  // RGB565, one colour: texture number and version
    const u16 c = __builtin_bswap16(u16((u32(tex) << 11) | (version & 0x7FFu)));
    for (u32 i = 0; i < kTexBytes; i += 2) std::memcpy(g_mem + kTexAddr + u32(tex) * 0x1000u + i, &c, 2);
}

void setup(Stream& s, float p2) {
    s.cp(0x50, (1u << 9) | (1u << 13));               // direct position, colour 0
    s.cp(0x60, 1u);                                   // direct texcoord 0
    s.cp(0x70, 1u | (4u << 1) | (1u << 13) | (5u << 14) | (1u << 21) | (4u << 22));
    s.xf(0x1018, {60u << 6});
    s.cp(0x30, 60u << 6);                             // position matrix 0, texture matrix identity
    s.xff(0x101A, {320.f, -240.f, 16777215.f, 662.f, 582.f, 16777215.f});
    s.xff(0x1020, {p2 * 0.75f, 0.f, p2, 0.f, -0.001f, -1.f});
    s.xf(0x1026, {0u});
    s.xf(0x1009, {1u});
    s.xf(0x100E, {1u, 1u, 1u, 1u});
    s.xf(0x103F, {1u});
    s.xf(0x1040, {5u << 7});
    s.bp(0x00, 1u | (1u << 4));
    s.bp(0xC0, (15u << 12) | (8u << 8) | (10u << 4) | 15u);
    s.bp(0xC1, (7u << 13) | (4u << 10) | (5u << 7) | (7u << 4));
    s.bp(0x30, kDim - 1); s.bp(0x31, kDim - 1);
    s.bp(0x40, 0x17u); s.bp(0x41, 0x18u);
}

void beginFrame(PreparedFrame& f) {  // as gxPrepThread
    f.reset();
    s_curPrep = &f;
    s_batchStartVert = s_batchVertCount = s_batchFirstIdx = s_batchIdxCount = 0;
    s_batchIndexed = false;
    s_batchStateGen = 0; s_batchStateDlKind = 0;
#ifdef SA2B_WAVE78_GX
    s_batchStateNonMtxGen = 0;
    s_prevDrawInfo = {};
#endif
    s_fsc.kind = 0; s_dlFsc.kind = 0;
    s_ren.drawStateGen++; s_ren.nonMtxGen++;
    s_ren.pendingClear = false;
    std::memset(s_ren.texMapValid, 0, sizeof(s_ren.texMapValid));
#ifdef SA2B_WAVE78_GX
    drainPendingFullTextures();
#endif
    executeClear(true);
}

void endFrame() {
    flushBatch();
#ifdef SA2B_WAVE78_GX
    coalesceOpaqueDraws();
#endif
    s_curPrep = nullptr;
}

struct Want { u16 colour; GLint s, t; };
struct Tex { u16 colour; GLint s, t; u16 w = 0, h = 0; bool mips = false; };
std::map<u32, Tex> g_gl;  // GL texture objects by slot

GLint glWrap(u32 w) { return w == 1u ? GL_REPEAT : w == 2u ? GL_MIRRORED_REPEAT : GL_CLAMP_TO_EDGE; }

u16 readUploadedRgb565(const PreparedFrame& f, const FrameCmd& c) {
    if (c.glType == GL_UNSIGNED_BYTE) {
        u32 p; std::memcpy(&p, f.texData.data() + c.dataOffset, 4);
        return u16((((p & 0xFFu) >> 3) << 11) | ((((p >> 8) & 0xFFu) >> 2) << 5) | (((p >> 16) & 0xFFu) >> 3));
    }
    u16 px; std::memcpy(&px, f.texData.data() + c.dataOffset, 2);
    return px;
}

// Runs the command list; returns the number of wrong quads.
void execute(const PreparedFrame& f, const std::vector<Want>& want, u32& seen, u32& badWrap, u32& badTexels, u32& draws) {
    for (const FrameCmd& c : f.cmds) {
        switch (c.type) {
        case FrameCmd::UploadTex: {
            g_gl[c.slot] = {readUploadedRgb565(f, c), c.wrapS, c.wrapT, c.w, c.h, c.genMips};
            break;
        }
        case FrameCmd::DeleteTex: g_gl.erase(c.slot); break;
        case FrameCmd::SamplerTex: g_gl.at(c.slot).s = c.wrapS; g_gl.at(c.slot).t = c.wrapT; break;
        case FrameCmd::Draw: {
            draws++;
            const auto it = g_gl.find(u32(c.state.texId));
            std::vector<u8> in(want.size());
            const u32 n = c.indexCount ? c.indexCount : c.vertCount;
            for (u32 k = 0; k < n; k++) {
                const u32 vi = c.firstVert + (c.indexCount ? f.indices.ptr[c.firstIndex + k] : k);
                in.at(size_t(f.verts.ptr[vi].x / 10.f)) = 1;
            }
            for (size_t q = 0; q < want.size(); q++) {
                if (!in[q]) continue;
                seen++;
                if (!c.state.textured || it == g_gl.end() || it->second.colour != want[q].colour) badTexels++;
                else if (it->second.s != want[q].s || it->second.t != want[q].t) badWrap++;
            }
            break;
        }
        default: break;
        }
    }
}

int wrapTest(u32 frames, bool rewrite) {
    u32 version[kTex] = {};
    for (int t = 0; t < kTex; t++) paint(t, 0);
    PreparedFrame f;
    u32 seen = 0, badWrap = 0, badTexels = 0, draws = 0, quads = 0;
    for (u32 fr = 0; fr < frames; fr++) {
        beginFrame(f);
        std::vector<Want> want;
        Stream s0;
        setup(s0, 1.5f);
        s0.xff(0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
        replayStream(s0.b.data(), s0.b.size(), true, true, 0);
        u32 mode[8], held[8];
        for (int m = 0; m < 8; m++) { mode[m] = ~0u; held[m] = 0; }
        u32 map = 0;
        const u32 n = 1u + rnd(40);
        for (u32 q = 0; q < n; q++) {
            Stream s;
            if (q == 0 || rnd(4) == 0) map = rnd(2);
            if (mode[map] == ~0u || rnd(3) != 0) {  // new material on this map
                if (mode[map] == ~0u || rnd(3) == 0) held[map] = rnd(kTex);
                mode[map] = rnd(3) | (rnd(3) << 2);
                s.bp(0x80 + map, mode[map] | 0x10u | (4u << 5));
                s.bp(0x88 + map, (kDim - 1) | ((kDim - 1) << 10) | (4u << 20));
                s.bp(0x94 + map, (kTexAddr + held[map] * 0x1000u) >> 5);
            }
            s.bp(0x28, map | (1u << 6));
            if (rnd(6) == 0) s.bp(0x40, rnd(2) ? 0x17u : 0x07u);  // another state change splits the batch
            if (rewrite && rnd(12) == 0) {  // the game rewrites a texture in place (text, video)
                const u32 t = rnd(kTex);
                // What was drawn before must be in the list already: the texels are read at draw time.
                replayStream(s.b.data(), s.b.size(), true, true, 0);
                s.b.clear();
                paint(int(t), ++version[t]);
                const u32 lo = kTexAddr + t * 0x1000u;
                s_texDirty[0].store((u64(lo) << 32) | (lo + kTexBytes));
                s_texDirtyPending.store(1u);
                for (int m = 0; m < 8; m++) {
                    if (mode[m] == ~0u || held[m] != t) continue;
                    s.bp(0x88 + u32(m), (kDim - 1) | ((kDim - 1) << 10) | (4u << 20) | 0x800000u);  // reload, as GXLoadTexObj
                    s.bp(0x88 + u32(m), (kDim - 1) | ((kDim - 1) << 10) | (4u << 20));
                }
            }
            const u32 strips = 1u + rnd(2);
            const u32 first = u32(want.size());
            u32 kind = strips;
            Stream prim;
            for (u32 k = 0; k < strips; k++) {
                const float x = float(want.size()) * 10.f + 1.f;
                const bool strip = rnd(2) != 0;
                kind = kind * 2u + u32(strip);
                prim.u8_(strip ? 0x98 : 0x80); prim.u16_(4);
                prim.vert(x, 0, -10, 0, 0); prim.vert(x + 1, 0, -10, 4, 0);
                prim.vert(x + (strip ? 0 : 1), 1, -10, strip ? 0.f : 4.f, 4);
                prim.vert(x + (strip ? 1 : 0), 1, -10, strip ? 4.f : 0.f, 4);
                want.push_back({u16((held[map] << 11) | (version[held[map]] & 0x7FFu)),
                                glWrap(mode[map] & 3u), glWrap(mode[map] >> 2)});
                quads++;
            }
            if (rnd(2)) {  // through a display list (one address per content: the game's lists are fixed)
                const u32 a = kDlAddr + (first * 16u + kind) * 0x200u;
                std::memcpy(g_mem + a, prim.b.data(), prim.b.size());
                s.u8_(0x40); s.u32_(a); s.u32_(u32(prim.b.size()));
            } else {
                s.b.insert(s.b.end(), prim.b.begin(), prim.b.end());
            }
            replayStream(s.b.data(), s.b.size(), true, true, 0);
        }
        endFrame();
        execute(f, want, seen, badWrap, badTexels, draws);
    }
    std::printf("%s: %u quads, %u drawn, %u with the wrong wrap mode, %u with the wrong texels, %.1f draws a frame\n",
                rewrite ? "textures rewritten in place" : "wrap modes                 ", quads, seen, badWrap, badTexels,
                double(draws) / frames);
    return seen != quads || badWrap || badTexels;
}

// Screen x, y (0..1) of the first vertex of the only draw.
bool project(const PreparedFrame& f, float out[2]) {
    for (const FrameCmd& c : f.cmds) {
        if (c.type != FrameCmd::Draw) continue;
        const BatchVertex& v = f.verts.ptr[c.firstVert + (c.indexCount ? f.indices.ptr[c.firstIndex] : 0u)];
        float p[4] = {v.x, v.y, v.z, 1.f}, e[4], q[4];
        for (int i = 0; i < 4; i++) {
            e[i] = p[i];
            if (c.state.hasMv) e[i] = c.state.mv[i] * p[0] + c.state.mv[4 + i] * p[1] + c.state.mv[8 + i] * p[2] + c.state.mv[12 + i];
        }
        for (int i = 0; i < 4; i++)
            q[i] = c.state.proj[i] * e[0] + c.state.proj[4 + i] * e[1] + c.state.proj[8 + i] * e[2] + c.state.proj[12 + i] * e[3];
        out[0] = (float(c.state.vpX) + float(c.state.vpW) * (0.5f + 0.5f * q[0] / q[3])) / float(s_fbW);
        out[1] = (float(c.state.vpY) + float(c.state.vpH) * (0.5f + 0.5f * q[1] / q[3])) / float(s_fbH);
        return true;
    }
    return false;
}

int boxTest() {
    s_fbW = 960; s_fbH = 544;
    paint(0, 0);
    int bad = 0;
    float worst = 0.f;
    for (int run = 0; run < 2000; run++) {
        const float p2 = 1.f + float(rnd(1000)) / 500.f;
        const float a = 1.f / (240.f * p2), z = -1.f / (1.f + float(rnd(100)));
        const float X = float(rnd(640)), Y = float(rnd(480));
        float at[2][2];
        for (int up = 0; up < 2; up++) {
            PreparedFrame f;
            beginFrame(f);
            Stream s;
            setup(s, p2);
            s.bp(0x28, 1u << 6);
            s.bp(0x80, 0x10u | (4u << 5));
            s.bp(0x88, (kDim - 1) | ((kDim - 1) << 10) | (4u << 20));
            s.bp(0x94, kTexAddr >> 5);
            // Formulas of 8011F57C (text) and 80119FD8 (window), 640x480, aspect 4/3.
            if (up) s.xff(0, {-a, 0, 320 * a, 0, 0, -a, 240 * a, 0, 0, 0, 1, 0});
            else s.xff(0, {-a, 0, 320 * a, 0, 0, a, -240 * a, 0, 0, 0, 1, 0});
            const float y = up ? 480.f - Y : Y;
            s.u8_(0x98); s.u16_(4);
            s.vert(X * z, y * z, z, 0, 0); s.vert((X + 9) * z, y * z, z, 1, 0);
            s.vert(X * z, (y + 9) * z, z, 0, 1); s.vert((X + 9) * z, (y + 9) * z, z, 1, 1);
            replayStream(s.b.data(), s.b.size(), true, true, 0);
            endFrame();
            if (!project(f, at[up])) return 1;
        }
        const float d = std::fabs(at[0][0] - at[1][0]) * 960.f, e = std::fabs(at[0][1] - at[1][1]) * 544.f;
        const float g = std::fabs(at[0][0] - X / 640.f) * 960.f;
        worst = std::max({worst, d, e, g});
        if (d > 0.5f || e > 0.5f || g > 0.5f) bad++;
    }
    std::printf("Chao box 16:9: window against text, %d of 2000 points apart, worst %.1f pixels\n", bad, double(worst));

    // Real 3D: rotation (or none), scale with or without mirror, any translation.
    u32 wrong = 0;
    std::uniform_real_distribution<float> U(-1.f, 1.f);
    for (int run = 0; run < 1000000; run++) {
        const bool still = rnd(2) != 0;
        float q[4] = {U(rng), U(rng), U(rng), U(rng)};
        const float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]) + 1e-9f;
        for (float& x : q) x /= l;
        if (still) { q[0] = 1; q[1] = q[2] = q[3] = 0; }
        const float w = q[0], x = q[1], y = q[2], z = q[3];
        const float r[9] = {1 - 2 * (y * y + z * z), 2 * (x * y - w * z), 2 * (x * z + w * y),
                            2 * (x * y + w * z), 1 - 2 * (x * x + z * z), 2 * (y * z - w * x),
                            2 * (x * z - w * y), 2 * (y * z + w * x), 1 - 2 * (x * x + y * y)};
        const float k[3] = {rnd(2) ? 1.f : U(rng) * 4.f, rnd(2) ? 1.f : U(rng) * 4.f, rnd(2) ? 1.f : U(rng) * 4.f};
        for (int i = 0; i < 3; i++) {
            for (int j = 0; j < 3; j++) { const float v = r[i * 3 + j] * k[j]; std::memcpy(&s_ren.xf[u32(i * 4 + j)], &v, 4); }
            const float t = U(rng) * 500.f;
            std::memcpy(&s_ren.xf[u32(i * 4 + 3)], &t, 4);
        }
        wrong += isNinja2DMatrix(s_ren, 0);
    }
    std::printf("3D matrices taken for 2D: %u of 1000000\n", wrong);
    return bad || wrong;
}

#ifdef SA2B_WAVE78_GX
void resetCacheForTest() {
    s_texLru.clear();
    s_texMap.clear();
    std::memset(s_slotEntry, 0, sizeof(s_slotEntry));
    s_pendingFullTex.clear();
    resetOpaqueEpochState();
    std::memset(s_texPageCount, 0, sizeof(s_texPageCount));
    for (auto& h : s_texPageHot) h.store(0u, std::memory_order_relaxed);
    clearFastTexCache();
    s_freeTexSlots.clear();
    for (u32 i = kMaxTexCacheEntries; i >= 1u; i--) s_freeTexSlots.push_back(u16(i));
    s_texCacheBytes = 0;
    g_gl.clear();
    s_ren.reset();
}

struct DrawnTri {
    int phase = 0;  // 0: opaque epoch 1, 1: translucent barrier, 2: opaque epoch 2, 3: ninja2D
    u16 colour = 0;
    GLint wrapS = 0, wrapT = 0;
    bool blend = false;
    float sx[3]{}, sy[3]{}, sz[3]{};
};

void projectVert(const FrameCmd& c, const BatchVertex& v, float& ox, float& oy, float& oz) {
    float p[4] = {v.x, v.y, v.z, 1.f}, e[4], q[4];
    for (int i = 0; i < 4; i++) {
        e[i] = c.state.hasMv
                   ? (c.state.mv[i] * p[0] + c.state.mv[4 + i] * p[1] + c.state.mv[8 + i] * p[2] + c.state.mv[12 + i])
                   : p[i];
    }
    for (int i = 0; i < 4; i++) {
        q[i] = c.state.proj[i] * e[0] + c.state.proj[4 + i] * e[1] + c.state.proj[8 + i] * e[2] + c.state.proj[12 + i] * e[3];
    }
    ox = float(c.state.vpX) + float(c.state.vpW) * (0.5f + 0.5f * q[0] / q[3]);
    oy = float(c.state.vpY) + float(c.state.vpH) * (0.5f + 0.5f * q[1] / q[3]);
    oz = q[2] / q[3];
}

// Wave 78 test 1: Weapons Bed carrier deck pattern (36 jets x 14 opaque meshes cycling 3 textures +
// translucent barrier + post-barrier opaque draws + 2D window) must collapse draw calls while keeping
// projected vertices, wrap modes, and barrier order identical to merge_opaque = 0.
int opaqueMergeTest() {
    s_fbW = 960; s_fbH = 544;
    for (int t = 0; t < 4; t++) paint(t, 10u + u32(t));

    auto buildSceneStream = [](Stream& s) {
        setup(s, 1.6f);
        s.bp(0x28, 1u << 6);
        // 36 multi-part objects x 14 meshes = 504 opaque 3D draws cycling 3 textures & 2 wrap modes,
        // each with its own 3x4 modelview matrix in a display list (so dlVclrHw uses hasMv = true).
        for (u32 obj = 0; obj < 36; obj++) {
            for (u32 part = 0; part < 14; part++) {
                const u32 idx = obj * 14u + part;
                const u32 tex = idx % 3u;
                const u32 wrap = (part == 13u) ? 0u : 1u;  // 13 repeating + 1 clamped per object
                s.bp(0x80, wrap | (wrap << 2) | 0x10u | (4u << 5));
                s.bp(0x88, (kDim - 1) | ((kDim - 1) << 10) | (4u << 20));
                s.bp(0x94, (kTexAddr + tex * 0x1000u) >> 5);
                const float ang = float(idx) * 0.17f;
                const float cs = std::cos(ang), sn = std::sin(ang);
                const float tx = -40.f + float(obj) * 2.2f, ty = -15.f + float(part) * 2.1f, tz = -30.f - float(obj % 5u) * 4.f;
                s.xff(0, {cs, -sn, 0.f, tx, sn, cs, 0.f, ty, 0.f, 0.f, 1.f, tz});

                Stream prim;
                prim.u8_(0x98); prim.u16_(4);
                prim.vert(0.f, 0.f, 0.f, 0.f, 0.f);
                prim.vert(1.f, 0.f, 0.f, 1.f, 0.f);
                prim.vert(0.f, 1.f, 0.f, 0.f, 1.f);
                prim.vert(1.f, 1.f, 0.f, 1.f, 1.f);
                const u32 dlA = kDlAddr + (0x100u + part) * 0x100u;
                std::memcpy(g_mem + dlA, prim.b.data(), prim.b.size());
                s.u8_(0x40); s.u32_(dlA); s.u32_(u32(prim.b.size()));
            }
        }
        // Translucent barrier (4 blended quads, tag z around -12)
        s.bp(0x40, 0x07u);  // depth test on, depth write off
        s.bp(0x41, 0x19u | (4u << 8) | (5u << 5));  // blend on
        for (u32 b = 0; b < 4; b++) {
            const u32 tex = b % 3u;
            s.bp(0x80, 0x10u | (4u << 5));
            s.bp(0x88, (kDim - 1) | ((kDim - 1) << 10) | (4u << 20));
            s.bp(0x94, (kTexAddr + tex * 0x1000u) >> 5);
            s.xff(0, {1.f, 0.f, 0.f, float(b) * 3.f, 0.f, 1.f, 0.f, 2.f, 0.f, 0.f, 1.f, -12.f});
            s.u8_(0x98); s.u16_(4);
            s.vert(0.f, 0.f, 0.f, 0.f, 0.f); s.vert(1.f, 0.f, 0.f, 1.f, 0.f);
            s.vert(0.f, 1.f, 0.f, 0.f, 1.f); s.vert(1.f, 1.f, 0.f, 1.f, 1.f);
        }
        // Second opaque epoch after the translucent barrier (6 draws across 2 textures)
        s.bp(0x40, 0x17u);
        s.bp(0x41, 0x18u);
        for (u32 k = 0; k < 6; k++) {
            const u32 tex = k % 2u;
            s.bp(0x80, 1u | (1u << 2) | 0x10u | (4u << 5));
            s.bp(0x88, (kDim - 1) | ((kDim - 1) << 10) | (4u << 20));
            s.bp(0x94, (kTexAddr + tex * 0x1000u) >> 5);
            s.xff(0, {1.f, 0.f, 0.f, float(k) * 4.f, 0.f, 1.f, 0.f, -6.f, 0.f, 0.f, 1.f, -18.f});
            s.u8_(0x98); s.u16_(4);
            s.vert(0.f, 0.f, 0.f, 0.f, 0.f); s.vert(1.f, 0.f, 0.f, 1.f, 0.f);
            s.vert(0.f, 1.f, 0.f, 0.f, 1.f); s.vert(1.f, 1.f, 0.f, 1.f, 1.f);
        }
        // Ninja 2D window quad at the very end (must stay a barrier after epoch 2)
        const float a = 1.f / (240.f * 1.6f);
        s.bp(0x80, 0x10u | (4u << 5));
        s.bp(0x88, (kDim - 1) | ((kDim - 1) << 10) | (4u << 20));
        s.bp(0x94, (kTexAddr + 3u * 0x1000u) >> 5);
        s.xff(0, {-a, 0.f, 320.f * a, 0.f, 0.f, a, -240.f * a, 0.f, 0.f, 0.f, 1.f, 0.f});
        s.u8_(0x98); s.u16_(4);
        s.vert(-100.f, -100.f, -1.f, 0.f, 0.f); s.vert(-110.f, -100.f, -1.f, 1.f, 0.f);
        s.vert(-100.f, -110.f, -1.f, 0.f, 1.f); s.vert(-110.f, -110.f, -1.f, 1.f, 1.f);
    };

    auto captureTris = [&](bool mergeOn, u32& outDrawCmds, std::vector<DrawnTri>& tris) {
        resetCacheForTest();
        g_vitaMergeOpaque = mergeOn;
        Stream s;
        buildSceneStream(s);
        PreparedFrame f;
        // Run 2 frames so the display-list cache is warm (exercises dlVclrHw hasMv = true on frame 2).
        for (int pass = 0; pass < 2; pass++) {
            tris.clear();
            outDrawCmds = 0;
            beginFrame(f);
            replayStream(s.b.data(), s.b.size(), true, true, 0);
            endFrame();
            int phase = 0;
            for (const FrameCmd& c : f.cmds) {
                if (c.type == FrameCmd::UploadTex) {
                    g_gl[c.slot] = {readUploadedRgb565(f, c), c.wrapS, c.wrapT, c.w, c.h, c.genMips};
                } else if (c.type == FrameCmd::DeleteTex) {
                    g_gl.erase(c.slot);
                } else if (c.type == FrameCmd::SamplerTex) {
                    g_gl.at(c.slot).s = c.wrapS;
                    g_gl.at(c.slot).t = c.wrapT;
                } else if (c.type == FrameCmd::Draw) {
                    outDrawCmds++;
                    if (c.state.blendEnable) phase = std::max(phase, 1);
                    else if (c.state.ninja2D) phase = std::max(phase, 3);
                    else if (phase == 1) phase = 2;
                    const Tex& tx = g_gl.at(u32(c.state.texId));
                    for (u32 i = 0; i + 2u < c.indexCount; i += 3u) {
                        DrawnTri dt{};
                        dt.phase = phase;
                        dt.colour = tx.colour;
                        dt.wrapS = tx.s;
                        dt.wrapT = tx.t;
                        dt.blend = c.state.blendEnable;
                        for (int v = 0; v < 3; v++) {
                            const BatchVertex& bv = f.verts.ptr[c.firstVert + f.indices.ptr[c.firstIndex + i + u32(v)]];
                            projectVert(c, bv, dt.sx[v], dt.sy[v], dt.sz[v]);
                        }
                        tris.push_back(dt);
                    }
                }
            }
        }
    };

    u32 rawDraws = 0, mergedDraws = 0;
    std::vector<DrawnTri> refTris, gotTris;
    captureTris(false, rawDraws, refTris);
    captureTris(true, mergedDraws, gotTris);
    resetCacheForTest();

    if (refTris.size() != gotTris.size() || refTris.empty()) {
        std::printf("opaque merge: triangle count mismatch (%zu vs %zu)\n", refTris.size(), gotTris.size());
        return 1;
    }

    // Within each phase, match every merged triangle to its reference triangle (order across different
    // textures in an opaque phase is grouped by texture; barrier phases 0 < 1 < 2 < 3 must never cross).
    int orderErr = 0, matchErr = 0;
    for (size_t i = 1; i < gotTris.size(); i++) {
        if (gotTris[i].phase < gotTris[i - 1].phase) orderErr++;
    }
    std::vector<u8> used(refTris.size(), 0);
    float worstPx = 0.f;
    for (const DrawnTri& g : gotTris) {
        int best = -1;
        float bestErr = 1e9f;
        for (size_t r = 0; r < refTris.size(); r++) {
            if (used[r]) continue;
            const DrawnTri& t = refTris[r];
            if (t.phase != g.phase || t.colour != g.colour || t.wrapS != g.wrapS || t.wrapT != g.wrapT || t.blend != g.blend)
                continue;
            float err = 0.f;
            for (int v = 0; v < 3; v++) {
                err = std::max({err, std::fabs(t.sx[v] - g.sx[v]), std::fabs(t.sy[v] - g.sy[v]),
                                std::fabs(t.sz[v] - g.sz[v]) * 544.f});
            }
            if (err < bestErr) {
                bestErr = err;
                best = int(r);
                if (err < 1e-4f) break;
            }
        }
        if (best < 0 || bestErr > 0.02f) {
            matchErr++;
        } else {
            used[size_t(best)] = 1u;
            worstPx = std::max(worstPx, bestErr);
        }
    }
    std::printf("opaque 3D coalescing       : %u -> %u draws (%zu tris, %d order errs, %d vertex errs, worst %.4f px)\n",
                rawDraws, mergedDraws, gotTris.size(), orderErr, matchErr, double(worstPx));
    return (mergedDraws > 20u) || (rawDraws < 500u) || orderErr != 0 || matchErr != 0;
}

// Wave 78 test 2: Dry Lagoon 23-texture burst (128x128 RGB565 = 32 KB each = 736 KB total) after a
// warm cache (>= 32 entries) must spread full decodes across frames at <= 256 KB/frame while drawing
// every quad with the right colour and wrap mode on Frame 0 (via 16x16 proxies) and draining to full
// resolution + mipmaps over the next frames, including an in-place texture rewrite while queued.
int burstSpreadTest() {
    resetCacheForTest();
    g_vitaMergeOpaque = true;
    g_vitaTexBurstSpread = true;
    g_vitaMipmaps = 2;

    constexpr u32 kWarmBase = 0x00400000u;
    constexpr u32 kBurstBase = 0x00600000u;
    constexpr u32 kBurstDim = 128u;
    constexpr u32 kBurstStride = 0x10000u;
    constexpr u32 kBurstTexBytes = kBurstDim * kBurstDim * 2u;  // 32 KB RGB565

    auto paintSolid565 = [](u32 addr, u32 bytes, u16 val) {
        const u16 be = __builtin_bswap16(val);
        for (u32 off = 0; off < bytes; off += 2u) std::memcpy(g_mem + addr + off, &be, 2);
    };

    // Frame W: warm the cache with 36 distinct 32x32 textures (>= kTexSpreadWarmCacheMin = 32).
    for (u32 i = 0; i < 36u; i++) {
        paintSolid565(kWarmBase + i * 0x1000u, kTexBytes, u16(0x0100u + i));
    }
    {
        PreparedFrame wf;
        beginFrame(wf);
        Stream s;
        setup(s, 1.5f);
        s.xff(0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
        s.bp(0x28, 1u << 6);
        for (u32 i = 0; i < 36u; i++) {
            s.bp(0x80, 0x10u | (4u << 5));
            s.bp(0x88, (kDim - 1) | ((kDim - 1) << 10) | (4u << 20));
            s.bp(0x94, (kWarmBase + i * 0x1000u) >> 5);
            const float x = float(i) * 10.f + 1.f;
            s.u8_(0x98); s.u16_(4);
            s.vert(x, 0, -10, 0, 0); s.vert(x + 1, 0, -10, 1, 0);
            s.vert(x, 1, -10, 0, 1); s.vert(x + 1, 1, -10, 1, 1);
        }
        replayStream(s.b.data(), s.b.size(), true, true, 0);
        endFrame();
        std::vector<Want> dummy(36);
        for (u32 i = 0; i < 36u; i++) dummy[i] = {u16(0x0100u + i), GL_CLAMP_TO_EDGE, GL_CLAMP_TO_EDGE};
        u32 sn = 0, bw = 0, bt = 0, dr = 0;
        execute(wf, dummy, sn, bw, bt, dr);
        if (sn != 36u || bw || bt) return 1;
    }

    // Prepare 23 new 128x128 textures (19 tiling -> mipmapped, 4 clamped -> no mipmaps).
    u16 texColour[23];
    for (u32 i = 0; i < 23u; i++) {
        texColour[i] = u16(((i & 0x1Fu) << 11) | ((i * 3u + 5u) & 0x7FFu));
        paintSolid565(kBurstBase + i * kBurstStride, kBurstTexBytes, texColour[i]);
    }

    u32 f0Full = 0, f0Proxy = 0, totalDrained = 0, maxFrameMips = 0;
    u32 badWrap = 0, badTex = 0;
    for (u32 fr = 0; fr < 6u; fr++) {
        // Before Frame 1, rewrite burst texture #20 in-place while it is still a queued 16x16 proxy!
        if (fr == 1u) {
            texColour[20] = u16((20u << 11) | 0x555u);
            paintSolid565(kBurstBase + 20u * kBurstStride, kBurstTexBytes, texColour[20]);
            const u32 lo = kBurstBase + 20u * kBurstStride;
            s_texDirty[0].store((u64(lo) << 32) | (lo + kBurstTexBytes));
            s_texDirtyPending.store(1u);
        }

        PreparedFrame bf;
        beginFrame(bf);
        Stream s;
        setup(s, 1.5f);
        s.bp(0x30, kBurstDim - 1u); s.bp(0x31, kBurstDim - 1u);
        s.xff(0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
        s.bp(0x28, 1u << 6);

        std::vector<Want> want;
        for (u32 i = 0; i < 23u; i++) {
            const u32 wrap = (i < 19u) ? 1u : 0u;  // 19 REPEAT (mipmapped), 4 CLAMP (no mipmaps)
            s.bp(0x80, wrap | (wrap << 2) | 0x10u | (4u << 5));
            s.bp(0x88, (kBurstDim - 1u) | ((kBurstDim - 1u) << 10) | (4u << 20));
            s.bp(0x94, (kBurstBase + i * kBurstStride) >> 5);
            const float x = float(want.size()) * 10.f + 1.f;
            s.u8_(0x98); s.u16_(4);
            s.vert(x, 0, -10, 0, 0); s.vert(x + 1, 0, -10, 2, 0);
            s.vert(x, 1, -10, 0, 2); s.vert(x + 1, 1, -10, 2, 2);
            want.push_back({texColour[i], glWrap(wrap), glWrap(wrap)});

            // Also draw texture #12 a second time with MIRRORED_REPEAT to test wrap changes on a proxy!
            if (i == 12u) {
                s.bp(0x80, 2u | (2u << 2) | 0x10u | (4u << 5));
                const float x2 = float(want.size()) * 10.f + 1.f;
                s.u8_(0x98); s.u16_(4);
                s.vert(x2, 0, -10, 0, 0); s.vert(x2 + 1, 0, -10, 2, 0);
                s.vert(x2, 1, -10, 0, 2); s.vert(x2 + 1, 1, -10, 2, 2);
                want.push_back({texColour[i], GL_MIRRORED_REPEAT, GL_MIRRORED_REPEAT});
            }
        }
        replayStream(s.b.data(), s.b.size(), true, true, 0);
        endFrame();

        if (fr == 0u) {
            f0Full = bf.texNewFull;
            f0Proxy = bf.texNewProxy;
        }
        totalDrained += bf.texDeferredFull;
        maxFrameMips = std::max(maxFrameMips, bf.texMips);

        u32 sn = 0, dr = 0;
        execute(bf, want, sn, badWrap, badTex, dr);
        if (sn != want.size()) return 1;
    }

    // Also test 16 small 64x64 mipmapped textures (total 128 KB < 256 KB): the mipmap-count cap must
    // still spread them to <= kTexSpreadMaxMips per frame (reproducing Weapons Bed 01:38.847).
    constexpr u32 kSmallBase = 0x00800000u;
    constexpr u32 kSmallDim = 64u;
    constexpr u32 kSmallBytes = kSmallDim * kSmallDim * 2u;  // 8 KB each -> 16 * 8 KB = 128 KB
    for (u32 i = 0; i < 16u; i++) {
        paintSolid565(kSmallBase + i * 0x4000u, kSmallBytes, u16(((i + 3u) << 11) | 0x321u));
    }
    u32 smallMaxMips = 0;
    for (u32 fr = 0; fr < 5u; fr++) {
        PreparedFrame sf;
        beginFrame(sf);
        Stream s;
        setup(s, 1.5f);
        s.bp(0x30, kSmallDim - 1u); s.bp(0x31, kSmallDim - 1u);
        s.xff(0, {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0});
        s.bp(0x28, 1u << 6);
        std::vector<Want> want;
        for (u32 i = 0; i < 16u; i++) {
            s.bp(0x80, 1u | (1u << 2) | 0x10u | (4u << 5));
            s.bp(0x88, (kSmallDim - 1u) | ((kSmallDim - 1u) << 10) | (4u << 20));
            s.bp(0x94, (kSmallBase + i * 0x4000u) >> 5);
            const float x = float(i) * 10.f + 1.f;
            s.u8_(0x98); s.u16_(4);
            s.vert(x, 0, -10, 0, 0); s.vert(x + 1, 0, -10, 2, 0);
            s.vert(x, 1, -10, 0, 2); s.vert(x + 1, 1, -10, 2, 2);
            want.push_back({u16(((i + 3u) << 11) | 0x321u), GL_REPEAT, GL_REPEAT});
        }
        replayStream(s.b.data(), s.b.size(), true, true, 0);
        endFrame();
        smallMaxMips = std::max(smallMaxMips, sf.texMips);
        u32 sn = 0, dr = 0;
        execute(sf, want, sn, badWrap, badTex, dr);
        if (sn != want.size()) return 1;
    }

    u32 stillProxy = 0, badMips = 0;
    for (const TexEntry& e : s_texLru) {
        if (e.key.w == kBurstDim) {
            const Tex& glt = g_gl.at(e.slot);
            if (e.pendingFull || glt.w != kBurstDim || glt.h != kBurstDim) stillProxy++;
            const bool expectMips = (e.key.addr < kBurstBase + 19u * kBurstStride);
            if (glt.mips != expectMips || e.hasMips != expectMips) badMips++;
        } else if (e.key.w == kSmallDim) {
            const Tex& glt = g_gl.at(e.slot);
            if (e.pendingFull || glt.w != kSmallDim || glt.h != kSmallDim) stillProxy++;
            if (!glt.mips || !e.hasMips) badMips++;
        }
    }
    resetCacheForTest();
    std::printf("texture burst spread       : frame0 %u full + %u proxies, %u drained, maxMips %u/%u, %u stuck, %u mip errs, %u wrap/%u tex errs\n",
                f0Full, f0Proxy, totalDrained, maxFrameMips, smallMaxMips, stillProxy, badMips, badWrap, badTex);
    return (f0Full != 8u) || (f0Proxy != 15u) || (maxFrameMips > kTexSpreadMaxMips) ||
           (smallMaxMips > kTexSpreadMaxMips) || !s_pendingFullTex.empty() ||
           stillProxy != 0u || badMips != 0u || badWrap != 0u || badTex != 0u;
}

// Wave 79 regression test: two >=48-vertex opaque strips using FastStripCache with hwMv=true and
// different PosMtx transforms (the exact pattern animated characters in eventD use).
// flushBatch() must NOT clear s_batchState.hasMv, or tryRefreshFscMatrix() leaves strip 2 untransformed!
int fscHwMvRefreshTest() {
    resetCacheForTest();
    s_fbW = 960; s_fbH = 544;
    paint(0, 7);

    auto runPass = [&](bool mergeOn, float outPos[2][2]) {
        resetCacheForTest();
        g_vitaMergeOpaque = mergeOn;
        PreparedFrame f;
        beginFrame(f);
        Stream s;
        setup(s, 1.5f);
        s.bp(0x28, 1u << 6);
        s.bp(0x80, 1u | (1u << 2) | 0x10u | (4u << 5));
        s.bp(0x88, (kDim - 1) | ((kDim - 1) << 10) | (4u << 20));
        s.bp(0x94, kTexAddr >> 5);
        // Strip 1: 48 verts (>= 48 triggers s_fsc.hwMv = true), PosMtx translates to (-5, 2, -20)
        s.xff(0, {1, 0, 0, -5.f, 0, 1, 0, 2.f, 0, 0, 1, -20.f});
        s.u8_(0x98); s.u16_(48);
        for (int i = 0; i < 48; i++) s.vert(float(i & 1), float(i >> 1) * 0.1f, 0.f, float(i & 1), float(i >> 1) * 0.1f);
        // Strip 2: PosMtx-only change (triggers tryRefreshFscMatrix with c.hwMv == true!) -> (+7, -3, -25)
        s.xff(0, {1, 0, 0, 7.f, 0, 1, 0, -3.f, 0, 0, 1, -25.f});
        s.u8_(0x98); s.u16_(48);
        for (int i = 0; i < 48; i++) s.vert(float(i & 1), float(i >> 1) * 0.1f, 0.f, float(i & 1), float(i >> 1) * 0.1f);
        replayStream(s.b.data(), s.b.size(), true, true, 0);
        endFrame();

        // Project vertex 0 of Strip 1 (vert index 0) and vertex 0 of Strip 2 (vert index 48)
        int seen = 0;
        for (const FrameCmd& c : f.cmds) {
            if (c.type != FrameCmd::Draw) continue;
            for (u32 k = 0; k < c.indexCount; k++) {
                const u32 vi = c.firstVert + f.indices.ptr[c.firstIndex + k];
                if (vi == 0u && (seen & 1) == 0) {
                    float oz;
                    projectVert(c, f.verts.ptr[vi], outPos[0][0], outPos[0][1], oz);
                    seen |= 1;
                } else if (vi == 48u && (seen & 2) == 0) {
                    float oz;
                    projectVert(c, f.verts.ptr[vi], outPos[1][0], outPos[1][1], oz);
                    seen |= 2;
                }
            }
        }
        return seen == 3;
    };

    float refP[2][2]{}, gotP[2][2]{};
    const bool ok1 = runPass(false, refP);
    const bool ok2 = runPass(true, gotP);
    resetCacheForTest();
    const float err0 = std::max(std::fabs(refP[0][0] - gotP[0][0]), std::fabs(refP[0][1] - gotP[0][1]));
    const float err1 = std::max(std::fabs(refP[1][0] - gotP[1][0]), std::fabs(refP[1][1] - gotP[1][1]));
    std::printf("fsc hwMv matrix refresh    : strip0 err %.4f px, strip1 err %.4f px\n", double(err0), double(err1));
    return (!ok1 || !ok2 || !std::isfinite(err0) || !std::isfinite(err1) || err0 > 0.02f || err1 > 0.02f);
}

// Wave 86: While a full-screen 16:9 Sofdec movie is active (movieStretch=true), 3D perspective
// projection must match the stretched 16:9 video 1:1 (no 4:3/16:9 narrowing), and revert to true
// widescreen FOV widening as soon as movieStretch=false.
int movieWideAlignTest() {
    s_fbW = 960;
    s_fbH = 544;
    RenState r;
    r.reset();
    auto putF = [&](u32 idx, float v) {
        u32 b;
        std::memcpy(&b, &v, 4);
        r.xf[idx] = b;
    };
    putF(0x101Au, 320.f);
    putF(0x101Bu, -240.f);
    putF(0x101Du, 342.f + 320.f);
    putF(0x101Eu, 342.f + 240.f);
    putF(0x1020u, 1.5f);  // perspective p0
    putF(0x1022u, 2.0f);  // perspective p2
    r.xf[0x1026u] = 0u;   // perspective

    GlPipelineState stWide{}, stMovie{};
    buildPipelineStateBase(r, true, false, stWide, false);
    buildPipelineStateBase(r, true, false, stMovie, true);
    const float expectedWide = 1.5f * ((4.f / 3.f) / (960.f / 544.f));
    const float errWide = std::fabs(stWide.proj[0] - expectedWide);
    const float errMovie = std::fabs(stMovie.proj[0] - 1.5f);
    std::printf("movie 16:9 3D alignment    : wide=%.4f (err %.5f), movie=%.4f (err %.5f)\n",
                double(stWide.proj[0]), double(errWide), double(stMovie.proj[0]), double(errMovie));
    return (errWide > 1e-4f || errMovie > 1e-4f || stMovie.vpW != 960 || stMovie.vpX != 0);
}
#endif
}  // namespace

int run() {
    g_mem = static_cast<u8*>(std::calloc(1, kHostMemSize + 0x10000));
    for (u32 i = kMaxTexCacheEntries; i >= 1u; i--) s_freeTexSlots.push_back(u16(i));
    s_tex16Bit = true;
    s_cgReady = true;
    int r = 0;
    r |= wrapTest(4000, false);
    r |= wrapTest(4000, true);
    r |= boxTest();
#ifdef SA2B_WAVE78_GX
    r |= opaqueMergeTest();
    r |= burstSpreadTest();
    r |= fscHwMvRefreshTest();
    r |= movieWideAlignTest();
#endif
#ifdef SA2B_WAVE88_GX
    {
        u8 tex[512];
        for (u32 i = 0; i < 512u; i++) tex[i] = (i & 7u) == 3u ? 1u : 0u;
        std::vector<u32> px(1024);
        decodeGxTexture(tex, sizeof(tex), 0xEu, 32u, 32u, nullptr, 0u, 0u, px.data());
        const bool on = px[0] == 0xB6000000u && px[31u * 32u] == 0u;
        g_vitaEventShadowFix = false;
        decodeGxTexture(tex, sizeof(tex), 0xEu, 32u, 32u, nullptr, 0u, 0u, px.data());
        g_vitaEventShadowFix = true;
        const bool off = px[0] == 0xFF000000u && px[31u * 32u] == 0xFF000000u;
        std::printf("event 0015 shadow decode   : fix on %s, off %s\n", on ? "ok" : "BAD", off ? "ok" : "BAD");
        r |= !(on && off);
#ifdef SA2B_WAVE88B_GX
        // Only the exact tree shadow of the disc is changed: a plain 64x64 one is decoded as before.
        std::vector<u8> t64(2048);
        for (u32 i = 0; i < 2048u; i++) t64[i] = (i & 7u) == 3u ? 1u : 0u;
        std::vector<u32> p64(4096);
        decodeGxTexture(t64.data(), t64.size(), 0xEu, 64u, 64u, nullptr, 0u, 0u, p64.data());
        bool same = p64[0] == 0xFF000000u && p64[4095] == 0xFF000000u;
        if (FILE* f = std::fopen("build/w88_test/tree.cmpr", "rb")) {  // written by run_w88.sh
            const bool got = std::fread(t64.data(), 1, 2048, f) == 2048u;
            std::fclose(f);
            decodeGxTexture(t64.data(), t64.size(), 0xEu, 64u, 64u, nullptr, 0u, 0u, p64.data());
            u32 top = 0;
            for (const u32 p : p64) top = std::max(top, p);
            same &= got && top == 0xB6000000u;
            std::printf("event 0015 tree shadow     : %s\n", same ? "ok" : "BAD");
        }
        r |= !same;
#endif
    }
#endif
    std::printf(r ? "FAILED\n" : "ALL OK\n");
    return r;
}
}  // namespace rt

int main() { return rt::run(); }
