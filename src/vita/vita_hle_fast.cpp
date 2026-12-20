// Native ARM/VFP HLE replacements for hot GameCube SDK GX, OS, cache, matrix/vector math, and libc functions.
#include "runtime/runtime.h"
#include "runtime/sched.h"
#include "vita/vita_bogy_shadow.h"
#include "vita/vita_mpeg_fast.h"
#include "vita/vita_mpeg_kernels.h"
#include "vita/vita_controls.h"
#include "vita/vita_perf.h"
#include "vita/mpeg_vlc8_table.h"
#include "vita/vita_gx.h"
#include "vita/vita_w50_kernels.h"
#include "vita/vita_w52_kernels.h"
#include "vita/vita_w53_kernels.h"
#include "vita/vita_w54_kernels.h"
#include "vita/vita_w58_kernels.h"
#include "vita/vita_w81_kernels.h"

#include <arm_neon.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace rt {
extern volatile u32 g_profInIrq;
extern std::atomic<u64> g_profViWaitUs;
extern std::atomic<u64> g_profDispUs;
extern u64 g_frameFirstBeginUs;  // first sa2bGXBegin of the current game frame (0 = none yet)
extern u64 g_vitaPadLastPolledFrame;  // Wave 44: last g_vitaGxFrames polled by padSnapshot()
extern u8* g_gxFastCur;
extern u8* g_gxFastEnd;
float g_vitaDrawDistScale = 1.0f;  // Wave 25: config.ini draw_distance_scale (1.0 = stock)
void gxWrite(u32 v, int size);
u8* gxReserveFast(size_t need);
void gxWriteRawBytes(const u8* src, size_t n);
GuestFn dispatchLookup(u32 addr);
void vitaFormatGuestFn(u32 addr, char* buf, size_t n);  // Wave 50 (vita_rel_loader.cpp)
u64 vitaGxBytesWritten();                                // Wave 52 (vita_gx.cpp)
float vitaGxWideCullFactor();                            // Wave 52 (vita_gx.cpp)
extern std::atomic<bool> g_relLinked[256];               // src/runtime/dispatch.cpp
bool g_vitaObjectCull = true;  // Wave 52: config.ini object_cull (skip off-screen whitelisted objects)
bool g_vitaChunkHashRelax = true;  // Wave 55: config.ini chunk_hash_relax
bool g_vitaChunkNative = true;     // Wave 73: config.ini chunk_native (vita_perf.cpp flips it in the A/B)
bool g_vitaGinjaNative = true;     // Wave 74: config.ini ginja_native (same)
bool g_vitaLightLoops = true;      // Wave 75: config.ini light_loops (same, over whole drawn frames)
bool g_vitaNativeSweep = true;     // Wave 55: config.ini native_sweep (Wave 54 solver)
float g_vitaObjDrawDist = 0.f;     // Wave 57: config.ini object_draw_distance (0 = off)
bool g_vitaColLinkFlat = true;     // Wave 58: config.ini col_link_flat (flat mesh copies at link time)
bool g_vitaMainSubProf = true;     // Wave 58: config.ini mainsub_profile ([mainsub] timing)
bool g_vitaWideCull = true;        // Wave 63: config.ini wide_cull (game visibility tests at 16:9)
bool g_vitaStg18dIdleFast = true;  // Wave 63: config.ini stg18d_idle_fast


namespace {

// Wave 21: save/restore g_profCurFn across any call from an HLE into translated guest code.
// Otherwise a translated body's afterCall() tag restore (e.g. f_80101948_orig restoring
// 0x80101948 = sa2bGXBegin) sticks for the rest of the caller HLE (like emitChunkStrips).
inline void callOrigKeepProf(GuestFn fn, Ctx& c) {
    const u32 saved = g_profCurFn;
    fn(c);
    g_profCurFn = saved;
}

inline void callDirectKeepProf(GuestFn fn, Ctx& c) {
    const u32 savedProf = g_profCurFn;
    const u32 savedLr = c.lr;
    fn(c);
    c.lr = savedLr;
    g_profCurFn = savedProf;
}

// Wave 37: Fast minimax atan2 -> signed 16-bit BAMS ([-32768, 32768]).
// Max error < 0.25 BAMS (0.0014 deg) across all 4 quadrants; ~15 VFP cycles vs ~150+ for newlib atan2f.
inline s32 fastAtan2Bams(float y, float x) {
    const float ax = std::fabs(x);
    const float ay = std::fabs(y);
    if (ax == 0.0f && ay == 0.0f) return 0;
    const bool swap = (ay > ax);
    const float z = swap ? (ax / ay) : (ay / ax);
    const float z2 = z * z;
    // 9th-order minimax for atan(z) * (32768 / pi) on [0, 1]
    float b = z * (10428.981f + z2 * (-3445.149f + z2 * (1878.939f + z2 * (-887.970f + z2 * 217.318f))));
    if (swap) b = 16384.0f - b;
    if (x < 0.0f) b = 32768.0f - b;
    if (y < 0.0f) b = -b;
    return s32(b);
}

inline void gxEmitCp(u8 reg, u32 val) {
    u8* p = g_gxFastCur;
    if (p && p + 6 <= g_gxFastEnd) [[likely]] {
        p[0] = 0x08u;
        p[1] = reg;
        const u32 be = __builtin_bswap32(val);
        std::memcpy(p + 2, &be, 4);
        g_gxFastCur = p + 6;
        return;
    }
    gxWrite(0x08u, 1);
    gxWrite(reg, 1);
    gxWrite(val, 4);
}

inline void gxEmitBp(u32 val) {
    u8* p = g_gxFastCur;
    if (p && p + 5 <= g_gxFastEnd && ((val >> 24) - 0x45u) > 3u) [[likely]] {
        p[0] = 0x61u;
        const u32 be = __builtin_bswap32(val);
        std::memcpy(p + 1, &be, 4);
        g_gxFastCur = p + 5;
        return;
    }
    gxWrite(0x61u, 1);
    gxWrite(val, 4);
}

inline void gxEmitXfWords(u32 xfHeader, const u8* rawBeSrc, u32 byteLen) {
    u8* p = g_gxFastCur;
    if (p && p + 5u + byteLen <= g_gxFastEnd) [[likely]] {
        p[0] = 0x10u;
        const u32 hdrBe = __builtin_bswap32(xfHeader);
        std::memcpy(p + 1, &hdrBe, 4);
        std::memcpy(p + 5, rawBeSrc, byteLen);
        g_gxFastCur = p + 5u + byteLen;
        return;
    }
    gxWrite(0x10u, 1);
    gxWrite(xfHeader, 4);
    for (u32 off = 0; off < byteLen; off += 4u) {
        u32 w;
        std::memcpy(&w, rawBeSrc + off, 4);
        gxWrite(__builtin_bswap32(w), 4);
    }
}

inline float32x4_t loadBeF32x4(const u8* p) {
    return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p)));
}

inline void storeBeF32x4(u8* p, float32x4_t v) {
    vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v)));
}

inline u32 loadBe32(const u8* p) {
    u32 w;
    std::memcpy(&w, p, 4);
    return __builtin_bswap32(w);
}

inline void storeBe32(u8* p, u32 v) {
    const u32 w = __builtin_bswap32(v);
    std::memcpy(p, &w, 4);
}

inline u16 loadBe16(const u8* p) {
    u16 w;
    std::memcpy(&w, p, 2);
    return __builtin_bswap16(w);
}

inline void storeBe16(u8* p, u16 v) {
    const u16 w = __builtin_bswap16(v);
    std::memcpy(p, &w, 2);
}

inline float loadF32(const u8* p) {
    u32 w;
    std::memcpy(&w, p, 4);
    w = __builtin_bswap32(w);
    return __builtin_bit_cast(float, w);
}

inline void storeF32(u8* p, float v) {
    const u32 w = __builtin_bswap32(__builtin_bit_cast(u32, v));
    std::memcpy(p, &w, 4);
}

#include "vita/vita_w75_kernels.h"  // Wave 75: lighter object / collision loops

// Wave 63 (wide_cull): with widescreen = 1 only the GPU projection is widened (Hor+), but the game
// decides what to draw with its 4:3 screen: every sphere test (Chunk model clip 8012192C, Ginja
// 80121A48, land table 80032830/8003295C and their native ports, REL code) checks kx*(x -/+ r)
// against the right/left bounds at 0x803578C0 +8/+0xC, so objects in the extra ~33 % on each side
// of the 16:9 view were not drawn. The Ninja screen setup 801126B0 writes those bounds as
// (right edge +0x20 - centre) and (left edge +0x18 - centre), centre = 0x803578E8 +8. This rewrites
// them from the same edges times the widescreen factor (+2 %), whenever the game set them again.
// The absolute edges (+0x18..+0x24, used for 2D) and kx/ky (screen projection) are left alone.
static float s_wideK = 1.0f;        // factor for this display frame (set at the display pass start)
static float s_wideKApplied = 1.0f; // factor the bounds in memory currently carry
static u32 s_wideRBits = 0u, s_wideLBits = 0u;
static u32 s_wideFixes = 0u;
inline void wideClipEnsure() {
    if (!g_vitaWideCull) return;
    u8* const cp = hostp(0x803578C0u);
    if (loadBe32(cp + 0x8u) == s_wideRBits && loadBe32(cp + 0xCu) == s_wideLBits && s_wideKApplied == s_wideK)
        return;
    const float cx = loadF32(hostp(0x803578F0u));
    const float r = (loadF32(cp + 0x20u) - cx) * s_wideK;
    const float l = (loadF32(cp + 0x18u) - cx) * s_wideK;
    storeF32(cp + 0x8u, r);
    storeF32(cp + 0xCu, l);
    s_wideRBits = loadBe32(cp + 0x8u);
    s_wideLBits = loadBe32(cp + 0xCu);
    s_wideKApplied = s_wideK;
    s_wideFixes++;
}
inline void wideClipFrameBegin() {
    if (!g_vitaWideCull) return;
    const float w = vitaGxWideCullFactor();
    s_wideK = w > 1.0f ? w * 1.02f : 1.0f;
    wideClipEnsure();
}

inline void loadMtx(const u8* p, float m[3][4]) {
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 4; col++) {
            m[r][col] = loadF32(p + (r * 4 + col) * 4);
        }
    }
}

inline void storeMtx(u8* p, const float m[3][4]) {
    for (int r = 0; r < 3; r++) {
        for (int col = 0; col < 4; col++) {
            storeF32(p + (r * 4 + col) * 4, m[r][col]);
        }
    }
}

inline void storeMtx4(u8* p, const float m[4][4]) {
    for (int r = 0; r < 4; r++) {
        for (int col = 0; col < 4; col++) {
            storeF32(p + (r * 4 + col) * 4, m[r][col]);
        }
    }
}

inline void loadVec3(const u8* p, float& x, float& y, float& z) {
    x = loadF32(p + 0);
    y = loadF32(p + 4);
    z = loadF32(p + 8);
}

inline void fastSinCos(float x, float& s, float& c) {
    // Cody-Waite range reduction to [-pi/4, pi/4] + degree-7/6 minimax polynomials (< 2e-7 error, zero libm).
    if (!(x >= -4096.f && x <= 4096.f)) [[unlikely]] {
        s = std::sin(x);
        c = std::cos(x);
        return;
    }
    const float y = x * 0.63661977236758134308f;
    const int k = int(y + (y >= 0.f ? 0.5f : -0.5f));
    const float kf = float(k);
    // 3-term exact Cody-Waite split of pi/2 (each hi/mid has <= 12 mantissa bits -> exact for |k| < 4096).
    const float r = ((x - kf * 1.5703125f) - kf * 4.837512969970703125e-4f) - kf * 7.549789948768648e-8f;
    const float r2 = r * r;
    const float sr = r * (1.0f + r2 * (-0.1666666716337204f + r2 * (0.00833333102054894f - 0.0001980741872729268f * r2)));
    const float cr = 1.0f + r2 * (-0.5f + r2 * (0.0416666679084301f + r2 * (-0.001388888888888889f + 2.48015873015873e-5f * r2)));
    switch (k & 3) {
    case 0: s = sr;  c = cr;  break;
    case 1: s = cr;  c = -sr; break;
    case 2: s = -sr; c = -cr; break;
    default: s = -cr; c = sr; break;
    }
}

void writeRotMtx(u8* dst, u32 axis, float s, float c) {
    std::memset(dst, 0, 48);
    switch (axis | 0x20u) {
    case 'x':
        storeBe32(dst + 0, 0x3F800000u);
        storeF32(dst + 20, c);
        storeF32(dst + 24, -s);
        storeF32(dst + 36, s);
        storeF32(dst + 40, c);
        break;
    case 'y':
        storeF32(dst + 0, c);
        storeF32(dst + 8, s);
        storeBe32(dst + 20, 0x3F800000u);
        storeF32(dst + 32, -s);
        storeF32(dst + 40, c);
        break;
    case 'z':
        storeF32(dst + 0, c);
        storeF32(dst + 4, -s);
        storeF32(dst + 16, s);
        storeF32(dst + 20, c);
        storeBe32(dst + 40, 0x3F800000u);
        break;
    default:
        storeBe32(dst + 0, 0x3F800000u);
        storeBe32(dst + 20, 0x3F800000u);
        storeBe32(dst + 40, 0x3F800000u);
        break;
    }
}

}  // namespace

// ---- GX & OS timing ----
// Wave 24: flush dirty GX state if any, without writing 32 useless NOP bytes or scanning the
// entire frame's raw FIFO on Core 1 (PE finish/token are handled directly in gxWrite).
HLE(GXFlush) {
    u8* const m = g_mem;
    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    if (rd32_m(m, gx + 0x4F0u) != 0u) [[unlikely]] {
        guestCall(c, 0x801018BCu);  // __GXSetDirtyState
    }
}

HLE(OSGetTime) {
    const u64 t = timebase();
    c.r[3] = u32(t >> 32);
    c.r[4] = u32(t);
}

HLE(OSGetTick) {
    c.r[3] = u32(timebase());
}

// ---- Cache operations (all unified coherent LPDDR on Vita) ----
// Wave 66: a flush / store means the CPU wrote data the GPU will read: the GX texture cache drops the
// cached textures in that range (subtitle and message text images are rewritten in place).
void vitaGxNoteCpuWrite(u32 addr, u32 len);  // vita_gx.cpp
HLE(DCEnable) {}
HLE(DCInvalidateRange) {}
HLE(DCFlushRange) { vitaGxNoteCpuWrite(c.r[3], c.r[4]); }
HLE(DCStoreRange) { vitaGxNoteCpuWrite(c.r[3], c.r[4]); }
HLE(DCFlushRangeNoSync) { vitaGxNoteCpuWrite(c.r[3], c.r[4]); }
HLE(DCStoreRangeNoSync) { vitaGxNoteCpuWrite(c.r[3], c.r[4]); }
HLE(ICInvalidateRange) {}
HLE(ICFlashInvalidate) {}
HLE(ICEnable) {}
HLE(L2GlobalInvalidate) {}

// ---- 3x4 Matrix & Vector math (native Cortex-A9 VFPv3) ----
HLE(PSMTXIdentity) {
    static constexpr float kId[3][4] = {
        {1.f, 0.f, 0.f, 0.f},
        {0.f, 1.f, 0.f, 0.f},
        {0.f, 0.f, 1.f, 0.f},
    };
    storeMtx(hostp(c.r[3]), kId);
}

HLE(PSMTXCopy) {
    std::memmove(hostp(c.r[4]), hostp(c.r[3]), 48);
}

HLE(PSMTXConcat) {
    const u8* ap = hostp(c.r[3]);
    const u8* bp = hostp(c.r[4]);
    u8* dp = hostp(c.r[5]);
    const float32x4_t b0 = loadBeF32x4(bp + 0);
    const float32x4_t b1 = loadBeF32x4(bp + 16);
    const float32x4_t b2 = loadBeF32x4(bp + 32);
    static const float kZeroT[4] = {0.f, 0.f, 0.f, 1.f};
    const float32x4_t maskW = vld1q_f32(kZeroT);

    const float32x4_t a0 = loadBeF32x4(ap + 0);
    const float32x4_t a1 = loadBeF32x4(ap + 16);
    const float32x4_t a2 = loadBeF32x4(ap + 32);

    float32x4_t r0 = vmulq_lane_f32(b0, vget_low_f32(a0), 0);
    r0 = vmlaq_lane_f32(r0, b1, vget_low_f32(a0), 1);
    r0 = vmlaq_lane_f32(r0, b2, vget_high_f32(a0), 0);
    r0 = vmlaq_lane_f32(r0, maskW, vget_high_f32(a0), 1);

    float32x4_t r1 = vmulq_lane_f32(b0, vget_low_f32(a1), 0);
    r1 = vmlaq_lane_f32(r1, b1, vget_low_f32(a1), 1);
    r1 = vmlaq_lane_f32(r1, b2, vget_high_f32(a1), 0);
    r1 = vmlaq_lane_f32(r1, maskW, vget_high_f32(a1), 1);

    float32x4_t r2 = vmulq_lane_f32(b0, vget_low_f32(a2), 0);
    r2 = vmlaq_lane_f32(r2, b1, vget_low_f32(a2), 1);
    r2 = vmlaq_lane_f32(r2, b2, vget_high_f32(a2), 0);
    r2 = vmlaq_lane_f32(r2, maskW, vget_high_f32(a2), 1);

    storeBeF32x4(dp + 0, r0);
    storeBeF32x4(dp + 16, r1);
    storeBeF32x4(dp + 32, r2);
}

HLE(PSMTXInverse) {
    float s[3][4];
    loadMtx(hostp(c.r[3]), s);
    const float c00 = s[1][1] * s[2][2] - s[2][1] * s[1][2];
    const float c01 = s[2][1] * s[0][2] - s[0][1] * s[2][2];
    const float c02 = s[0][1] * s[1][2] - s[1][1] * s[0][2];
    const float det = s[0][0] * c00 + s[1][0] * c01 + s[2][0] * c02;
    if (det == 0.f) {
        c.r[3] = 0u;
        return;
    }
    const float invDet = 1.f / det;
    float out[3][4];
    out[0][0] = c00 * invDet;
    out[0][1] = c01 * invDet;
    out[0][2] = c02 * invDet;
    out[1][0] = (s[2][0] * s[1][2] - s[1][0] * s[2][2]) * invDet;
    out[1][1] = (s[0][0] * s[2][2] - s[2][0] * s[0][2]) * invDet;
    out[1][2] = (s[1][0] * s[0][2] - s[0][0] * s[1][2]) * invDet;
    out[2][0] = (s[1][0] * s[2][1] - s[2][0] * s[1][1]) * invDet;
    out[2][1] = (s[2][0] * s[0][1] - s[0][0] * s[2][1]) * invDet;
    out[2][2] = (s[0][0] * s[1][1] - s[1][0] * s[0][1]) * invDet;

    const float tx = s[0][3], ty = s[1][3], tz = s[2][3];
    out[0][3] = -(out[0][0] * tx + out[0][1] * ty + out[0][2] * tz);
    out[1][3] = -(out[1][0] * tx + out[1][1] * ty + out[1][2] * tz);
    out[2][3] = -(out[2][0] * tx + out[2][1] * ty + out[2][2] * tz);

    storeMtx(hostp(c.r[4]), out);
    c.r[3] = 1u;
}

HLE(PSMTXTrans) {
    const float out[3][4] = {
        {1.f, 0.f, 0.f, float(c.f[1])},
        {0.f, 1.f, 0.f, float(c.f[2])},
        {0.f, 0.f, 1.f, float(c.f[3])},
    };
    storeMtx(hostp(c.r[3]), out);
}

HLE(PSMTXRotTrig) {
    writeRotMtx(hostp(c.r[3]), c.r[4], float(c.f[1]), float(c.f[2]));
}

HLE(PSMTXRotRad) {
    float s, co;
    fastSinCos(float(c.f[1]), s, co);
    writeRotMtx(hostp(c.r[3]), c.r[4], s, co);
}

HLE(PSMTXQuat) {
    const u8* qp = hostp(c.r[4]);
    const float x = loadF32(qp + 0), y = loadF32(qp + 4), z = loadF32(qp + 8), w = loadF32(qp + 12);
    const float n2 = x * x + y * y + z * z + w * w;
    const float s = (n2 == 0.f) ? 0.f : (2.f / n2);
    const float xs = x * s, ys = y * s, zs = z * s;
    const float wx = w * xs, wy = w * ys, wz = w * zs;
    const float xx = x * xs, xy = x * ys, xz = x * zs;
    const float yy = y * ys, yz = y * zs, zz = z * zs;
    const float out[3][4] = {
        {1.f - (yy + zz), xy - wz, xz + wy, 0.f},
        {xy + wz, 1.f - (xx + zz), yz - wx, 0.f},
        {xz - wy, yz + wx, 1.f - (xx + yy), 0.f},
    };
    storeMtx(hostp(c.r[3]), out);
}

HLE(C_MTXLookAt) {
    float cx, cy, cz, ux, uy, uz, tx, ty, tz;
    loadVec3(hostp(c.r[4]), cx, cy, cz);
    loadVec3(hostp(c.r[5]), ux, uy, uz);
    loadVec3(hostp(c.r[6]), tx, ty, tz);

    float lx = cx - tx, ly = cy - ty, lz = cz - tz;
    const float lInv = 1.f / std::sqrt(lx * lx + ly * ly + lz * lz);
    lx *= lInv; ly *= lInv; lz *= lInv;

    float rx = uy * lz - uz * ly;
    float ry = uz * lx - ux * lz;
    float rz = ux * ly - uy * lx;
    const float rInv = 1.f / std::sqrt(rx * rx + ry * ry + rz * rz);
    rx *= rInv; ry *= rInv; rz *= rInv;

    const float vx = ly * rz - lz * ry;
    const float vy = lz * rx - lx * rz;
    const float vz = lx * ry - ly * rx;

    const float out[3][4] = {
        {rx, ry, rz, -(rx * cx + ry * cy + rz * cz)},
        {vx, vy, vz, -(vx * cx + vy * cy + vz * cz)},
        {lx, ly, lz, -(lx * cx + ly * cy + lz * cz)},
    };
    storeMtx(hostp(c.r[3]), out);
}

HLE(C_MTXPerspective) {
    const float fovY = float(c.f[1]), aspect = float(c.f[2]), n = float(c.f[3]), f = float(c.f[4]);
    constexpr float kDegToRad = 3.14159265358979323846f / 180.f;
    const float cot = 1.f / std::tan(fovY * 0.5f * kDegToRad);
    const float tmp = 1.f / (f - n);
    const float out[4][4] = {
        {cot / aspect, 0.f, 0.f, 0.f},
        {0.f, cot, 0.f, 0.f},
        {0.f, 0.f, -n * tmp, -(f * n) * tmp},
        {0.f, 0.f, -1.f, 0.f},
    };
    storeMtx4(hostp(c.r[3]), out);
}

HLE(C_MTXOrtho) {
    const float t = float(c.f[1]), b = float(c.f[2]), l = float(c.f[3]);
    const float r = float(c.f[4]), n = float(c.f[5]), f = float(c.f[6]);
    const float tx = 1.f / (r - l), ty = 1.f / (t - b), tz = 1.f / (f - n);
    const float out[4][4] = {
        {2.f * tx, 0.f, 0.f, -(r + l) * tx},
        {0.f, 2.f * ty, 0.f, -(t + b) * ty},
        {0.f, 0.f, -tz, -f * tz},
        {0.f, 0.f, 0.f, 1.f},
    };
    storeMtx4(hostp(c.r[3]), out);
}

HLE(PSMTXScale) {
    const float out[3][4] = {
        {float(c.f[1]), 0.f, 0.f, 0.f},
        {0.f, float(c.f[2]), 0.f, 0.f},
        {0.f, 0.f, float(c.f[3]), 0.f},
    };
    storeMtx(hostp(c.r[3]), out);
}

HLE(PSMTXMultVec) {
    const u8* mp = hostp(c.r[3]);
    const u8* sp = hostp(c.r[4]);
    u8* dp = hostp(c.r[5]);
    const float32x4_t m0 = loadBeF32x4(mp + 0);
    const float32x4_t m1 = loadBeF32x4(mp + 16);
    const float32x4_t m2 = loadBeF32x4(mp + 32);
    const float vBuf[4] = {loadF32(sp + 0), loadF32(sp + 4), loadF32(sp + 8), 1.f};
    const float32x4_t v = vld1q_f32(vBuf);
    const float32x4_t p0 = vmulq_f32(m0, v);
    const float32x4_t p1 = vmulq_f32(m1, v);
    const float32x4_t p2 = vmulq_f32(m2, v);
    const float32x2_t s0 = vpadd_f32(vget_low_f32(p0), vget_high_f32(p0));
    const float32x2_t s1 = vpadd_f32(vget_low_f32(p1), vget_high_f32(p1));
    const float32x2_t s2 = vpadd_f32(vget_low_f32(p2), vget_high_f32(p2));
    storeF32(dp + 0, vget_lane_f32(vpadd_f32(s0, s0), 0));
    storeF32(dp + 4, vget_lane_f32(vpadd_f32(s1, s1), 0));
    storeF32(dp + 8, vget_lane_f32(vpadd_f32(s2, s2), 0));
}

HLE(PSMTXMultVecSR) {
    float m[3][4];
    loadMtx(hostp(c.r[3]), m);
    const u8* sp = hostp(c.r[4]);
    const float x = loadF32(sp + 0), y = loadF32(sp + 4), z = loadF32(sp + 8);
    u8* dp = hostp(c.r[5]);
    storeF32(dp + 0, m[0][0] * x + m[0][1] * y + m[0][2] * z);
    storeF32(dp + 4, m[1][0] * x + m[1][1] * y + m[1][2] * z);
    storeF32(dp + 8, m[2][0] * x + m[2][1] * y + m[2][2] * z);
}

HLE(PSMTXMultVecArray) {
    float m[3][4];
    loadMtx(hostp(c.r[3]), m);
    const u8* sp = hostp(c.r[4]);
    u8* dp = hostp(c.r[5]);
    const u32 count = c.r[6];
    for (u32 i = 0; i < count; i++) {
        const float x = loadF32(sp + 0), y = loadF32(sp + 4), z = loadF32(sp + 8);
        sp += 12;
        storeF32(dp + 0, m[0][0] * x + m[0][1] * y + m[0][2] * z + m[0][3]);
        storeF32(dp + 4, m[1][0] * x + m[1][1] * y + m[1][2] * z + m[1][3]);
        storeF32(dp + 8, m[2][0] * x + m[2][1] * y + m[2][2] * z + m[2][3]);
        dp += 12;
    }
}

HLE(PSVECNormalize) {
    const u8* sp = hostp(c.r[3]);
    const float x = loadF32(sp + 0), y = loadF32(sp + 4), z = loadF32(sp + 8);
    const float len2 = x * x + y * y + z * z;
    u8* dp = hostp(c.r[4]);
    if (len2 > 0.f) {
        const float inv = 1.f / std::sqrt(len2);
        storeF32(dp + 0, x * inv);
        storeF32(dp + 4, y * inv);
        storeF32(dp + 8, z * inv);
    } else {
        storeF32(dp + 0, 0.f);
        storeF32(dp + 4, 0.f);
        storeF32(dp + 8, 0.f);
    }
}

HLE(PSVECCrossProduct) {
    const u8* ap = hostp(c.r[3]);
    const u8* bp = hostp(c.r[4]);
    const float ax = loadF32(ap + 0), ay = loadF32(ap + 4), az = loadF32(ap + 8);
    const float bx = loadF32(bp + 0), by = loadF32(bp + 4), bz = loadF32(bp + 8);
    u8* dp = hostp(c.r[5]);
    storeF32(dp + 0, ay * bz - az * by);
    storeF32(dp + 4, az * bx - ax * bz);
    storeF32(dp + 8, ax * by - ay * bx);
}

// ---- Native Libc memory & string ops ----
HLE(memmove) {
    if (c.r[5]) std::memmove(hostp(c.r[3]), hostp(c.r[4]), c.r[5]);
}

HLE(memcmp) {
    c.r[3] = c.r[5] ? u32(std::memcmp(hostp(c.r[3]), hostp(c.r[4]), c.r[5])) : 0u;
}

HLE(strcpy) {
    std::strcpy(reinterpret_cast<char*>(hostp(c.r[3])), reinterpret_cast<const char*>(hostp(c.r[4])));
}

HLE(strcmp) {
    c.r[3] = u32(std::strcmp(reinterpret_cast<const char*>(hostp(c.r[3])),
                             reinterpret_cast<const char*>(hostp(c.r[4]))));
}

HLE(strncpy) {
    if (c.r[5]) std::strncpy(reinterpret_cast<char*>(hostp(c.r[3])),
                             reinterpret_cast<const char*>(hostp(c.r[4])), c.r[5]);
}

HLE(strncmp) {
    c.r[3] = c.r[5] ? u32(std::strncmp(reinterpret_cast<const char*>(hostp(c.r[3])),
                                       reinterpret_cast<const char*>(hostp(c.r[4])), c.r[5])) : 0u;
}

HLE(strcat) {
    std::strcat(reinterpret_cast<char*>(hostp(c.r[3])), reinterpret_cast<const char*>(hostp(c.r[4])));
}

HLE(strchr) {
    const char* base = reinterpret_cast<const char*>(hostp(c.r[3]));
    const char* found = std::strchr(base, int(c.r[4] & 0xFFu));
    c.r[3] = found ? (c.r[3] + u32(found - base)) : 0u;
}

HLE(memchr) {
    if (!c.r[5]) {
        c.r[3] = 0u;
        return;
    }
    const u8* base = hostp(c.r[3]);
    const void* found = std::memchr(base, int(c.r[4] & 0xFFu), c.r[5]);
    c.r[3] = found ? (c.r[3] + u32(static_cast<const u8*>(found) - base)) : 0u;
}

// ---- Top-10 Game Hotspots (profiled on PS Vita) ----
HLE(sa2bDistSphereSq) {
    const u8* p = hostp(c.r[3]);
    const float r2 = float(c.f[4]);
    const float dx = float(c.f[1]) - loadF32(p + 0);
    float d2 = dx * dx;
    if (d2 > r2) { c.r[3] = 0u; return; }
    const float dy = float(c.f[2]) - loadF32(p + 4);
    d2 += dy * dy;
    if (d2 > r2) { c.r[3] = 0u; return; }
    const float dz = float(c.f[3]) - loadF32(p + 8);
    d2 += dz * dz;
    c.r[3] = (d2 > r2) ? 0u : 1u;
}

HLE(sa2bMatVec64x32) {
    const u8* srcA = hostp(c.r[3]);
    const u8* srcB = hostp(c.r[4]);
    u8* dst = hostp(c.r[5]);
    const float init = loadF32(hostp(c.r[2] + 0xFFFFAB68u));

    const float32x4_t a0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(srcA + 0)));
    const float32x4_t a1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(srcA + 16)));
    const float32x4_t a2 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(srcA + 32)));
    const float32x4_t a3 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(srcA + 48)));
    const float32x4_t a4 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(srcA + 64)));
    const float32x4_t a5 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(srcA + 80)));
    const float32x4_t a6 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(srcA + 96)));
    const float32x4_t a7 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(srcA + 112)));

    for (int i = 0; i < 64; i++) {
        const u8* row = srcB + i * 128;
        float32x4_t acc0 = vmulq_f32(a0, vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(row + 0))));
        float32x4_t acc1 = vmulq_f32(a1, vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(row + 16))));
        acc0 = vmlaq_f32(acc0, a2, vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(row + 32))));
        acc1 = vmlaq_f32(acc1, a3, vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(row + 48))));
        acc0 = vmlaq_f32(acc0, a4, vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(row + 64))));
        acc1 = vmlaq_f32(acc1, a5, vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(row + 80))));
        acc0 = vmlaq_f32(acc0, a6, vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(row + 96))));
        acc1 = vmlaq_f32(acc1, a7, vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(row + 112))));
        acc0 = vaddq_f32(acc0, acc1);
        const float32x2_t sum2 = vadd_f32(vget_low_f32(acc0), vget_high_f32(acc0));
        const float sum = init + vget_lane_f32(sum2, 0) + vget_lane_f32(sum2, 1);
        storeF32(dst + i * 4, sum);
    }
}

HLE(sa2bAudioTableLookup) {
    constexpr u32 kTablePhys = 0x001DB0F0u;
    constexpr int kCount = 1025;
    static bool s_built = false;
    static bool s_sorted = false;
    static u32 s_tag0 = 0, s_tagLast = 0;
    static float s_vals[kCount];
    static float s_keys[kCount];

    const u8* tbl = g_mem + kTablePhys;
    u32 t0, tLast;
    std::memcpy(&t0, tbl, 4);
    std::memcpy(&tLast, tbl + (kCount - 1) * 8 + 4, 4);
    if (!s_built || t0 != s_tag0 || tLast != s_tagLast) {
        s_tag0 = t0;
        s_tagLast = tLast;
        s_sorted = true;
        for (int i = 0; i < kCount; i++) {
            s_vals[i] = loadF32(tbl + i * 8 + 0);
            s_keys[i] = loadF32(tbl + i * 8 + 4);
            if (i > 0 && !(s_keys[i] >= s_keys[i - 1])) s_sorted = false;
        }
        s_built = true;
    }

    const double x = c.f[1];
    float res = 0.f;
    bool found = false;
    if (x == x) {
        if (s_sorted) {
            const float* it = std::upper_bound(
                s_keys, s_keys + kCount, x,
                [](double val, float elem) { return val < double(elem); });
            if (it != s_keys + kCount) {
                res = s_vals[it - s_keys];
                found = true;
            }
        } else {
            for (int i = 0; i < kCount; i++) {
                if (double(s_keys[i]) > x) {
                    res = s_vals[i];
                    found = true;
                    break;
                }
            }
        }
    }
    if (!found) {
        res = loadF32(hostp(c.r[2] + 0xFFFFACC8u));
    }
    c.f[1] = double(res);
    c.ps1[1] = res;
}

namespace {
// VIGetRetraceCount idle accounting. A run of polls from one call site seeing no new retrace is a
// wait loop; the frame pacer HLE (sa2bWaitFrameRetrace) measures its own waits instead, since with
// catch-up most of its calls return at once and a clock started there would run through a frame.
u32 s_viLastCnt = ~0u;
u32 s_viSpinHits = 0;
SceUInt64 s_viSpinStartUs = 0;
u32 s_viSpinLr = 0;
bool s_viPacerActive = false;
// Wave 16: retrace waits by caller (the return address of the polling call), for the intro where
// most of Core 1 waits on VIGetRetraceCount outside the frame pacer. Core 1 writes, Core 0 reads.
constexpr int kViSites = 6;
std::atomic<u32> s_viSiteLr[kViSites]{};
std::atomic<u64> s_viSiteUs[kViSites]{};
std::atomic<u64> s_viPacerUs{0};
void viSiteAdd(u32 lr, u64 us) {
    for (int i = 0; i < kViSites; i++) {
        const u32 cur = s_viSiteLr[i].load(std::memory_order_relaxed);
        if (cur == lr || cur == 0u) {
            if (cur == 0u) s_viSiteLr[i].store(lr, std::memory_order_relaxed);
            s_viSiteUs[i].fetch_add(us, std::memory_order_relaxed);
            return;
        }
    }
    s_viSiteUs[kViSites - 1].fetch_add(us, std::memory_order_relaxed);  // last slot also takes overflow
}
}  // namespace

// Wave 16: "pacer=X 801233F4=Y ..." in ms per second of the window; resets the counters.
std::string vitaTakeViSites(double sec) {
    const double div = sec > 0.001 ? sec * 1000.0 : 1.0;
    char buf[64];
    std::snprintf(buf, sizeof(buf), "pacer=%.0f", double(s_viPacerUs.exchange(0, std::memory_order_relaxed)) / div);
    std::string out = buf;
    for (int i = 0; i < kViSites; i++) {
        const u32 lr = s_viSiteLr[i].exchange(0, std::memory_order_relaxed);
        const u64 us = s_viSiteUs[i].exchange(0, std::memory_order_relaxed);
        if (!lr && !us) continue;
        std::snprintf(buf, sizeof(buf), " %08X=%.0f", lr, double(us) / div);
        out += buf;
    }
    return out;
}

HLE(VIGetRetraceCount) {
    const u32 cnt = rd32_mem(g_mem, c.r[13] + 0xFFFF8B00u);
    c.r[3] = cnt;
    if (g_profInIrq) return;
    if (cnt != s_viLastCnt) {
        if (s_viSpinStartUs != 0 && !s_viPacerActive) {
            const u64 us = sceKernelGetProcessTimeWide() - s_viSpinStartUs;
            g_profViWaitUs.fetch_add(us, std::memory_order_relaxed);
            viSiteAdd(s_viSpinLr, us);
        }
        s_viSpinStartUs = 0;
        s_viLastCnt = cnt;
        s_viSpinHits = 0;
        return;
    }
    if (!s_viPacerActive && (s_viSpinStartUs == 0 || c.lr != s_viSpinLr)) {
        // Only a run of polls from one call site is a wait loop. A lone poll from elsewhere (the
        // game reads the counter during its logic too) used to start the clock early.
        s_viSpinStartUs = sceKernelGetProcessTimeWide();
        s_viSpinLr = c.lr;
        s_viSpinHits = 0;
    }
    if (++s_viSpinHits >= 32u) {
        sceKernelDelayThread(400);
        s_viSpinHits = 0;
    }
}

// Wave 45: object-space Chunk records. Ninja transforms each Chunk VList on the CPU with the
// model-view matrix (sa2bSkinVertsPsq for CV_D8 0x23, Psq2 for CV_VN 0x29) into _nj_vertex_buf_ and
// draws with an identity PosMtx, so the vertices changed whenever the camera moved and Core 2's
// ChunkMeshCache never hit in gameplay (Wave 44: ref=0). Each skin call records its destination
// range, its untransformed source and the matrix, so emitChunkStrips can send the source plus the
// matrix (CMD_CHUNK_OBJ, 0xFC) and let Core 2 keep the mesh cached. Valid records never overlap: a
// new one drops the ones it overwrites; weighted/other VList writers drop them all.
struct ChunkSkinRec {
    u32 dst = 0u, end = 0u, src = 0u;
    u32 fpFirst = 0u, fpLast = 0u;  // dst words written by the skin: catch any later foreign write
    u8 type = 0u, valid = 0u;
    u8 pending = 0u;                // Wave 46: transform not run yet (dst not written)
    float g[12]{};  // GX row-major 3x4: row r = (c0[r], c1[r], c2[r], t[r])
};
static constexpr u32 kSkinRecCap = 32u;
static ChunkSkinRec s_skinRec[kSkinRecCap];
static u32 s_skinRecNext = 0u;
static u32 s_skinRecLive = 0u;
static u32 s_skinRecPending = 0u;
static u32 s_skinDeferV = 0u, s_skinMatV = 0u;  // vertices deferred / materialized (log)

static void skinPsqRun(u32 dstAddr, u32 srcAddr, u32 count, const float* g);
static void skinPsq2Run(u32 dstAddr, u32 srcAddr, u32 count, const float* g);

static inline u32 skinSrcStride(u8 type) { return type == 0x23u ? 16u : 24u; }

static inline void skinRecTakeFp(ChunkSkinRec& r) {
    const u8* const d = hostp(r.dst);
    std::memcpy(&r.fpFirst, d, 4);
    std::memcpy(&r.fpLast, hostp(r.end - 32u) + 8u, 4);
}

// Wave 46: lazy skin. sa2bSkinVertsPsq/Psq2 only record the transform; it runs here, the first time
// something reads that part of the vertex buffer (view-space or raw strip paths, the multi-UV strip
// emitter, weighted VLists). Object-space references never need it.
static void skinRecMaterialize(ChunkSkinRec& r) {
    if (!r.pending) return;
    const u32 count = (r.end - r.dst) >> 5;
    const u32 savedProf = g_profCurFn;
    g_profCurFn = 0x80000107u;  // Wave 48 phase tag: lazy skin run
    if (r.type == 0x23u) skinPsqRun(r.dst, r.src, count, r.g);
    else skinPsq2Run(r.dst, r.src, count, r.g);
    g_profCurFn = savedProf;
    r.pending = 0u;
    s_skinRecPending--;
    s_skinMatV += count;
    skinRecTakeFp(r);
}

static void skinRecMaterializeRange(u32 lo, u32 hi) {
    if (s_skinRecPending == 0u) return;
    for (ChunkSkinRec& r : s_skinRec) {
        if (r.valid && r.pending && r.dst < hi && lo < r.end) skinRecMaterialize(r);
    }
}

static void skinRecMaterializeAll() {
    if (s_skinRecPending == 0u) return;
    for (ChunkSkinRec& r : s_skinRec) {
        if (r.valid && r.pending) skinRecMaterialize(r);
    }
}

static inline void skinRecDrop(ChunkSkinRec& r) {
    if (!r.valid) return;
    if (r.pending) s_skinRecPending--;
    r.valid = 0u;
    r.pending = 0u;
    s_skinRecLive--;
}

static inline void skinRecInvalidateAll() {
    if (s_skinRecLive == 0u) return;
    for (ChunkSkinRec& r : s_skinRec) {
        r.valid = 0u;
        r.pending = 0u;
    }
    s_skinRecLive = 0u;
    s_skinRecPending = 0u;
}

// Records a skin of `count` vertices (dst stride 32) without running it. Older records the new range
// overwrites are dropped (fully covered), trimmed (one side left), or materialized then dropped (new
// range strictly inside), so every vertex keeps exactly the value the eager skin would have left.
static void skinRecDeferG(u8 type, u32 dst, u32 count, u32 src, const float* g) {
    const u32 end = dst + count * 32u;
    if (s_skinRecLive != 0u) {
        for (ChunkSkinRec& r : s_skinRec) {
            if (!r.valid || r.end <= dst || end <= r.dst) continue;
            if (dst <= r.dst && r.end <= end) {
                skinRecDrop(r);
            } else if (r.dst < dst && end < r.end) {
                skinRecMaterialize(r);
                skinRecDrop(r);
            } else if (r.dst < dst) {
                r.end = dst;  // r keeps its head
                if (!r.pending) skinRecTakeFp(r);
            } else {
                r.src += ((end - r.dst) >> 5) * skinSrcStride(r.type);  // r keeps its tail
                r.dst = end;
                if (!r.pending) skinRecTakeFp(r);
            }
        }
    }
    const u32 srcBytes = count * skinSrcStride(type);
    if (count > 16384u || dst < 0x80000000u || (dst & 0x01FFFFFFu) + count * 32u > 0x01800000u ||
        src < 0x80000000u || (src & 0x01FFFFFFu) + srcBytes > 0x01800000u) {
        if (type == 0x23u) skinPsqRun(dst, src, count, g);
        else skinPsq2Run(dst, src, count, g);
        return;
    }
    ChunkSkinRec& r = s_skinRec[s_skinRecNext];
    s_skinRecNext = (s_skinRecNext + 1u) & (kSkinRecCap - 1u);
    if (r.valid) {
        skinRecMaterialize(r);  // evicted: its vertices must be in memory from now on
        skinRecDrop(r);
    }
    r.dst = dst;
    r.end = end;
    r.src = src;
    r.type = type;
    std::memcpy(r.g, g, sizeof(r.g));
    r.valid = 1u;
    r.pending = 1u;
    s_skinRecLive++;
    s_skinRecPending++;
    s_skinDeferV += count;
}

// Same, from the game's transposed (column-major) matrix.
static void skinRecDefer(u8 type, u32 dst, u32 count, u32 src, const u8* mp) {
    float g[12];
    for (u32 row = 0u; row < 3u; row++) {
        g[row * 4u + 0u] = loadF32(mp + 4u * row);
        g[row * 4u + 1u] = loadF32(mp + 12u + 4u * row);
        g[row * 4u + 2u] = loadF32(mp + 24u + 4u * row);
        g[row * 4u + 3u] = loadF32(mp + 36u + 4u * row);
    }
    skinRecDeferG(type, dst, count, src, g);
}

// The record holding [lo, hi) of the vertex buffer, written (or to be written) by a skin of `type`.
static const ChunkSkinRec* skinRecFind(u32 lo, u32 hi, u8 type) {
    if (s_skinRecLive == 0u) return nullptr;
    for (const ChunkSkinRec& r : s_skinRec) {
        if (!r.valid || r.type != type || lo < r.dst || hi > r.end || ((lo - r.dst) & 31u) != 0u) continue;
        if (r.pending) return &r;
        u32 a, b;
        std::memcpy(&a, hostp(r.dst), 4);
        std::memcpy(&b, hostp(r.end - 32u) + 8u, 4);
        return (a == r.fpFirst && b == r.fpLast) ? &r : nullptr;
    }
    return nullptr;
}

// Wave 46: kernel of sa2bSkinVertsPsq, matrix given as the GX row-major 3x4 g (row r = c0[r], c1[r], c2[r], t[r]).
static void skinPsqRun(u32 dstAddr, u32 srcAddr, u32 count, const float* g) {
    const float c0a[4] = {g[0], g[4], g[8], 0.f};
    const float c1a[4] = {g[1], g[5], g[9], 0.f};
    const float c2a[4] = {g[2], g[6], g[10], 0.f};
    const float cta[4] = {g[3], g[7], g[11], 0.f};
    const float32x4_t c0 = vld1q_f32(c0a);
    const float32x4_t c1 = vld1q_f32(c1a);
    const float32x4_t c2 = vld1q_f32(c2a);
    const float32x4_t ct = vld1q_f32(cta);

    const u8* src = hostp(srcAddr);
    u8* dst = hostp(dstAddr);
    u32 i = 0u;
    for (; i + 1u < count; i += 2u, src += 32, dst += 64) {
        __builtin_prefetch(src + 128, 0, 0);
        const float32x4_t v0 = loadBeF32x4(src);
        const float32x4_t v1 = loadBeF32x4(src + 16);
        float32x4_t p0 = vmlaq_lane_f32(ct, c0, vget_low_f32(v0), 0);
        float32x4_t p1 = vmlaq_lane_f32(ct, c0, vget_low_f32(v1), 0);
        p0 = vmlaq_lane_f32(p0, c1, vget_low_f32(v0), 1);
        p1 = vmlaq_lane_f32(p1, c1, vget_low_f32(v1), 1);
        p0 = vmlaq_lane_f32(p0, c2, vget_high_f32(v0), 0);
        p1 = vmlaq_lane_f32(p1, c2, vget_high_f32(v1), 0);
        const uint8x16_t be0 = vrev32q_u8(vreinterpretq_u8_f32(p0));
        const uint8x16_t be1 = vrev32q_u8(vreinterpretq_u8_f32(p1));
        vst1_u8(dst, vget_low_u8(be0));
        vst1_lane_u32(reinterpret_cast<uint32_t*>(dst + 8), vreinterpret_u32_u8(vget_high_u8(be0)), 0);
        u32 argb0, argb1;
        std::memcpy(&argb0, src + 12, 4);
        std::memcpy(&argb1, src + 28, 4);
        const u32 rgba0 = (argb0 >> 8) | (argb0 << 24);
        const u32 rgba1 = (argb1 >> 8) | (argb1 << 24);
        std::memcpy(dst + 24, &rgba0, 4);
        vst1_u8(dst + 32, vget_low_u8(be1));
        vst1_lane_u32(reinterpret_cast<uint32_t*>(dst + 40), vreinterpret_u32_u8(vget_high_u8(be1)), 0);
        std::memcpy(dst + 56, &rgba1, 4);
    }
    if (i < count) {
        const float32x4_t v = loadBeF32x4(src);
        float32x4_t p = vmlaq_lane_f32(ct, c0, vget_low_f32(v), 0);
        p = vmlaq_lane_f32(p, c1, vget_low_f32(v), 1);
        p = vmlaq_lane_f32(p, c2, vget_high_f32(v), 0);
        const uint8x16_t be = vrev32q_u8(vreinterpretq_u8_f32(p));
        vst1_u8(dst, vget_low_u8(be));
        vst1_lane_u32(reinterpret_cast<uint32_t*>(dst + 8), vreinterpret_u32_u8(vget_high_u8(be)), 0);
        u32 argb0;
        std::memcpy(&argb0, src + 12, 4);
        const u32 rgba0 = (argb0 >> 8) | (argb0 << 24);
        std::memcpy(dst + 24, &rgba0, 4);
    }
}

HLE(sa2bSkinVertsPsq) {
    u8* const m = g_mem;
    const u32 info = c.r[3];
    const u32 dstAddr = rd32_m(m, info + 0u);
    const u32 srcAddr = rd32_m(m, info + 4u);
    const u32 count = rd32_m(m, info + 8u);
    if (count == 0u) return;
    skinRecDefer(0x23u, dstAddr, count, srcAddr, hostp(c.r[4]));
}

HLE(sa2bVideoCopyPsq) {
    u8* const m = g_mem;
    const u32 g = c.gqr[3];
    const u32 ldType = (g >> 16) & 7u;
    const u32 ldScale = (g >> 24) & 0x3Fu;
    const u32 stType = g & 7u;
    const u32 stScale = (g >> 8) & 0x3Fu;

    u32 srcAddr = c.r[3];
    u32 tabAddr = c.r[4] + 4u;

    if (ldType == 7u && stType == 4u && ldScale == 0u && stScale == 0u) {
        // Dominant Sofdec/MPEG 8x8 block copy: BE s16 -> clamped u8 (6 blocks)
        for (int blk = 0; blk < 6; blk++) {
            u32 dstAddr = rd32_m(m, tabAddr);
            const u32 stride = rd32_m(m, tabAddr + 4u);
            tabAddr += 8u;
            const bool aligned32 = (dstAddr & 0x1Fu) == 0u;
            const u8* src = hostp(srcAddr);
            for (int row = 0; row < 8; row++) {
                if (aligned32) std::memset(hostp(dstAddr & ~31u), 0, 32);
                u8* dst = hostp(dstAddr);
                for (int x = 0; x < 8; x++) {
                    u16 raw;
                    std::memcpy(&raw, src + x * 2, 2);
                    const int v = s16(__builtin_bswap16(raw));
                    dst[x] = u8(v < 0 ? 0 : (v > 255 ? 255 : v));
                }
                src += 16;
                dstAddr += stride;
            }
            srcAddr += 0x80u;
        }
        return;
    }

    // Generic fallback for any other GQR[3] quantization settings
    for (int blk = 0; blk < 6; blk++) {
        u32 dstAddr = rd32_m(m, tabAddr);
        const u32 stride = rd32_m(m, tabAddr + 4u);
        tabAddr += 8u;
        const bool aligned32 = (dstAddr & 0x1Fu) == 0u;
        for (int row = 0; row < 8; row++) {
            if (aligned32) c.dcbz(dstAddr);
            const u32 rSrc = srcAddr + u32(row) * 16u;
            c.psqLoadFast(m, 0, rSrc + 0u, false, 3);
            c.psqLoadFast(m, 1, rSrc + 4u, false, 3);
            c.psqLoadFast(m, 2, rSrc + 8u, false, 3);
            c.psqLoadFast(m, 3, rSrc + 12u, false, 3);
            c.psqStoreFast(m, 0, dstAddr + 0u, false, 3);
            c.psqStoreFast(m, 1, dstAddr + 2u, false, 3);
            c.psqStoreFast(m, 2, dstAddr + 4u, false, 3);
            c.psqStoreFast(m, 3, dstAddr + 6u, false, 3);
            dstAddr += stride;
        }
        srcAddr += 0x80u;
    }
}

// 0x80169B9C: Sofdec colour conversion. Turns a decoded YUV 4:2:0 picture (r3: Y, Cb, Cr plane
// pointers, then the Y and chroma pitches) into GX RGBA8 4x4 tiles (r4: destination, height,
// width), through five 256-float tables at 0x803AB780 (Y, Cb->G, Cb->B, Cr->G, Cr->R). The
// recompiled body stored every byte through the out-of-line psq_st u8 quantizer (GQR4): about
// 50 % of Core 1 during the intro movie. Same single-precision sums and the same clamp-then-
// truncate quantization, so the output bytes are the same.
// Wave 62 (movie_snapshot, vita_gx.cpp): RGB565 copy of each converted frame for Core 2.
u16* vitaMovieSnapBegin(u32 phys, u32 w, u32 h, u32& gen);
void vitaMovieSnapEnd(u32 gen);
void vitaMovieSnapInvalidate();

HLE(sa2bYuvToRgba8Tiles) {
    u8* const m = g_mem;
    const u32 src = c.r[3];
    const u32 dsc = c.r[4];
    u32 dst = rd32_m(m, dsc + 0x0u);
    if ((dst & 31u) != 0u) [[unlikely]] {
        vitaMovieSnapInvalidate();
        // The game's dcbz would also clear bytes before the tile: keep its exact behaviour.
        static const GuestFn s_orig = originalOf("sa2bYuvToRgba8Tiles");
        callOrigKeepProf(s_orig, c);
        return;
    }
    c.gqr[4] = 0x00040004u;  // the body leaves GQR4 = u8 load/store

    // Wave 32: 0-KB LUT pure fixed-point NEON Q15/Q6 path (eliminates the 128 KB LUTs that
    // thrashed Cortex-A9's 32 KB L1D cache). Dynamically verifies that the 5 Sofdec float tables
    // at 0x803AB780 are linear affine BT.601 functions and fits Q15 coefficients (max error <= 1 LSB);
    // falls back to exact float NEON if any non-linear table is ever installed.
    static u8 s_rawTab[5120];
    static bool s_tabValid = false;
    static bool s_linearOk = false;
    static s16 s_cY = 0, s_cR = 0, s_cB2 = 0, s_cGr = 0, s_cGb = 0;
    static float tY[256], tGb[256], tB[256], tGr[256], tR[256];
    const u8* tab = hostp(0x803AB780u);
    if (!s_tabValid || std::memcmp(s_rawTab, tab, sizeof(s_rawTab)) != 0) [[unlikely]] {
        std::memcpy(s_rawTab, tab, sizeof(s_rawTab));
        for (u32 i = 0; i < 256u; i += 4u) {
            vst1q_f32(tY + i, loadBeF32x4(tab + i * 4u));
            vst1q_f32(tGb + i, loadBeF32x4(tab + 0x400u + i * 4u));
            vst1q_f32(tB + i, loadBeF32x4(tab + 0x800u + i * 4u));
            vst1q_f32(tGr + i, loadBeF32x4(tab + 0xC00u + i * 4u));
            vst1q_f32(tR + i, loadBeF32x4(tab + 0x1000u + i * 4u));
        }
        const float kY = (tY[235] - tY[16]) / 219.f;
        const float kGb = (tGb[240] - tGb[128]) / 112.f;
        const float kB = (tB[240] - tB[128]) / 112.f;
        const float kGr = (tGr[240] - tGr[128]) / 112.f;
        const float kR = (tR[240] - tR[128]) / 112.f;
        bool lin = (std::fabs(kY) < 1.99f && std::fabs(kR) < 1.99f && std::fabs(kB) < 3.98f &&
                    std::fabs(kGr) < 1.99f && std::fabs(kGb) < 1.99f);
        for (int i = 0; lin && i < 256; i++) {
            const float dy = float(i - 16), dc = float(i - 128);
            if (std::fabs(tY[i] - kY * dy) > 0.05f || std::fabs(tGb[i] - kGb * dc) > 0.05f ||
                std::fabs(tB[i] - kB * dc) > 0.05f || std::fabs(tGr[i] - kGr * dc) > 0.05f ||
                std::fabs(tR[i] - kR * dc) > 0.05f) {
                lin = false;
            }
        }
        s_linearOk = lin;
        if (lin) {
            s_cY = s16(std::lrintf(kY * 16384.f));
            s_cR = s16(std::lrintf(kR * 16384.f));
            s_cB2 = s16(std::lrintf(kB * 8192.f));
            s_cGr = s16(std::lrintf(kGr * 16384.f));
            s_cGb = s16(std::lrintf(kGb * 16384.f));
        }
        s_tabValid = true;
    }

    const float af = loadF32(hostp(c.r[2] + 0xFFFFAF10u));
    const u8 alpha8 = u8(u32(s32(af < 0.f ? 0.f : (af > 255.f ? 255.f : af))) & 0xFFu);

    const s32 nCols = s32(rd32_m(m, dsc + 0xCu)) / 4;
    const s32 nRows = s32(rd32_m(m, dsc + 0x8u)) / 4;
    u32 yp = rd32_m(m, src + 0x0u);
    u32 cbRow = rd32_m(m, src + 0x4u);
    u32 crRow = rd32_m(m, src + 0x8u);
    const u32 yq = rd32_m(m, src + 0xCu) >> 2;
    const u32 yRow1 = yq << 2, yRow2 = yq << 3, yRow3 = yRow2 + yRow1, yNext = yq * 12u;
    const u32 ch = rd32_m(m, src + 0x10u) >> 1;
    const u32 cRow1 = ch << 1, cNext = ch << 2;

    if (s_linearOk) [[likely]] {
        static u32 s_yuvCalls = 0u;
        static u64 s_yuvUs = 0u;
        const u64 t0 = sceKernelGetProcessTimeWide();
        const u32 snapW = u32(nCols) * 4u;
        u32 snapGen = 0u;
        u16* const snap = (nCols > 0 && nRows > 0)
                              ? vitaMovieSnapBegin(dst & 0x01FFFFFFu, snapW, u32(nRows) * 4u, snapGen)
                              : nullptr;

        const int16x8_t vYBias = vdupq_n_s16(16);
        const int16x4_t vCBias = vdup_n_s16(128);
        const s16 cY = s_cY, cR = s_cR, cB2 = s_cB2, cGr = s_cGr, cGb = s_cGb;

        if (snap) [[likely]] {
            // Wave 86: When movie_snapshot=1, Core 2 uploads directly from linear RGB565 `snap`,
            // so skip the unused 307 KB tiled GameCube RGBA8 writes (`dst`) & vzip_u8 work!
            // Wave 89: 8 pixels at a time, same pixels (tools/vita/tests/test_w89_yuv.cpp).
            struct Half {
                u16* px; const u8 *y, *cb, *cr; s32 rows;
                u32 yRow1, yNext, cRow1, cNext; s32 cols; s16 cY, cR, cB2, cGr, cGb;
                Ctx* c;  // Core 1 only: lets interrupts in
            };
            const auto convert = [](void* arg) {
                const Half& h = *static_cast<const Half*>(arg);
                sa2b_mpeg::yuv420ToRgb565Neon8(h.px, h.y, h.yRow1, h.yNext, h.cb, h.cr, h.cRow1, h.cNext, h.cols, h.rows,
                                               h.cY, h.cR, h.cB2, h.cGr, h.cGb, [&h] { if (h.c) h.c->poll(); });
            };
            Half all{snap, hostp(yp), hostp(cbRow), hostp(crRow), nRows, yRow1, yNext, cRow1, cNext, nCols,
                     cY, cR, cB2, cGr, cGb, &c};
            // Wave 90: full-screen videos, the lower half on Core 2.
            Half top = all, low = all;
            top.rows = nRows / 2, low.rows = nRows - top.rows, low.c = nullptr;
            low.px += size_t(top.rows) * 4u * snapW;
            low.y += size_t(top.rows) * (u32(nCols) * 4u + yNext);
            low.cb += size_t(top.rows) * cNext, low.cr += size_t(top.rows) * cNext;
            if (nCols * nRows < 160 * 100 || !vitaMpegSplit(convert, &top, &low)) convert(&all);
            vitaMovieSnapEnd(snapGen);
        } else {
            const uint8x8_t vAlpha = vdup_n_u8(alpha8);
            for (s32 row = 0; row < nRows; row++) {
                const u8* yP = hostp(yp);
                const u8* cbP = hostp(cbRow);
                const u8* crP = hostp(crRow);
                u8* d = hostp(dst);
                for (s32 t = 0; t < nCols; t++, yP += 4, cbP += 2, crP += 2, d += 64) {
                    __builtin_prefetch(yP + 32, 0, 0);
                    __builtin_prefetch(yP + yRow2 + 32, 0, 0);
                    const u16 cb01 = u16(cbP[0]) | (u16(cbP[1]) << 8);
                    const u16 cb23 = u16(cbP[cRow1]) | (u16(cbP[cRow1 + 1u]) << 8);
                    const u16 cr01 = u16(crP[0]) | (u16(crP[1]) << 8);
                    const u16 cr23 = u16(crP[cRow1]) | (u16(crP[cRow1 + 1u]) << 8);
                    const uint8x8_t cPack = vcreate_u8(u64(cb01) | (u64(cb23) << 16) |
                                                       (u64(cr01) << 32) | (u64(cr23) << 48));
                    const int16x8_t cS16 = vreinterpretq_s16_u16(vmovl_u8(cPack));
                    const int16x4_t cb7 = vshl_n_s16(vsub_s16(vget_low_s16(cS16), vCBias), 7);
                    const int16x4_t cr7 = vshl_n_s16(vsub_s16(vget_high_s16(cS16), vCBias), 7);
                    const int16x4_t rOff4 = vqrdmulh_n_s16(cr7, cR);
                    const int16x4_t bOff4 = vshl_n_s16(vqrdmulh_n_s16(cb7, cB2), 1);
                    const int16x4_t gOff4 = vadd_s16(vqrdmulh_n_s16(cr7, cGr), vqrdmulh_n_s16(cb7, cGb));
                    const int16x4x2_t rDup = vzip_s16(rOff4, rOff4);
                    const int16x4x2_t bDup = vzip_s16(bOff4, bOff4);
                    const int16x4x2_t gDup = vzip_s16(gOff4, gOff4);

                    u32 y0w, y1w, y2w, y3w;
                    std::memcpy(&y0w, yP, 4);
                    std::memcpy(&y1w, yP + yRow1, 4);
                    std::memcpy(&y2w, yP + yRow2, 4);
                    std::memcpy(&y3w, yP + yRow3, 4);

                    // Top 2 rows of 4x4 tile
                    {
                        const int16x8_t y7 = vshlq_n_s16(
                            vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(u64(y0w) | (u64(y1w) << 32)))), vYBias), 7);
                        const int16x8_t yQ6 = vqrdmulhq_n_s16(y7, cY);
                        const uint8x8_t r8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(rDup.val[0], rDup.val[0])), 6);
                        const uint8x8_t g8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(gDup.val[0], gDup.val[0])), 6);
                        const uint8x8_t b8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(bDup.val[0], bDup.val[0])), 6);
                        const uint8x8x2_t ar = vzip_u8(vAlpha, r8);
                        const uint8x8x2_t gb = vzip_u8(g8, b8);
                        vst1q_u8(d + 0x00, vcombine_u8(ar.val[0], ar.val[1]));
                        vst1q_u8(d + 0x20, vcombine_u8(gb.val[0], gb.val[1]));
                    }
                    // Bottom 2 rows of 4x4 tile
                    {
                        const int16x8_t y7 = vshlq_n_s16(
                            vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(u64(y2w) | (u64(y3w) << 32)))), vYBias), 7);
                        const int16x8_t yQ6 = vqrdmulhq_n_s16(y7, cY);
                        const uint8x8_t r8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(rDup.val[1], rDup.val[1])), 6);
                        const uint8x8_t g8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(gDup.val[1], gDup.val[1])), 6);
                        const uint8x8_t b8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(bDup.val[1], bDup.val[1])), 6);
                        const uint8x8x2_t ar = vzip_u8(vAlpha, r8);
                        const uint8x8x2_t gb = vzip_u8(g8, b8);
                        vst1q_u8(d + 0x10, vcombine_u8(ar.val[0], ar.val[1]));
                        vst1q_u8(d + 0x30, vcombine_u8(gb.val[0], gb.val[1]));
                    }
                }
                yp += u32(nCols) * 4u + yNext;
                dst += u32(nCols) * 0x40u;
                cbRow += cNext;
                crRow += cNext;
                if ((u32(row) & 7u) == 0u) c.poll();
            }
        }
        const u64 t1 = sceKernelGetProcessTimeWide();
        s_yuvUs += t1 - t0;
        vitaMpegConverted(t0, t1);
        if ((++s_yuvCalls % 120u) == 0u) {
            log("[hle] yuv-neon: %.1f us/frame (%dx%d)\n",
                double(s_yuvUs) / 120.0, int(nCols * 4), int(nRows * 4));
            s_yuvUs = 0u;
        }
        return;
    }

    // Exact float fallback if non-linear tables are ever used
    vitaMovieSnapInvalidate();
    const float32x4_t vZero = vdupq_n_f32(0.f);
    const float32x4_t v255 = vdupq_n_f32(255.f);
    const uint8x8_t vAlpha = vdup_n_u8(alpha8);
    auto tileHalfFloat = [&](const u8* y0, const u8* y1, const u8* cb, const u8* cr,
                             u8* arDst, u8* gbDst) {
        const u8 crA = cr[0], crB = cr[1], cbA = cb[0], cbB = cb[1];
        float yFa[4] = {tY[y0[0]], tY[y0[1]], tY[y1[0]], tY[y1[1]]};
        float yFb[4] = {tY[y0[2]], tY[y0[3]], tY[y1[2]], tY[y1[3]]};
        const float32x4_t yA = vld1q_f32(yFa), yB = vld1q_f32(yFb);
        auto q8 = [&](float32x4_t offA, float32x4_t offB) {
            const uint16x4_t a16 = vmovn_u32(vcvtq_u32_f32(vminq_f32(vmaxq_f32(vaddq_f32(yA, offA), vZero), v255)));
            const uint16x4_t b16 = vmovn_u32(vcvtq_u32_f32(vminq_f32(vmaxq_f32(vaddq_f32(yB, offB), vZero), v255)));
            return vmovn_u16(vcombine_u16(a16, b16));
        };
        const uint8x8_t r8 = q8(vdupq_n_f32(tR[crA]), vdupq_n_f32(tR[crB]));
        const uint8x8_t g8 = q8(vdupq_n_f32(tGr[crA] + tGb[cbA]), vdupq_n_f32(tGr[crB] + tGb[cbB]));
        const uint8x8_t b8 = q8(vdupq_n_f32(tB[cbA]), vdupq_n_f32(tB[cbB]));
        const uint8x8x2_t ar = vzip_u8(vAlpha, r8);
        const uint8x8x2_t gb = vzip_u8(g8, b8);
        const uint32x2x2_t arRows = vzip_u32(vreinterpret_u32_u8(ar.val[0]), vreinterpret_u32_u8(ar.val[1]));
        const uint32x2x2_t gbRows = vzip_u32(vreinterpret_u32_u8(gb.val[0]), vreinterpret_u32_u8(gb.val[1]));
        vst1_u8(arDst, vreinterpret_u8_u32(arRows.val[0]));
        vst1_u8(arDst + 8, vreinterpret_u8_u32(arRows.val[1]));
        vst1_u8(gbDst, vreinterpret_u8_u32(gbRows.val[0]));
        vst1_u8(gbDst + 8, vreinterpret_u8_u32(gbRows.val[1]));
    };
    for (s32 row = 0; row < nRows; row++) {
        u32 cb = cbRow, cr = crRow;
        for (s32 t = 0; t < nCols; t++) {
            u8* d = hostp(dst);
            tileHalfFloat(hostp(yp), hostp(yp + yRow1), hostp(cb), hostp(cr), d + 0x00, d + 0x20);
            tileHalfFloat(hostp(yp + yRow2), hostp(yp + yRow3), hostp(cb + cRow1), hostp(cr + cRow1),
                          d + 0x10, d + 0x30);
            yp += 4u;
            cb += 2u;
            cr += 2u;
            dst += 0x40u;
        }
        yp += yNext;
        cbRow += cNext;
        crRow += cNext;
        c.poll();
    }
}

// 0x8014FD4C: Sofdec macroblock reconstruction. For each of the 6 blocks (r5 = coded-block
// pattern, bit 31 first) it either copies the 8x8 u8 prediction (r3+8, 64 bytes a block) to the
// picture, or adds the s16 IDCT residual (r3+4, 128 bytes a block) to it with u8 saturation (psq
// through GQR3 = s16 and GQR4 = u8). Destinations and strides come from the table at r4+4. On a
// 32-byte aligned block every row is dcbz'd first, as the game does. Saturating integer adds give
// exactly the quantizer's clamp-then-truncate result.
HLE(sa2bMpegBlockRecon) {
    u8* const m = g_mem;
    const u32 g3 = c.gqr[3], g4 = c.gqr[4];
    const bool gqrOk = ((g3 >> 16) & 7u) == 7u && ((g3 >> 24) & 0x3Fu) == 0u &&
                       ((g4 >> 16) & 7u) == 4u && ((g4 >> 24) & 0x3Fu) == 0u &&
                       (g4 & 7u) == 4u && ((g4 >> 8) & 0x3Fu) == 0u;
    if (!gqrOk) [[unlikely]] {
        static const GuestFn s_orig = originalOf("sa2bMpegBlockRecon");
        callOrigKeepProf(s_orig, c);
        return;
    }
    u32 res = rd32_m(m, c.r[3] + 0x4u);
    u32 pred = rd32_m(m, c.r[3] + 0x8u);
    u32 tab = c.r[4] + 4u;
    u32 cbp = c.r[5];
    for (u32 blk = 0; blk < 6u; blk++, cbp <<= 1) {
        u32 d = rd32_m(m, tab + 0x0u);
        const u32 stride = rd32_m(m, tab + 0x4u);
        tab += 8u;
        const bool aligned = (d & 31u) == 0u;
        const u8* p = hostp(pred);
        if (s32(cbp) >= 0) {
            const u32 step = stride & ~7u;
            for (u32 r = 0; r < 8u; r++, d += step) {
                if (aligned) c.dcbz(d);
                std::memcpy(hostp(d), p + r * 8u, 8);
            }
        } else {
            const u8* s = hostp(res);
            for (u32 r = 0; r < 8u; r++, d += stride) {
                if (aligned) c.dcbz(d);
                const int16x8_t resid = vreinterpretq_s16_u8(vrev16q_u8(vld1q_u8(s + r * 16u)));
                const int16x8_t pr = vreinterpretq_s16_u16(vmovl_u8(vld1_u8(p + r * 8u)));
                vst1_u8(hostp(d), vqmovun_s16(vqaddq_s16(resid, pr)));
            }
        }
        pred += 0x40u;
        res += 0x80u;
    }
}

// Wave 20: Sofdec float AAN IDCT (0x8014454C with the coded-block mask at +0x28, 0x801448D0 with
// all six blocks coded). Paired-single code with separate add/sub/mul/fsel (no fused ops), so the
// NEON version gives the same bits: each 8-point pass is the game's op sequence, four lanes at a
// time (two pair iterations in the row pass, four columns in the column pass).
namespace mpegidct {
struct Consts {
    float32x4_t k29, k30, k31, k13, k12, k11;
};

inline float32x4_t pairQ(const float* k) { return vcombine_f32(vld1_f32(k), vld1_f32(k)); }

// One 8-point pass, in the order of the game's instructions. y[0..7] are the outputs in the
// order the game stores them (row/column 0..7).
inline void pass8(const float32x4_t* x, float32x4_t* y, const Consts& K) {
    float32x4_t a = vsubq_f32(x[2], x[6]);
    const float32x4_t s26 = vaddq_f32(x[2], x[6]);
    a = vmulq_f32(a, K.k29);
    const float32x4_t b = vsubq_f32(x[0], x[4]);
    a = vsubq_f32(a, s26);
    const float32x4_t s04 = vaddq_f32(x[0], x[4]);
    const float32x4_t d = vsubq_f32(s04, s26);
    const float32x4_t e = vaddq_f32(s04, s26);
    const float32x4_t g = vsubq_f32(b, a);
    const float32x4_t h = vaddq_f32(b, a);
    float32x4_t i = vsubq_f32(x[5], x[3]);
    const float32x4_t j = vaddq_f32(x[5], x[3]);
    float32x4_t k = vsubq_f32(x[1], x[7]);
    const float32x4_t l = vaddq_f32(x[1], x[7]);
    float32x4_t mm = vsubq_f32(l, j);
    const float32x4_t n = vaddq_f32(l, j);
    float32x4_t o = vsubq_f32(i, k);
    o = vmulq_f32(o, K.k13);
    k = vmulq_f32(k, K.k31);
    k = vsubq_f32(k, o);
    i = vmulq_f32(i, K.k30);
    k = vsubq_f32(k, n);
    i = vsubq_f32(i, o);
    mm = vmulq_f32(mm, K.k29);
    y[7] = vsubq_f32(e, n);
    mm = vsubq_f32(mm, k);
    y[0] = vaddq_f32(e, n);
    y[6] = vsubq_f32(h, k);
    i = vsubq_f32(i, mm);
    y[1] = vaddq_f32(h, k);
    y[4] = vsubq_f32(d, i);
    y[3] = vaddq_f32(d, i);
    y[5] = vsubq_f32(g, mm);
    y[2] = vaddq_f32(g, mm);
}

// Wave 33: exact IEEE-754 simplification of pass8 when x[4..7] are all +0.0f (~70% of MPEG blocks).
inline void pass8Top4(const float32x4_t* x, float32x4_t* y, const Consts& K) {
    const float32x4_t x0 = x[0], x1 = x[1], x2 = x[2], x3 = x[3];
    const float32x4_t a = vsubq_f32(vmulq_f32(x2, K.k29), x2);
    const float32x4_t d = vsubq_f32(x0, x2);
    const float32x4_t e = vaddq_f32(x0, x2);
    const float32x4_t g = vsubq_f32(x0, a);
    const float32x4_t h = vaddq_f32(x0, a);
    float32x4_t i = vnegq_f32(x3);
    float32x4_t k = x1;
    float32x4_t mm = vsubq_f32(x1, x3);
    const float32x4_t n = vaddq_f32(x1, x3);
    const float32x4_t o = vmulq_f32(vsubq_f32(i, k), K.k13);
    k = vsubq_f32(vsubq_f32(vmulq_f32(k, K.k31), o), n);
    i = vsubq_f32(vmulq_f32(i, K.k30), o);
    mm = vsubq_f32(vmulq_f32(mm, K.k29), k);
    y[7] = vsubq_f32(e, n);
    y[0] = vaddq_f32(e, n);
    y[6] = vsubq_f32(h, k);
    i = vsubq_f32(i, mm);
    y[1] = vaddq_f32(h, k);
    y[4] = vsubq_f32(d, i);
    y[3] = vaddq_f32(d, i);
    y[5] = vsubq_f32(g, mm);
    y[2] = vaddq_f32(g, mm);
}

inline void transpose4(float32x4_t& a, float32x4_t& b, float32x4_t& c, float32x4_t& d) {
    const float32x4x2_t ab = vtrnq_f32(a, b);
    const float32x4x2_t cd = vtrnq_f32(c, d);
    a = vcombine_f32(vget_low_f32(ab.val[0]), vget_low_f32(cd.val[0]));
    b = vcombine_f32(vget_low_f32(ab.val[1]), vget_low_f32(cd.val[1]));
    c = vcombine_f32(vget_high_f32(ab.val[0]), vget_high_f32(cd.val[0]));
    d = vcombine_f32(vget_high_f32(ab.val[1]), vget_high_f32(cd.val[1]));
}

inline bool overlaps(u32 a, u32 alen, u32 b, u32 blen) { return a < b + blen && b < a + alen; }

// r3 = the decoder's macroblock struct: +0 six s8 flags (0 = DC only), +0x2C coefficient blocks
// (64 floats each, 0x100 apart), +0x30 six output pointers (64 s16 each, rows 16 bytes apart),
// +0x48 a 64-float scratch block. Returns false (nothing written) when the GQRs or the buffer
// layout are not what the native version handles; the caller then runs the game's body.
template <class Poll>
bool run(u8* m, u32 r3, u32 mask, u32 r2, u32 gqr0, u32 gqr7, Poll&& poll) {
    if (((gqr0 >> 16) & 7u) != 0u || (gqr7 & 7u) != 7u) return false;
    const u32 coef0 = rd32_m(m, r3 + 0x2Cu);
    const u32 list = rd32_m(m, r3 + 0x30u);
    // Buffer checks first, so a fallback never follows a partial native run.
    {
        u32 msk = mask;
        for (u32 b = 0; b < 6u; b++, msk <<= 1) {
            if (s32(msk) >= 0) continue;
            const u32 out = rd32_m(m, list + b * 4u);
            if (overlaps(out, 0x80u, r3, 6u) || overlaps(out, 0x80u, list, 24u) ||
                overlaps(out, 0x80u, r3 + 0x28u, 4u))
                return false;
        }
    }
    // Wave 32: cache ROM IDCT constants once, construct qs in O(1), load directly from guest
    // coef without an intermediate in[64] stack copy, and skip the dead 256B scratch writeback
    // to r3+0x48 (callers f_80146DA0 / f_80146E4C return immediately after IDCT).
    static bool s_kcValid = false;
    static float s_kc[12];
    if (!s_kcValid) [[unlikely]] {
        for (u32 i = 0; i < 12u; i++) s_kc[i] = loadF32(hostp(0x801DD718u + i * 4u));
        s_kcValid = true;
    }
    const Consts K{pairQ(s_kc + 0), pairQ(s_kc + 2), pairQ(s_kc + 4), pairQ(s_kc + 6),
                   pairQ(s_kc + 8), pairQ(s_kc + 10)};
    const double dcCmp = rdf64_mem(m, r2 + 0xFFFFAE68u);
    const double dcHalf = double(loadF32(hostp(r2 + 0xFFFFAE70u)));
    const u32 sIdx = (gqr7 >> 8) & 0x3Fu;
    const int sExp = (sIdx & 0x20u) ? int(sIdx) - 64 : int(sIdx);
    const u32 qsBits = u32(127 + sExp) << 23;
    float qs;
    std::memcpy(&qs, &qsBits, 4);
    const float32x4_t vZero = vdupq_n_f32(0.0f);
    const float32x4_t vLo = vdupq_n_f32(-32768.0f), vHi = vdupq_n_f32(32767.0f);

    u32 coef = coef0;
    for (u32 b = 0; b < 6u; b++, mask <<= 1, coef += 0x100u) {
        if (s32(mask) >= 0) continue;
        const u32 out = rd32_m(m, list + b * 4u);
        u8* const ho = hostp(out);
        if (s8(u8(rd8_m(m, r3 + b))) == 0) {
            const float f0 = loadF32(hostp(coef));
            const float t = double(f0) < dcCmp ? float(double(f0) - dcHalf)
                                               : float(dcHalf + double(f0));
            const double v = double(t);
            u32 w;
            if (v != v) w = 0x80000000u;
            else if (v >= 2147483647.0) w = 0x7FFFFFFFu;
            else if (v <= -2147483648.0) w = 0x80000000u;
            else w = u32(s32(v));
            const u16 h = u16(w);
            const uint16x8_t fill = vdupq_n_u16(u16((h >> 8) | (h << 8)));
            for (u32 i = 0; i < 8u; i++) vst1q_u8(ho + i * 16u, vreinterpretq_u8_u16(fill));
            continue;
        }
        const u8* hc = hostp(coef);
        float T[64];
        bool bot4Zero = false;
        for (u32 it = 0; it < 4u; it += 2u) {
            const u8* pA = hc + it * 64u;
            const u8* pB = pA + 64u;
            const float32x4_t a0 = loadBeF32x4(pA + 0),  b0 = loadBeF32x4(pB + 0);
            const float32x4_t a1 = loadBeF32x4(pA + 16), b1 = loadBeF32x4(pB + 16);
            const float32x4_t a2 = loadBeF32x4(pA + 32), b2 = loadBeF32x4(pB + 32);
            const float32x4_t a3 = loadBeF32x4(pA + 48), b3 = loadBeF32x4(pB + 48);
            const uint32x4_t nz = vorrq_u32(
                vorrq_u32(vorrq_u32(vreinterpretq_u32_f32(a0), vreinterpretq_u32_f32(a1)),
                          vorrq_u32(vreinterpretq_u32_f32(a2), vreinterpretq_u32_f32(a3))),
                vorrq_u32(vorrq_u32(vreinterpretq_u32_f32(b0), vreinterpretq_u32_f32(b1)),
                          vorrq_u32(vreinterpretq_u32_f32(b2), vreinterpretq_u32_f32(b3))));
            const uint32x2_t nz2 = vorr_u32(vget_low_u32(nz), vget_high_u32(nz));
            if ((vget_lane_u32(nz2, 0) | vget_lane_u32(nz2, 1)) == 0u) {
                if (it == 2u) {
                    bot4Zero = true;
                } else {
                    std::memset(T, 0, 32 * sizeof(float));
                }
                continue;
            }
            float32x4_t x[8], y[8];
            x[0] = vcombine_f32(vget_low_f32(a0),  vget_low_f32(b0));
            x[1] = vcombine_f32(vget_high_f32(a0), vget_high_f32(b0));
            x[2] = vcombine_f32(vget_low_f32(a1),  vget_low_f32(b1));
            x[3] = vcombine_f32(vget_high_f32(a1), vget_high_f32(b1));
            x[4] = vcombine_f32(vget_low_f32(a2),  vget_low_f32(b2));
            x[5] = vcombine_f32(vget_high_f32(a2), vget_high_f32(b2));
            x[6] = vcombine_f32(vget_low_f32(a3),  vget_low_f32(b3));
            x[7] = vcombine_f32(vget_high_f32(a3), vget_high_f32(b3));
            pass8(x, y, K);
            transpose4(y[0], y[1], y[2], y[3]);
            transpose4(y[4], y[5], y[6], y[7]);
            for (u32 r = 0; r < 4u; r++) {
                vst1q_f32(T + (it * 2u + r) * 8u, y[r]);
                vst1q_f32(T + (it * 2u + r) * 8u + 4u, y[4u + r]);
            }
        }
        int16x4_t half[2][8];
        if (bot4Zero) [[likely]] {
            for (u32 hc4 = 0; hc4 < 2u; hc4++) {
                float32x4_t x[4], y[8];
                for (u32 r = 0; r < 4u; r++) x[r] = vld1q_f32(T + r * 8u + hc4 * 4u);
                pass8Top4(x, y, K);
                for (u32 r = 0; r < 8u; r++) {
                    float32x4_t v = y[r];
                    v = vaddq_f32(v, vbslq_f32(vcgeq_f32(v, vZero), K.k12, K.k11));
                    v = vminq_f32(vmaxq_f32(vmulq_n_f32(v, qs), vLo), vHi);
                    half[hc4][r] = vmovn_s32(vcvtq_s32_f32(v));
                }
            }
        } else {
            for (u32 hc4 = 0; hc4 < 2u; hc4++) {
                float32x4_t x[8], y[8];
                for (u32 r = 0; r < 8u; r++) x[r] = vld1q_f32(T + r * 8u + hc4 * 4u);
                pass8(x, y, K);
                for (u32 r = 0; r < 8u; r++) {
                    float32x4_t v = y[r];
                    v = vaddq_f32(v, vbslq_f32(vcgeq_f32(v, vZero), K.k12, K.k11));
                    v = vminq_f32(vmaxq_f32(vmulq_n_f32(v, qs), vLo), vHi);
                    half[hc4][r] = vmovn_s32(vcvtq_s32_f32(v));
                }
            }
        }
        for (u32 r = 0; r < 8u; r++) {
            const int16x8_t row = vcombine_s16(half[0][r], half[1][r]);
            vst1q_u8(ho + r * 16u, vrev16q_u8(vreinterpretq_u8_s16(row)));
        }
    }
    poll();
    return true;
}
}  // namespace mpegidct

HLE(sa2bMpegIdctCbp) {
    if (!mpegidct::run(g_mem, c.r[3], rd32_m(g_mem, c.r[3] + 0x28u), c.r[2], c.gqr[0], c.gqr[7],
                       [&c] { c.poll(); })) [[unlikely]] {
        static const GuestFn s_orig = originalOf("sa2bMpegIdctCbp");
        callOrigKeepProf(s_orig, c);
    }
}

HLE(sa2bMpegIdctAll) {
    if (!mpegidct::run(g_mem, c.r[3], 0xFFFFFFFFu, c.r[2], c.gqr[0], c.gqr[7],
                       [&c] { c.poll(); })) [[unlikely]] {
        static const GuestFn s_orig = originalOf("sa2bMpegIdctAll");
        callOrigKeepProf(s_orig, c);
    }
}

HLE(sa2bFillMem) {
    const u32 len = c.r[5];
    if (len == 0u) return;
    std::memset(hostp(c.r[3]), int(c.r[4] & 0xFFu), len);
}

HLE(sa2bPushMatrix) {
    u8* const m = g_mem;
    constexpr u32 kMtxPtrAddr = 0x803AE0C4u;
    const u32 cur = rd32_mem(m, kMtxPtrAddr);
    const u32 next = cur + 0x30u;
    wr32_mem(m, kMtxPtrAddr, next);
    std::memcpy(hostp(next), hostp(cur), 48);
    c.r[3] = 1u;
}

// Wave 46: kernel of sa2bSkinVertsPsq2, matrix given as the GX row-major 3x4 g (row r = c0[r], c1[r], c2[r], t[r]).
static void skinPsq2Run(u32 dstAddr, u32 srcAddr, u32 count, const float* g) {
    const float c0a[4] = {g[0], g[4], g[8], 0.f};
    const float c1a[4] = {g[1], g[5], g[9], 0.f};
    const float c2a[4] = {g[2], g[6], g[10], 0.f};
    const float cta[4] = {g[3], g[7], g[11], 0.f};
    const float32x4_t c0 = vld1q_f32(c0a);
    const float32x4_t c1 = vld1q_f32(c1a);
    const float32x4_t c2 = vld1q_f32(c2a);
    const float32x4_t ct = vld1q_f32(cta);

    const u8* src = hostp(srcAddr);
    u8* dst = hostp(dstAddr);
    u32 i = 0u;
    for (; i + 1u < count; i += 2u, src += 48, dst += 64) {
        __builtin_prefetch(src + 144, 0, 0);
        const float32x4_t v0 = loadBeF32x4(src);
        const float32x4_t n0 = loadBeF32x4(src + 8);
        const float32x4_t v1 = loadBeF32x4(src + 24);
        const float32x4_t n1 = loadBeF32x4(src + 32);

        float32x4_t p0 = vmlaq_lane_f32(ct, c0, vget_low_f32(v0), 0);
        float32x4_t rn0 = vmulq_lane_f32(c0, vget_low_f32(n0), 1);
        float32x4_t p1 = vmlaq_lane_f32(ct, c0, vget_low_f32(v1), 0);
        float32x4_t rn1 = vmulq_lane_f32(c0, vget_low_f32(n1), 1);

        p0 = vmlaq_lane_f32(p0, c1, vget_low_f32(v0), 1);
        rn0 = vmlaq_lane_f32(rn0, c1, vget_high_f32(n0), 0);
        p1 = vmlaq_lane_f32(p1, c1, vget_low_f32(v1), 1);
        rn1 = vmlaq_lane_f32(rn1, c1, vget_high_f32(n1), 0);

        p0 = vmlaq_lane_f32(p0, c2, vget_high_f32(v0), 0);
        rn0 = vmlaq_lane_f32(rn0, c2, vget_high_f32(n0), 1);
        p1 = vmlaq_lane_f32(p1, c2, vget_high_f32(v1), 0);
        rn1 = vmlaq_lane_f32(rn1, c2, vget_high_f32(n1), 1);

        const uint8x16_t beP0 = vrev32q_u8(vreinterpretq_u8_f32(p0));
        const uint8x16_t beN0 = vrev32q_u8(vreinterpretq_u8_f32(rn0));
        const uint8x16_t beP1 = vrev32q_u8(vreinterpretq_u8_f32(p1));
        const uint8x16_t beN1 = vrev32q_u8(vreinterpretq_u8_f32(rn1));

        vst1q_u8(dst, beP0);
        vst1_u8(dst + 12, vget_low_u8(beN0));
        vst1_lane_u32(reinterpret_cast<uint32_t*>(dst + 20), vreinterpret_u32_u8(vget_high_u8(beN0)), 0);

        vst1q_u8(dst + 32, beP1);
        vst1_u8(dst + 44, vget_low_u8(beN1));
        vst1_lane_u32(reinterpret_cast<uint32_t*>(dst + 52), vreinterpret_u32_u8(vget_high_u8(beN1)), 0);
    }
    if (i < count) {
        const float32x4_t v = loadBeF32x4(src);
        const float32x4_t n = loadBeF32x4(src + 8);
        float32x4_t p = vmlaq_lane_f32(ct, c0, vget_low_f32(v), 0);
        float32x4_t rn = vmulq_lane_f32(c0, vget_low_f32(n), 1);
        p = vmlaq_lane_f32(p, c1, vget_low_f32(v), 1);
        rn = vmlaq_lane_f32(rn, c1, vget_high_f32(n), 0);
        p = vmlaq_lane_f32(p, c2, vget_high_f32(v), 0);
        rn = vmlaq_lane_f32(rn, c2, vget_high_f32(n), 1);
        const uint8x16_t beP = vrev32q_u8(vreinterpretq_u8_f32(p));
        const uint8x16_t beN = vrev32q_u8(vreinterpretq_u8_f32(rn));
        vst1q_u8(dst, beP);
        vst1_u8(dst + 12, vget_low_u8(beN));
        vst1_lane_u32(reinterpret_cast<uint32_t*>(dst + 20), vreinterpret_u32_u8(vget_high_u8(beN)), 0);
    }
}

HLE(sa2bSkinVertsPsq2) {
    u8* const m = g_mem;
    const u32 info = c.r[3];
    const u32 dstAddr = rd32_m(m, info + 0u);
    const u32 srcAddr = rd32_m(m, info + 4u);
    const u32 count = rd32_m(m, info + 8u);
    if (count == 0u) return;
    skinRecDefer(0x29u, dstAddr, count, srcAddr, hostp(c.r[4]));
}

// Wave 45: CV_VN_D8 (0x2A) VLists keep the generated body; their writes only drop the skin records.
HLE(sa2bSkinVertsVnD8) {
    skinRecMaterializeAll();
    skinRecInvalidateAll();
    static const GuestFn s_orig = originalOf("sa2bSkinVertsVnD8");
    s_orig(c);
}

// Wave 46: multi-UV Chunk strips (0x80120158) keep the generated body, which reads the vertex buffer.
HLE(sa2bEmitStripMultiUV) {
    skinRecMaterializeAll();
    static const GuestFn s_orig = originalOf("sa2bEmitStripMultiUV");
    s_orig(c);
}

// Wave 37: Full NEON 4-wide matrix-vector skinning for sa2bSkinVertsPsq3 (0x8011DC98).
HLE(sa2bSkinVertsPsq3) {
    skinRecMaterializeAll();  // Wave 46: weighted VLists may blend onto earlier vertices
    skinRecInvalidateAll();   // Wave 45: weighted writes land anywhere in the vertex buffer
    u8* const m = g_mem;
    const u32 info = c.r[3];
    const u32 dstBase = rd32_m(m, info + 0u);
    const u32 srcAddr = rd32_m(m, info + 4u);
    const u32 count = rd32_m(m, info + 8u);
    c.gqr[1] = 0x08070807u;
    if (count == 0u) return;

    const u8* mp = hostp(c.r[4]);
    const float c0Arr[4] = {loadF32(mp + 0),  loadF32(mp + 4),  loadF32(mp + 8),  0.f};
    const float c1Arr[4] = {loadF32(mp + 12), loadF32(mp + 16), loadF32(mp + 20), 0.f};
    const float c2Arr[4] = {loadF32(mp + 24), loadF32(mp + 28), loadF32(mp + 32), 0.f};
    const float trArr[4] = {loadF32(mp + 36), loadF32(mp + 40), loadF32(mp + 44), 0.f};
    const float32x4_t vc0 = vld1q_f32(c0Arr);
    const float32x4_t vc1 = vld1q_f32(c1Arr);
    const float32x4_t vc2 = vld1q_f32(c2Arr);
    const float32x4_t vtr = vld1q_f32(trArr);

    const bool accum = (c.r[5] != 0u);
    const u8* src = hostp(srcAddr);
    u8* const dstArr = hostp(dstBase);
    constexpr float kWeightScale = 1.f / 256.f;

    if (!accum) {
        for (u32 i = 0; i < count; i++, src += 28) {
            __builtin_prefetch(src + 112, 0, 0);
            const float32x2_t pXY = vreinterpret_f32_u8(vrev32_u8(vld1_u8(src + 0)));
            const float32x2_t pZN = vreinterpret_f32_u8(vrev32_u8(vld1_u8(src + 8)));
            const float32x2_t nYZ = vreinterpret_f32_u8(vrev32_u8(vld1_u8(src + 16)));
            u16 wRaw, idxRaw;
            std::memcpy(&wRaw, src + 24, 2);
            std::memcpy(&idxRaw, src + 26, 2);
            const float w = float(s16(__builtin_bswap16(wRaw))) * kWeightScale;
            const u32 idx = u32(__builtin_bswap16(idxRaw));
            u8* dst = dstArr + (idx << 5);

            float32x4_t po = vmlaq_lane_f32(vtr, vc0, pXY, 0);
            po = vmlaq_lane_f32(po, vc1, pXY, 1);
            po = vmlaq_lane_f32(po, vc2, pZN, 0);
            po = vmulq_n_f32(po, w);

            float32x4_t no = vmulq_lane_f32(vc0, pZN, 1);
            no = vmlaq_lane_f32(no, vc1, nYZ, 0);
            no = vmlaq_lane_f32(no, vc2, nYZ, 1);
            no = vmulq_n_f32(no, w);

            const uint8x16_t pBe = vrev32q_u8(vreinterpretq_u8_f32(po));
            const uint8x16_t nBe = vrev32q_u8(vreinterpretq_u8_f32(no));
            // Wave 44: pure NEON stores (zero Cortex-A9 NEON->ARM transfer stalls; [12..15] overwritten by nBe).
            vst1q_u8(dst + 0, pBe);
            vst1_u8(dst + 12, vget_low_u8(nBe));
            vst1_lane_u32(reinterpret_cast<u32*>(dst + 20), vreinterpret_u32_u8(vget_high_u8(nBe)), 0);
        }
    } else {
        for (u32 i = 0; i < count; i++, src += 28) {
            __builtin_prefetch(src + 112, 0, 0);
            const float32x2_t pXY = vreinterpret_f32_u8(vrev32_u8(vld1_u8(src + 0)));
            const float32x2_t pZN = vreinterpret_f32_u8(vrev32_u8(vld1_u8(src + 8)));
            const float32x2_t nYZ = vreinterpret_f32_u8(vrev32_u8(vld1_u8(src + 16)));
            u16 wRaw, idxRaw;
            std::memcpy(&wRaw, src + 24, 2);
            std::memcpy(&idxRaw, src + 26, 2);
            const float w = float(s16(__builtin_bswap16(wRaw))) * kWeightScale;
            const u32 idx = u32(__builtin_bswap16(idxRaw));
            u8* dst = dstArr + (idx << 5);

            float32x4_t po = vmlaq_lane_f32(vtr, vc0, pXY, 0);
            po = vmlaq_lane_f32(po, vc1, pXY, 1);
            po = vmlaq_lane_f32(po, vc2, pZN, 0);
            const float32x4_t oldP = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(dst + 0)));
            po = vmlaq_n_f32(oldP, po, w);

            float32x4_t no = vmulq_lane_f32(vc0, pZN, 1);
            no = vmlaq_lane_f32(no, vc1, nYZ, 0);
            no = vmlaq_lane_f32(no, vc2, nYZ, 1);
            const float32x4_t oldN = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(dst + 12)));
            no = vmlaq_n_f32(oldN, no, w);

            const uint8x16_t pBe = vrev32q_u8(vreinterpretq_u8_f32(po));
            const uint8x16_t nBe = vrev32q_u8(vreinterpretq_u8_f32(no));
            vst1q_u8(dst + 0, pBe);
            vst1_u8(dst + 12, vget_low_u8(nBe));
            vst1_lane_u32(reinterpret_cast<u32*>(dst + 20), vreinterpret_u32_u8(vget_high_u8(nBe)), 0);
        }
    }
}

HLE(__GXSetVAT) {
    u8* const m = g_mem;
    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    u32 dirty = rd8_m(m, gx + 0x4EEu);
    for (u32 i = 0; dirty != 0u && i < 8u; i++, dirty >>= 1) {
        if (dirty & 1u) {
            const u32 off = i * 4u;
            gxEmitCp(u8(0x70u | i), rd32_m(m, gx + 0x1Cu + off));
            gxEmitCp(u8(0x80u | i), rd32_m(m, gx + 0x3Cu + off));
            gxEmitCp(u8(0x90u | i), rd32_m(m, gx + 0x5Cu + off));
        }
    }
    wr8_m(m, gx + 0x4EEu, 0u);
}

HLE(GXSetArray) {
    u8* const m = g_mem;
    u32 attr = c.r[3];
    if (attr == 25u) attr = 10u;
    const u32 idx = attr - 9u;
    const u32 base = c.r[4] & 0x3FFFFFFFu;
    const u32 stride = c.r[5] & 0xFFu;
    gxEmitCp(u8(0xA0u | idx), base);
    gxEmitCp(u8(0xB0u | idx), stride);
    const s32 cpSlot = s32(idx) - 12;
    if (cpSlot >= 0 && cpSlot < 4) {
        const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
        wr32_m(m, gx + 0x88u + u32(cpSlot) * 4u, base);
        wr32_m(m, gx + 0x98u + u32(cpSlot) * 4u, stride);
    }
}

HLE(sa2bGXSetTexCoordScaleManually) {
    u8* const m = g_mem;
    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    const u32 mapOff = (c.r[3] & 7u) * 4u;
    const u32 coordOff = (c.r[4] & 7u) * 4u;
    const u32 img0 = rd32_m(m, gx + mapOff + 0x45Cu);
    const u32 mode0 = rd32_m(m, gx + mapOff + 0x47Cu);

    u32 suS = (rd32_m(m, gx + coordOff + 0xB8u) & 0xFFFE0000u) | (img0 & 0x3FFu);
    if ((mode0 & 3u) == 1u) suS |= 0x10000u;
    wr32_m(m, gx + coordOff + 0xB8u, suS);

    u32 suT = (rd32_m(m, gx + coordOff + 0xD8u) & 0xFFFE0000u) | ((img0 >> 10) & 0x3FFu);
    if (((mode0 >> 2) & 3u) == 1u) suT |= 0x10000u;
    wr32_m(m, gx + coordOff + 0xD8u, suT);

    gxEmitBp(suS);
    gxEmitBp(suT);
    wr16_m(m, gx + 2u, 0u);
}

// GameCube hardware silicon workaround (__GXSendFlushPrim): sends a dummy all-zero triangle strip
// after BP writes. Completely unnecessary on our Vita GX bridge and previously generated hundreds
// of fake zero-vertex draws per frame on Core 2/0!
HLE(sa2bGXSendFlushPrim) {
    u8* const m = g_mem;
    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    wr16_m(m, gx + 2u, 1u);
}

// ---- Wave 8: logic 60 Hz, display 30 Hz ----
// 0x80070C20 / 0x80070BA8 are the stage frame's whole display pass:
//   80117D38  finish the previous frame (GXCopyDisp, GXFlush, GXDrawDone)
//   80117D74  VISetNextFrameBuffer -> gxEndFrame: the previous frame goes to Core 2
//   80117D14  GXInvalidateVtxCache + GXInvalidateTexAll (start of the new frame)
//   80070F5C  scene / camera / light setup, then 80070C54 every DisplaySub pass, then GXFlush.
// SA2B steps its logic once per game frame and assumes 59.94 of them a second. At 30 FPS output
// every second frame is thrown away anyway, so on those frames only the present part runs: the
// game logic gets the whole Core 1 time the drawing pass took, and Core 2 replays that frame's
// (draw-free) GX stream for state only. A drawn frame is always followed by one skip; a second or
// third skip in a row only happens while the game is behind (Wave 12, max_skip).
namespace {
bool s_dispPrevDrew = false;
u32 s_dispSkipRun = 0;  // display passes skipped in a row
u32 s_paceLag = 0;      // retraces behind schedule at the last frame pacer exit (Wave 12)
// Wave 12: adaptive skip. After a drawn frame the next one is always skipped (Wave 8). Further
// skips in a row (up to max_skip) happen only while the game is behind: the frame pacer found no
// time to wait (lag >= 1 retrace), or Core 2 has still not taken the last drawn frame (it would
// present only the newest one and replay this one for state: its 20-28 ms of Core 1 are wasted).
bool displayShouldSkip() {
    if (!vitaGxLogic60()) return false;
    bool skip;
    if (s_dispPrevDrew) {
        skip = true;
    } else {
        skip = s_dispSkipRun < vitaGxMaxSkip() && (s_paceLag >= 1u || vitaGxPresentBacklog() > 0u);
        if (skip) g_vitaDisplayExtraSkips.fetch_add(1, std::memory_order_relaxed);
    }
    s_dispSkipRun = skip ? s_dispSkipRun + 1u : 0u;
    s_dispPrevDrew = !skip;
    return skip;
}
}  // namespace

// Wave 61 (input replay): restart the draw/skip pattern so that the next display pass is drawn and
// they alternate from there (with max_skip 1 the pattern no longer depends on timing).
void vitaDisplayResetSkipPattern() {
    s_dispPrevDrew = false;
    s_dispSkipRun = 1u;
}

namespace {
void displayPresentOnly(Ctx& c) {
    guestCall(c, 0x80117D38u);
    guestCall(c, 0x80117D74u);
    guestCall(c, 0x80117D14u);
    vitaGxMarkStreamStateOnly();
}
}  // namespace

namespace {
void w81RegisterParticleHookOnce();
}  // namespace

HLE(sa2bDisplayFrame) {
    w81RegisterParticleHookOnce();
    if (displayShouldSkip()) {
        displayPresentOnly(c);
        return;
    }
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
    wideClipFrameBegin();  // Wave 63
    sched::aiConcDisplayBegin();  // Wave 61: the AI interrupt may run on Core 0 meanwhile
    vitaPerfDisplayBegin();       // Wave 72: counters, flush-to-zero A/B
    callOriginal(c, "sa2bDisplayFrame");
    vitaPerfDisplayEnd();
    sched::aiConcDisplayEnd();
    g_profDispUs.fetch_add(sceKernelGetProcessTimeWide() - t0, std::memory_order_relaxed);
}

HLE(sa2bDisplayFrameN) {
    w81RegisterParticleHookOnce();
    if (displayShouldSkip()) {
        displayPresentOnly(c);
        return;
    }
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
    wideClipFrameBegin();  // Wave 63
    sched::aiConcDisplayBegin();  // Wave 61: the AI interrupt may run on Core 0 meanwhile
    vitaPerfDisplayBegin();       // Wave 72: counters, flush-to-zero A/B
    callOriginal(c, "sa2bDisplayFrameN");
    vitaPerfDisplayEnd();
    sched::aiConcDisplayEnd();
    g_profDispUs.fetch_add(sceKernelGetProcessTimeWide() - t0, std::memory_order_relaxed);
}

// 0x80117DF8: the game's frame pacer. It spins until (retraceCount - last) >= interval, then sets
// last = retraceCount, so a frame that ran long is never paid back. Under logic 60 Hz the drawn
// frame (20-28 ms of Core 1 in City Escape) eats two retraces and the light skipped frame after it
// still waits for a third: 3 retraces per 2 game frames = 67% speed with Core 1 partly idle.
// Credit the overrun instead (last = previous target), so a drawn+skipped pair keeps 59.94 steps a
// second whenever it fits in two retraces on average. A lag beyond kMaxCatchUp retraces resyncs as
// the original does, so a load or a pause never makes the game sprint.
HLE(sa2bWaitFrameRetrace) {
    if (!vitaGxLogic60()) {
        callOriginal(c, "sa2bWaitFrameRetrace");
        return;
    }
    // Wave 12: with adaptive skipping the extra skipped frames pay a lag back, so allow more of it.
    const u32 kMaxCatchUp = vitaGxMaxSkip() > 1u ? 4u : 2u;
    u8* const m = g_mem;
    const u32 lastAddr = c.r[13] + 0xFFFF8DC0u;
    const u32 intervalAddr = c.r[13] + 0xFFFF8DC4u;
    const u32 savedLr = c.lr;
    u32 cnt;
    const u32 pmuPrev = pmuCurrentRegion();  // Wave 72: the wait is not game logic
    if (g_pmuOn) [[unlikely]] pmuMark(PMU_WAIT);
    s_viPacerActive = true;
    s_viSpinStartUs = 0;
    SceUInt64 waitStart = 0;
    for (;;) {
        guestCall(c, 0x800F3710u);  // VIGetRetraceCount HLE: sleeps while spinning
        cnt = c.r[3];
        const u32 last = rd32_mem(m, lastAddr);
        const u32 interval = rd32_mem(m, intervalAddr);
        if (s32(cnt - (last + interval)) >= 0) break;  // original: loop while cnt <= last + interval - 1
        if (waitStart == 0) waitStart = sceKernelGetProcessTimeWide();
        c.poll();
    }
    if (waitStart != 0) {
        const u64 us = sceKernelGetProcessTimeWide() - waitStart;
        g_profViWaitUs.fetch_add(us, std::memory_order_relaxed);
        s_viPacerUs.fetch_add(us, std::memory_order_relaxed);
    }
    s_viPacerActive = false;
    if (g_pmuOn) [[unlikely]] pmuMark(pmuPrev);
    const u32 target = rd32_mem(m, lastAddr) + rd32_mem(m, intervalAddr);
    const u32 lag = cnt - target;
    wr32_mem(m, lastAddr, lag <= kMaxCatchUp ? target : cnt);
    s_paceLag = lag;  // kept even on a resync: that is when the game is furthest behind
    // Wave 15: the main loop calls a second vsync wait right after this one, the frame callback
    // 0x80022EF0: it spins until the VI pre-retrace callback 0x80022F5C has decremented the counter
    // at r13-0x7A18 to 0, then reloads it from r13-0x7A10. 0x80022F08(n, m) sets that reload and
    // this pacer's interval to the same n, so it waits for the same retraces as this pacer, without
    // the credit: a short frame after a long one (the skipped frame after a drawn one) still waits
    // for the next retrace. It re-synced real time to the retraces every frame while `last` above
    // stayed behind, so once lagging the pacer never waited again (vi=0.0), s_paceLag stayed >= 1
    // and every cycle took an extra skip: 20 fps for good, even in light scenes, with the freed
    // time spinning in 80022EF0 (untagged, < 64 bytes: it showed as 800D3AD0 "self", 10-26 %).
    // Clearing the counter makes the callback return at once; this pacer alone keeps the interval.
    const u32 cbCountAddr = c.r[13] + 0xFFFF85E8u;
    const u32 cbReload = rd32_mem(m, c.r[13] + 0xFFFF85F0u);
    if (cbReload <= rd32_mem(m, intervalAddr) && s32(rd32_mem(m, cbCountAddr)) > 0) {
        wr32_mem(m, cbCountAddr, 0u);
    }
    // Wave 44: Under logic60=1 + heavy drawn frames (~31 ms), Core 1 is behind VI so sa2bWaitVSync
    // returns immediately for the next 1-2 skipped 60 Hz logic frames without waiting for a VI.
    // Run SA2B's pad update (f_80119A04) once whenever the new game frame hasn't been polled yet,
    // giving EVERY 60 Hz frame (drawn & skipped) 0-ms input delivery and clean 1-frame press edges.
    const u64 curGxFrame = g_vitaGxFrames.load(std::memory_order_relaxed);
    if (g_vitaPadLastPolledFrame != curGxFrame && rd32_m(m, 0x80357E90u) >= 0x80000000u) {
        static GuestFn s_padUpdateFn = nullptr;
        if (!s_padUpdateFn) s_padUpdateFn = dispatchLookup(0x80119A04u);
        if (s_padUpdateFn) {
            callDirectKeepProf(s_padUpdateFn, c);
        }
    }
    c.r[3] = cnt;
    c.lr = savedLr;
}

// 0x80065C40: SET-object spawn scan. Every game frame it walks the whole stage SET list (16-byte
// entries) and, for each entry not spawned yet, tests the player/camera position against the
// object's squared range (sa2bDistSphereSq) and loads the object when inside. City Escape has
// enough entries that the walk and its per-entry call were ~5% of Core 1. The walk and the range
// test run natively here; the spawn path (rare) still calls the game's own loader and init.
HLE(sa2bSetObjSpawnScan) {
    const SceUInt64 scanT0 = sceKernelGetProcessTimeWide();
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u32 savedLr = c.lr;
    u32 src = rd32_m(m, 0x801E7768u);
    if (src == 0u) {
        src = rd32_mem(m, r13 + 0xFFFF8844u);
        if (src == 0u) return;
    }
    const s32 count = s32(s16(u16(rd16_mem(m, r13 + 0xFFFF8754u))));
    if (count <= 0) return;

    const float px = loadF32(hostp(src + 0x14u));
    const float py = loadF32(hostp(src + 0x18u));
    const float pz = loadF32(hostp(src + 0x1Cu));
    const double radAdd = double(loadF32(hostp(c.r[2] + 0xFFFF8E58u)));
    const float radFlag2 = loadF32(hostp(c.r[2] + 0xFFFF8E50u));
    const float radDefault = loadF32(hostp(c.r[2] + 0xFFFF8E54u));
    // Wave 21: hoist per-frame reads (refreshed after any spawn call) and poll every 64 entries.
    const u32 objListPtr0 = rd32_mem(m, r13 + 0xFFFF876Cu);
    u32 objList = objListPtr0 ? rd32_m(m, objListPtr0 + 0x4u) : 0u;
    u32 spawnFlag4 = rd32_mem(m, r13 + 0xFFFF874Cu);

    auto inRange = [&](u32 p, float r2) -> bool {
        const u8* q = hostp(p);
        const float dx = px - loadF32(q + 0);
        float d2 = dx * dx;
        if (d2 > r2) return false;
        const float dy = py - loadF32(q + 4);
        d2 += dy * dy;
        if (d2 > r2) return false;
        const float dz = pz - loadF32(q + 8);
        d2 += dz * dz;
        return !(d2 > r2);
    };

    // Wave 30: 3D expanded-AABB 16-entry spatial cluster accelerator on top of SoA4 cache.
    // Clusters are sorted along the stage's dominant axis (X, Y, or Z) and packed into 4-wide NEON
    // AABB boxes (~2.2 KB total in L1D). Only clusters overlapping (px, py, pz) are tested, plus a
    // tiny special/dynamic list and a rolling 1/8th header audit to detect any scripted mutation.
    static constexpr u32 kSetCacheCap = 4096u;
    static constexpr u32 kSetPackCap = kSetCacheCap / 4u;
    static constexpr u32 kClusterSize = 16u;
    static constexpr u32 kMaxClusters = kSetCacheCap / kClusterSize;  // 256
    static constexpr u32 kMaxBoxPacks = kMaxClusters / 4u;            // 64
    struct alignas(16) SetScanHot4 {
        float x[4];
        float rad[4];
        u32   sdBe[4];
        u8    simple[4];  // 0 = always-spawn/uncached, 1 = (defFlags&6)==0, 2 = (defFlags&6)==4
    };
    static SetScanHot4 s_scHot[kSetPackCap];
    alignas(16) static float s_scY[kSetCacheCap];
    alignas(16) static float s_scZ[kSetCacheCap];
    struct SetScanCold {
        u32 def;
        s16 defFlags;
        u8 pad[2];
    };
    static SetScanCold s_scCold[kSetCacheCap];
    struct alignas(16) ClusterBox4 {
        float minX[4], maxX[4];
        float minY[4], maxY[4];
        float minZ[4], maxZ[4];
    };
    struct alignas(16) ClusterItem4 {
        float x[4], y[4], z[4], rad[4];
        u32   sdBe[4];
        u16   origIdx[4];
    };
    static ClusterBox4 s_clBoxes[kMaxBoxPacks];
    static ClusterItem4 s_clItems[kMaxClusters * 4u];  // 4 packs of 4 = 16 items per cluster
    static u8 s_clPackCnt[kMaxClusters];
    static u8 s_inSpecial[kSetCacheCap];
    static u16 s_specialIdx[kSetCacheCap];
    static u16 s_flag4Idx[kSetCacheCap];
    static u32 s_nClusters = 0u, s_nBoxPacks = 0u, s_nSpecial = 0u, s_nFlag4 = 0u;
    static u32 s_clusterCount = 0u, s_auditPhase = 0u;
    static bool s_clusterBuilt = false;
    static bool s_clusterReadyToBuild = false;
    // Wave 43: Triangle-inequality motion guard. If the player moved less than the smallest
    // unspawned object margin (and at most 3 skipped scans in a row), skip the 41-cluster loop!
    static float s_lastScanX = 0.f, s_lastScanY = 0.f, s_lastScanZ = 0.f;
    static float s_lastMinMarginSq = 0.f;
    static u32 s_motionSkipStreak = 0u;
    static bool s_hasMotionRef = false;

    static u32 s_setCacheObjList = 0u;
    static float s_setCacheRadFlag2 = 0.f, s_setCacheRadDef = 0.f;
    if (objList != s_setCacheObjList || radFlag2 != s_setCacheRadFlag2 || radDefault != s_setCacheRadDef) [[unlikely]] {
        std::memset(s_scHot, 0, sizeof(s_scHot));
        s_setCacheObjList = objList;
        s_setCacheRadFlag2 = radFlag2;
        s_setCacheRadDef = radDefault;
        s_clusterBuilt = false;
        s_clusterReadyToBuild = false;
        s_hasMotionRef = false;
        s_motionSkipStreak = 0u;
    }

    const float32x4_t vPx = vdupq_n_f32(px);
    const float32x4_t vPy = vdupq_n_f32(py);
    const float32x4_t vPz = vdupq_n_f32(pz);
    static GuestFn s_fnSpawnObj = nullptr;
    static GuestFn s_fnFreeXf = nullptr;
    if (!s_fnSpawnObj) [[unlikely]] {
        s_fnSpawnObj = dispatchLookup(0x80071E0Cu);
        s_fnFreeXf = dispatchLookup(0x80119828u);
    }

    u32 e = 0x801F5968u;
    const u8* ep = hostp(e);
    u32 activeCnt = 0u, cacheHitCnt = 0u, spawnCnt = 0u, fast4Packs = 0u, actPacks = 0u;

    auto handleOne = [&](u32 i, u32 entAddr, const u8* entP) {
        if ((entP[2] & 0x80u) == 0u || (entP[3] & 1u) != 0u) return;
        activeCnt++;
        const u32 flagsLo = entP[3];
        u32 setDataBe;
        std::memcpy(&setDataBe, entP + 8u, 4);
        const u32 setData = __builtin_bswap32(setDataBe);

        u32 def;
        s32 defFlags;
        float rad;
        bool spawn;
        const u32 pk = i >> 2;
        const u32 ln = i & 3u;
        if (i < kSetCacheCap && s_scHot[pk].sdBe[ln] == setDataBe && setDataBe != 0u) [[likely]] {
            cacheHitCnt++;
            def = s_scCold[i].def;
            defFlags = s_scCold[i].defFlags;
            rad = s_scHot[pk].rad[ln];
            if (defFlags & 2) {
                spawn = true;
            } else if ((defFlags & 4) && spawnFlag4 == 0u) {
                spawn = true;
            } else if (flagsLo & 2u) {
                spawn = inRange(loadBe32(entP + 12u) + 0xCu, rad);
            } else {
                const float dx = px - s_scHot[pk].x[ln];
                float d2 = dx * dx;
                if (d2 > rad) return;
                const float dy = py - s_scY[i];
                d2 += dy * dy;
                if (d2 > rad) return;
                const float dz = pz - s_scZ[i];
                d2 += dz * dz;
                if (d2 > rad) return;
                spawn = true;
            }
        } else {
            def = objList + ((rd16_m(m, setData + 0x0u) << 4) & 0x7FFF0u);
            defFlags = s32(s16(u16(rd16_m(m, def + 0x2u))));
            if (defFlags & 1) {
                rad = loadF32(hostp(def + 0x4u));
                spawn = false;
            } else if (defFlags & 2) {
                rad = radFlag2;
                spawn = true;
            } else {
                rad = radDefault;
                spawn = false;
            }
            if (i < kSetCacheCap && setDataBe != 0u) {
                const u8* sdP = hostp(setData);
                s_scHot[pk].x[ln] = loadF32(sdP + 8u);
                s_scY[i] = loadF32(sdP + 12u);
                s_scZ[i] = loadF32(sdP + 16u);
                s_scHot[pk].rad[ln] = rad;
                s_scHot[pk].sdBe[ln] = setDataBe;
                const u32 f6 = u32(defFlags) & 6u;
                s_scHot[pk].simple[ln] = (f6 == 0u) ? 1u : (f6 == 4u ? 2u : 0u);
                s_scCold[i] = {def, s16(defFlags), {0, 0}};
            }
            if (!spawn) {
                if ((defFlags & 4) && spawnFlag4 == 0u) {
                    spawn = true;
                } else {
                    const u32 pos = (flagsLo & 2u) ? (loadBe32(entP + 12u) + 0xCu) : (setData + 0x8u);
                    spawn = inRange(pos, rad);
                }
            }
        }
        if (!spawn) return;

        // Spawn path, as the game has it.
        spawnCnt++;
        c.r[3] = rd8_m(m, def + 0x0u);
        c.r[4] = rd8_m(m, def + 0x1u);
        c.r[5] = rd32_m(m, def + 0x8u);
        c.r[6] = rd32_m(m, def + 0xCu);
        callDirectKeepProf(s_fnSpawnObj, c);
        const u32 obj = c.r[3];
        if (obj == 0u) {
            const u32 p = rd32_mem(m, r13 + 0xFFFF876Cu);
            objList = p ? rd32_m(m, p + 0x4u) : 0u;
            spawnFlag4 = rd32_mem(m, r13 + 0xFFFF874Cu);
            return;
        }
        wr8_m(m, entAddr + 0x0u, rd8_m(m, entAddr + 0x0u) + 1u);
        wr16_m(m, entAddr + 0x2u, u32(s32(s16(u16(rd16_m(m, entAddr + 0x2u))))) | 1u);
        wr32_m(m, obj + 0x30u, entAddr);
        const u32 tw = rd32_m(m, obj + 0x34u);
        if (tw != 0u) {
            if (flagsLo & 2u) {
                const u32 xf = rd32_m(m, entAddr + 0xCu);
                wr32_m(m, tw + 0x14u, rd32_m(m, xf + 0xCu));
                wr32_m(m, tw + 0x18u, rd32_m(m, xf + 0x10u));
                wr32_m(m, tw + 0x1Cu, rd32_m(m, xf + 0x14u));
                wr32_m(m, tw + 0x8u, rd32_m(m, xf + 0x0u));
                wr32_m(m, tw + 0xCu, rd32_m(m, xf + 0x4u));
                wr32_m(m, tw + 0x10u, rd32_m(m, xf + 0x8u));
                wr32_m(m, tw + 0x20u, rd32_m(m, xf + 0x18u));
                wr32_m(m, tw + 0x24u, rd32_m(m, xf + 0x1Cu));
                wr32_m(m, tw + 0x28u, rd32_m(m, xf + 0x20u));
                c.r[3] = rd32_m(m, entAddr + 0xCu);
                callDirectKeepProf(s_fnFreeXf, c);
                wr16_m(m, entAddr + 0x2u, u32(s32(s16(u16(rd16_m(m, entAddr + 0x2u))))) & 0xFFFFFFFDu);
            } else {
                wr32_m(m, tw + 0x14u, rd32_m(m, setData + 0x8u));
                wr32_m(m, tw + 0x18u, rd32_m(m, setData + 0xCu));
                wr32_m(m, tw + 0x1Cu, rd32_m(m, setData + 0x10u));
                wr32_m(m, tw + 0x8u, u32(s32(s16(u16(rd16_m(m, setData + 0x2u))))));
                wr32_m(m, tw + 0xCu, u32(s32(s16(u16(rd16_m(m, setData + 0x4u))))));
                wr32_m(m, tw + 0x10u, u32(s32(s16(u16(rd16_m(m, setData + 0x6u))))));
                wr32_m(m, tw + 0x20u, rd32_m(m, setData + 0x14u));
                wr32_m(m, tw + 0x24u, rd32_m(m, setData + 0x18u));
                wr32_m(m, tw + 0x28u, rd32_m(m, setData + 0x1Cu));
            }
        }
        storeF32(hostp(entAddr + 0xCu), float(radAdd + double(rad)));
        wr32_m(m, entAddr + 0x4u, obj);
        const u32 p = rd32_mem(m, r13 + 0xFFFF876Cu);
        objList = p ? rd32_m(m, p + 0x4u) : 0u;
        spawnFlag4 = rd32_mem(m, r13 + 0xFFFF874Cu);
        if (objList != s_setCacheObjList) {
            std::memset(s_scHot, 0, sizeof(s_scHot));
            s_setCacheObjList = objList;
            s_clusterBuilt = false;
            s_clusterReadyToBuild = false;
        }
    };

    const u32 uCount = u32(count);
    const u8* const epBase = ep;
    const u32 eBase = e;

    // Build 3D AABB clusters once after the initial linear scan has populated s_scHot.
    if (!s_clusterBuilt && s_clusterReadyToBuild && uCount > 32u && uCount <= kSetCacheCap) [[unlikely]] {
        static u16 s_statIdx[kSetCacheCap];
        u32 nStat = 0u;
        s_nSpecial = 0u;
        s_nFlag4 = 0u;
        std::memset(s_inSpecial, 0, uCount);
        float loX = 1e30f, hiX = -1e30f, loY = 1e30f, hiY = -1e30f, loZ = 1e30f, hiZ = -1e30f;
        for (u32 i = 0u; i < uCount; i++) {
            const SetScanHot4& h = s_scHot[i >> 2];
            const u32 ln = i & 3u;
            const u8 sm = h.simple[ln];
            const u8* entP = epBase + i * 16u;
            if (sm != 0u && h.sdBe[ln] != 0u && !(entP[3] & 2u)) {
                s_statIdx[nStat++] = u16(i);
                if (sm == 2u) s_flag4Idx[s_nFlag4++] = u16(i);
                const float x = h.x[ln], y = s_scY[i], z = s_scZ[i];
                if (x < loX) loX = x;
                if (x > hiX) hiX = x;
                if (y < loY) loY = y;
                if (y > hiY) hiY = y;
                if (z < loZ) loZ = z;
                if (z > hiZ) hiZ = z;
            } else {
                s_inSpecial[i] = 1u;
                s_specialIdx[s_nSpecial++] = u16(i);
            }
        }
        // Wave 41: 3D 10-bit Morton Z-order clustering (groups spatially close objects in X, Y, AND Z!)
        // plus separate large-radius bucket (r > 400 -> rad > 160000) so one huge trigger never
        // inflates 15 normal neighbors' cluster AABB in 2D open stages like Dry Lagoon.
        auto expand10 = [](u32 v) -> u32 {
            v &= 0x3FFu;
            v = (v | (v << 16)) & 0x030000FFu;
            v = (v | (v << 8))  & 0x0300F00Fu;
            v = (v | (v << 4))  & 0x030C30C3u;
            v = (v | (v << 2))  & 0x09249249u;
            return v;
        };
        const float invX = (hiX > loX + 1e-3f) ? (1023.f / (hiX - loX)) : 0.f;
        const float invY = (hiY > loY + 1e-3f) ? (1023.f / (hiY - loY)) : 0.f;
        const float invZ = (hiZ > loZ + 1e-3f) ? (1023.f / (hiZ - loZ)) : 0.f;
        static u32 s_mortonKey[kSetCacheCap];
        for (u32 k = 0u; k < nStat; k++) {
            const u16 oi = s_statIdx[k];
            const float x = s_scHot[oi >> 2].x[oi & 3u];
            const float y = s_scY[oi];
            const float z = s_scZ[oi];
            const float rad = s_scHot[oi >> 2].rad[oi & 3u];
            const u32 mx = u32((x - loX) * invX);
            const u32 my = u32((y - loY) * invY);
            const u32 mz = u32((z - loZ) * invZ);
            const u32 bigBit = (rad > 160000.f) ? 0x80000000u : 0u;
            s_mortonKey[oi] = bigBit | expand10(mx) | (expand10(my) << 1) | (expand10(mz) << 2);
        }
        std::sort(s_statIdx, s_statIdx + nStat, [&](u16 a, u16 b) {
            return s_mortonKey[a] < s_mortonKey[b];
        });
        s_nClusters = (nStat + kClusterSize - 1u) / kClusterSize;
        s_nBoxPacks = (s_nClusters + 3u) >> 2;
        for (u32 bp = 0u; bp < s_nBoxPacks; bp++) {
            for (u32 ln = 0u; ln < 4u; ln++) {
                s_clBoxes[bp].minX[ln] = 1e30f;  s_clBoxes[bp].maxX[ln] = -1e30f;
                s_clBoxes[bp].minY[ln] = 1e30f;  s_clBoxes[bp].maxY[ln] = -1e30f;
                s_clBoxes[bp].minZ[ln] = 1e30f;  s_clBoxes[bp].maxZ[ln] = -1e30f;
            }
        }
        for (u32 cl = 0u; cl < s_nClusters; cl++) {
            const u32 beg = cl * kClusterSize;
            const u32 end = (beg + kClusterSize < nStat) ? (beg + kClusterSize) : nStat;
            const u32 cnt = end - beg;
            const u32 nPk = (cnt + 3u) >> 2;
            s_clPackCnt[cl] = u8(nPk);
            float bMinX = 1e30f, bMaxX = -1e30f;
            float bMinY = 1e30f, bMaxY = -1e30f;
            float bMinZ = 1e30f, bMaxZ = -1e30f;
            for (u32 pk = 0u; pk < nPk; pk++) {
                ClusterItem4& dst = s_clItems[cl * 4u + pk];
                for (u32 ln = 0u; ln < 4u; ln++) {
                    const u32 pos = beg + pk * 4u + ln;
                    if (pos < end) {
                        const u16 oi = s_statIdx[pos];
                        const float x = s_scHot[oi >> 2].x[oi & 3u];
                        const float y = s_scY[oi];
                        const float z = s_scZ[oi];
                        const float rad = s_scHot[oi >> 2].rad[oi & 3u];
                        const float r = (rad > 0.f) ? (std::sqrt(rad) + 0.05f) : 0.f;
                        dst.x[ln] = x; dst.y[ln] = y; dst.z[ln] = z; dst.rad[ln] = rad;
                        dst.sdBe[ln] = s_scHot[oi >> 2].sdBe[oi & 3u];
                        dst.origIdx[ln] = oi;
                        if (x - r < bMinX) bMinX = x - r;
                        if (x + r > bMaxX) bMaxX = x + r;
                        if (y - r < bMinY) bMinY = y - r;
                        if (y + r > bMaxY) bMaxY = y + r;
                        if (z - r < bMinZ) bMinZ = z - r;
                        if (z + r > bMaxZ) bMaxZ = z + r;
                    } else {
                        dst.x[ln] = 0.f; dst.y[ln] = 0.f; dst.z[ln] = 0.f; dst.rad[ln] = -1.f;
                        dst.sdBe[ln] = 0u; dst.origIdx[ln] = 0u;
                    }
                }
            }
            const u32 bp = cl >> 2;
            const u32 bl = cl & 3u;
            s_clBoxes[bp].minX[bl] = bMinX; s_clBoxes[bp].maxX[bl] = bMaxX;
            s_clBoxes[bp].minY[bl] = bMinY; s_clBoxes[bp].maxY[bl] = bMaxY;
            s_clBoxes[bp].minZ[bl] = bMinZ; s_clBoxes[bp].maxZ[bl] = bMaxZ;
        }
        s_clusterCount = uCount;
        s_auditPhase = 0u;
        s_clusterBuilt = true;
    }

    bool usedClusters = false;
    if (s_clusterBuilt && uCount == s_clusterCount) [[likely]] {
        u16 cand[192];
        u32 nCand = 0u;
        bool candOverflow = false;
        auto pushCand = [&](u16 oi) {
            if (nCand < 192u) cand[nCand++] = oi;
            else candOverflow = true;
        };

        // 1) Wave 43: Triangle-inequality motion guard (skips ~75% of full cluster scans!)
        const float mdx = px - s_lastScanX, mdy = py - s_lastScanY, mdz = pz - s_lastScanZ;
        const float movedSq = mdx * mdx + mdy * mdy + mdz * mdz;
        const bool canSkipClusters = s_hasMotionRef && (spawnFlag4 != 0u) && (s_motionSkipStreak < 3u) &&
                                     (movedSq < s_lastMinMarginSq);
        u32 hitClusters = 0u;
        if (canSkipClusters) {
            s_motionSkipStreak++;
        } else {
            s_motionSkipStreak = 0u;
            float minMargin = 48.0f;
            for (u32 bp = 0u; bp < s_nBoxPacks; bp++) {
                const ClusterBox4& b = s_clBoxes[bp];
                uint32x4_t in = vandq_u32(vcgeq_f32(vPx, vld1q_f32(b.minX)), vcleq_f32(vPx, vld1q_f32(b.maxX)));
                in = vandq_u32(in, vandq_u32(vcgeq_f32(vPy, vld1q_f32(b.minY)), vcleq_f32(vPy, vld1q_f32(b.maxY))));
                in = vandq_u32(in, vandq_u32(vcgeq_f32(vPz, vld1q_f32(b.minZ)), vcleq_f32(vPz, vld1q_f32(b.maxZ))));
                const uint32x2_t mOr = vorr_u32(vget_low_u32(in), vget_high_u32(in));
                if (vget_lane_u32(vpmax_u32(mOr, mOr), 0) == 0u) [[likely]] {
                    // Track closest box distance conservatively
                    const float32x4_t gx = vmaxq_f32(vsubq_f32(vld1q_f32(b.minX), vPx), vsubq_f32(vPx, vld1q_f32(b.maxX)));
                    const float32x4_t gy = vmaxq_f32(vsubq_f32(vld1q_f32(b.minY), vPy), vsubq_f32(vPy, vld1q_f32(b.maxY)));
                    const float32x4_t gz = vmaxq_f32(vsubq_f32(vld1q_f32(b.minZ), vPz), vsubq_f32(vPz, vld1q_f32(b.maxZ)));
                    const float32x4_t gmax = vmaxq_f32(gx, vmaxq_f32(gy, gz));
                    const float32x2_t gmin2 = vpmin_f32(vget_low_f32(gmax), vget_high_f32(gmax));
                    const float boxGap = vget_lane_f32(vpmin_f32(gmin2, gmin2), 0);
                    if (boxGap < minMargin) minMargin = (boxGap > 0.f) ? boxGap : 0.f;
                    continue;
                }

                u32 boxMask[4];
                vst1q_u32(boxMask, in);
                for (u32 bl = 0u; bl < 4u; bl++) {
                    if (boxMask[bl] == 0u) continue;
                    const u32 cl = (bp << 2) + bl;
                    hitClusters++;
                    const u32 nPk = s_clPackCnt[cl];
                    for (u32 pk = 0u; pk < nPk; pk++) {
                        const ClusterItem4& it = s_clItems[cl * 4u + pk];
                        const float32x4_t dx = vsubq_f32(vPx, vld1q_f32(it.x));
                        const float32x4_t dy = vsubq_f32(vPy, vld1q_f32(it.y));
                        const float32x4_t dz = vsubq_f32(vPz, vld1q_f32(it.z));
                        const float32x4_t d2 = vaddq_f32(vaddq_f32(vmulq_f32(dx, dx), vmulq_f32(dy, dy)), vmulq_f32(dz, dz));
                        const float32x4_t vRad = vld1q_f32(it.rad);
                        const uint32x4_t mxyz = vmvnq_u32(vcgtq_f32(d2, vRad));
                        const uint32x2_t iOr = vorr_u32(vget_low_u32(mxyz), vget_high_u32(mxyz));
                        if (vget_lane_u32(vpmax_u32(iOr, iOr), 0) == 0u) [[likely]] {
                            // Fast conservative margin lower bound: (d2 - rad) / (2 * (sqrt(d2)+1)) -> only when d2 close to rad
                            const float32x4_t diff = vsubq_f32(d2, vRad);
                            const float32x4_t nearLim = vmulq_f32(vRad, vdupq_n_f32(0.18f));
                            const uint32x4_t isNear = vcltq_f32(diff, nearLim);
                            const uint32x2_t nOr = vorr_u32(vget_low_u32(isNear), vget_high_u32(isNear));
                            if (vget_lane_u32(vpmax_u32(nOr, nOr), 0) != 0u) {
                                float d2Arr[4], rArr[4];
                                vst1q_f32(d2Arr, d2);
                                vst1q_f32(rArr, vRad);
                                for (u32 ln = 0u; ln < 4u; ln++) {
                                    if (rArr[ln] > 0.f) {
                                        const float gap = std::sqrt(d2Arr[ln]) - std::sqrt(rArr[ln]);
                                        if (gap < minMargin) minMargin = (gap > 0.f) ? gap : 0.f;
                                    }
                                }
                            }
                            continue;
                        }
                        u32 laneMask[4];
                        vst1q_u32(laneMask, mxyz);
                        for (u32 ln = 0u; ln < 4u; ln++) {
                            if (laneMask[ln] == 0u) continue;
                            const u16 oi = it.origIdx[ln];
                            const u8* entP = epBase + u32(oi) * 16u;
                            if ((entP[2] & 0x80u) != 0u && (entP[3] & 1u) == 0u) {
                                pushCand(oi);
                            }
                        }
                    }
                }
            }
            s_lastScanX = px; s_lastScanY = py; s_lastScanZ = pz;
            const float safeM = (minMargin > 1.0f) ? (minMargin - 1.0f) : 0.f;
            s_lastMinMarginSq = safeM * safeM;
            s_hasMotionRef = (nCand == 0u && safeM > 0.5f);
        }
        fast4Packs = hitClusters;
        actPacks = s_nClusters;

        // 2) Always check special/dynamic/uncached entries (fast 1-byte active/spawned skip).
        for (u32 k = 0u; k < s_nSpecial; k++) {
            const u16 oi = s_specialIdx[k];
            const u8* entP = epBase + u32(oi) * 16u;
            if ((entP[2] & 0x80u) != 0u && (entP[3] & 1u) == 0u) {
                pushCand(oi);
            }
        }
        // 3) If spawnFlag4 == 0, defFlags & 4 entries must always spawn regardless of distance.
        if (spawnFlag4 == 0u) [[unlikely]] {
            for (u32 k = 0u; k < s_nFlag4; k++) {
                const u16 oi = s_flag4Idx[k];
                const u8* entP = epBase + u32(oi) * 16u;
                if ((entP[2] & 0x80u) != 0u && (entP[3] & 1u) == 0u) {
                    pushCand(oi);
                }
            }
        }
        // 4) Rolling 1/8th header audit: catch any object that gained flagsLo&2 (moved xf) or changed setData.
        const u32 aBeg = (s_auditPhase * uCount) >> 3;
        const u32 aEnd = ((s_auditPhase + 1u) * uCount) >> 3;
        s_auditPhase = (s_auditPhase + 1u) & 7u;
        for (u32 i = aBeg; i < aEnd; i++) {
            if (s_inSpecial[i]) continue;
            const u8* entP = epBase + i * 16u;
            u32 sdBe;
            std::memcpy(&sdBe, entP + 8u, 4);
            if ((entP[3] & 2u) != 0u || sdBe != s_scHot[i >> 2].sdBe[i & 3u]) [[unlikely]] {
                s_inSpecial[i] = 1u;
                s_specialIdx[s_nSpecial++] = u16(i);
                if ((entP[2] & 0x80u) != 0u && (entP[3] & 1u) == 0u) {
                    pushCand(u16(i));
                }
            }
        }

        if (!candOverflow) [[likely]] {
            usedClusters = true;
            if (nCand > 1u) std::sort(cand, cand + nCand);
            u32 prevOi = 0xFFFFFFFFu;
            for (u32 k = 0u; k < nCand; k++) {
                const u32 oi = cand[k];
                if (oi == prevOi) continue;
                prevOi = oi;
                handleOne(oi, eBase + oi * 16u, epBase + oi * 16u);
                if (!s_clusterBuilt) {
                    // objList changed mid-spawn: finish remaining entries linearly to stay 100% exact.
                    for (u32 j = oi + 1u; j < uCount; j++) {
                        if ((j & 63u) == 0u) [[unlikely]] c.poll();
                        handleOne(j, eBase + j * 16u, epBase + j * 16u);
                    }
                    break;
                }
            }
            c.poll();
        }
    }

    if (!usedClusters) {
    const u32 fastLim = (uCount < kSetCacheCap) ? (uCount & ~3u) : kSetCacheCap;
    alignas(16) static constexpr u32 kActMask[16][4] = {
        {0u, 0u, 0u, 0u},           {~0u, 0u, 0u, 0u},         {0u, ~0u, 0u, 0u},         {~0u, ~0u, 0u, 0u},
        {0u, 0u, ~0u, 0u},          {~0u, 0u, ~0u, 0u},        {0u, ~0u, ~0u, 0u},        {~0u, ~0u, ~0u, 0u},
        {0u, 0u, 0u, ~0u},          {~0u, 0u, 0u, ~0u},        {0u, ~0u, 0u, ~0u},        {~0u, ~0u, 0u, ~0u},
        {0u, 0u, ~0u, ~0u},         {~0u, 0u, ~0u, ~0u},       {0u, ~0u, ~0u, ~0u},       {~0u, ~0u, ~0u, ~0u},
    };
    u32 idx = 0u;
    for (; idx < fastLim; idx += 4u, e += 64u, ep += 64u) {
        if ((idx & 63u) == 0u) [[unlikely]] c.poll();
        __builtin_prefetch(ep + 256, 0, 0);
        const u8 l0 = ep[3], l1 = ep[19], l2 = ep[35], l3 = ep[51];
        const u32 act = (((ep[2] & 0x80u) && !(l0 & 1u)) ? 1u : 0u)
                      | (((ep[18] & 0x80u) && !(l1 & 1u)) ? 2u : 0u)
                      | (((ep[34] & 0x80u) && !(l2 & 1u)) ? 4u : 0u)
                      | (((ep[50] & 0x80u) && !(l3 & 1u)) ? 8u : 0u);
        if (act == 0u) continue;
        actPacks++;

        const SetScanHot4& h = s_scHot[idx >> 2];
        __builtin_prefetch(&s_scHot[(idx >> 2) + 4u], 0, 0);
        const u8 maxSimp = (spawnFlag4 != 0u) ? 2u : 1u;
        bool allActiveSimple = true;
        if (act & 1u) {
            u32 sd0; std::memcpy(&sd0, ep + 8u, 4);
            const u8 sm = h.simple[0];
            if (sm == 0u || sm > maxSimp || (l0 & 2u) || sd0 != h.sdBe[0]) allActiveSimple = false;
        }
        if (allActiveSimple && (act & 2u)) {
            u32 sd1; std::memcpy(&sd1, ep + 24u, 4);
            const u8 sm = h.simple[1];
            if (sm == 0u || sm > maxSimp || (l1 & 2u) || sd1 != h.sdBe[1]) allActiveSimple = false;
        }
        if (allActiveSimple && (act & 4u)) {
            u32 sd2; std::memcpy(&sd2, ep + 40u, 4);
            const u8 sm = h.simple[2];
            if (sm == 0u || sm > maxSimp || (l2 & 2u) || sd2 != h.sdBe[2]) allActiveSimple = false;
        }
        if (allActiveSimple && (act & 8u)) {
            u32 sd3; std::memcpy(&sd3, ep + 56u, 4);
            const u8 sm = h.simple[3];
            if (sm == 0u || sm > maxSimp || (l3 & 2u) || sd3 != h.sdBe[3]) allActiveSimple = false;
        }

        if (allActiveSimple) [[likely]] {
            fast4Packs++;
            const u32 nAct = u32(__builtin_popcount(act));
            activeCnt += nAct;
            cacheHitCnt += nAct;

            const uint32x4_t vAct = vld1q_u32(kActMask[act]);
            const float32x4_t vRad = vld1q_f32(h.rad);
            const float32x4_t dx = vsubq_f32(vPx, vld1q_f32(h.x));
            const float32x4_t dx2 = vmulq_f32(dx, dx);
            const uint32x4_t mx = vandq_u32(vAct, vmvnq_u32(vcgtq_f32(dx2, vRad)));
            const uint32x2_t mxOr = vorr_u32(vget_low_u32(mx), vget_high_u32(mx));
            if (vget_lane_u32(vpmax_u32(mxOr, mxOr), 0) == 0u) [[likely]] continue;

            const float32x4_t dy = vsubq_f32(vPy, vld1q_f32(&s_scY[idx]));
            const float32x4_t dz = vsubq_f32(vPz, vld1q_f32(&s_scZ[idx]));
            const float32x4_t d2 = vaddq_f32(vaddq_f32(dx2, vmulq_f32(dy, dy)), vmulq_f32(dz, dz));
            const uint32x4_t mxyz = vandq_u32(vAct, vmvnq_u32(vcgtq_f32(d2, vRad)));
            const uint32x2_t mOr = vorr_u32(vget_low_u32(mxyz), vget_high_u32(mxyz));
            if (vget_lane_u32(vpmax_u32(mOr, mOr), 0) == 0u) [[likely]] continue;

            // At least one active lane is in range: undo counts and run exact scalar handler on active lanes.
            activeCnt -= nAct;
            cacheHitCnt -= nAct;
        }
        if (act & 1u) handleOne(idx + 0u, e + 0u,  ep + 0u);
        if (act & 2u) handleOne(idx + 1u, e + 16u, ep + 16u);
        if (act & 4u) handleOne(idx + 2u, e + 32u, ep + 32u);
        if (act & 8u) handleOne(idx + 3u, e + 48u, ep + 48u);
    }
    for (; idx < uCount; idx++, e += 16u, ep += 16u) {
        if ((idx & 63u) == 0u) [[unlikely]] c.poll();
        handleOne(idx, e, ep);
    }
    if (uCount > 32u && uCount <= kSetCacheCap) s_clusterReadyToBuild = true;
    }
    static u32 s_scanCalls = 0u;
    static u64 s_scanUs = 0u, s_scanTotN = 0u, s_scanTotAct = 0u, s_scanTotHits = 0u, s_scanTotSpawns = 0u;
    static u64 s_scanTotFast4 = 0u, s_scanTotActPacks = 0u;
    s_scanUs += sceKernelGetProcessTimeWide() - scanT0;
    s_scanTotN += u32(count);
    s_scanTotAct += activeCnt;
    s_scanTotHits += cacheHitCnt;
    s_scanTotSpawns += spawnCnt;
    s_scanTotFast4 += fast4Packs;
    s_scanTotActPacks += actPacks;
    if (++s_scanCalls == 600u) {
        log("[hle] setscan: %.1f us/call (avg count=%u active=%u hits=%u fast4=%u/%u spawns=%u/600)\n",
            double(s_scanUs) / 600.0, u32(s_scanTotN / 600u), u32(s_scanTotAct / 600u),
            u32(s_scanTotHits / 600u), u32(s_scanTotFast4 / 600u), u32(s_scanTotActPacks / 600u),
            u32(s_scanTotSpawns));
        s_scanCalls = 0u; s_scanUs = 0u; s_scanTotN = 0u; s_scanTotAct = 0u; s_scanTotHits = 0u; s_scanTotSpawns = 0u;
        s_scanTotFast4 = 0u; s_scanTotActPacks = 0u;
    }
    c.lr = savedLr;
}

// 0x800FA704: AXFX reverb for one channel (r5 = 0..2) of a 160-sample AX frame (r3, s32 samples
// in place; r4 = the reverb state): optional pre-delay, 3 parallel combs, 2 all-passes, a damped
// low-pass, a third all-pass, then a dry/wet mix. It runs 3x per AI irq (200/s) and was 10-13% of
// all Core 1 time in City Escape, mostly guest-memory byte swaps of the recompiled body. Native
// port with the same state layout and the same double-then-single rounding of every operation.
bool g_vitaAudioReverb = true;  // config.ini audio_reverb
extern bool g_vitaAudioLazyWake;  // Wave A1, vita_audio_fast.cpp (config.ini audio_lazy_wake)

namespace {
struct ScopedArmFtz {
    u32 saved = 0;
    ScopedArmFtz() {
#if defined(__arm__) && defined(__VFP_FP__)
        asm volatile("vmrs %0, fpscr" : "=r"(saved));
        if ((saved & (1u << 24)) == 0u) {
            const u32 ftz = saved | (1u << 24);
            asm volatile("vmsr fpscr, %0" :: "r"(ftz));
        }
#endif
    }
    ~ScopedArmFtz() {
#if defined(__arm__) && defined(__VFP_FP__)
        if ((saved & (1u << 24)) == 0u) {
            asm volatile("vmsr fpscr, %0" :: "r"(saved));
        }
#endif
    }
};
}  // namespace

// Wave 31: Core 0 pipelined worker for axfxReverbHiProc (1-block = 5 ms latency, zero guest RAM
// access from Core 0 via private host little-endian float rings, lock-free zero-syscall fast path).
namespace {
struct ReverbHostChan {
    u32 lastR = 0u;
    s32 preLen = 0;
    u32 cl[3]{}, al[3]{};      // ring lengths in float samples
    u32 ci[3]{}, co[3]{};      // comb write/read indices in samples
    u32 ai[3]{}, ao[3]{};      // allpass write/read indices in samples
    float cs[3]{}, as[3]{};
    float lpf = 0.f, preVal = 0.f;
    std::vector<float> cb[3], ab[3];

    float coef = 0.f, damp = 0.f, wet = 0.f, dry = 1.f, kAp2Gain = 0.f;
    float cg[3]{};
    bool hasOut = false;
    bool vecOk = false;

    alignas(16) u8 inBuf[640]{};
    alignas(16) u8 outBuf[640]{};

    std::atomic<u32> busy{0u};  // 0 = idle, 1 = running on Core 0, 2 = Core 1 waiting on doneSema
    SceUID doneSema = -1;
};

static ReverbHostChan s_revCh[3];
static u32 s_revQ[16]{};
static std::atomic<u32> s_revQHead{0u};
static std::atomic<u32> s_revQTail{0u};
static SceUID s_revWorkSema = -1;
static SceUID s_revThread = -1;
static std::atomic<u64> s_revC0Us{0u};
static bool s_revInitDone = false;
static bool s_revAsyncOk = false;
// Wave A1: config.ini audio_lazy_wake. The worker drains the queue and sleeps only when it is
// empty; Core 1 signals the semaphore only when the worker sleeps (Dekker-style handshake on
// s_revSleeping / s_revQHead, both seq_cst). Fixed at worker start.
static bool s_revLazy = false;
static std::atomic<u32> s_revSleeping{0u};

void processReverbHostChan(ReverbHostChan& ch) {
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
    ScopedArmFtz ftzGuard;

    const float damp = ch.damp;
    const float d2 = damp * damp;
    const float dampPowArr[4] = {damp, d2, d2 * damp, d2 * d2};
    const float32x4_t vDampPow = vld1q_f32(dampPowArr);
    const float32x4_t vZero = vdupq_n_f32(0.f);
    const float32x4_t vD = vdupq_n_f32(damp);
    const float32x4_t vD2 = vdupq_n_f32(d2);
    const float32x4_t vAp2Gain = vdupq_n_f32(ch.kAp2Gain);
    const float32x4_t vCoef = vdupq_n_f32(ch.coef);
    const float32x4_t vWet = vdupq_n_f32(ch.wet);
    const float32x4_t vDry = vdupq_n_f32(ch.dry);
    const float32x4_t vCg0 = vdupq_n_f32(ch.cg[0]);
    const float32x4_t vCg1 = vdupq_n_f32(ch.cg[1]);
    const float32x4_t vCg2 = vdupq_n_f32(ch.cg[2]);

    float* const cb0 = ch.cb[0].data();
    float* const cb1 = ch.cb[1].data();
    float* const cb2 = ch.cb[2].data();
    float* const ab0 = ch.ab[0].data();
    float* const ab1 = ch.ab[1].data();
    float* const ab2 = ch.ab[2].data();
    const bool hasPre = (ch.preLen != 0);

    for (u32 i = 0u; i < 160u;) {
        if (ch.vecOk) {
            u32 maxSmp = 160u - i;
            for (u32 j = 0u; j < 3u; j++) {
                const u32 rci = ch.cl[j] - ch.ci[j]; if (rci < maxSmp) maxSmp = rci;
                const u32 rco = ch.cl[j] - ch.co[j]; if (rco < maxSmp) maxSmp = rco;
                const u32 rai = ch.al[j] - ch.ai[j]; if (rai < maxSmp) maxSmp = rai;
                const u32 rao = ch.al[j] - ch.ao[j]; if (rao < maxSmp) maxSmp = rao;
            }
            const u32 nBatch = maxSmp >> 2;
            if (nBatch != 0u) {
                float32x4_t csPrev0 = vdupq_n_f32(ch.cs[0]);
                float32x4_t csPrev1 = vdupq_n_f32(ch.cs[1]);
                float32x4_t csPrev2 = vdupq_n_f32(ch.cs[2]);
                float32x4_t asPrev0 = vdupq_n_f32(ch.as[0]);
                float32x4_t asPrev1 = vdupq_n_f32(ch.as[1]);
                float32x4_t asPrev2 = vdupq_n_f32(ch.as[2]);
                float32x4_t lpfPrev = vdupq_n_f32(ch.lpf);
                float32x4_t prePrev = hasPre ? vdupq_n_f32(ch.preVal) : vZero;

                const u8* inP = ch.inBuf + i * 4u;
                u8* outP = ch.outBuf + i * 4u;
                float* cbI0 = cb0 + ch.ci[0]; const float* cbO0 = cb0 + ch.co[0];
                float* cbI1 = cb1 + ch.ci[1]; const float* cbO1 = cb1 + ch.co[1];
                float* cbI2 = cb2 + ch.ci[2]; const float* cbO2 = cb2 + ch.co[2];
                float* abI0 = ab0 + ch.ai[0]; const float* abO0 = ab0 + ch.ao[0];
                float* abI1 = ab1 + ch.ai[1]; const float* abO1 = ab1 + ch.ao[1];
                float* abI2 = ab2 + ch.ai[2]; const float* abO2 = ab2 + ch.ao[2];

                for (u32 b = 0u; b < nBatch; b++) {
                    const float32x4_t x = vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(inP))));
                    inP += 16;
                    float32x4_t in = x;
                    if (hasPre) {
                        in = vextq_f32(prePrev, x, 3);
                        prePrev = x;
                    }
                    const float32x4_t o0 = vld1q_f32(cbO0); cbO0 += 4;
                    vst1q_f32(cbI0, vaddq_f32(vmulq_f32(vextq_f32(csPrev0, o0, 3), vCg0), in));
                    cbI0 += 4; csPrev0 = o0;

                    const float32x4_t o1 = vld1q_f32(cbO1); cbO1 += 4;
                    vst1q_f32(cbI1, vaddq_f32(vmulq_f32(vextq_f32(csPrev1, o1, 3), vCg1), in));
                    cbI1 += 4; csPrev1 = o1;

                    const float32x4_t o2 = vld1q_f32(cbO2); cbO2 += 4;
                    vst1q_f32(cbI2, vaddq_f32(vmulq_f32(vextq_f32(csPrev2, o2, 3), vCg2), in));
                    cbI2 += 4; csPrev2 = o2;

                    float32x4_t y = vaddq_f32(vaddq_f32(o0, o1), o2);

                    {
                        const float32x4_t a = vld1q_f32(abO0); abO0 += 4;
                        const float32x4_t asv = vextq_f32(asPrev0, a, 3);
                        const float32x4_t t = vaddq_f32(vmulq_f32(asv, vCoef), y);
                        vst1q_f32(abI0, t); abI0 += 4;
                        y = vsubq_f32(asv, vmulq_f32(t, vCoef));
                        asPrev0 = a;
                    }
                    {
                        const float32x4_t a = vld1q_f32(abO1); abO1 += 4;
                        const float32x4_t asv = vextq_f32(asPrev1, a, 3);
                        const float32x4_t t = vaddq_f32(vmulq_f32(asv, vCoef), y);
                        vst1q_f32(abI1, t); abI1 += 4;
                        y = vsubq_f32(asv, vmulq_f32(t, vCoef));
                        asPrev1 = a;
                    }
                    {
                        float32x4_t u = vmulq_f32(y, vAp2Gain);
                        u = vaddq_f32(u, vmulq_f32(vextq_f32(vZero, u, 3), vD));
                        u = vaddq_f32(u, vmulq_f32(vextq_f32(vZero, u, 2), vD2));
                        y = vaddq_f32(u, vmulq_lane_f32(vDampPow, vget_high_f32(lpfPrev), 1));
                        lpfPrev = y;
                    }
                    {
                        const float32x4_t a = vld1q_f32(abO2); abO2 += 4;
                        const float32x4_t asv = vextq_f32(asPrev2, a, 3);
                        const float32x4_t t = vaddq_f32(vmulq_f32(asv, vCoef), y);
                        vst1q_f32(abI2, t); abI2 += 4;
                        y = vsubq_f32(asv, vmulq_f32(t, vCoef));
                        asPrev2 = a;
                    }
                    const float32x4_t outF = vaddq_f32(vmulq_f32(y, vWet), vmulq_f32(x, vDry));
                    vst1q_u8(outP, vrev32q_u8(vreinterpretq_u8_s32(vcvtq_s32_f32(outF))));
                    outP += 16;
                }

                ch.cs[0] = vgetq_lane_f32(csPrev0, 3);
                ch.cs[1] = vgetq_lane_f32(csPrev1, 3);
                ch.cs[2] = vgetq_lane_f32(csPrev2, 3);
                ch.as[0] = vgetq_lane_f32(asPrev0, 3);
                ch.as[1] = vgetq_lane_f32(asPrev1, 3);
                ch.as[2] = vgetq_lane_f32(asPrev2, 3);
                ch.lpf = vgetq_lane_f32(lpfPrev, 3);
                if (hasPre) ch.preVal = vgetq_lane_f32(prePrev, 3);

                const u32 smps = nBatch << 2;
                for (u32 j = 0u; j < 3u; j++) {
                    ch.ci[j] += smps; if (ch.ci[j] == ch.cl[j]) ch.ci[j] = 0u;
                    ch.co[j] += smps; if (ch.co[j] == ch.cl[j]) ch.co[j] = 0u;
                    ch.ai[j] += smps; if (ch.ai[j] == ch.al[j]) ch.ai[j] = 0u;
                    ch.ao[j] += smps; if (ch.ao[j] == ch.al[j]) ch.ao[j] = 0u;
                }
                i += smps;
                continue;
            }
        }
        // Scalar wrap step
        u32 raw;
        std::memcpy(&raw, ch.inBuf + i * 4u, 4);
        const float x = float(s32(__builtin_bswap32(raw)));
        float in = x;
        if (hasPre) {
            in = ch.preVal;
            ch.preVal = x;
        }
        float sum = 0.f;
        for (u32 j = 0u; j < 3u; j++) {
            float* cbp = ch.cb[j].data();
            cbp[ch.ci[j]] = ch.cg[j] * ch.cs[j] + in;
            if (++ch.ci[j] == ch.cl[j]) ch.ci[j] = 0u;
            const float o = cbp[ch.co[j]];
            if (++ch.co[j] == ch.cl[j]) ch.co[j] = 0u;
            ch.cs[j] = o;
            sum = (j == 0u) ? o : (sum + o);
        }
        float y = sum;
        for (u32 j = 0u; j < 3u; j++) {
            if (j == 2u) {
                y = ch.damp * ch.lpf + y * ch.kAp2Gain;
                ch.lpf = y;
            }
            float* abp = ch.ab[j].data();
            const float t = ch.coef * ch.as[j] + y;
            abp[ch.ai[j]] = t;
            y = ch.as[j] - ch.coef * t;
            if (++ch.ai[j] == ch.al[j]) ch.ai[j] = 0u;
            ch.as[j] = abp[ch.ao[j]];
            if (++ch.ao[j] == ch.al[j]) ch.ao[j] = 0u;
        }
        const u32 w = __builtin_bswap32(Ctx::fctiw(double(ch.wet * y + ch.dry * x), true));
        std::memcpy(ch.outBuf + i * 4u, &w, 4);
        i++;
    }
    ch.hasOut = true;
    s_revC0Us.fetch_add(sceKernelGetProcessTimeWide() - t0, std::memory_order_relaxed);
}

void reverbFinishJob(u32 k) {
    ReverbHostChan& ch = s_revCh[k];
    processReverbHostChan(ch);
    if (ch.busy.exchange(0u, std::memory_order_acq_rel) == 2u) {
        sceKernelSignalSema(ch.doneSema, 1);
    }
}

int reverbWorkerEntry(SceSize, void*) {
    if (s_revLazy) {
        for (;;) {
            const u32 tail = s_revQTail.load(std::memory_order_relaxed);
            if (tail != s_revQHead.load(std::memory_order_seq_cst)) {
                const u32 k = s_revQ[tail & 15u];
                s_revQTail.store(tail + 1u, std::memory_order_release);
                if (k < 3u) reverbFinishJob(k);
                continue;
            }
            s_revSleeping.store(1u, std::memory_order_seq_cst);
            if (s_revQTail.load(std::memory_order_relaxed) != s_revQHead.load(std::memory_order_seq_cst)) {
                s_revSleeping.store(0u, std::memory_order_relaxed);
                continue;
            }
            if (sceKernelWaitSema(s_revWorkSema, 1, nullptr) < 0) break;
            s_revSleeping.store(0u, std::memory_order_relaxed);
        }
        return 0;
    }
    for (;;) {
        if (sceKernelWaitSema(s_revWorkSema, 1, nullptr) < 0) break;
        const u32 tail = s_revQTail.fetch_add(1u, std::memory_order_acq_rel);
        const u32 k = s_revQ[tail & 15u];
        if (k < 3u) {
            ReverbHostChan& ch = s_revCh[k];
            processReverbHostChan(ch);
            if (ch.busy.exchange(0u, std::memory_order_acq_rel) == 2u) {
                sceKernelSignalSema(ch.doneSema, 1);
            }
        }
    }
    return 0;
}

void initReverbCore0Worker() {
    s_revInitDone = true;
    s_revLazy = g_vitaAudioLazyWake;
    s_revWorkSema = sceKernelCreateSema("sa2b_rev_w", 0, 0, 16, nullptr);
    if (s_revWorkSema < 0) return;
    for (u32 k = 0u; k < 3u; k++) {
        s_revCh[k].doneSema = sceKernelCreateSema("sa2b_rev_d", 0, 0, 4, nullptr);
        if (s_revCh[k].doneSema < 0) return;
    }
    // Wave 31b: pin to Core 2 (0x40000, ~42% idle) at prio 64 (above gxPrepThread prio 72) so each
    // ~31 us reverb block finishes immediately (< 0.1 ms of a 5 ms AX tick) instead of starving behind
    // Core 0's 15-20 ms vitaGL render bursts (which caused 973/6000 Core 1 waits at prio 76 on Core 0).
    s_revThread = sceKernelCreateThread("sa2b_reverb", reverbWorkerEntry, 64, 0x8000, 0, 0x40000, nullptr);
    if (s_revThread < 0) return;
    if (sceKernelStartThread(s_revThread, 0, nullptr) < 0) return;
    s_revAsyncOk = true;
}
}  // namespace

HLE(axfxReverbHiProc) {
    const SceUInt64 revT0 = sceKernelGetProcessTimeWide();
    u8* const m = g_mem;
    const u32 smp = c.r[3];
    const u32 R = c.r[4];
    const u32 k = c.r[5];
    auto F = [](u32 a) -> float { return loadF32(hostp(a)); };

    const float kAp2Gain = F(0x803B0844u);
    const float kOne = F(0x803B0840u);
    const float coef = F(R + 0x168u);
    const float damp = F(R + 0x1A0u);
    const float wet = F(R + 0x19Cu) * kOne;
    const float dry = kOne - wet;
    u8* const io = hostp(smp);
    c.r[3] = smp + 159u * 4u;

    if (!g_vitaAudioReverb) {
        // Reverb off: keep the dry share of the aux signal, drop the tail.
        for (u32 i = 0; i < 160u; i++) {
            u32 w;
            std::memcpy(&w, io + i * 4u, 4);
            const float x = float(s32(__builtin_bswap32(w)));
            w = __builtin_bswap32(Ctx::fctiw(double(dry * x), true));
            std::memcpy(io + i * 4u, &w, 4);
        }
        return;
    }

    if (!s_revInitDone) [[unlikely]] initReverbCore0Worker();

    if (s_revAsyncOk && k < 3u) [[likely]] {
        ReverbHostChan& ch = s_revCh[k];
        static u32 s_c1Calls = 0u, s_c1Waits = 0u, s_c1Wakes = 0u;
        static u64 s_c1Us = 0u;

        // Wait for channel k's previous Core 0 job (zero syscalls when Core 0 already finished).
        if (ch.busy.load(std::memory_order_acquire) != 0u) [[unlikely]] {
            u32 exp = 1u;
            if (ch.busy.compare_exchange_strong(exp, 2u, std::memory_order_acq_rel)) {
                s_c1Waits++;
                sceKernelWaitSema(ch.doneSema, 1, nullptr);
            }
        }

        const u32 combBase = R + 0xB4u + k * 60u;
        const u32 apBase = R + k * 60u;
        const s32 preLen = s32(rd32_m(m, R + 0x1A4u));
        u32 clS[3], alS[3];
        bool dimsValid = true;
        for (u32 j = 0u; j < 3u; j++) {
            const u32 clB = rd32_m(m, combBase + j * 0x14u + 0x8u);
            const u32 alB = rd32_m(m, apBase + j * 0x14u + 0x8u);
            clS[j] = clB >> 2;
            alS[j] = alB >> 2;
            if (clS[j] < 8u || clS[j] > 65536u || alS[j] < 8u || alS[j] > 65536u || ((clB | alB) & 3u)) {
                dimsValid = false;
            }
        }
        if (dimsValid) [[likely]] {
            if (ch.lastR != R || ch.preLen != preLen ||
                ch.cl[0] != clS[0] || ch.cl[1] != clS[1] || ch.cl[2] != clS[2] ||
                ch.al[0] != alS[0] || ch.al[1] != alS[1] || ch.al[2] != alS[2]) [[unlikely]] {
                ch.lastR = R;
                ch.preLen = preLen;
                ch.hasOut = false;
                auto distOkS = [](u32 wr, u32 rd, u32 len) -> bool {
                    if (len < 8u || wr >= len || rd >= len) return false;
                    const u32 d = rd >= wr ? (rd - wr) : (rd + len - wr);
                    return d >= 1u && d <= len - 4u;
                };
                bool vOk = true;
                for (u32 j = 0u; j < 3u; j++) {
                    const u32 cbs = combBase + j * 0x14u;
                    ch.cl[j] = clS[j];
                    ch.ci[j] = (rd32_m(m, cbs + 0x0u) >> 2) % clS[j];
                    ch.co[j] = (rd32_m(m, cbs + 0x4u) >> 2) % clS[j];
                    ch.cs[j] = F(cbs + 0x10u);
                    ch.cb[j].resize(clS[j]);
                    const u8* gcb = hostp(rd32_m(m, cbs + 0xCu));
                    for (u32 s = 0u; s < clS[j]; s++) ch.cb[j][s] = loadF32(gcb + s * 4u);

                    const u32 abs_ = apBase + j * 0x14u;
                    ch.al[j] = alS[j];
                    ch.ai[j] = (rd32_m(m, abs_ + 0x0u) >> 2) % alS[j];
                    ch.ao[j] = (rd32_m(m, abs_ + 0x4u) >> 2) % alS[j];
                    ch.as[j] = F(abs_ + 0x10u);
                    ch.ab[j].resize(alS[j]);
                    const u8* gab = hostp(rd32_m(m, abs_ + 0xCu));
                    for (u32 s = 0u; s < alS[j]; s++) ch.ab[j][s] = loadF32(gab + s * 4u);

                    vOk = vOk && distOkS(ch.ci[j], ch.co[j], clS[j]) && distOkS(ch.ai[j], ch.ao[j], alS[j]);
                }
                ch.lpf = F(R + 0x190u + k * 4u);
                ch.preVal = (preLen != 0) ? F(rd32_m(m, R + k * 4u + 0x1B8u)) : 0.f;
                ch.vecOk = vOk;
            }

            std::memcpy(ch.inBuf, io, 640);
            if (ch.hasOut) [[likely]] {
                std::memcpy(io, ch.outBuf, 640);
            } else {
                for (u32 i = 0u; i < 160u; i++) {
                    u32 w;
                    std::memcpy(&w, ch.inBuf + i * 4u, 4);
                    const float x = float(s32(__builtin_bswap32(w)));
                    w = __builtin_bswap32(Ctx::fctiw(double(dry * x), true));
                    std::memcpy(io + i * 4u, &w, 4);
                }
            }
            ch.coef = coef; ch.damp = damp; ch.wet = wet; ch.dry = dry; ch.kAp2Gain = kAp2Gain;
            ch.cg[0] = F(R + 0x16Cu + k * 12u);
            ch.cg[1] = F(R + 0x170u + k * 12u);
            ch.cg[2] = F(R + 0x174u + k * 12u);

            ch.busy.store(1u, std::memory_order_release);
            const u32 h = s_revQHead.load(std::memory_order_relaxed);
            s_revQ[h & 15u] = k;
            if (s_revLazy) {
                s_revQHead.store(h + 1u, std::memory_order_seq_cst);
                if (s_revSleeping.load(std::memory_order_seq_cst) != 0u &&
                    s_revSleeping.exchange(0u, std::memory_order_seq_cst) != 0u) {
                    sceKernelSignalSema(s_revWorkSema, 1);
                    s_c1Wakes++;
                }
            } else {
                s_revQHead.store(h + 1u, std::memory_order_release);
                sceKernelSignalSema(s_revWorkSema, 1);
                s_c1Wakes++;
            }

            s_c1Us += sceKernelGetProcessTimeWide() - revT0;
            if (++s_c1Calls == 6000u) {
                const u64 c0Us = s_revC0Us.exchange(0u, std::memory_order_relaxed);
                log("[hle] reverb-c0: %.1f us/call Core1 (%.1f ms/s) | %.1f us/call Core0 | waits=%u/6000 wakes=%u/6000%s\n",
                    double(s_c1Us) / 6000.0, double(s_c1Us) / 10000.0, double(c0Us) / 6000.0, s_c1Waits,
                    s_c1Wakes, s_revLazy ? " (lazy)" : "");
                s_c1Calls = 0u; s_c1Waits = 0u; s_c1Wakes = 0u; s_c1Us = 0u;
            }
            return;
        }
    }

    // Synchronous fallback (if k >= 3, invalid ring dims, or Core 0 worker unavailable).
    ScopedArmFtz ftzGuard;

    const u32 combBase = R + 0xB4u + k * 60u;
    const u32 apBase = R + k * 60u;
    const float cg[3] = {F(R + 0x16Cu + k * 12u), F(R + 0x170u + k * 12u), F(R + 0x174u + k * 12u)};
    float lpf = F(R + 0x190u + k * 4u);
    const s32 preLen = s32(rd32_m(m, R + 0x1A4u));
    const u32 preLastOff = (u32(preLen) - 1u) << 2;
    const u32 preSlot = R + k * 4u;

    u32 ci[3], co[3], cl[3];
    u8* cb[3];
    float cs[3];
    u32 ai[3], ao[3], al[3];
    u8* ab[3];
    float as[3];
    for (u32 j = 0; j < 3u; j++) {
        const u32 cbs = combBase + j * 0x14u;
        ci[j] = rd32_m(m, cbs + 0x0u);
        co[j] = rd32_m(m, cbs + 0x4u);
        cl[j] = rd32_m(m, cbs + 0x8u);
        cb[j] = hostp(rd32_m(m, cbs + 0xCu));
        cs[j] = F(cbs + 0x10u);
        const u32 abs_ = apBase + j * 0x14u;
        ai[j] = rd32_m(m, abs_ + 0x0u);
        ao[j] = rd32_m(m, abs_ + 0x4u);
        al[j] = rd32_m(m, abs_ + 0x8u);
        ab[j] = hostp(rd32_m(m, abs_ + 0xCu));
        as[j] = F(abs_ + 0x10u);
    }

    // Wave 19: 4 samples at a time with NEON when it gives the same result as the serial loop.
    // Only the low-pass state is truly serial; each delay line reads a position written long ago.
    // A batch loads every delay-line read first, then stores, so a read that the serial order
    // makes before a write of the same position sees the old value. The reverse case (a read of a
    // position written earlier in the same batch) happens only when the read point trails the
    // write point by 0-3 samples; such lines keep the serial loop. A batch also never crosses a
    // ring wrap.
    auto distOk = [](u32 wr, u32 rd, u32 len) -> bool {
        if (len < 32u || wr >= len || rd >= len || ((wr | rd | len) & 3u)) return false;
        const u32 d = rd >= wr ? rd - wr : rd + len - wr;
        return d >= 4u && d <= len - 16u;
    };
    // Wave 20: pre-delay in batches too (City Escape uses preDelay = 320, so Wave 19 never
    // batched). The game stores the advanced pre-delay pointer at base + 0x1B8 instead of back in
    // the state (see the serial step), so the read/write point preP never moves and the pre-delay
    // is a one-sample delay: in[i] = x[i-1], in[0] = the value at preP. A batch needs preP, the
    // pointer store and the state slots to stay apart from each other, the io block and the rings.
    u32 preP = 0u, preWr = 0u, preNext = 0u;
    bool vecOk = true;
    if (preLen != 0) {
        const u32 base = rd32_m(m, preSlot + 0x1ACu);
        preP = rd32_m(m, preSlot + 0x1B8u);
        preWr = base + 0x1B8u;
        preNext = (preP + 4u == preLastOff + base) ? base : preP + 4u;
        auto apart = [](const u8* a, u32 alen, const u8* b, u32 blen) -> bool {
            return a + alen <= b || b + blen <= a;
        };
        const u8* hp = hostp(preP);
        const u8* hw = hostp(preWr);
        const u8* hs = hostp(R + 0x1ACu);
        vecOk = apart(hp, 4u, hw, 4u) && apart(hp, 4u, io, 640u) && apart(hw, 4u, io, 640u) &&
                apart(hp, 4u, hs, 24u) && apart(hw, 4u, hs, 24u);
        for (u32 j = 0; j < 3u && vecOk; j++)
            vecOk = apart(hp, 4u, cb[j], cl[j]) && apart(hw, 4u, cb[j], cl[j]) &&
                    apart(hp, 4u, ab[j], al[j]) && apart(hw, 4u, ab[j], al[j]);
    }
    for (u32 j = 0; j < 3u && vecOk; j++)
        vecOk = distOk(ci[j], co[j], cl[j]) && distOk(ai[j], ao[j], al[j]);

    // Wave 21: pure-NEON batch inner loop. Keeps cs[0..2], as[0..2], prePrev, and lpf in NEON Q
    // registers across consecutive non-wrapping batches and computes the 1st-order damped LPF via
    // a 2-step parallel prefix sum in NEON, eliminating all NEON<->VFP lane transfers, the
    // stack vst1q/vld1q round-trip, and per-batch wrap checks.
    const float d2 = damp * damp;
    const float dampPowArr[4] = {damp, d2, d2 * damp, d2 * d2};
    const float32x4_t vDampPow = vld1q_f32(dampPowArr);
    const float32x4_t vZero = vdupq_n_f32(0.f);
    const float32x4_t vD = vdupq_n_f32(damp);
    const float32x4_t vD2 = vdupq_n_f32(d2);
    const float32x4_t vAp2Gain = vdupq_n_f32(kAp2Gain);
    const float32x4_t vCoef = vdupq_n_f32(coef);
    const float32x4_t vWet = vdupq_n_f32(wet);
    const float32x4_t vDry = vdupq_n_f32(dry);
    const float32x4_t vCg0 = vdupq_n_f32(cg[0]);
    const float32x4_t vCg1 = vdupq_n_f32(cg[1]);
    const float32x4_t vCg2 = vdupq_n_f32(cg[2]);

    // Diagnostic: share of samples taken in batches and direct µs/call, logged once per 6000 calls (~10 s).
    static u32 s_revCalls = 0, s_revVec = 0;
    static u64 s_revUs = 0;
    for (u32 i = 0; i < 160u;) {
      if (vecOk) {
        u32 maxBytes = (160u - i) << 2;
        for (u32 j = 0; j < 3u; j++) {
            const u32 rci = cl[j] - ci[j]; if (rci < maxBytes) maxBytes = rci;
            const u32 rco = cl[j] - co[j]; if (rco < maxBytes) maxBytes = rco;
            const u32 rai = al[j] - ai[j]; if (rai < maxBytes) maxBytes = rai;
            const u32 rao = al[j] - ao[j]; if (rao < maxBytes) maxBytes = rao;
        }
        const u32 nBatch = maxBytes >> 4;
        if (nBatch != 0u) {
            float32x4_t csPrev0 = vdupq_n_f32(cs[0]);
            float32x4_t csPrev1 = vdupq_n_f32(cs[1]);
            float32x4_t csPrev2 = vdupq_n_f32(cs[2]);
            float32x4_t asPrev0 = vdupq_n_f32(as[0]);
            float32x4_t asPrev1 = vdupq_n_f32(as[1]);
            float32x4_t asPrev2 = vdupq_n_f32(as[2]);
            float32x4_t lpfPrev = vdupq_n_f32(lpf);
            float32x4_t prePrev = preLen != 0 ? vdupq_n_f32(F(preP)) : vZero;

            u8* ioP = io + i * 4u;
            u8* cbI0 = cb[0] + ci[0]; const u8* cbO0 = cb[0] + co[0];
            u8* cbI1 = cb[1] + ci[1]; const u8* cbO1 = cb[1] + co[1];
            u8* cbI2 = cb[2] + ci[2]; const u8* cbO2 = cb[2] + co[2];
            u8* abI0 = ab[0] + ai[0]; const u8* abO0 = ab[0] + ao[0];
            u8* abI1 = ab[1] + ai[1]; const u8* abO1 = ab[1] + ao[1];
            u8* abI2 = ab[2] + ai[2]; const u8* abO2 = ab[2] + ao[2];

            for (u32 b = 0; b < nBatch; b++) {
                const float32x4_t x =
                    vcvtq_f32_s32(vreinterpretq_s32_u8(vrev32q_u8(vld1q_u8(ioP))));
                float32x4_t in = x;
                if (preLen != 0) {
                    in = vextq_f32(prePrev, x, 3);  // {prev, x0, x1, x2}
                    prePrev = x;
                }
                const float32x4_t o0 = loadBeF32x4(cbO0); cbO0 += 16;
                storeBeF32x4(cbI0, vaddq_f32(vmulq_f32(vextq_f32(csPrev0, o0, 3), vCg0), in));
                cbI0 += 16;
                csPrev0 = o0;

                const float32x4_t o1 = loadBeF32x4(cbO1); cbO1 += 16;
                storeBeF32x4(cbI1, vaddq_f32(vmulq_f32(vextq_f32(csPrev1, o1, 3), vCg1), in));
                cbI1 += 16;
                csPrev1 = o1;

                const float32x4_t o2 = loadBeF32x4(cbO2); cbO2 += 16;
                storeBeF32x4(cbI2, vaddq_f32(vmulq_f32(vextq_f32(csPrev2, o2, 3), vCg2), in));
                cbI2 += 16;
                csPrev2 = o2;

                float32x4_t y = vaddq_f32(vaddq_f32(o0, o1), o2);

                // All-pass 0
                {
                    const float32x4_t a = loadBeF32x4(abO0); abO0 += 16;
                    const float32x4_t asv = vextq_f32(asPrev0, a, 3);
                    const float32x4_t t = vaddq_f32(vmulq_f32(asv, vCoef), y);
                    storeBeF32x4(abI0, t); abI0 += 16;
                    y = vsubq_f32(asv, vmulq_f32(t, vCoef));
                    asPrev0 = a;
                }
                // All-pass 1
                {
                    const float32x4_t a = loadBeF32x4(abO1); abO1 += 16;
                    const float32x4_t asv = vextq_f32(asPrev1, a, 3);
                    const float32x4_t t = vaddq_f32(vmulq_f32(asv, vCoef), y);
                    storeBeF32x4(abI1, t); abI1 += 16;
                    y = vsubq_f32(asv, vmulq_f32(t, vCoef));
                    asPrev1 = a;
                }
                // Damped LPF: lpf[n] = damp * lpf[n-1] + y[n] * kAp2Gain
                {
                    float32x4_t u = vmulq_f32(y, vAp2Gain);
                    u = vaddq_f32(u, vmulq_f32(vextq_f32(vZero, u, 3), vD));
                    u = vaddq_f32(u, vmulq_f32(vextq_f32(vZero, u, 2), vD2));
                    y = vaddq_f32(u, vmulq_lane_f32(vDampPow, vget_high_f32(lpfPrev), 1));
                    lpfPrev = y;
                }
                // All-pass 2
                {
                    const float32x4_t a = loadBeF32x4(abO2); abO2 += 16;
                    const float32x4_t asv = vextq_f32(asPrev2, a, 3);
                    const float32x4_t t = vaddq_f32(vmulq_f32(asv, vCoef), y);
                    storeBeF32x4(abI2, t); abI2 += 16;
                    y = vsubq_f32(asv, vmulq_f32(t, vCoef));
                    asPrev2 = a;
                }
                const float32x4_t outF = vaddq_f32(vmulq_f32(y, vWet), vmulq_f32(x, vDry));
                vst1q_u8(ioP, vrev32q_u8(vreinterpretq_u8_s32(vcvtq_s32_f32(outF))));
                ioP += 16;
            }

            cs[0] = vgetq_lane_f32(csPrev0, 3);
            cs[1] = vgetq_lane_f32(csPrev1, 3);
            cs[2] = vgetq_lane_f32(csPrev2, 3);
            as[0] = vgetq_lane_f32(asPrev0, 3);
            as[1] = vgetq_lane_f32(asPrev1, 3);
            as[2] = vgetq_lane_f32(asPrev2, 3);
            lpf = vgetq_lane_f32(lpfPrev, 3);
            if (preLen != 0) {
                storeF32(hostp(preP), vgetq_lane_f32(prePrev, 3));
                wr32_m(m, preWr, preNext);
            }
            const u32 bytes = nBatch << 4;
            for (u32 j = 0; j < 3u; j++) {
                ci[j] += bytes; if (ci[j] == cl[j]) ci[j] = 0u;
                co[j] += bytes; if (co[j] == cl[j]) co[j] = 0u;
                ai[j] += bytes; if (ai[j] == al[j]) ai[j] = 0u;
                ao[j] += bytes; if (ao[j] == al[j]) ao[j] = 0u;
            }
            i += nBatch << 2;
            s_revVec += nBatch << 2;
            continue;
        }
      }
      {
        u32 raw;
        std::memcpy(&raw, io + i * 4u, 4);
        const float x = float(s32(__builtin_bswap32(raw)));
        float in = x;
        if (preLen != 0) {
            // Kept exactly as the game has it, the store of the advanced pointer included.
            const u32 base = rd32_m(m, preSlot + 0x1ACu);
            u32 cur = rd32_m(m, preSlot + 0x1B8u) + 4u;
            const u32 lastP = preLastOff + base;
            in = F(cur - 4u);
            storeF32(hostp(cur - 4u), x);
            if (cur == lastP) cur = base;
            wr32_m(m, base + 0x1B8u, cur);
        }

        float sum = 0.f;
        for (u32 j = 0; j < 3u; j++) {
            storeF32(cb[j] + ci[j], cg[j] * cs[j] + in);
            ci[j] += 4u;
            const float o = loadF32(cb[j] + co[j]);
            co[j] += 4u;
            cs[j] = o;
            if (ci[j] == cl[j]) ci[j] = 0u;
            if (co[j] == cl[j]) co[j] = 0u;
            sum = (j == 0u) ? o : sum + o;
        }

        float y = sum;
        for (u32 j = 0; j < 3u; j++) {
            if (j == 2u) {
                y = damp * lpf + y * kAp2Gain;
                lpf = y;
            }
            const float t = coef * as[j] + y;
            storeF32(ab[j] + ai[j], t);
            y = as[j] - coef * t;
            ai[j] += 4u;
            as[j] = loadF32(ab[j] + ao[j]);
            ao[j] += 4u;
            if (ai[j] == al[j]) ai[j] = 0u;
            if (ao[j] == al[j]) ao[j] = 0u;
        }

        const u32 w = __builtin_bswap32(Ctx::fctiw(double(wet * y + dry * x), true));
        std::memcpy(io + i * 4u, &w, 4);
        i++;
      }
    }

    for (u32 j = 0; j < 3u; j++) {
        const u32 cbs = combBase + j * 0x14u;
        wr32_m(m, cbs + 0x0u, ci[j]);
        wr32_m(m, cbs + 0x4u, co[j]);
        storeF32(hostp(cbs + 0x10u), cs[j]);
        const u32 abs_ = apBase + j * 0x14u;
        wr32_m(m, abs_ + 0x0u, ai[j]);
        wr32_m(m, abs_ + 0x4u, ao[j]);
        storeF32(hostp(abs_ + 0x10u), as[j]);
    }
    storeF32(hostp(R + 0x190u + k * 4u), lpf);

    s_revUs += sceKernelGetProcessTimeWide() - revT0;
    if (++s_revCalls == 6000u) {
        const double usPerCall = double(s_revUs) / 6000.0;
        log("[hle] reverb: %u%% of samples in NEON batches (preDelay=%d, %.1f us/call, %.1f ms/s)\n",
            u32(u64(s_revVec) * 100u / (6000u * 160u)), preLen, usPerCall, usPerCall * 0.6);
        s_revCalls = 0;
        s_revVec = 0;
        s_revUs = 0;
    }
}

namespace {
void gxFlushDirtyStateNative(u32 r13, u8* gxp);
}  // namespace

HLE(sa2bGXBegin) {
    if (g_frameFirstBeginUs == 0) [[unlikely]] g_frameFirstBeginUs = sceKernelGetProcessTimeWide();
    u8* const gxp = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    if (loadBe32(gxp + 0x4F0u) != 0u) [[unlikely]] {
        gxFlushDirtyStateNative(c.r[13], gxp);
    }
    // No need to call __GXSendFlushPrim; just mark bpSentNot = 1 if clear.
    if (loadBe32(gxp + 0x0u) == 0u) {
        storeBe16(gxp + 2u, 1u);
    }
    const u8 hdr = u8((c.r[4] | c.r[3]) & 0xFFu);
    const u16 nverts = u16(c.r[5] & 0xFFFFu);
    u8* p = g_gxFastCur;
    if (p && p + 3 <= g_gxFastEnd) [[likely]] {
        p[0] = hdr;
        const u16 be = __builtin_bswap16(nverts);
        std::memcpy(p + 1, &be, 2);
        g_gxFastCur = p + 3;
        return;
    }
    gxWrite(hdr, 1);
    gxWrite(nverts, 2);
}

// Wave 14 + Wave 25: GXInitTexObj (0x8010334C, SDK GXTexture.c) natively.
// Verified 0 mismatches in 4096 live calls on Vita; Wave 25 removes the self-check and uses direct
// hostp() + constexpr 16-entry format table + integer maxLod (zero MMIO checks, zero float ops).
HLE(GXInitTexObj) {
    u8* const op = hostp(c.r[3]);
    const u32 image = c.r[4];
    const u32 w16 = c.r[5] & 0xFFFFu;
    const u32 h16 = c.r[6] & 0xFFFFu;
    const u32 format = c.r[7];
    const u32 wrapS = c.r[8];
    const u32 wrapT = c.r[9];
    const u32 mipmap = c.r[10] & 0xFFu;

    u32 w0 = ((wrapS & 0xFFFFFFF3u) | ((wrapT << 2) & 0xFFFFFFFCu)) | 0x10u;
    u32 w1 = 0u;
    u8 flags = 2u;
    if (mipmap != 0u) {
        flags = 3u;
        w0 = (w0 & 0xFFFFFF1Fu) | ((format - 8u) > 2u ? 0xC0u : 0xA0u);
        const u32 maxDim = (w16 > h16) ? w16 : h16;
        const u32 maxLod = (maxDim != 0u) ? ((31u - u32(__builtin_clz(maxDim))) << 4) : 0xFFu;
        w1 = (maxLod & 0xFFu) << 8;
    } else {
        w0 = (w0 & 0xFFFFFF1Fu) | 0x80u;
    }

    u32 w2 = (w16 - 1u);
    w2 = (w2 & 0xFFF003FFu) | (((h16 - 1u) << 10) & 0xFFFFFC00u);
    w2 = (w2 & 0xFF0FFFFFu) | ((format << 20) & 0xF00000u);
    const u32 w3 = (image >> 5) & 0x01FFFFFFu;

    static constexpr struct { u8 loadFmt, shW, shH; } kFmtInfo[16] = {
        {1, 3, 3}, {2, 3, 2}, {2, 3, 2}, {2, 2, 2},
        {2, 2, 2}, {2, 2, 2}, {3, 2, 2}, {2, 2, 2},
        {1, 3, 3}, {2, 3, 2}, {2, 2, 2}, {2, 2, 2},
        {2, 2, 2}, {2, 2, 2}, {0, 3, 3}, {2, 2, 2},
    };
    const auto fi = kFmtInfo[format & 0xFu];
    const s32 tilesW = s32(w16 + ((1u << fi.shW) - 1u)) >> fi.shW;
    const s32 tilesH = s32(h16 + ((1u << fi.shH) - 1u)) >> fi.shH;

    storeBe32(op + 0x0u, w0);
    storeBe32(op + 0x4u, w1);
    storeBe32(op + 0x8u, w2);
    storeBe32(op + 0xCu, w3);
    storeBe32(op + 0x10u, 0u);
    storeBe32(op + 0x14u, format);
    storeBe32(op + 0x18u, 0u);
    storeBe16(op + 0x1Cu, u16((tilesW * tilesH) & 0x7FFFu));
    op[0x1Eu] = fi.loadFmt;
    op[0x1Fu] = flags;
}

HLE(sa2bGXLoadTexObjPreLoaded) {
    u8* const m = g_mem;
    u8* const op = hostp(c.r[3]);
    u8* const rp = hostp(c.r[4]);
    const u32 map = c.r[5] & 7u;
    const u32 r13 = c.r[13];
    const u8* const ids = hostp(r13 + 0xFFFF8398u);

    op[0] = ids[map];
    op[4] = ids[8u + map];
    op[8] = ids[16u + map];
    rp[0] = ids[24u + map];
    rp[4] = ids[32u + map];
    op[12] = ids[40u + map];

    u8* p = g_gxFastCur;
    if (p && p + 30 <= g_gxFastEnd) [[likely]] {
        p[0] = 0x61u;  std::memcpy(p + 1,  op + 0,  4);
        p[5] = 0x61u;  std::memcpy(p + 6,  op + 4,  4);
        p[10] = 0x61u; std::memcpy(p + 11, op + 8,  4);
        p[15] = 0x61u; std::memcpy(p + 16, rp + 0,  4);
        p[20] = 0x61u; std::memcpy(p + 21, rp + 4,  4);
        p[25] = 0x61u; std::memcpy(p + 26, op + 12, 4);
        g_gxFastCur = p + 30;
    } else {
        gxEmitBp(loadBe32(op + 0));
        gxEmitBp(loadBe32(op + 4));
        gxEmitBp(loadBe32(op + 8));
        gxEmitBp(loadBe32(rp + 0));
        gxEmitBp(loadBe32(rp + 4));
        gxEmitBp(loadBe32(op + 12));
    }

    u8* const gxp = hostp(rd32_mem(m, r13 + 0xFFFF8380u));
    if ((op[0x1Fu] & 2u) == 0u) [[unlikely]] {
        // CI paletted texture: invoke tlutRegionCallback(tlutName)
        const u32 cb = loadBe32(gxp + 0x414u);
        const u32 tlutName = loadBe32(op + 0x18u);
        const u32 savedLr = c.lr;
        const u32 savedProf = g_profCurFn;
        c.r[3] = tlutName;
        c.call(cb);
        g_profCurFn = savedProf;
        c.lr = savedLr;
        u8* const tlp = hostp(c.r[3]);
        tlp[4] = ids[48u + map];
        gxEmitBp(loadBe32(tlp + 4));
    }

    const u32 mapOff = map * 4u;
    std::memcpy(gxp + mapOff + 0x45Cu, op + 8, 4);
    std::memcpy(gxp + mapOff + 0x47Cu, op + 0, 4);
    gxp[0x4F3u] |= 1u;
    gxp[2u] = 0u;
    gxp[3u] = 0u;
}

HLE(sa2bGXLoadPosMtxImm) {
    const u32 addr = (c.r[4] << 2) & 0xFFFFFFFCu;
    gxEmitXfWords(0x000B0000u | addr, hostp(c.r[3]), 48u);
}

HLE(sa2bGXLoadNrmMtxImm) {
    const u32 addr = 0x400u + c.r[4] * 3u;
    const u8* src = hostp(c.r[3]);
    u8* p = g_gxFastCur;
    if (p && p + 41u <= g_gxFastEnd) [[likely]] {
        p[0] = 0x10u;
        const u32 hdrBe = __builtin_bswap32(0x00080000u | addr);
        std::memcpy(p + 1, &hdrBe, 4);
        std::memcpy(p + 5, src + 0, 12);
        std::memcpy(p + 17, src + 16, 12);
        std::memcpy(p + 29, src + 32, 12);
        g_gxFastCur = p + 41u;
        return;
    }
    u8 tmp[36];
    std::memcpy(tmp + 0, src + 0, 12);
    std::memcpy(tmp + 12, src + 16, 12);
    std::memcpy(tmp + 24, src + 32, 12);
    gxEmitXfWords(0x00080000u | addr, tmp, 36u);
}

HLE(sa2bGXLoadTexMtxImm) {
    const u32 id = c.r[4];
    const u32 addr = (id >= 0x40u) ? (0x500u + ((id - 0x40u) << 2)) : (id << 2);
    const u32 cnt = (c.r[5] == 1u) ? 8u : 12u;
    gxEmitXfWords(((cnt - 1u) << 16) | addr, hostp(c.r[3]), cnt * 4u);
}

HLE(sa2bAtanf) {
    const float r = std::atan(float(c.f[1]));
    c.f[1] = double(r);
    c.ps1[1] = r;
}

HLE(GXSetVtxDesc) {
    u8* const m = g_mem;
    const u32 attr = c.r[3];
    const u32 type = c.r[4];
    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    if (attr <= 8u) {
        u32 v = rd32_m(m, gx + 0x14u);
        v = (v & ~(1u << attr)) | ((type & 1u) << attr);
        wr32_m(m, gx + 0x14u, v);
    } else if (attr == 9u) {
        u32 v = rd32_m(m, gx + 0x14u);
        v = (v & ~0x600u) | ((type & 3u) << 9);
        wr32_m(m, gx + 0x14u, v);
    } else if (attr == 10u) {
        if (type != 0u) {
            wr8_m(m, gx + 0x41Cu, 1u);
            wr8_m(m, gx + 0x41Du, 0u);
            wr32_m(m, gx + 0x418u, type);
        } else {
            wr8_m(m, gx + 0x41Cu, 0u);
        }
    } else if (attr == 11u) {
        u32 v = rd32_m(m, gx + 0x14u);
        v = (v & ~0x6000u) | ((type & 3u) << 13);
        wr32_m(m, gx + 0x14u, v);
    } else if (attr == 12u) {
        u32 v = rd32_m(m, gx + 0x14u);
        v = (v & ~0x18000u) | ((type & 3u) << 15);
        wr32_m(m, gx + 0x14u, v);
    } else if (attr >= 13u && attr <= 20u) {
        const u32 sh = (attr - 13u) * 2u;
        u32 v = rd32_m(m, gx + 0x18u);
        v = (v & ~(3u << sh)) | ((type & 3u) << sh);
        wr32_m(m, gx + 0x18u, v);
    } else if (attr == 25u) {
        if (type != 0u) {
            wr8_m(m, gx + 0x41Du, 1u);
            wr8_m(m, gx + 0x41Cu, 0u);
            wr32_m(m, gx + 0x418u, type);
        } else {
            wr8_m(m, gx + 0x41Du, 0u);
        }
    }
    u32 vcdLo = rd32_m(m, gx + 0x14u);
    if (rd8_m(m, gx + 0x41Cu) != 0u || rd8_m(m, gx + 0x41Du) != 0u) {
        vcdLo = (vcdLo & ~0x1800u) | ((rd32_m(m, gx + 0x418u) & 3u) << 11);
    } else {
        vcdLo &= ~0x1800u;
    }
    wr32_m(m, gx + 0x14u, vcdLo);
    wr32_m(m, gx + 0x4F0u, rd32_m(m, gx + 0x4F0u) | 0x8u);
}

HLE(GXSetVtxAttrFmt) {
    u8* const m = g_mem;
    const u32 fmt = c.r[3] & 7u;
    const u32 attr = c.r[4];
    const u32 cnt = c.r[5];
    const u32 type = c.r[6];
    const u32 frac = c.r[7] & 0x1Fu;
    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    const u32 vaAddr = gx + 0x1Cu + fmt * 4u;
    const u32 vbAddr = gx + 0x3Cu + fmt * 4u;
    const u32 vcAddr = gx + 0x5Cu + fmt * 4u;

    switch (attr) {
    case 9u: {  // POS
        u32 va = rd32_m(m, vaAddr);
        va = (va & ~0x1FFu) | (cnt & 1u) | ((type & 7u) << 1) | (frac << 4);
        wr32_m(m, vaAddr, va);
        break;
    }
    case 10u:
    case 25u: {  // NRM / NBT
        u32 va = rd32_m(m, vaAddr);
        va = (va & ~0x80001E00u) | ((type & 7u) << 10);
        if (cnt == 2u) va |= 0x80000200u;
        else va |= ((cnt & 1u) << 9);
        wr32_m(m, vaAddr, va);
        break;
    }
    case 11u: {  // CLR0
        u32 va = rd32_m(m, vaAddr);
        va = (va & ~0x1E000u) | ((cnt & 1u) << 13) | ((type & 7u) << 14);
        wr32_m(m, vaAddr, va);
        break;
    }
    case 12u: {  // CLR1
        u32 va = rd32_m(m, vaAddr);
        va = (va & ~0x1E0000u) | ((cnt & 1u) << 17) | ((type & 7u) << 18);
        wr32_m(m, vaAddr, va);
        break;
    }
    case 13u: {  // TEX0
        u32 va = rd32_m(m, vaAddr);
        va = (va & ~0x3FE00000u) | ((cnt & 1u) << 21) | ((type & 7u) << 22) | (frac << 25);
        wr32_m(m, vaAddr, va);
        break;
    }
    case 14u: {  // TEX1
        u32 vb = rd32_m(m, vbAddr);
        vb = (vb & ~0x1FFu) | (cnt & 1u) | ((type & 7u) << 1) | (frac << 4);
        wr32_m(m, vbAddr, vb);
        break;
    }
    case 15u: {  // TEX2
        u32 vb = rd32_m(m, vbAddr);
        vb = (vb & ~0x3FE00u) | ((cnt & 1u) << 9) | ((type & 7u) << 10) | (frac << 13);
        wr32_m(m, vbAddr, vb);
        break;
    }
    case 16u: {  // TEX3
        u32 vb = rd32_m(m, vbAddr);
        vb = (vb & ~0x7FC0000u) | ((cnt & 1u) << 18) | ((type & 7u) << 19) | (frac << 22);
        wr32_m(m, vbAddr, vb);
        break;
    }
    case 17u: {  // TEX4
        u32 vb = rd32_m(m, vbAddr);
        vb = (vb & ~0x78000000u) | ((cnt & 1u) << 27) | ((type & 7u) << 28);
        wr32_m(m, vbAddr, vb);
        u32 vc = rd32_m(m, vcAddr);
        vc = (vc & ~0x1Fu) | frac;
        wr32_m(m, vcAddr, vc);
        break;
    }
    case 18u: {  // TEX5
        u32 vc = rd32_m(m, vcAddr);
        vc = (vc & ~0x3FE0u) | ((cnt & 1u) << 5) | ((type & 7u) << 6) | (frac << 9);
        wr32_m(m, vcAddr, vc);
        break;
    }
    case 19u: {  // TEX6
        u32 vc = rd32_m(m, vcAddr);
        vc = (vc & ~0x7FC000u) | ((cnt & 1u) << 14) | ((type & 7u) << 15) | (frac << 18);
        wr32_m(m, vcAddr, vc);
        break;
    }
    case 20u: {  // TEX7
        u32 vc = rd32_m(m, vcAddr);
        vc = (vc & ~0xFF800000u) | ((cnt & 1u) << 23) | ((type & 7u) << 24) | (frac << 27);
        wr32_m(m, vcAddr, vc);
        break;
    }
    default:
        break;
    }

    wr32_m(m, gx + 0x4F0u, rd32_m(m, gx + 0x4F0u) | 0x10u);
    wr8_m(m, gx + 0x4EEu, u8(rd8_m(m, gx + 0x4EEu) | (1u << fmt)));
}

HLE(sa2bRotateMatrixXYZ) {
    u8* const m = g_mem;
    const u32 angPtr = c.r[3];
    const u32 order = c.r[4];
    constexpr u32 kSinCosTable = 0x802D7758u;
    const u32 mtxAddr = rd32_mem(m, 0x803AE0C4u);
    u8* mp = hostp(mtxAddr);

    float m00 = loadF32(mp + 0),  m01 = loadF32(mp + 4),  m02 = loadF32(mp + 8);
    float m10 = loadF32(mp + 16), m11 = loadF32(mp + 20), m12 = loadF32(mp + 24);
    float m20 = loadF32(mp + 32), m21 = loadF32(mp + 36), m22 = loadF32(mp + 40);

    auto rotZ = [&]() {
        const u32 idx = (rd32_m(m, angPtr + 8u) << 3) & 0x7FFF8u;
        if (!idx) return;
        const u8* tp = hostp(kSinCosTable + idx);
        const float s = loadF32(tp + 0), cs = loadF32(tp + 4);
        const float n00 = cs * m00 + s * m01, n01 = -s * m00 + cs * m01; m00 = n00; m01 = n01;
        const float n10 = cs * m10 + s * m11, n11 = -s * m10 + cs * m11; m10 = n10; m11 = n11;
        const float n20 = cs * m20 + s * m21, n21 = -s * m20 + cs * m21; m20 = n20; m21 = n21;
    };
    auto rotY = [&]() {
        const u32 idx = (rd32_m(m, angPtr + 4u) << 3) & 0x7FFF8u;
        if (!idx) return;
        const u8* tp = hostp(kSinCosTable + idx);
        const float s = loadF32(tp + 0), cs = loadF32(tp + 4);
        const float n02 = cs * m02 + s * m00, n00 = -s * m02 + cs * m00; m00 = n00; m02 = n02;
        const float n12 = cs * m12 + s * m10, n10 = -s * m12 + cs * m10; m10 = n10; m12 = n12;
        const float n22 = cs * m22 + s * m20, n20 = -s * m22 + cs * m20; m20 = n20; m22 = n22;
    };
    auto rotX = [&]() {
        const u32 idx = (rd32_m(m, angPtr + 0u) << 3) & 0x7FFF8u;
        if (!idx) return;
        const u8* tp = hostp(kSinCosTable + idx);
        const float s = loadF32(tp + 0), cs = loadF32(tp + 4);
        const float n02 = cs * m02 - s * m01, n01 = s * m02 + cs * m01; m01 = n01; m02 = n02;
        const float n12 = cs * m12 - s * m11, n11 = s * m12 + cs * m11; m11 = n11; m12 = n12;
        const float n22 = cs * m22 - s * m21, n21 = s * m22 + cs * m21; m21 = n21; m22 = n22;
    };

    if (order == 0u) {
        rotZ();
        rotY();
        rotX();
    } else {
        rotY();
        rotX();
        rotZ();
    }

    storeF32(mp + 0, m00);  storeF32(mp + 4, m01);  storeF32(mp + 8, m02);
    storeF32(mp + 16, m10); storeF32(mp + 20, m11); storeF32(mp + 24, m12);
    storeF32(mp + 32, m20); storeF32(mp + 36, m21); storeF32(mp + 40, m22);
}

HLE(GXClearVtxDesc) {
    u8* const m = g_mem;
    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    wr32_m(m, gx + 0x14u, 0x200u);
    wr32_m(m, gx + 0x18u, 0u);
    wr8_m(m, gx + 0x41Cu, 0u);
    wr8_m(m, gx + 0x41Du, 0u);
    wr32_m(m, gx + 0x4F0u, rd32_m(m, gx + 0x4F0u) | 0x8u);
}

HLE(__GXXfVtxSpecs) {
    u8* const m = g_mem;
    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    const u32 vcdLo = rd32_m(m, gx + 0x14u);
    const u32 vcdHi = rd32_m(m, gx + 0x18u);
    const u32 nClr = (((vcdLo >> 13) & 3u) != 0u ? 1u : 0u) + (((vcdLo >> 15) & 3u) != 0u ? 1u : 0u);
    const u32 nNrm = (rd8_m(m, gx + 0x41Du) != 0u) ? 2u : (rd8_m(m, gx + 0x41Cu) != 0u ? 1u : 0u);
    u32 nTex = 0u;
    for (u32 i = 0; i < 8u; i++) {
        if (((vcdHi >> (i * 2u)) & 3u) != 0u) nTex++;
    }
    const u32 spec = nClr | (nNrm << 2) | (nTex << 4);
    const u32 beSpec = __builtin_bswap32(spec);
    gxEmitXfWords(0x00001008u, reinterpret_cast<const u8*>(&beSpec), 4u);
    wr16_m(m, gx + 2u, 1u);
}

namespace {

inline void gxSetSUTexRegsNative(u8* gxp) {
    const u32 manualMask = loadBe32(gxp + 0x4DCu);
    if (manualMask == 0xFFu) return;

    auto setTexCoordScale = [&](u32 map, u32 coord) {
        const u32 mapOff = (map & 7u) * 4u;
        const u32 coordOff = (coord & 7u) * 4u;
        const u32 img0 = loadBe32(gxp + mapOff + 0x45Cu);
        const u32 mode0 = loadBe32(gxp + mapOff + 0x47Cu);
        u32 suS = (loadBe32(gxp + coordOff + 0xB8u) & 0xFFFE0000u) | (img0 & 0x3FFu);
        if ((mode0 & 3u) == 1u) suS |= 0x10000u;
        storeBe32(gxp + coordOff + 0xB8u, suS);
        u32 suT = (loadBe32(gxp + coordOff + 0xD8u) & 0xFFFE0000u) | ((img0 >> 10) & 0x3FFu);
        if (((mode0 >> 2) & 3u) == 1u) suT |= 0x10000u;
        storeBe32(gxp + coordOff + 0xD8u, suT);
        u8* p = g_gxFastCur;
        if (p && p + 10 <= g_gxFastEnd) [[likely]] {
            p[0] = 0x61u;
            storeBe32(p + 1, suS);
            p[5] = 0x61u;
            storeBe32(p + 6, suT);
            g_gxFastCur = p + 10;
        } else {
            gxEmitBp(suS);
            gxEmitBp(suT);
        }
        gxp[2u] = 0u;
        gxp[3u] = 0u;
    };

    const u32 genMode = loadBe32(gxp + 0x204u);
    const u32 numStages = ((genMode >> 10) & 0xFu) + 1u;
    const u32 numIndStages = (genMode >> 16) & 7u;

    if (numIndStages != 0u) [[unlikely]] {
        const u32 iref = loadBe32(gxp + 0x120u);
        for (u32 i = 0; i < numIndStages && i < 4u; i++) {
            const u32 shift = i * 6u;
            const u32 map = (iref >> shift) & 7u;
            const u32 coord = (iref >> (shift + 3u)) & 7u;
            if ((manualMask & (1u << coord)) == 0u) {
                setTexCoordScale(map, coord);
            }
        }
    }

    for (u32 st = 0; st < numStages; st++) {
        const u32 map = loadBe32(gxp + 0x49Cu + st * 4u) & 0xFFFFFEFFu;
        if (map == 0xFFu) continue;
        const u32 tref = loadBe32(gxp + 0x100u + (st >> 1) * 4u);
        const u32 coord = (st & 1u) ? ((tref >> 15) & 7u) : ((tref >> 3) & 7u);
        if ((manualMask & (1u << coord)) == 0u) {
            setTexCoordScale(map, coord);
        }
    }
}

inline void gxUpdateBPMaskNative(u8* gxp) {
    const u32 genMode = loadBe32(gxp + 0x204u);
    const u32 nInd = (genMode >> 16) & 7u;
    u32 mask = 0u;
    if (nInd != 0u) [[unlikely]] {
        const u32 iref = loadBe32(gxp + 0x120u);
        for (u32 i = 0u; i < nInd && i < 4u; i++) {
            mask |= (1u << ((iref >> (i * 6u)) & 7u));
        }
    }
    const u32 oldBp = loadBe32(gxp + 0x124u);
    if ((oldBp & 0xFFu) != mask) {
        const u32 newBp = (oldBp & 0xFFFFFF00u) | mask;
        storeBe32(gxp + 0x124u, newBp);
        gxEmitBp(newBp);
        gxp[2u] = 0u;
        gxp[3u] = 0u;
    }
}

inline void gxSetVCDNative(u32 r13, u8* gxp) {
    const u32 vcdLo = loadBe32(gxp + 0x14u);
    const u32 vcdHi = loadBe32(gxp + 0x18u);
    const u32 nClr = (((vcdLo >> 13) & 3u) != 0u ? 1u : 0u) + (((vcdLo >> 15) & 3u) != 0u ? 1u : 0u);
    const u32 nNrm = (gxp[0x41Du] != 0u) ? 2u : (gxp[0x41Cu] != 0u ? 1u : 0u);
    u32 nTex = 0u;
    for (u32 i = 0u; i < 8u; i++) {
        if (((vcdHi >> (i * 2u)) & 3u) != 0u) nTex++;
    }
    const u32 spec = nClr | (nNrm << 2) | (nTex << 4);
    u8* p = g_gxFastCur;
    if (p && p + 21 <= g_gxFastEnd) [[likely]] {
        p[0] = 0x08u; p[1] = 0x50u; storeBe32(p + 2, vcdLo);
        p[6] = 0x08u; p[7] = 0x60u; storeBe32(p + 8, vcdHi);
        p[12] = 0x10u; storeBe32(p + 13, 0x00001008u); storeBe32(p + 17, spec);
        g_gxFastCur = p + 21;
    } else {
        gxWrite(0x08u, 1); gxWrite(0x50u, 1); gxWrite(vcdLo, 4);
        gxWrite(0x08u, 1); gxWrite(0x60u, 1); gxWrite(vcdHi, 4);
        const u32 beSpec = __builtin_bswap32(spec);
        gxEmitXfWords(0x00001008u, reinterpret_cast<const u8*>(&beSpec), 4u);
    }
    storeBe16(gxp + 2u, 1u);
    if (loadBe16(gxp + 4u) != 0u) [[unlikely]] {
        const u8* const szPosNrm = hostp(r13 + 0xFFFF8390u);
        const u8* const szClr    = hostp(r13 + 0xFFFF8388u);
        const u8* const szTex    = hostp(r13 + 0xFFFF838Cu);
        const u32 nrmMul = (u32(gxp[0x41Du]) << 1) + 1u;
        u32 sz = u32(__builtin_popcount(vcdLo & 0x1FFu));
        sz += szPosNrm[(vcdLo >> 9) & 3u];
        sz += szPosNrm[(vcdLo >> 11) & 3u] * nrmMul;
        sz += szClr[(vcdLo >> 13) & 3u];
        sz += szClr[(vcdLo >> 15) & 3u];
        for (u32 i = 0u; i < 8u; i++) sz += szTex[(vcdHi >> (i * 2u)) & 3u];
        storeBe16(gxp + 6u, u16(sz));
    }
}

inline void gxSetVATNative(u8* gxp) {
    const u8 dirtyVat = gxp[0x4EEu];
    if (dirtyVat != 0u) {
        for (u32 i = 0u; i < 8u; i++) {
            if (dirtyVat & (1u << i)) {
                const u32 off = i * 4u;
                u8* p = g_gxFastCur;
                if (p && p + 18 <= g_gxFastEnd) [[likely]] {
                    p[0] = 0x08u;  p[1] = u8(0x70u | i); std::memcpy(p + 2,  gxp + 0x1Cu + off, 4);
                    p[6] = 0x08u;  p[7] = u8(0x80u | i); std::memcpy(p + 8,  gxp + 0x3Cu + off, 4);
                    p[12] = 0x08u; p[13] = u8(0x90u | i); std::memcpy(p + 14, gxp + 0x5Cu + off, 4);
                    g_gxFastCur = p + 18;
                } else {
                    gxWrite(0x08u, 1); gxWrite(0x70u | i, 1); gxWrite(loadBe32(gxp + 0x1Cu + off), 4);
                    gxWrite(0x08u, 1); gxWrite(0x80u | i, 1); gxWrite(loadBe32(gxp + 0x3Cu + off), 4);
                    gxWrite(0x08u, 1); gxWrite(0x90u | i, 1); gxWrite(loadBe32(gxp + 0x5Cu + off), 4);
                }
            }
        }
        gxp[0x4EEu] = 0u;
    }
}

void gxFlushDirtyStateNative(u32 r13, u8* gxp) {
    const u32 dirty = loadBe32(gxp + 0x4F0u);
    if (dirty & 0x01u) gxSetSUTexRegsNative(gxp);
    if (dirty & 0x02u) gxUpdateBPMaskNative(gxp);
    if (dirty & 0x04u) {
        gxEmitBp(loadBe32(gxp + 0x204u));
        gxp[2u] = 0u;
        gxp[3u] = 0u;
    }
    if (dirty & 0x08u) gxSetVCDNative(r13, gxp);
    if (dirty & 0x10u) gxSetVATNative(gxp);
    storeBe32(gxp + 0x4F0u, 0u);
}

}  // namespace

HLE(__GXSetSUTexRegs) {
    u8* const gxp = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    gxSetSUTexRegsNative(gxp);
}

HLE(__GXUpdateBPMask) {
    u8* const gxp = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    gxUpdateBPMaskNative(gxp);
}

namespace {

inline void emitGxBeginForStrip(Ctx& c, u32 gx, u16 nverts, bool firstStrip) {
    u8* const gxp = hostp(gx);
    if (firstStrip || loadBe32(gxp + 0x4F0u) != 0u) [[unlikely]] {
        if (loadBe32(gxp + 0x4F0u) != 0u) {
            gxFlushDirtyStateNative(c.r[13], gxp);
        }
    }
    if (loadBe32(gxp + 0x0u) == 0u) {
        storeBe16(gxp + 2u, 1u);
    }
    u8 hdr[3] = {0x98u, u8(nverts >> 8), u8(nverts & 0xFFu)};
    u8* p = g_gxFastCur;
    if (p && p + 3 <= g_gxFastEnd) [[likely]] {
        std::memcpy(p, hdr, 3);
        g_gxFastCur = p + 3;
    } else {
        gxWriteRawBytes(hdr, 3);
    }
}

// Wave 43: Shared non-template Chunk Strip Cache metadata (1-to-1 with Core 2's 512-slot
// ChunkMeshCache). Allows static Chunk meshes across all 5 emit modes to emit a 12-byte
// CMD_CHUNK_REF (0xFD) instead of re-sending vertices + strips every frame!
struct SharedChunkMeta {
    u32 stripAddr = 0u;
    u32 packedMode = 0u;
    u32 fp0 = 0u;
    u32 fpEnd = 0u;
    u32 stripBytes = 0u;
    u64 lastVtxHash = 0u;
    u32 lastTag = 0u;
    u16 minIdx = 0u;
    u16 nUnique = 0u;
    u16 totalVerts = 0u;
    u8 valid = 0u;
    u8 uploaded = 0u;
    u8 tiny = 0u;    // Wave 46: < 6 vertices: object-space only (raw strips are cheaper view-space)
    u8 sparse = 0u;  // Wave 46: index range much wider than the strips: object-space refs only
    u8 sampleOk = 0u;   // Wave 49: sampleHash describes the source data of the uploaded tag
    u8 sampleAge = 0u;  // Wave 49: references served from the sample since the last full hash
    u32 sampleHash = 0u;
    u32 stripHash = 0u;  // Wave 51: hash of the strip bytes (indices + UVs) at the last full hash
    u8 stripDyn = 0u;    // Wave 51: strip bytes changed while the meta stayed (UV animation): no sampling
    u8 staticRuns = 0u;  // Wave 55: consecutive full hashes equal to the previous one (saturates at 255)
    u8 stripSkip = 0u;   // Wave 55: full hashes since the strip bytes were last hashed
};
static constexpr u32 kSharedChunkMetaCap = 2048u;  // Wave 86: 1024 sets x 2-way LRU (Core 2 ChunkMeshCache too)
static_assert(kSharedChunkMetaCap == kChunkObjSlots, "Core 1 / Core 2 chunk slot counts differ");
static constexpr u32 kSharedChunkSets = kSharedChunkMetaCap / 2u;
static SharedChunkMeta s_sharedChunkMeta[kSharedChunkMetaCap];
static u8 s_sharedChunkVictim[kSharedChunkSets]{};
static u32 s_sharedChunkTagGen = 0u;
static u32 s_chunkRefHits = 0u, s_chunkFullSends = 0u, s_chunkFallbacks = 0u;
static u32 s_chunkObjRefs = 0u, s_chunkObjFulls = 0u, s_chunkFbDyn = 0u, s_chunkObjSampled = 0u;
static u32 s_chunkStripChg = 0u;  // Wave 51: strip-byte (UV) changes caught by the strip hash
static u32 s_chunkResends = 0u;   // Wave 53b: full resends asked by Core 2 (lost uploads)
static u32 s_chunkObjFullHash = 0u, s_chunkStripReuse = 0u;  // Wave 55: full object hashes / strip hashes reused

// Wave 51: exact content hash of a mesh's strip bytes (indices, UVs, user bytes). Before this,
// a cached mesh was only matched on the first and last strip words, so a game animating the strip
// UVs (eyes in the event cutscenes) kept getting Core 2's stale copy through CMD_CHUNK_REF.
static inline u32 chunkStripHash(const u8* sp, u32 bytes) {
    uint32x4_t acc = vdupq_n_u32(0x9747B28Cu ^ bytes);
    const uint32x4_t kMul = vdupq_n_u32(0x85EBCA77u);
    u32 i = 0u;
    for (; i + 16u <= bytes; i += 16u) {
        const uint32x4_t q = vreinterpretq_u32_u8(vld1q_u8(sp + i));
        acc = veorq_u32(vaddq_u32(acc, q), vmulq_u32(q, kMul));
        acc = vorrq_u32(vshlq_n_u32(acc, 5), vshrq_n_u32(acc, 27));
    }
    if (i < bytes) {
        alignas(16) u8 tail[16] = {};
        std::memcpy(tail, sp + i, bytes - i);
        const uint32x4_t q = vreinterpretq_u32_u8(vld1q_u8(tail));
        acc = veorq_u32(vaddq_u32(acc, q), vmulq_u32(q, kMul));
    }
    u32 h4[4];
    vst1q_u32(h4, acc);
    u32 h = (h4[0] * 0x9E3779B1u) ^ (h4[1] * 0x85EBCA77u) ^ (h4[2] * 0xC2B2AE3Du) ^ (h4[3] * 0x27D4EB2Fu);
    return h ? h : 1u;
}

// Folds the strip hash into a vertex hash and records strip changes on the meta.
static inline u64 chunkFoldStripHash(SharedChunkMeta& sm, u64 vtxHash, const u8* sp) {
    const u32 sh = chunkStripHash(sp, sm.stripBytes);
    if (sm.stripHash != 0u && sm.stripHash != sh) {
        sm.stripDyn = 1u;
        s_chunkStripChg++;
    }
    sm.stripHash = sh;
    u64 h = vtxHash ^ (u64(sh) * 0x9E3779B97F4A7C15ull);
    return h ? h : 1u;
}

static inline void chunkStatsTick() {
    if (s_chunkRefHits + s_chunkFullSends + s_chunkFallbacks < 9600u) [[likely]] return;
    log("[hle] chunk: ref=%u full=%u fallback=%u (dynTiny/Sparse=%u) | obj ref=%u (sampled %u) full=%u | skin deferred=%u materialized=%u verts"
        " | stripChg=%u | core2 obj ref=%u full=%u unsafe=%u texAdj=%u | refMiss=%u resend=%u queueDrops=%u"
        " | relax=%d fullHash=%u stripReuse=%u\n",
        s_chunkRefHits, s_chunkFullSends, s_chunkFallbacks, s_chunkFbDyn, s_chunkObjRefs, s_chunkObjSampled, s_chunkObjFulls,
        s_skinDeferV, s_skinMatV, s_chunkStripChg,
        g_oscCore2Ref.exchange(0u, std::memory_order_relaxed), g_oscCore2Full.exchange(0u, std::memory_order_relaxed),
        g_oscCore2Unsafe.exchange(0u, std::memory_order_relaxed), g_oscCore2TexAdj.exchange(0u, std::memory_order_relaxed),
        g_chunkRefMissCount.exchange(0u, std::memory_order_relaxed), s_chunkResends,
        g_vitaQueueDrops.exchange(0u, std::memory_order_relaxed), int(g_vitaChunkHashRelax), s_chunkObjFullHash,
        s_chunkStripReuse);
    s_chunkResends = 0u;
    s_chunkObjFullHash = s_chunkStripReuse = 0u;
    s_chunkRefHits = s_chunkFullSends = s_chunkFallbacks = 0u;
    s_chunkObjRefs = s_chunkObjFulls = s_chunkFbDyn = s_chunkObjSampled = 0u;
    s_skinDeferV = s_skinMatV = 0u;
    s_chunkStripChg = 0u;
}

// Wave 48: profiler phase tags inside the Chunk strip emitters (names in vita_rel_loader.cpp
// profPhaseName). The sampler charges the samples to the phase running, not to the emitter.
constexpr u32 kPhChunkState = 0x80000101u;    // VCD/VAT update + gxFlushDirtyStateNative
constexpr u32 kPhChunkMeta = 0x80000102u;     // strip meta lookup / rebuild
constexpr u32 kPhChunkObjHash = 0x80000103u;  // skin record find + source hash
constexpr u32 kPhChunkObjEmit = 0x80000104u;  // 0xFC + 0xFD/0xFE packet write
constexpr u32 kPhChunkView = 0x80000105u;     // view-space path (hash + packet)
constexpr u32 kPhChunkRaw = 0x80000106u;      // raw strips (+ lazy skin index scan)

template <int Mode>
void emitChunkStrips(Ctx& c) {
    // Mode 0: PN (skip = userFlags*2), Mode 1: PNSkipUV (skip = 4 + userFlags*2)
    // Mode 2: PNUV (no extra skip, reads 4B UV), Mode 3: PC (skip = userFlags*2)
    // Mode 4: PCUV (reads 4B UV, then skip = userFlags*2)
    // Wave 29: native gxFlushDirtyStateNative hoisted before strip loop (zero PPC GXBegin fallback!)
    // + NEON vld1q_u8/vst1q_u8 24B/28B/16B/20B vertex copy + next-vertex prefetch.
    u8* const m = g_mem;
    const u32 stripAddr = c.r[3];
    const u32 vtxAddr = c.r[4];
    const u32 packed = c.r[5];
    const u32 uv1024 = c.r[6];
    const u32 nStrips = packed & 0x3FFFu;
    const u32 userSkip = ((packed >> 14) & 3u) * 2u;
    g_profCurFn = kPhChunkState;

    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    u8* const gxP = hostp(gx);
    constexpr bool hasNrm = (Mode == 0 || Mode == 1 || Mode == 2);
    constexpr bool hasUv  = (Mode == 2 || Mode == 4);

    u32 dirtyAdd = 0u;
    if constexpr (hasUv) {
        const u32 frac = (uv1024 != 0u) ? 12u : 8u;
        const u32 oldVa = loadBe32(gxP + 0x1Cu);
        const u32 newVa = (oldVa & ~0x3FE00000u) | (1u << 21) | (3u << 22) | (frac << 25);
        if (newVa != oldVa) {
            storeBe32(gxP + 0x1Cu, newVa);
            gxP[0x4EEu] |= 1u;
            dirtyAdd |= 0x10u;
        }
    }

    const u32 newVcdLo = hasNrm ? 0x0A00u : 0x2200u;
    const u32 newVcdHi = hasUv ? 0x0001u : 0u;
    if (loadBe32(gxP + 0x14u) != newVcdLo || loadBe32(gxP + 0x18u) != newVcdHi ||
        gxP[0x41Cu] != (hasNrm ? 1u : 0u) || gxP[0x41Du] != 0u ||
        (hasNrm && loadBe32(gxP + 0x418u) != 1u)) {
        storeBe32(gxP + 0x14u, newVcdLo);
        storeBe32(gxP + 0x18u, newVcdHi);
        gxP[0x41Cu] = hasNrm ? 1u : 0u;
        gxP[0x41Du] = 0u;
        if constexpr (hasNrm) storeBe32(gxP + 0x418u, 1u);
        dirtyAdd |= 0x08u;
    }
    u32 dirtyState = loadBe32(gxP + 0x4F0u);
    if (dirtyAdd != 0u) {
        dirtyState |= dirtyAdd;
        storeBe32(gxP + 0x4F0u, dirtyState);
    }

    if (nStrips == 0u) return;

    if (dirtyState != 0u) [[unlikely]] {
        gxFlushDirtyStateNative(c.r[13], gxP);
    }
    if (loadBe32(gxP + 0x0u) == 0u) {
        storeBe16(gxP + 2u, 1u);
    }

    constexpr u32 kVtxBytes = (Mode == 2) ? 28u : (Mode == 4) ? 20u : (hasNrm ? 24u : 16u);
    const u32 extraSkip = (Mode == 1) ? (4u + userSkip) : (Mode == 2) ? 0u : userSkip;
    const u32 spStep = (Mode == 2) ? 6u : (Mode == 4) ? (6u + extraSkip) : (2u + extraSkip);

    const u8* sp = hostp(stripAddr);
    const u8* const vtxBase = hostp(vtxAddr);

    u8* fastCur = g_gxFastCur;
    u8* fastEnd = g_gxFastEnd;

    // Wave 40/41/43: Self-Contained Compact Chunk Strip Handoff (0xFE) + 12-byte Static Mesh
    // Reference (CMD_CHUNK_REF = 0xFD) backed by Core 2's 512-slot ChunkMeshCache.
    // Core 1 NEON-hashes all unique vertices so static object-space meshes hit 0xFD (12 bytes total,
    // 1 memcpy on Core 2!), while dynamic/skinned/morphed meshes seamlessly stream 0xFE.
    constexpr u32 kUniqStride = (Mode >= 3) ? 16u : 24u;
    // Wave 46: tiny 1-strip quads/tris (< 6 verts) no longer bypass the meta lookup: static ones become
    // object-space references (and then never force their VList's lazy skin to run).
    const bool tryChunkHandoff = (stripAddr >= 0x80000000u && stripAddr < 0x81800000u &&
                                  vtxAddr >= 0x80000000u && vtxAddr < 0x81800000u && (fastCur != nullptr));
    g_profCurFn = kPhChunkMeta;
    if (tryChunkHandoff) [[likely]] {
        const u32 stripPhys = stripAddr & 0x01FFFFFFu;
        if (stripPhys + 4u <= 0x01800000u) [[likely]] {
            u32 fp0 = 0u;
            std::memcpy(&fp0, sp, 4);
            const u32 uvBit = (hasUv && uv1024 != 0u) ? 1u : 0u;
            const u32 packedMode = (packed & 0xFFFFu) | (u32(Mode) << 16) | (uvBit << 20);
            const u32 setIdx = ((stripAddr ^ (packedMode * 2654435761u)) >> 2) & (kSharedChunkSets - 1u);
            const u32 slot0 = setIdx * 2u;
            const u32 slot1 = slot0 + 1u;

            auto matchSlot = [&](u32 s) -> bool {
                const SharedChunkMeta& m0 = s_sharedChunkMeta[s];
                if (m0.stripAddr != stripAddr || m0.packedMode != packedMode || m0.fp0 != fp0) return false;
                if (!m0.valid) return true;
                if (stripPhys + m0.stripBytes > 0x01800000u || m0.stripBytes < 4u) return false;
                u32 curEnd = 0u;
                std::memcpy(&curEnd, sp + m0.stripBytes - 4u, 4);
                return curEnd == m0.fpEnd;
            };

            u32 slot = slot0;
            bool hit = false;
            if (matchSlot(slot0)) {
                slot = slot0;
                hit = true;
                s_sharedChunkVictim[setIdx] = 1u;
            } else if (matchSlot(slot1)) {
                slot = slot1;
                hit = true;
                s_sharedChunkVictim[setIdx] = 0u;
            } else {
                const u8 v = (s_sharedChunkMeta[slot0].stripAddr == 0u) ? 0u
                           : (s_sharedChunkMeta[slot1].stripAddr == 0u) ? 1u
                           : s_sharedChunkVictim[setIdx];
                slot = slot0 + u32(v);
                s_sharedChunkVictim[setIdx] = u8(v ^ 1u);
            }
            SharedChunkMeta& sm = s_sharedChunkMeta[slot];

            if (!hit) [[unlikely]] {
                g_chunkObjUnsafe[slot] = 0u;
                sm.sampleOk = 0u;
                sm.stripHash = 0u;
                sm.stripDyn = 0u;
                sm.staticRuns = 0u;
                sm.stripSkip = 0u;
                sm.stripAddr = stripAddr;
                sm.packedMode = packedMode;
                sm.fp0 = fp0;
                sm.uploaded = 0u;
                sm.lastTag = 0u;
                sm.lastVtxHash = 0u;
                const u8* const spLimit = m + 0x01800000u;
                const u8* scan = sp;
                s32 minI = 0x7FFFFFFF, maxI = -1;
                u32 totV = 0u;
                bool bad = false;
                for (u32 s = 0u; s < nStrips; s++) {
                    if (scan + 2 > spLimit) { bad = true; break; }
                    s32 cnt = s32(s16(loadBe16(scan)));
                    scan += 2;
                    if (cnt < 0) cnt = -cnt;
                    const u32 nv = u32(cnt & 0xFFFF);
                    totV += nv;
                    if (totV > 16384u || scan + size_t(nv) * spStep > spLimit) { bad = true; break; }
                    for (u32 v = 0u; v < nv; v++, scan += spStep) {
                        const s32 idx = s32(s16(loadBe16(scan)));
                        if (idx < 0 || idx >= 32768) { bad = true; break; }
                        if (idx < minI) minI = idx;
                        if (idx > maxI) maxI = idx;
                    }
                    if (bad) break;
                }
                const u32 stripBytes = u32(scan - sp);
                const u32 nUniq = (!bad && maxI >= minI) ? u32(maxI - minI + 1) : 0u;
                if (!bad && totV >= 3u && nUniq >= 1u && nUniq <= 1024u &&
                    stripBytes >= 4u && stripBytes <= 65536u) {
                    sm.minIdx = u16(minI);
                    sm.nUnique = u16(nUniq);
                    sm.totalVerts = u16(totV);
                    sm.stripBytes = stripBytes;
                    std::memcpy(&sm.fpEnd, sp + stripBytes - 4u, 4);
                    sm.tiny = (totV < 6u) ? 1u : 0u;
                    sm.sparse = (nUniq * kUniqStride + stripBytes > totV * kVtxBytes + 96u) ? 1u : 0u;
                    sm.valid = 1u;
                } else {
                    sm.stripBytes = 0u;
                    sm.fpEnd = 0u;
                    sm.valid = 0u;
                }
            }

            if (sm.valid) [[likely]] {
                const u32 vtxEndPhys = (vtxAddr & 0x01FFFFFFu) + ((u32(sm.minIdx) + u32(sm.nUnique)) << 5);
                if (vtxEndPhys <= 0x01800000u && stripPhys + sm.stripBytes <= 0x01800000u) [[likely]] {
                    const u8* const vp0 = vtxBase + (u32(sm.minIdx) << 5);
                    const u32 nU = sm.nUnique;
                    const bool canCacheRef = (sm.totalVerts <= 4096u);

                    // Wave 45: object-space path. When one skin record (same VList type) holds every
                    // referenced vertex, send its untransformed source + matrix: the hash then only
                    // changes when the mesh itself does, so static meshes hit CMD_CHUNK_REF again.
                    if (canCacheRef && g_chunkObjUnsafe[slot] == 0u) [[likely]] {
                        g_profCurFn = kPhChunkObjHash;
                        constexpr u8 kWantType = (Mode >= 3) ? 0x23u : 0x29u;
                        constexpr u32 kSrcStride = (Mode >= 3) ? 16u : 24u;
                        const u32 loAddr = vtxAddr + (u32(sm.minIdx) << 5);
                        const ChunkSkinRec* const sr = skinRecFind(loAddr, loAddr + (nU << 5), kWantType);
                        const u32 osrc = sr ? sr->src + ((loAddr - sr->dst) >> 5) * kSrcStride : 0u;
                        if (sr != nullptr && osrc >= 0x80000000u &&
                            (osrc & 0x01FFFFFFu) + nU * kSrcStride <= 0x01800000u) [[likely]] {
                            const u8* const op0 = hostp(osrc);
                            // Wave 49: 8 source vertices spread over the mesh (first and last included). A
                            // matching sample serves the reference without the full hash for 3 of every 4
                            // calls; any sample change, a new upload or a meta rebuild forces the full hash.
                            u32 sampleHash = 0x811C9DC5u ^ (nU << 8) ^ sm.stripBytes;
                            for (u32 k = 0u; k < 8u; k++) {
                                const u32 vi = (nU > 1u) ? (k * (nU - 1u)) / 7u : 0u;
                                u32 w[4];
                                std::memcpy(w, op0 + vi * kSrcStride, 16);
                                sampleHash = (sampleHash ^ w[0]) * 0x01000193u;
                                sampleHash = (sampleHash ^ w[1]) * 0x01000193u;
                                sampleHash = (sampleHash ^ w[2]) * 0x01000193u;
                                sampleHash = (sampleHash ^ w[3]) * 0x01000193u;
                            }
                            u64 objHash;
                            // Wave 55: a mesh whose last 8 full hashes all matched takes the full hash once
                            // every 16 calls instead of every 4 (the 8-point sample still runs every call).
                            const bool proven = g_vitaChunkHashRelax && sm.staticRuns >= 8u;
                            const u8 ageLimit = proven ? 15u : 3u;
                            if (sm.sampleOk && !sm.stripDyn && sm.uploaded && sm.lastTag != 0u &&
                                sm.sampleHash == sampleHash && sm.sampleAge < ageLimit) [[likely]] {
                                objHash = sm.lastVtxHash;
                                sm.sampleAge++;
                                s_chunkObjSampled++;
                            } else {
                            uint32x4_t acc0 = vdupq_n_u32(0x0B1EC7A5u ^ sm.stripBytes);
                            uint32x4_t acc1 = vdupq_n_u32(0x27D4EB2Fu ^ (u32(sm.totalVerts) << 16 | nU));
                            const uint32x4_t kMul = vdupq_n_u32(2654435761u);
                            const u8* hp = op0;
                            if constexpr (Mode >= 3) {
                                for (u32 u = 0u; u < nU; u++, hp += 16u) {
                                    __builtin_prefetch(hp + 256);
                                    const uint32x4_t q = vreinterpretq_u32_u8(vld1q_u8(hp));
                                    acc0 = veorq_u32(vaddq_u32(acc0, q), vmulq_u32(q, kMul));
                                }
                            } else {
                                const uint32x2_t z2 = vdup_n_u32(0u);
                                for (u32 u = 0u; u < nU; u++, hp += 24u) {
                                    __builtin_prefetch(hp + 256);
                                    const uint32x4_t q0 = vreinterpretq_u32_u8(vld1q_u8(hp));
                                    const uint32x4_t q1 = vcombine_u32(vreinterpret_u32_u8(vld1_u8(hp + 16u)), z2);
                                    acc0 = veorq_u32(vaddq_u32(acc0, q0), vmulq_u32(q0, kMul));
                                    acc1 = veorq_u32(vaddq_u32(acc1, q1), vmulq_u32(q1, kMul));
                                }
                            }
                            u32 oh4[4];
                            vst1q_u32(oh4, veorq_u32(acc0, vrev64q_u32(acc1)));
                            objHash = (u64(oh4[0] ^ oh4[2]) << 32) | u64(oh4[1] ^ oh4[3]);
                            s_chunkObjFullHash++;
                            // Wave 55: on proven-static meshes the strip bytes are hashed every 4th full hash.
                            if (proven && !sm.stripDyn && sm.stripHash != 0u && ((++sm.stripSkip) & 3u) != 0u) {
                                const u64 h = objHash ^ (u64(sm.stripHash) * 0x9E3779B97F4A7C15ull);
                                objHash = h ? h : 1u;
                                s_chunkStripReuse++;
                            } else {
                                objHash = chunkFoldStripHash(sm, objHash, sp);
                            }
                            // The full hash of this data: the sample may stand for it once it is uploaded.
                            sm.sampleOk = (objHash == sm.lastVtxHash) ? 1u : 0u;
                            if (sm.sampleOk) {
                                if (sm.staticRuns < 255u) sm.staticRuns++;
                            } else {
                                sm.staticRuns = 0u;
                            }
                            sm.sampleHash = sampleHash;
                            sm.sampleAge = 0u;
                            }

                            g_profCurFn = kPhChunkObjEmit;
                            const bool missed = g_chunkRefMiss[slot] != 0u;  // Wave 53b: Core 2 lost the upload
                            const bool refHit = !missed && sm.uploaded && objHash == sm.lastVtxHash && sm.lastTag != 0u;
                            if (!refHit && (sm.tiny | sm.sparse) != 0u && sm.lastVtxHash != 0u &&
                                objHash != sm.lastVtxHash) {
                                // Changing tiny/sparse mesh: a full packet would cost more than raw strips.
                                sm.lastVtxHash = objHash;
                                sm.lastTag = 0u;
                                sm.uploaded = 0u;
                                s_chunkFbDyn++;
                                goto chunkRaw;
                            }
                            const size_t objVtxBytes = size_t(nU) * kUniqStride;
                            const size_t need = 52u + (refHit ? 12u : (24u + objVtxBytes + size_t(sm.stripBytes)));
                            u8* dst = fastCur;
                            if (!dst || dst + need > fastEnd) [[unlikely]] {
                                g_gxFastCur = fastCur;
                                dst = gxReserveFast(need);
                                fastCur = g_gxFastCur;
                                fastEnd = g_gxFastEnd;
                            }
                            if (dst) [[likely]] {
                                dst[0] = 0xFCu;  // CMD_CHUNK_OBJ
                                dst[1] = hasNrm ? 1u : 0u;
                                dst[2] = 0u;
                                dst[3] = 0u;
                                std::memcpy(dst + 4, sr->g, 48);
                                u8* const q = dst + 52;
                                const u16 slot16 = u16(slot);
                                const u16 ns16 = u16(nStrips);
                                if (refHit) {
                                    q[0] = 0xFDu;  // CMD_CHUNK_REF
                                    q[1] = u8(Mode);
                                    std::memcpy(q + 2, &slot16, 2);
                                    std::memcpy(q + 4, &sm.lastTag, 4);
                                    std::memcpy(q + 8, &sm.totalVerts, 2);
                                    std::memcpy(q + 10, &ns16, 2);
                                    s_chunkRefHits++;
                                    s_chunkObjRefs++;
                                } else {
                                    u32 tag = 0u;
                                    if (objHash == sm.lastVtxHash) {
                                        tag = ++s_sharedChunkTagGen;
                                        if (tag == 0u) tag = ++s_sharedChunkTagGen;
                                        sm.lastTag = tag;
                                        sm.uploaded = 1u;
                                    } else {
                                        sm.lastVtxHash = objHash;
                                        sm.lastTag = 0u;
                                        sm.uploaded = 0u;
                                    }
                                    if (missed) { g_chunkRefMiss[slot] = 0u; s_chunkResends++; }
                                    q[0] = 0xFEu;  // CMD_CHUNK_STRIPS
                                    q[1] = u8(Mode);
                                    q[2] = u8(extraSkip);
                                    q[3] = u8((hasUv && uv1024 != 0u) ? 1u : 0u);
                                    std::memcpy(q + 4, &sm.stripBytes, 4);
                                    std::memcpy(q + 8, &ns16, 2);
                                    std::memcpy(q + 10, &sm.minIdx, 2);
                                    std::memcpy(q + 12, &sm.nUnique, 2);
                                    std::memcpy(q + 14, &sm.totalVerts, 2);
                                    std::memcpy(q + 16, &slot16, 2);
                                    q[18] = 0u;
                                    q[19] = 0u;
                                    std::memcpy(q + 20, &tag, 4);
                                    const u8* vp = op0;
                                    u8* vd = q + 24;
                                    if constexpr (Mode >= 3) {
                                        // Source CV_D8: BE pos + ARGB; the skin stores RGBA bytes.
                                        for (u32 u = 0u; u < nU; u++, vp += 16u, vd += 16u) {
                                            u32 argb;
                                            std::memcpy(&argb, vp + 12, 4);
                                            const u32 rgba = (argb >> 8) | (argb << 24);
                                            vst1q_u8(vd, vreinterpretq_u8_u32(
                                                vsetq_lane_u32(rgba, vreinterpretq_u32_u8(vld1q_u8(vp)), 3)));
                                        }
                                    } else {
                                        // Source CV_VN: BE pos + BE normal, already the 24-byte layout.
                                        std::memcpy(vd, vp, objVtxBytes);
                                    }
                                    std::memcpy(q + 24 + objVtxBytes, sp, sm.stripBytes);
                                    s_chunkFullSends++;
                                    s_chunkObjFulls++;
                                }
                                g_gxFastCur = dst + need;
                                chunkStatsTick();
                                return;
                            }
                        }
                    }

                    if ((sm.tiny | sm.sparse) != 0u) goto chunkRaw;  // view-space: raw strips are cheaper
                    g_profCurFn = kPhChunkView;
                    skinRecMaterializeRange(vtxAddr + (u32(sm.minIdx) << 5), vtxAddr + ((u32(sm.minIdx) + nU) << 5));

                    u64 vtxHash = 0u;
                    if (canCacheRef) {
                        // Fast NEON exact content hash over all unique vertices (~0.04 us for 64 verts)
                        uint32x4_t acc0 = vdupq_n_u32(0x9E3779B9u ^ sm.stripBytes);
                        uint32x4_t acc1 = vdupq_n_u32(0x85EBCA6Bu ^ (u32(sm.totalVerts) << 16 | nU));
                        const uint32x4_t kMul = vdupq_n_u32(2654435761u);
                        const u8* hp = vp0;
                        if constexpr (Mode >= 3) {
                            // Wave 44: PC/PCUV only writes pos [0..11] + color [24..27]; skip stale unwritten bytes!
                            static const u32 kMask0[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u};
                            const uint32x4_t m0 = vld1q_u32(kMask0);
                            for (u32 u = 0u; u < nU; u++, hp += 32u) {
                                const uint32x4_t q0 = vandq_u32(vreinterpretq_u32_u8(vld1q_u8(hp)), m0);
                                u32 col32;
                                std::memcpy(&col32, hp + 24u, 4);
                                const uint32x4_t q1 = vsetq_lane_u32(col32, q0, 3);
                                acc0 = veorq_u32(vaddq_u32(acc0, q1), vmulq_u32(q1, kMul));
                            }
                        } else {
                            // Wave 44: PN/PNUV only writes pos [0..11] + nrm [12..23]; skip stale [24..31]!
                            static const u32 kMask1[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u};
                            const uint32x4_t m1 = vld1q_u32(kMask1);
                            for (u32 u = 0u; u < nU; u++, hp += 32u) {
                                const uint32x4_t q0 = vreinterpretq_u32_u8(vld1q_u8(hp));
                                const uint32x4_t q1 = vandq_u32(vreinterpretq_u32_u8(vld1q_u8(hp + 16u)), m1);
                                acc0 = veorq_u32(vaddq_u32(acc0, q0), vmulq_u32(q0, kMul));
                                acc1 = veorq_u32(vaddq_u32(acc1, q1), vmulq_u32(q1, kMul));
                            }
                        }
                        u32 h4[4];
                        vst1q_u32(h4, veorq_u32(acc0, vrev64q_u32(acc1)));
                        vtxHash = (u64(h4[0] ^ h4[2]) << 32) | u64(h4[1] ^ h4[3]);
                        vtxHash = chunkFoldStripHash(sm, vtxHash, sp);
                    }

                    const bool viewMissed = g_chunkRefMiss[slot] != 0u;  // Wave 53b
                    if (canCacheRef && !viewMissed && sm.uploaded && vtxHash == sm.lastVtxHash && sm.lastTag != 0u) [[likely]] {
                        // 12-byte CMD_CHUNK_REF (0xFD): zero vertex copy, zero strip copy!
                        u8* dst = fastCur;
                        if (!dst || dst + 12u > fastEnd) [[unlikely]] {
                            g_gxFastCur = fastCur;
                            dst = gxReserveFast(12u);
                            fastCur = g_gxFastCur;
                            fastEnd = g_gxFastEnd;
                        }
                        if (dst) [[likely]] {
                            dst[0] = 0xFDu;  // CMD_CHUNK_REF
                            dst[1] = u8(Mode);
                            const u16 slot16 = u16(slot);
                            std::memcpy(dst + 2, &slot16, 2);
                            std::memcpy(dst + 4, &sm.lastTag, 4);
                            std::memcpy(dst + 8, &sm.totalVerts, 2);
                            const u16 ns16 = u16(nStrips);
                            std::memcpy(dst + 10, &ns16, 2);
                            g_gxFastCur = dst + 12u;
                            s_chunkRefHits++;
                            chunkStatsTick();
                            return;
                        }
                    }

                    const size_t vtxBytes = size_t(nU) * kUniqStride;
                    const size_t stripBytes = size_t(sm.stripBytes);
                    const size_t need = 24u + vtxBytes + stripBytes;
                    u8* dst = fastCur;
                    if (!dst || dst + need > fastEnd) [[unlikely]] {
                        g_gxFastCur = fastCur;
                        dst = gxReserveFast(need);
                        fastCur = g_gxFastCur;
                        fastEnd = g_gxFastEnd;
                    }
                    if (dst) [[likely]] {
                        // Wave 43: Only assign a cache tag once a mesh's vtxHash stays identical across
                        // 2 frames (proves it is static, so dynamic/skinned meshes never churn Core 2's cache!).
                        u32 tag = 0u;
                        if (canCacheRef) {
                            if (vtxHash == sm.lastVtxHash) {
                                tag = ++s_sharedChunkTagGen;
                                if (tag == 0u) tag = ++s_sharedChunkTagGen;
                                sm.lastTag = tag;
                                sm.uploaded = 1u;
                            } else {
                                sm.lastVtxHash = vtxHash;
                                sm.lastTag = 0u;
                                sm.uploaded = 0u;
                            }
                        } else {
                            sm.uploaded = 0u;
                            sm.lastTag = 0u;
                        }
                        if (viewMissed) { g_chunkRefMiss[slot] = 0u; s_chunkResends++; }
                        dst[0] = 0xFEu;  // CMD_CHUNK_STRIPS (24B header)
                        dst[1] = u8(Mode);
                        dst[2] = u8(extraSkip);
                        dst[3] = u8(uvBit);
                        std::memcpy(dst + 4, &sm.stripBytes, 4);
                        const u16 ns16 = u16(nStrips);
                        std::memcpy(dst + 8, &ns16, 2);
                        std::memcpy(dst + 10, &sm.minIdx, 2);
                        std::memcpy(dst + 12, &sm.nUnique, 2);
                        std::memcpy(dst + 14, &sm.totalVerts, 2);
                        const u16 slot16 = u16(slot);
                        std::memcpy(dst + 16, &slot16, 2);
                        dst[18] = 0u; dst[19] = 0u;
                        std::memcpy(dst + 20, &tag, 4);

                        const u8* vp = vp0;
                        u8* vd = dst + 24;
                        if constexpr (Mode >= 3) {
                            u32 u = 0u;
                            for (; u + 1u < nU; u += 2u, vp += 64u, vd += 32u) {
                                __builtin_prefetch(vp + 128, 0, 0);
                                u32 col0, col1;
                                std::memcpy(&col0, vp + 24, 4);
                                std::memcpy(&col1, vp + 56, 4);
                                const uint32x4_t p0 = vsetq_lane_u32(col0, vreinterpretq_u32_u8(vld1q_u8(vp)), 3);
                                const uint32x4_t p1 = vsetq_lane_u32(col1, vreinterpretq_u32_u8(vld1q_u8(vp + 32u)), 3);
                                vst1q_u8(vd, vreinterpretq_u8_u32(p0));
                                vst1q_u8(vd + 16u, vreinterpretq_u8_u32(p1));
                            }
                            if (u < nU) {
                                u32 col0;
                                std::memcpy(&col0, vp + 24, 4);
                                const uint32x4_t p0 = vsetq_lane_u32(col0, vreinterpretq_u32_u8(vld1q_u8(vp)), 3);
                                vst1q_u8(vd, vreinterpretq_u8_u32(p0));
                            }
                        } else {
                            for (u32 u = 0u; u < nU; u++, vp += 32u, vd += 24u) {
                                vst1q_u8(vd, vld1q_u8(vp));
                                vst1_u8(vd + 16, vld1_u8(vp + 16));
                            }
                        }
                        std::memcpy(dst + 24 + vtxBytes, sp, stripBytes);
                        g_gxFastCur = dst + need;
                        s_chunkFullSends++;
                        chunkStatsTick();
                        return;
                    }
                }
            }
        }
    }
chunkRaw:
    g_profCurFn = kPhChunkRaw;
    s_chunkFallbacks++;
    chunkStatsTick();
    if (s_skinRecPending != 0u) {
        // Wave 46: raw strips read the vertex buffer: run the lazy skins covering their indices.
        const u8* const spLimit = m + 0x01800000u;
        const u8* scan = sp;
        s32 minI = 0x7FFFFFFF, maxI = -1;
        for (u32 s = 0u; s < nStrips && scan + 2 <= spLimit; s++) {
            s32 cnt = s32(s16(loadBe16(scan)));
            scan += 2;
            if (cnt < 0) cnt = -cnt;
            const u32 nv = u32(cnt & 0xFFFF);
            if (scan + size_t(nv) * spStep > spLimit) break;
            for (u32 v = 0u; v < nv; v++, scan += spStep) {
                const s32 idx = s32(s16(loadBe16(scan)));
                if (idx < minI) minI = idx;
                if (idx > maxI) maxI = idx;
            }
        }
        if (maxI >= minI) {
            skinRecMaterializeRange(vtxAddr + u32(minI) * 32u, vtxAddr + u32(maxI + 1) * 32u);
        }
    }

    for (u32 s = 0; s < nStrips; s++) {
        s32 cnt = s32(s16(loadBe16(sp)));
        sp += 2;
        if (cnt < 0) cnt = -cnt;
        const u16 nverts = u16(cnt & 0xFFFF);

        const size_t payloadBytes = size_t(nverts) * kVtxBytes;
        const size_t need = 3u + payloadBytes;
        u8* dst = fastCur;
        if (!dst || dst + need > fastEnd) [[unlikely]] {
            g_gxFastCur = fastCur;
            dst = gxReserveFast(need);
            fastCur = g_gxFastCur;
            fastEnd = g_gxFastEnd;
        }
        if (dst) [[likely]] {
            dst[0] = 0x98u;
            dst[1] = u8(nverts >> 8);
            dst[2] = u8(nverts & 0xFFu);
            dst += 3;
            if (nverts > 0u) [[likely]] {
                if constexpr (Mode == 4) {
                    auto emitPcuv = [](u8* dOut, const u8* vp, const u8* spCur) __attribute__((always_inline)) {
                        // Wave 34: 5 contiguous non-overlapping 32-bit ARM stores (eliminates
                        // Cortex-A9 NEON vst1q + overlapping ARM str store-queue drain stall!)
                        u32 w0, w1, w2, clr, uv;
                        std::memcpy(&w0, vp, 4);
                        std::memcpy(&w1, vp + 4, 4);
                        std::memcpy(&w2, vp + 8, 4);
                        std::memcpy(&clr, vp + 24, 4);
                        std::memcpy(&uv, spCur + 2, 4);
                        std::memcpy(dOut, &w0, 4);
                        std::memcpy(dOut + 4, &w1, 4);
                        std::memcpy(dOut + 8, &w2, 4);
                        std::memcpy(dOut + 12, &clr, 4);
                        std::memcpy(dOut + 16, &uv, 4);
                    };
                    if (extraSkip == 0u) [[likely]] {
                        // Hot PCUV fast path (10% Core 1 in eventD): 2-ahead pipelined index load
                        // (1 loadBe16/vert, 0 branches inside loop, 0 NEON/ARM store overlap).
                        if (nverts >= 3u) [[likely]] {
                            const u8* vp0 = vtxBase + (s32(s16(loadBe16(sp))) << 5);
                            const u8* vp1 = vtxBase + (s32(s16(loadBe16(sp + 6))) << 5);
                            __builtin_prefetch(vp1, 0, 0);
                            u32 rem = nverts - 2u;
                            do {
                                const u8* vp2 = vtxBase + (s32(s16(loadBe16(sp + 12))) << 5);
                                __builtin_prefetch(vp2, 0, 0);
                                emitPcuv(dst, vp0, sp);
                                vp0 = vp1;
                                vp1 = vp2;
                                sp += 6;
                                dst += 20;
                            } while (--rem != 0u);
                            emitPcuv(dst, vp0, sp); sp += 6; dst += 20;
                            emitPcuv(dst, vp1, sp); sp += 6; dst += 20;
                        } else {
                            for (u32 v = 0; v < nverts; v++, sp += 6, dst += 20) {
                                emitPcuv(dst, vtxBase + (s32(s16(loadBe16(sp))) << 5), sp);
                            }
                        }
                    } else {
                        for (u32 v = 0; v < nverts; v++, sp += spStep, dst += 20) {
                            emitPcuv(dst, vtxBase + (s32(s16(loadBe16(sp))) << 5), sp);
                        }
                    }
                } else if constexpr (Mode == 2) {
                    auto emitPnuv = [](u8* dOut, const u8* vp, const u8* spCur) __attribute__((always_inline)) {
                        vst1q_u8(dOut, vld1q_u8(vp));
                        vst1_u8(dOut + 16, vld1_u8(vp + 16));
                        u32 uv;
                        std::memcpy(&uv, spCur + 2, 4);
                        std::memcpy(dOut + 24, &uv, 4);
                    };
                    if (nverts >= 3u) [[likely]] {
                        const u8* vp0 = vtxBase + (s32(s16(loadBe16(sp))) << 5);
                        const u8* vp1 = vtxBase + (s32(s16(loadBe16(sp + 6))) << 5);
                        __builtin_prefetch(vp1, 0, 0);
                        u32 rem = nverts - 2u;
                        do {
                            const u8* vp2 = vtxBase + (s32(s16(loadBe16(sp + 12))) << 5);
                            __builtin_prefetch(vp2, 0, 0);
                            emitPnuv(dst, vp0, sp);
                            vp0 = vp1;
                            vp1 = vp2;
                            sp += 6;
                            dst += 28;
                        } while (--rem != 0u);
                        emitPnuv(dst, vp0, sp); sp += 6; dst += 28;
                        emitPnuv(dst, vp1, sp); sp += 6; dst += 28;
                    } else {
                        for (u32 v = 0; v < nverts; v++, sp += 6, dst += 28) {
                            emitPnuv(dst, vtxBase + (s32(s16(loadBe16(sp))) << 5), sp);
                        }
                    }
                } else if constexpr (Mode == 0) {
                    auto emitPn = [](u8* dOut, const u8* vp) __attribute__((always_inline)) {
                        vst1q_u8(dOut, vld1q_u8(vp));
                        vst1_u8(dOut + 16, vld1_u8(vp + 16));
                    };
                    if (extraSkip == 0u) [[likely]] {
                        if (nverts >= 3u) [[likely]] {
                            const u8* vp0 = vtxBase + (s32(s16(loadBe16(sp))) << 5);
                            const u8* vp1 = vtxBase + (s32(s16(loadBe16(sp + 2))) << 5);
                            __builtin_prefetch(vp1, 0, 0);
                            u32 rem = nverts - 2u;
                            do {
                                const u8* vp2 = vtxBase + (s32(s16(loadBe16(sp + 4))) << 5);
                                __builtin_prefetch(vp2, 0, 0);
                                emitPn(dst, vp0);
                                vp0 = vp1;
                                vp1 = vp2;
                                sp += 2;
                                dst += 24;
                            } while (--rem != 0u);
                            emitPn(dst, vp0); sp += 2; dst += 24;
                            emitPn(dst, vp1); sp += 2; dst += 24;
                        } else {
                            for (u32 v = 0; v < nverts; v++, sp += 2, dst += 24) {
                                emitPn(dst, vtxBase + (s32(s16(loadBe16(sp))) << 5));
                            }
                        }
                    } else {
                        for (u32 v = 0; v < nverts; v++, sp += spStep, dst += 24) {
                            emitPn(dst, vtxBase + (s32(s16(loadBe16(sp))) << 5));
                        }
                    }
                } else if constexpr (Mode == 1) {
                    for (u32 v = 0; v < nverts; v++, sp += spStep, dst += 24) {
                        const s32 idx = s32(s16(loadBe16(sp)));
                        const u8* vp = vtxBase + (idx << 5);
                        vst1q_u8(dst, vld1q_u8(vp));
                        vst1_u8(dst + 16, vld1_u8(vp + 16));
                    }
                } else {
                    // Mode == 3 (PC, 16B) — 4 non-overlapping 32-bit stores
                    for (u32 v = 0; v < nverts; v++, sp += spStep, dst += 16) {
                        const s32 idx = s32(s16(loadBe16(sp)));
                        const u8* vp = vtxBase + (idx << 5);
                        u32 w0, w1, w2, clr;
                        std::memcpy(&w0, vp, 4);
                        std::memcpy(&w1, vp + 4, 4);
                        std::memcpy(&w2, vp + 8, 4);
                        std::memcpy(&clr, vp + 24, 4);
                        std::memcpy(dst, &w0, 4);
                        std::memcpy(dst + 4, &w1, 4);
                        std::memcpy(dst + 8, &w2, 4);
                        std::memcpy(dst + 12, &clr, 4);
                    }
                }
            }
            fastCur = dst;
        } else {
            const u8 hdr[3] = {0x98u, u8(nverts >> 8), u8(nverts & 0xFFu)};
            gxWriteRawBytes(hdr, 3);
            u8 tmp[28];
            for (u32 v = 0; v < nverts; v++) {
                const s32 idx = s32(s16(loadBe16(sp)));
                sp += 2;
                const u8* vp = vtxBase + (idx << 5);
                if constexpr (Mode == 0 || Mode == 1) {
                    gxWriteRawBytes(vp, 24);
                    sp += extraSkip;
                } else if constexpr (Mode == 2) {
                    std::memcpy(tmp, vp, 24);
                    std::memcpy(tmp + 24, sp, 4);
                    gxWriteRawBytes(tmp, 28);
                    sp += 4;
                } else if constexpr (Mode == 3) {
                    std::memcpy(tmp, vp, 12);
                    std::memcpy(tmp + 12, vp + 24, 4);
                    gxWriteRawBytes(tmp, 16);
                    sp += extraSkip;
                } else {
                    std::memcpy(tmp, vp, 12);
                    std::memcpy(tmp + 12, vp + 24, 4);
                    std::memcpy(tmp + 16, sp, 4);
                    gxWriteRawBytes(tmp, 20);
                    sp += 4u + extraSkip;
                }
            }
            fastCur = g_gxFastCur;
            fastEnd = g_gxFastEnd;
        }
    }
    g_gxFastCur = fastCur;
    c.poll();
}

}  // namespace

HLE(sa2bEmitStripPN)       { emitChunkStrips<0>(c); }
HLE(sa2bEmitStripPN2)      { emitChunkStrips<0>(c); }
HLE(sa2bEmitStripPNSkipUV) { emitChunkStrips<1>(c); }
HLE(sa2bEmitStripPNUV)     { emitChunkStrips<2>(c); }
HLE(sa2bEmitStripPC)       { emitChunkStrips<3>(c); }
HLE(sa2bEmitStripPCUV)     { emitChunkStrips<4>(c); }

HLE(sa2bEmitPoly3D) {
    u8* const m = g_mem;
    const u32 vtxAddr = c.r[3];
    const s32 count = s32(c.r[4]);
    const u32 gx = rd32_mem(m, c.r[13] + 0xFFFF8380u);
    const u16 nverts = u16(u32(count) & 0xFFFFu);
    emitGxBeginForStrip(c, gx, nverts, false);
    if (count <= 0) return;

    const u8* vp = hostp(vtxAddr);
    const size_t payloadBytes = size_t(count) * 24u;
    u8* dst = g_gxFastCur;
    if (!dst || dst + payloadBytes > g_gxFastEnd) [[unlikely]] {
        dst = gxReserveFast(payloadBytes);
    }
    if (dst) [[likely]] {
        for (s32 i = 0; i < count; i++, vp += 24, dst += 24) {
            std::memcpy(dst, vp, 12);      // x, y, z
            dst[12] = vp[21];              // R (from ARGB at +20)
            dst[13] = vp[22];              // G
            dst[14] = vp[23];              // B
            dst[15] = vp[20];              // A
            std::memcpy(dst + 16, vp + 12, 8);  // u, v
        }
        g_gxFastCur = dst;
    } else {
        u8 tmp[24];
        for (s32 i = 0; i < count; i++, vp += 24) {
            std::memcpy(tmp, vp, 12);
            tmp[12] = vp[21];
            tmp[13] = vp[22];
            tmp[14] = vp[23];
            tmp[15] = vp[20];
            std::memcpy(tmp + 16, vp + 12, 8);
            gxWriteRawBytes(tmp, 24);
        }
    }
}

// ---- Wave 22: Top City Escape DOL Native Rewrites ----

// 0x801225AC: Ginja parameter list dispatcher (2.2 % of Core 1 in heavy City Escape).
// Inlines the 18-line state-cache check f_80121CE8 (cache base 0x80358148: values at +0x8,
// dirty flags at +0x34) and dispatches changed parameters through table 0x801D5348.
namespace {
// Wave 31: direct GX FIFO emitters for GXSetChanMatColor (0x80102D90) and GXSetBlendMode (0x80104FF8).
inline void gxEmitChanMatColorIdx(u8* gxP, u32 idx, u32 rgba) {
    u8 pkt[9];
    pkt[0] = 0x10u;
    const u32 hdr = __builtin_bswap32(0x100Cu + idx);
    const u32 col = __builtin_bswap32(rgba);
    std::memcpy(pkt + 1, &hdr, 4);
    std::memcpy(pkt + 5, &col, 4);
    u8* p = g_gxFastCur;
    if (p && p + 9 <= g_gxFastEnd) [[likely]] {
        std::memcpy(p, pkt, 9);
        g_gxFastCur = p + 9;
    } else {
        gxWriteRawBytes(pkt, 9);
    }
    storeBe16(gxP + 2u, 1u);
    storeBe32(gxP + 0xB0u + (idx << 2), rgba);
}

inline void gxEmitBlendMode(u8* gxP, u32 type, u32 src, u32 dst, u32 op) {
    u32 reg = loadBe32(gxP + 0x1D0u);
    const u32 bEn = (type == 1u || type == 3u) ? 1u : 0u;
    const u32 subEn = (type == 3u) ? 1u : 0u;
    const u32 logEn = (type == 2u) ? 1u : 0u;
    reg = (reg & 0x00FF0000u) | 0x41000000u |
          ((op & 0xFu) << 12) | (subEn << 11) | ((src & 7u) << 8) | ((dst & 7u) << 5) |
          (logEn << 1) | bEn | (reg & 0x0000001Cu);
    storeBe32(gxP + 0x1D0u, reg);
    u8 pkt[5];
    pkt[0] = 0x61u;
    const u32 regBe = __builtin_bswap32(reg);
    std::memcpy(pkt + 1, &regBe, 4);
    u8* p = g_gxFastCur;
    if (p && p + 5 <= g_gxFastEnd) [[likely]] {
        std::memcpy(p, pkt, 5);
        g_gxFastCur = p + 5;
    } else {
        gxWriteRawBytes(pkt, 5);
    }
    storeBe16(gxP + 2u, 0u);
}
}  // namespace

HLE(sa2bGXSetChanMatColor) {
    u8* const m = g_mem;
    const s32 chan = s32(c.r[3]);
    const u8* cp = hostp(c.r[4]);
    u8* const gxP = hostp(rd32_mem(m, c.r[13] + 0xFFFF8380u));
    u32 idx = 0u, rgba = 0u;
    if (chan == 0 || chan == 1) {
        idx = u32(chan);
        const u32 oldA = loadBe32(gxP + 0xB0u + (idx << 2)) & 0xFFu;
        rgba = (u32(cp[0]) << 24) | (u32(cp[1]) << 16) | (u32(cp[2]) << 8) | oldA;
    } else if (chan == 2 || chan == 3) {
        idx = u32(chan - 2);
        rgba = (loadBe32(gxP + 0xB0u + (idx << 2)) & 0xFFFFFF00u) | u32(cp[3]);
    } else if (chan == 4 || chan == 5) {
        idx = u32(chan - 4);
        rgba = (u32(cp[0]) << 24) | (u32(cp[1]) << 16) | (u32(cp[2]) << 8) | u32(cp[3]);
    } else {
        return;
    }
    gxEmitChanMatColorIdx(gxP, idx, rgba);
}

HLE(sa2bGXSetBlendMode) {
    u8* const gxP = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    gxEmitBlendMode(gxP, c.r[3], c.r[4], c.r[5], c.r[6]);
}

// 0x801014A8: GXSetNumTexGens (2.3% Core 1 in eventD — direct 9-byte XF 0x103F FIFO write).
HLE(sa2bGXSetNumTexGens) {
    u8* const gxP = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    const u32 val = c.r[3] & 0xFFu;
    storeBe32(gxP + 0x204u, (loadBe32(gxP + 0x204u) & 0xFFFFFFF0u) | val);
    u8 pkt[9];
    pkt[0] = 0x10u;
    const u32 hdr = __builtin_bswap32(0x103Fu);
    const u32 valBe = __builtin_bswap32(val);
    std::memcpy(pkt + 1, &hdr, 4);
    std::memcpy(pkt + 5, &valBe, 4);
    u8* p = g_gxFastCur;
    if (p && p + 9 <= g_gxFastEnd) [[likely]] {
        std::memcpy(p, pkt, 9);
        g_gxFastCur = p + 9;
    } else {
        gxWriteRawBytes(pkt, 9);
    }
    storeBe32(gxP + 0x4F0u, loadBe32(gxP + 0x4F0u) | 4u);
}

static void hle_sa2bSetTexture(Ctx& c);

HLE(sa2bGinjaApplyParams) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u8* hdr = hostp(c.r[3]);
    u32 p = loadBe32(hdr + 0u);
    const s32 count = s32(loadBe32(hdr + 4u));
    if (count <= 0) return;

    u8* const cacheVals = hostp(0x80358150u);   // 0x80358148 + 0x08
    u8* const cacheDirty = hostp(0x8035817Cu);  // 0x80358148 + 0x34
    const u8* const tbl = hostp(0x801D5348u);
    u8* const ginjaState = hostp(0x80358148u);
    u8* const gxP = hostp(rd32_mem(m, r13 + 0xFFFF8380u));
    static GuestFn s_ginjaFns[64]{};
    static u32 s_ginjaAddrs[64]{};

    for (s32 i = 0; i < count; i++, p += 8u) {
        if ((u32(i) & 63u) == 0u) [[unlikely]] c.poll();
        const u8* ep = hostp(p);
        const u32 type = ep[0];
        const u32 val = loadBe32(ep + 4u);
        const u32 off = type << 2;
        const u32 oldVal = loadBe32(cacheVals + off);
        const u32 dirty = loadBe32(cacheDirty + off);
        storeBe32(cacheVals + off, val);
        storeBe32(cacheDirty + off, 0u);
        const u32 changed = dirty != 0u ? dirty : val ^ oldVal;
        if (changed != 0u) {
            const u32 fnAddr = loadBe32(tbl + off);
            // Wave 31: inline the 5 hottest Ginja setters directly (exact match on stock fnAddr).
            if (type == 6u && fnAddr == 0x80122268u) {
                storeBe32(ginjaState + 0x64u, val);
                continue;
            }
            if (type == 7u && fnAddr == 0x801222A8u) {
                storeBe32(ginjaState + 0x68u, val);
                continue;
            }
            if (type == 4u && fnAddr == 0x801222E8u) {
                wr32_mem(m, r13 + 0xFFFF8EE4u, val);
                gxEmitBlendMode(gxP, (val >> 14) & 3u, (val >> 11) & 7u, (val >> 8) & 7u, val & 0xFFu);
                continue;
            }
            if (type == 5u && fnAddr == 0x8012213Cu) {
                storeBe32(ginjaState + 0x60u, val);
                if ((rd32_mem(m, r13 + 0xFFFF8E28u) & 0x30u) == 0u) [[likely]] {
                    gxEmitChanMatColorIdx(gxP, 0u, val);
                    continue;
                }
            }
            if (type == 8u && fnAddr == 0x801223A8u) {
                c.r[3] = val & 0x1FFFu;
                c.r[4] = (val >> 18) & 3u;
                c.r[5] = (val >> 16) & 3u;
                c.r[6] = (val >> 13) & 3u;
                hle_sa2bSetTexture(c);
                continue;
            }
            if (type < 64u) [[likely]] {
                GuestFn fn = s_ginjaFns[type];
                if (!fn || s_ginjaAddrs[type] != fnAddr) [[unlikely]] {
                    fn = dispatchLookup(fnAddr);
                    s_ginjaFns[type] = fn;
                    s_ginjaAddrs[type] = fnAddr;
                }
                c.r[3] = val;
                // Wave 74 fix: 80121E78 (type 2) reads the changed bits. Without them the texture
                // generator and TEV stage counts kept the values of the model drawn before.
                c.r[4] = changed;
                callDirectKeepProf(fn, c);
            } else {
                guestCall(c, fnAddr, {val, changed});
            }
        }
    }
}

// 0x8002334C: Stage collision broadphase (3.7 % — #1 function in heavy City Escape).
// Walks dynamic collision objects and the stage landtable every game frame, collecting entries
// within sphere/cylinder range of P1/P2. Native float32 port with fast squared-distance reject
// before hardware vsqrt.f32 (exact fallback on boundary).
HLE(sa2bColBroadphase) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u32 r2 = c.r[2];

    float pos[2][3];
    s32 numPlayers = 1;
    {
        const u8* defP = hostp(rd32_m(m, 0x80175378u));
        pos[0][0] = loadF32(defP + 0u);
        pos[0][1] = loadF32(defP + 4u);
        pos[0][2] = loadF32(defP + 8u);
        const u32 p0 = rd32_m(m, 0x801E7768u);
        const u32 p1 = rd32_m(m, 0x801E776Cu);
        if (p0 != 0u) {
            const u8* q = hostp(p0);
            pos[0][0] = loadF32(q + 0x14u);
            pos[0][1] = loadF32(q + 0x18u);
            pos[0][2] = loadF32(q + 0x1Cu);
            if (p1 != 0u) {
                numPlayers = 2;
                const u8* q1 = hostp(p1);
                pos[1][0] = loadF32(q1 + 0x14u);
                pos[1][1] = loadF32(q1 + 0x18u);
                pos[1][2] = loadF32(q1 + 0x1Cu);
            }
        } else if (p1 != 0u) {
            const u8* q1 = hostp(p1);
            pos[0][0] = loadF32(q1 + 0x14u);
            pos[0][1] = loadF32(q1 + 0x18u);
            pos[0][2] = loadF32(q1 + 0x1Cu);
        }
    }

    u32 outAll = rd32_mem(m, r13 + 0xFFFF860Cu);
    u32 outDyn = rd32_mem(m, r13 + 0xFFFF8600u);
    s32 totalCnt = 0;
    s32 dynCnt = 0;
    wr16_mem(m, r13 + 0xFFFF865Cu, 0u);
    wr32_mem(m, r13 + 0xFFFF85F8u, 0u);

    guestCall(c, 0x80116098u);  // sa2bPushMatrix

    const float margin0 = loadF32(hostp(r13 + 0xFFFF80D0u));
    const float margin1 = loadF32(hostp(r2 + 0xFFFF853Cu));
    const s32 dynNum = s32(s16(rd16_mem(m, r13 + 0xFFFF861Cu)));
    const u32 dynBase = rd32_mem(m, r13 + 0xFFFF8620u);
    u32 cur = dynBase + u32(dynNum - 1) * 12u;

    // Loop 1: dynamic collision list (walked backwards from cur down to dynBase).
    u32 pollCnt = 0u;
    while (cur >= dynBase) {
        if ((++pollCnt & 63u) == 0u) [[unlikely]] c.poll();
        const u8* cp = hostp(cur);
        const u32 task = loadBe32(cp + 8u);
        const u32 col = loadBe32(cp + 4u);
        const u8* taskP = hostp(task);
        if (loadBe32(taskP + 0x10u) != 0x80071AF0u) {
            const u32 parent = loadBe32(taskP + 0x8u);
            if (parent == 0u || loadBe32(hostp(parent + 0x10u)) != 0x80071AF0u) {
                const u32 tw = loadBe32(taskP + 0x34u);
                if ((s16(loadBe16(hostp(tw + 0x4u))) & 0x100) != 0) {
                    const u32 cFlags = loadBe32(cp + 0u);
                    const u8* colP = hostp(col);
                    const u32 mdl = loadBe32(colP + 4u);
                    float cx, cy, cz;
                    if ((cFlags & 0x10000000u) == 0u) {
                        const u8* mdlP = hostp(mdl + 0x18u);
                        cx = loadF32(colP + 0x8u)  + loadF32(mdlP + 0u);
                        cy = loadF32(colP + 0xCu)  + loadF32(mdlP + 4u);
                        cz = loadF32(colP + 0x10u) + loadF32(mdlP + 8u);
                    } else {
                        guestCall(c, 0x801153E4u, {0u});
                        if (loadBe32(colP + 0u) & 0x20u) {
                            guestCall(c, 0x80115828u, {0u, loadBe32(colP + 0x18u)});
                            guestCall(c, 0x80115C60u, {0u, loadBe32(colP + 0x14u)});
                            guestCall(c, 0x801158A8u, {0u, loadBe32(colP + 0x1Cu)});
                        } else {
                            guestCall(c, 0x801158A8u, {0u, loadBe32(colP + 0x1Cu)});
                            guestCall(c, 0x80115828u, {0u, loadBe32(colP + 0x18u)});
                            guestCall(c, 0x80115C60u, {0u, loadBe32(colP + 0x14u)});
                        }
                        c.r[1] -= 0x20u;
                        const u32 scratch = c.r[1] + 0x8u;
                        guestCall(c, 0x80114F0Cu, {0u, mdl + 0x18u, scratch});
                        const u8* scP = hostp(scratch);
                        cx = loadF32(colP + 0x8u)  + loadF32(scP + 0u);
                        cy = loadF32(colP + 0xCu)  + loadF32(scP + 4u);
                        cz = loadF32(colP + 0x10u) + loadF32(scP + 8u);
                        c.r[1] += 0x20u;
                    }
                    const float rad = loadF32(hostp(mdl + 0x24u));
                    bool hit = false;
                    for (s32 p = 0; p < numPlayers; p++) {
                        const float margin = (p == 0) ? margin0 : margin1;
                        const float dy = pos[p][1] - cy;
                        const float dx = pos[p][0] - cx;
                        const float dz = pos[p][2] - cz;
                        const float d2 = dz * dz + (dx * dx + dy * dy);
                        const float thr = rad + margin;
                        if (d2 < thr * thr) {
                            hit = true;
                            break;
                        }
                    }
                    if (hit) {
                        std::memcpy(hostp(outDyn), cp, 12);
                        outDyn += 12u;
                        dynCnt++;
                        wr32_mem(m, r13 + 0xFFFF85F8u, u32(dynCnt));
                        u8* oaP = hostp(outAll);
                        storeBe32(oaP + 0u, cFlags);
                        storeBe32(oaP + 4u, col);
                        storeBe32(oaP + 8u, task);
                        outAll += 12u;
                        totalCnt++;
                        wr16_mem(m, r13 + 0xFFFF865Cu, u32(totalCnt));
                        if (dynCnt >= 0x80) break;
                        if (totalCnt >= 0x400) {
                            guestCall(c, 0x801160E4u);
                            return;
                        }
                    }
                }
            }
        }
        cur -= 12u;
    }

    guestCall(c, 0x801160E4u);  // pop matrix
    wr32_mem(m, r13 + 0xFFFF85FCu, 0u);
    if (s32(rd32_mem(m, r13 + 0xFFFF80D8u)) != 1) return;
    const u32 landTbl = rd32_mem(m, r13 + 0xFFFF8610u);
    if (landTbl == 0u) return;

    u32 outLand = rd32_mem(m, r13 + 0xFFFF8604u);
    const u8* ltP = hostp(landTbl);
    const s32 totalLand = s32(s16(loadBe16(ltP + 0u)));
    const s32 skip = s32(s16(loadBe16(ltP + 2u)));
    u32 entryAddr = loadBe32(ltP + 0x10u);
    s32 rem = totalLand;
    if (skip >= 0) {
        entryAddr += u32(skip) << 5;
        rem = totalLand - skip;
    }
    if (rem <= 0) return;

    const float zeroF = loadF32(hostp(r2 + 0xFFFF8530u));
    const u8* ep = hostp(entryAddr);
    s32 landCnt = 0;

    // Loop 2: stage landtable entries.
    for (s32 left = rem; left > 0; left--, ep += 0x20u) {
        if ((u32(left) & 63u) == 0u) [[unlikely]] c.poll();
        const u32 eFlags = loadBe32(ep + 0x1Cu);
        if ((eFlags & 0x2003u) == 0u) continue;
        const float ex = loadF32(ep + 0u);
        const float ey = loadF32(ep + 4u);
        const float ez = loadF32(ep + 8u);
        const float eRad = loadF32(ep + 0xCu);
        // Note: original clears dy^2 when (eFlags & 0x2002) != 0 (2D XZ cylinder check).
        const bool flatY = (eFlags & 0x2002u) != 0u;

        bool hit = false;
        for (s32 p = 0; p < numPlayers; p++) {
            const float margin = (p == 0) ? margin0 : margin1;
            const float dx = ex - pos[p][0];
            const float dy = ey - pos[p][1];
            const float dz = ez - pos[p][2];
            const float dy2 = flatY ? zeroF : (dy * dy);
            const float d2 = dz * dz + (dx * dx + dy2);
            if (d2 > zeroF) {
                const float lim = eRad + margin;
                if (lim <= 0.f) {
                    if (d2 > 1e-4f) continue;
                } else {
                    const float limHi = lim + 0.01f;
                    if (d2 > limHi * limHi) continue;
                }
                if (std::sqrt(d2) - margin < eRad) {
                    hit = true;
                    break;
                }
            } else {
                if (d2 - margin < eRad) {
                    hit = true;
                    break;
                }
            }
        }
        if (!hit) continue;

        std::memcpy(hostp(outLand), ep, 32);
        outLand += 0x20u;
        landCnt++;
        wr32_mem(m, r13 + 0xFFFF85FCu, u32(landCnt));
        u8* oaP = hostp(outAll);
        storeBe32(oaP + 0u, eFlags);
        storeBe32(oaP + 4u, loadBe32(ep + 0x10u));
        storeBe32(oaP + 8u, 0u);
        outAll += 12u;
        totalCnt++;
        wr16_mem(m, r13 + 0xFFFF865Cu, u32(totalCnt));
        if (landCnt >= 0x80 || totalCnt >= 0x400) return;
    }
}

// ============================================================================
// Wave 58: flat copies of collision meshes taken when the game links them (vita_w58_kernels.h).
// Node pool: 0xC0 nodes of 0x40 bytes at 0x8020C998 (main.dol 0x800D0F3C).
// ============================================================================
namespace {
constexpr u32 kW58NodeBase = 0x8020C998u;
constexpr u32 kW58Nodes = 0xC0u;
w58::LinkCopy s_w58Copies[kW58Nodes];
u32 s_w58Links = 0u, s_w58LinkTris = 0u, s_w58LinkUs = 0u, s_w58Frees = 0u, s_w58Inits = 0u;
u32 s_w58RcUse = 0u, s_w58RcMiss = 0u, s_w58CcUse = 0u, s_w58CcMiss = 0u;

inline w58::LinkCopy* w58Copy(u32 node) {
    const u32 off = node - kW58NodeBase;
    if ((off & 0x3Fu) != 0u || off >= kW58Nodes * 0x40u) return nullptr;
    return &s_w58Copies[off >> 6];
}
inline auto w58Host() {
    return [](u32 a) { return hostp(a); };
}
}  // namespace

// 0x800D2298: links the bucket-sorted triangles of a freshly built mesh node (r3) into its list.
HLE(sa2bColLinkMeshTris) {
    const u32 node = c.r[3];
    static const GuestFn s_orig = originalOf("sa2bColLinkMeshTris");
    s_orig(c);
    if (!g_vitaColLinkFlat) return;
    w58::LinkCopy* lc = w58Copy(node);
    if (lc == nullptr) return;
    const u32 t0 = sceKernelGetProcessTimeLow();
    const u8* np = hostp(node);
    if (w58::build(loadBe32(np + 0x10u), loadBe32(np + 0x14u), loadBe32(np + 0xCu), 4096u, *lc, w58Host(),
                   [&c] { c.poll(); })) {
        s_w58Links++;
        s_w58LinkTris += u32(lc->cc.size());
    }
    s_w58LinkUs += sceKernelGetProcessTimeLow() - t0;
}

// 0x800D24B4: frees a mesh node (its triangles go back to the free list).
HLE(sa2bColFreeMeshNode) {
    if (w58::LinkCopy* lc = w58Copy(c.r[3])) lc->valid = false;
    s_w58Frees++;
    static const GuestFn s_orig = originalOf("sa2bColFreeMeshNode");
    s_orig(c);
}

// 0x800D2560: (re)initialises the node pool; every node becomes free.
HLE(sa2bColInitMeshNodes) {
    for (w58::LinkCopy& lc : s_w58Copies) lc.valid = false;
    s_w58Inits++;
    static const GuestFn s_orig = originalOf("sa2bColInitMeshNodes");
    s_orig(c);
}

// 0x800D05D0: Vertical raycast against a collision triangle linked list (3.77% in Dry Lagoon, ~3000 calls/s).
// Wave 39: Flat little-endian + 16x16 2D XZ spatial grid cache with precomputed plane equations,
// normals, and BAMS angles. O(1) mesh AABB reject kills ~93% of empty raycasts in ~5 ns; static
// meshes test ~1-4 contiguous LE triangles with zero pointer chasing, zero byteswaps, zero trig.
// Dynamic/moving meshes are auto-detected via 3-point raw-byte hash and fall back seamlessly.
HLE(sa2bColRaycastList) {
    u8* const m = g_mem;
    const u32 info = c.r[3];
    const u32 targetId = c.r[4];
    const u32 r2 = c.r[2];

    u8* const infoP = hostp(info);
    storeBe32(infoP + 0xCu, 0u);
    storeBe32(infoP + 0x2Cu, 0u);
    const float kYOff = loadF32(hostp(r2 + 0xFFFF9F70u));
    const float px = loadF32(infoP + 0u);
    const float py = loadF32(infoP + 4u);
    const float pz = loadF32(infoP + 8u);
    storeF32(infoP + 0x1Cu, kYOff + py);
    storeF32(infoP + 0x3Cu, py - kYOff);

    u32 node = rd32_mem(m, c.r[13] + 0xFFFF88C8u);
    while (node != 0u) {
        const u8* np = hostp(node);
        if (loadBe32(np + 8u) == targetId) break;
        node = loadBe32(np + 0u);
    }
    if (node == 0u) {
        c.r[3] = 0u;
        return;
    }

    const u8* np = hostp(node);
    const u32 headTri = loadBe32(np + 0x10u);
    if (headTri == 0u) {
        c.r[3] = 0u;
        return;
    }
    const u32 tailTri = loadBe32(np + 0x14u);
    const u32 nodeVal = loadBe32(np + 0xCu);
    const float kZero = loadF32(hostp(r2 + 0xFFFF9F50u));
    const float kOne = loadF32(hostp(r2 + 0xFFFF9F58u));
    const float kRadSq = loadF32(hostp(r2 + 0xFFFF9F98u));
    const float kEpsSq = loadF32(hostp(r2 + 0xFFFF9F54u));

    struct FlatRcTri {
        float v0x, v0y, v0z;
        float v1x, v1z, v2x, v2z;
        float minX, maxX, minZ, maxZ;
        float e0x, e0z, e1x, e1z, e2x, e2z;
        float nx, nz, dPlane, negInvNy;
        float nnx, nny, nnz;
        u32 angX, angZ;
    };
    struct RcMeshGrid {
        u32 node = 0u, headTri = 0u, tailTri = 0u, midTri = 0u, nodeVal = 0u;
        u32 sampleHash = 0u;
        u32 lruStamp = 0u;
        bool valid = false;
        bool isDynamic = false;
        float meshMinX = 0.f, meshMaxX = 0.f, meshMinZ = 0.f, meshMaxZ = 0.f;
        float invCellX = 0.f, invCellZ = 0.f;
        u32 cellOff[257];
        std::vector<FlatRcTri> tris;
        std::vector<u16> cellTris;
        // Wave 53: flat copy for dynamic meshes, valid while (head, tail, nodeVal, hash) hold.
        w53::FlatMesh flat;
        bool flatValid = false;
        u32 flatHead = 0u, flatTail = 0u, flatNodeVal = 0u, flatHash = 0u;
        u64 flatFrame = 0u;    // game frame (g_vitaGxFrames) the copy was taken in
        u32 stableCalls = 0u;  // calls on the current copy (statistics)
    };
    // Wave 44: 64x4 = 256-slot 4-way set-associative cache (O(1) 4-way lookup vs 64-slot linear scan)
    // + detect dynamic per-frame rebuilt nodes (same node, changing headTri/tailTri) to stop thrashing!
    static constexpr u32 kRcBuckets = 64u;
    static constexpr u32 kRcWays = 4u;
    static constexpr u32 kRcSlots = kRcBuckets * kRcWays;
    static RcMeshGrid s_grids[kRcSlots];
    static u32 s_lruClock = 0u;

    auto hashTri3 = [](u32 a, u32 b, u32 d) -> u32 {
        auto h1 = [](u32 addr) -> u32 {
            if (!addr) return 0u;
            const u8* p = hostp(addr + 0x18u);
            u32 w0, w1, w2;
            std::memcpy(&w0, p + 0u, 4);
            std::memcpy(&w1, p + 4u, 4);
            std::memcpy(&w2, p + 8u, 4);
            return (w0 * 2654435761u) ^ (w1 * 2246822519u) ^ (w2 * 3266489917u);
        };
        return h1(a) ^ (h1(b) * 16777619u) ^ (h1(d) * 374761393u);
    };

    static u32 s_rcCalls = 0u, s_rcGridHit = 0u, s_rcAabbRej = 0u, s_rcHits = 0u, s_rcBuilds = 0u;
    static u32 s_rcFlat = 0u, s_rcFlatBuilds = 0u, s_rcDemote = 0u;
    static u64 s_rcTris = 0u;

    // Look up or allocate a slot in the 4-way bucket for this mesh node
    const u32 bucketBase = (((node >> 5) ^ (node >> 11)) & (kRcBuckets - 1u)) * kRcWays;
    RcMeshGrid* g = nullptr;
    RcMeshGrid* lruSlot = &s_grids[bucketBase];
    for (u32 w = 0u; w < kRcWays; w++) {
        RcMeshGrid& sl = s_grids[bucketBase + w];
        if (sl.valid && sl.node == node) {
            if (sl.headTri == headTri && sl.tailTri == tailTri && sl.nodeVal == nodeVal) {
                g = &sl;
            } else {
                // Same collision node with mutating tri list -> mark dynamic and skip grid rebuilds!
                sl.headTri = headTri;
                sl.tailTri = tailTri;
                sl.nodeVal = nodeVal;
                sl.isDynamic = true;
                sl.tris.clear();
                sl.cellTris.clear();
                sl.stableCalls = 0u;
                g = &sl;
            }
            break;
        }
        if (!sl.valid) {
            lruSlot = &sl;
        } else if (lruSlot->valid && sl.lruStamp < lruSlot->lruStamp) {
            lruSlot = &sl;
        }
    }

    // Builds the flat LE + 16x16 2D XZ grid of g (max 4096 tris); g->node/headTri/tailTri/nodeVal set.
    auto buildGrid = [&](RcMeshGrid* g) {
        g->isDynamic = false;
        g->tris.clear();
        g->cellTris.clear();

        u32 totalRaw = 0u;
        u32 midCandidate = headTri;
        u32 slow = headTri;
        bool tooBig = false;
        float mMinX = 1e30f, mMaxX = -1e30f, mMinZ = 1e30f, mMaxZ = -1e30f;

        for (u32 t = headTri; t != 0u; t = loadBe32(hostp(t))) {
            if (++totalRaw > 4096u) { tooBig = true; break; }
            if ((totalRaw & 1u) == 0u) slow = loadBe32(hostp(slow));
            const u8* tp = hostp(t);
            const float v0x = loadF32(tp + 0x18u), v0y = loadF32(tp + 0x1Cu), v0z = loadF32(tp + 0x20u);
            const float v1x = loadF32(tp + 0x24u), v1y = loadF32(tp + 0x28u), v1z = loadF32(tp + 0x2Cu);
            const float v2x = loadF32(tp + 0x30u), v2y = loadF32(tp + 0x34u), v2z = loadF32(tp + 0x38u);

            const float e0x = v1x - v0x, e0z = v1z - v0z;
            const float e1x = v2x - v1x, e1z = v2z - v1z;
            const float e2x = v0x - v2x, e2z = v0z - v2z;
            const float ny = float(double(e2z) * double(e0x) - double(float(e2x * e0z)));
            if (ny * ny < kEpsSq) continue;

            const float dy01 = v1y - v0y;
            const float dy20 = v0y - v2y;
            const float nx = float(double(dy20) * double(e0z) - double(float(e2z * dy01)));
            const float nz = float(double(e2x) * double(dy01) - double(float(dy20 * e0x)));
            const float d0 = float(double(nx) * double(v0x) + double(float(ny * v0y)));
            const float dPlane = float(-(double(nz) * double(v0z) + double(d0)));

            const float lenSq = nx * nx + ny * ny + nz * nz;
            float nnx, nny, nnz;
            if (lenSq == kZero) {
                nnx = kZero; nny = kOne; nnz = kZero;
            } else {
                const float invLen = 1.0f / std::sqrt(lenSq);
                nnx = nx * invLen; nny = ny * invLen; nnz = nz * invLen;
            }
            const float clZ = (nnz > 1.0f) ? 1.0f : ((nnz < -1.0f) ? -1.0f : nnz);

            FlatRcTri ft;
            ft.v0x = v0x; ft.v0y = v0y; ft.v0z = v0z;
            ft.v1x = v1x; ft.v1z = v1z; ft.v2x = v2x; ft.v2z = v2z;
            ft.minX = std::min({v0x, v1x, v2x});
            ft.maxX = std::max({v0x, v1x, v2x});
            ft.minZ = std::min({v0z, v1z, v2z});
            ft.maxZ = std::max({v0z, v1z, v2z});
            ft.e0x = e0x; ft.e0z = e0z;
            ft.e1x = e1x; ft.e1z = e1z;
            ft.e2x = e2x; ft.e2z = e2z;
            ft.nx = nx; ft.nz = nz; ft.dPlane = dPlane; ft.negInvNy = -1.0f / ny;
            ft.nnx = nnx; ft.nny = nny; ft.nnz = nnz;
            ft.angZ = u32(-fastAtan2Bams(nnx, nny));
            ft.angX = u32(fastAtan2Bams(clZ, std::sqrt(1.0f - clZ * clZ)));
            g->tris.push_back(ft);

            if (ft.minX < mMinX) mMinX = ft.minX;
            if (ft.maxX > mMaxX) mMaxX = ft.maxX;
            if (ft.minZ < mMinZ) mMinZ = ft.minZ;
            if (ft.maxZ > mMaxZ) mMaxZ = ft.maxZ;
        }
        midCandidate = slow;
        g->midTri = midCandidate;
        g->sampleHash = hashTri3(headTri, midCandidate, tailTri);
        if (tooBig) {
            g->isDynamic = true;
            g->tris.clear();
        } else {
            s_rcBuilds++;
            g->meshMinX = mMinX; g->meshMaxX = mMaxX;
            g->meshMinZ = mMinZ; g->meshMaxZ = mMaxZ;
            const float spanX = mMaxX - mMinX;
            const float spanZ = mMaxZ - mMinZ;
            g->invCellX = (spanX > 1e-3f) ? (16.0f / spanX) : 0.0f;
            g->invCellZ = (spanZ > 1e-3f) ? (16.0f / spanZ) : 0.0f;

            u32 counts[256] = {};
            const u32 nT = u32(g->tris.size());
            auto clamp15 = [](int v) -> int { return v < 0 ? 0 : (v > 15 ? 15 : v); };
            for (u32 i = 0u; i < nT; i++) {
                const FlatRcTri& ft = g->tris[i];
                const int x0 = clamp15(int((ft.minX - mMinX) * g->invCellX));
                const int x1 = clamp15(int((ft.maxX - mMinX) * g->invCellX));
                const int z0 = clamp15(int((ft.minZ - mMinZ) * g->invCellZ));
                const int z1 = clamp15(int((ft.maxZ - mMinZ) * g->invCellZ));
                for (int cz = z0; cz <= z1; cz++) {
                    for (int cx = x0; cx <= x1; cx++) counts[(cz << 4) | cx]++;
                }
            }
            u32 sum = 0u;
            for (u32 cIdx = 0u; cIdx < 256u; cIdx++) {
                g->cellOff[cIdx] = sum;
                sum += counts[cIdx];
            }
            g->cellOff[256] = sum;
            g->cellTris.resize(sum);
            u32 curOff[256];
            std::memcpy(curOff, g->cellOff, 256u * sizeof(u32));
            for (u32 i = 0u; i < nT; i++) {
                const FlatRcTri& ft = g->tris[i];
                const int x0 = clamp15(int((ft.minX - mMinX) * g->invCellX));
                const int x1 = clamp15(int((ft.maxX - mMinX) * g->invCellX));
                const int z0 = clamp15(int((ft.minZ - mMinZ) * g->invCellZ));
                const int z1 = clamp15(int((ft.maxZ - mMinZ) * g->invCellZ));
                for (int cz = z0; cz <= z1; cz++) {
                    for (int cx = x0; cx <= x1; cx++) {
                        g->cellTris[curOff[(cz << 4) | cx]++] = u16(i);
                    }
                }
            }
        }
    };

    if (g != nullptr && !g->isDynamic) {
        if (hashTri3(headTri, g->midTri, tailTri) != g->sampleHash) {
            g->isDynamic = true;
            g->flatValid = false;
            g->stableCalls = 0u;
            s_rcDemote++;
        }
    } else if (g == nullptr) {
        g = lruSlot;
        g->valid = true;
        g->node = node;
        g->headTri = headTri;
        g->tailTri = tailTri;
        g->nodeVal = nodeVal;
        g->flatValid = false;
        g->stableCalls = 0u;
        buildGrid(g);
    }
    g->lruStamp = ++s_lruClock;

    // Wave 53: dynamic mesh -> flat copy (exact same per-triangle math as the list walk below).
    // Reused only within the same game frame, and only while head, tail, nodeVal and the
    // 3-triangle vertex hash are unchanged; every new frame takes a fresh copy. Dynamic meshes
    // are not promoted back to the grid (they may animate only part of their triangles).
    bool useFlat = false;
    const w53::FlatMesh* flatUse = &g->flat;
    if (g->isDynamic && g_vitaColLinkFlat) {
        // Wave 58: copy taken at link time (0x800D2298), checked against the live list.
        const w58::LinkCopy* lc = w58Copy(node);
        if (lc != nullptr && w58::matches(*lc, headTri, tailTri, nodeVal, w58Host())) {
            flatUse = &lc->fm;
            useFlat = true;
            s_w58RcUse++;
        } else {
            s_w58RcMiss++;
        }
    }
    if (g->isDynamic && !useFlat) {
        const u64 frame = g_vitaGxFrames.load(std::memory_order_relaxed);
        const bool same = g->flatValid && g->flatFrame == frame && g->flatHead == headTri &&
                          g->flatTail == tailTri && g->flatNodeVal == nodeVal &&
                          hashTri3(headTri, g->flat.midTri, tailTri) == g->flatHash;
        if (same) {
            g->stableCalls++;
        } else if (w53::flatten(headTri, 4096u, g->flat, [](u32 a) { return hostp(a); }, [&c] { c.poll(); })) {
            g->flatValid = true;
            g->flatHead = headTri;
            g->flatTail = tailTri;
            g->flatNodeVal = nodeVal;
            g->flatHash = hashTri3(headTri, g->flat.midTri, tailTri);
            g->flatFrame = frame;
            g->stableCalls = 0u;
            s_rcFlatBuilds++;
        } else {
            g->flatValid = false;
        }
        useFlat = g->flatValid;
    }

    u32 foundAny = 0u;
    u32 trisVisited = 0u;

    if (!g->isDynamic) [[likely]] {
        s_rcGridHit++;
        if (g->tris.empty() || px < g->meshMinX || px > g->meshMaxX || pz < g->meshMinZ || pz > g->meshMaxZ) {
            s_rcAabbRej++;
            s_rcCalls++;
            if (s_rcCalls == 2400u) {
                log("[hle] raycast: 2400 calls | grid=%u aabbRej=%u flat=%u hits=%u avgTris=%.1f builds=%u flatBuilds=%u demote=%u\n",
                    s_rcGridHit, s_rcAabbRej, s_rcFlat, s_rcHits, double(s_rcTris) / 2400.0, s_rcBuilds, s_rcFlatBuilds,
                    s_rcDemote);
                s_rcCalls = 0u; s_rcGridHit = 0u; s_rcAabbRej = 0u; s_rcHits = 0u; s_rcTris = 0u; s_rcFlat = 0u; s_rcFlatBuilds = 0u;
            }
            c.r[3] = 0u;
            return;
        }
        int cx = int((px - g->meshMinX) * g->invCellX);
        if (cx < 0) cx = 0; else if (cx > 15) cx = 15;
        int cz = int((pz - g->meshMinZ) * g->invCellZ);
        if (cz < 0) cz = 0; else if (cz > 15) cz = 15;
        const u32 cell = u32((cz << 4) | cx);
        const u32 beg = g->cellOff[cell];
        const u32 end = g->cellOff[cell + 1u];
        const FlatRcTri* const tArr = g->tris.data();
        const u16* const idxArr = g->cellTris.data();

        bool hasFloor = false, hasCeil = false;
        float bestFloorY = kYOff + py;
        float bestCeilY = py - kYOff;

        for (u32 k = beg; k < end; k++) {
            trisVisited++;
            const FlatRcTri& t = tArr[idxArr[k]];
            if (px < t.minX || px > t.maxX || pz < t.minZ || pz > t.maxZ) continue;

            const float dx0 = px - t.v0x;
            float d2 = dx0 * dx0;
            if (d2 > kRadSq) continue;
            const float dz0 = pz - t.v0z;
            d2 = dz0 * dz0 + d2;
            if (d2 > kRadSq) continue;
            const float dy0 = py - t.v0y;
            d2 = dy0 * dy0 + d2;
            if (d2 > kRadSq) continue;

            const float c0 = t.e0z * dx0 - t.e0x * dz0;
            const float c1 = t.e1z * (px - t.v1x) - t.e1x * (pz - t.v1z);
            if (c0 * c1 < kZero) continue;
            const float c2 = t.e2z * (px - t.v2x) - t.e2x * (pz - t.v2z);
            if (c1 * c2 < kZero) continue;
            if (c2 * c0 < kZero) continue;

            const float pDot = float(double(t.nz) * double(pz) + double(float(t.nx * px)));
            const float yHit = float(t.dPlane + pDot) * t.negInvNy;

            u32 slotOff = 0u;
            if (yHit < py) {
                if (!hasFloor || yHit > bestFloorY) { hasFloor = true; bestFloorY = yHit; slotOff = 0xCu; }
            } else {
                if (!hasCeil || yHit < bestCeilY) { hasCeil = true; bestCeilY = yHit; slotOff = 0x2Cu; }
            }
            if (slotOff == 0u) continue;

            u8* sp = infoP + slotOff;
            storeBe32(sp + 0x0u, 1u);
            foundAny = 1u;
            storeBe32(sp + 0x4u, nodeVal);
            storeBe32(sp + 0x8u, t.angX);
            storeBe32(sp + 0xCu, t.angZ);
            storeF32(sp + 0x10u, yHit);
            storeF32(sp + 0x14u, t.nnx);
            storeF32(sp + 0x18u, t.nny);
            storeF32(sp + 0x1Cu, t.nnz);
        }
    } else if (useFlat) {
        s_rcFlat++;
        const w53::RcK rk{kZero, kOne, kRadSq, kEpsSq};
        foundAny = w53::flatRaycast(rk, *flatUse, px, py, pz, infoP, nodeVal, trisVisited, [&c] { c.poll(); });
    } else {
        // Fallback for dynamic/moving collision meshes (lists longer than 4096 triangles)
        u32 tri = headTri;
        u32 pollCnt = 0u;
        while (tri != 0u) {
            if ((++pollCnt & 255u) == 0u) [[unlikely]] c.poll();
            const u8* tp = hostp(tri);
            const u32 nextTri = loadBe32(tp + 0u);
            if (nextTri) __builtin_prefetch(hostp(nextTri), 0, 0);
            trisVisited++;

            const float v0x = loadF32(tp + 0x18u);
            const float dx0 = px - v0x;
            float d2 = dx0 * dx0;
            if (d2 > kRadSq) { tri = nextTri; continue; }
            const float v0z = loadF32(tp + 0x20u);
            const float dz0 = pz - v0z;
            d2 = dz0 * dz0 + d2;
            if (d2 > kRadSq) { tri = nextTri; continue; }
            const float v0y = loadF32(tp + 0x1Cu);
            const float dy0 = py - v0y;
            d2 = dy0 * dy0 + d2;
            if (d2 > kRadSq) { tri = nextTri; continue; }

            const float v1x = loadF32(tp + 0x24u);
            const float v1z = loadF32(tp + 0x2Cu);
            const float v2x = loadF32(tp + 0x30u);
            const float v2z = loadF32(tp + 0x38u);
            const float e0x = v1x - v0x, e0z = v1z - v0z;
            const float e1x = v2x - v1x, e1z = v2z - v1z;
            const float c0 = e0z * dx0 - e0x * dz0;
            const float c1 = e1z * (px - v1x) - e1x * (pz - v1z);
            if (c0 * c1 < kZero) { tri = nextTri; continue; }
            const float e2x = v0x - v2x, e2z = v0z - v2z;
            const float c2 = e2z * (px - v2x) - e2x * (pz - v2z);
            if (c1 * c2 < kZero) { tri = nextTri; continue; }
            if (c2 * c0 < kZero) { tri = nextTri; continue; }

            const float v1y = loadF32(tp + 0x28u);
            const float v2y = loadF32(tp + 0x34u);
            const float dy01 = v1y - v0y, dy20 = v0y - v2y;
            const float ny = float(double(e2z) * double(e0x) - double(float(e2x * e0z)));
            if (ny * ny < kEpsSq) { tri = nextTri; continue; }
            const float nx = float(double(dy20) * double(e0z) - double(float(e2z * dy01)));
            const float nz = float(double(e2x) * double(dy01) - double(float(dy20 * e0x)));

            const float d0 = float(double(nx) * double(v0x) + double(float(ny * v0y)));
            const float dPlane = float(-(double(nz) * double(v0z) + double(d0)));
            const float pDot = float(double(nz) * double(pz) + double(float(nx * px)));
            const float yHit = -float(dPlane + pDot) / ny;

            u32 slotOff = 0u;
            if (yHit < py) {
                if (loadBe32(infoP + 0xCu) == 0u || yHit > loadF32(infoP + 0x1Cu)) slotOff = 0xCu;
            } else {
                if (loadBe32(infoP + 0x2Cu) == 0u || yHit < loadF32(infoP + 0x3Cu)) slotOff = 0x2Cu;
            }
            if (slotOff == 0u) { tri = nextTri; continue; }

            const float lenSq = nx * nx + ny * ny + nz * nz;
            float nnx, nny, nnz;
            if (lenSq == kZero) { nnx = kZero; nny = kOne; nnz = kZero; }
            else { const float invLen = 1.0f / std::sqrt(lenSq); nnx = nx * invLen; nny = ny * invLen; nnz = nz * invLen; }

            u8* sp = infoP + slotOff;
            storeBe32(sp + 0x0u, 1u);
            foundAny = 1u;
            storeBe32(sp + 0x4u, nodeVal);
            storeF32(sp + 0x10u, yHit);
            storeF32(sp + 0x14u, nnx);
            storeF32(sp + 0x18u, nny);
            storeF32(sp + 0x1Cu, nnz);
            storeBe32(sp + 0xCu, u32(-fastAtan2Bams(nnx, nny)));
            const float clZ = (nnz > 1.0f) ? 1.0f : ((nnz < -1.0f) ? -1.0f : nnz);
            storeBe32(sp + 0x8u, u32(fastAtan2Bams(clZ, std::sqrt(1.0f - clZ * clZ))));
            tri = nextTri;
        }
    }

    s_rcCalls++;
    if (foundAny) s_rcHits++;
    s_rcTris += trisVisited;
    if (s_rcCalls == 2400u) {
        log("[hle] raycast: 2400 calls | grid=%u aabbRej=%u flat=%u hits=%u avgTris=%.1f builds=%u flatBuilds=%u demote=%u\n",
            s_rcGridHit, s_rcAabbRej, s_rcFlat, s_rcHits, double(s_rcTris) / 2400.0, s_rcBuilds, s_rcFlatBuilds,
            s_rcDemote);
        s_rcCalls = 0u; s_rcGridHit = 0u; s_rcAabbRej = 0u; s_rcHits = 0u; s_rcTris = 0u; s_rcFlat = 0u; s_rcFlatBuilds = 0u;
        // Wave 58: link-time copies (taken / triangles / time) and their use by raycast and colcollect.
        log("[hle] linkflat: links=%u (%.1f tris, %.1f us each) frees=%u inits=%u | raycast use=%u miss=%u | colcollect "
            "use=%u miss=%u\n",
            s_w58Links, s_w58Links ? double(s_w58LinkTris) / s_w58Links : 0.0,
            s_w58Links ? double(s_w58LinkUs) / s_w58Links : 0.0, s_w58Frees, s_w58Inits, s_w58RcUse, s_w58RcMiss,
            s_w58CcUse, s_w58CcMiss);
        s_w58Links = s_w58LinkTris = s_w58LinkUs = s_w58Frees = s_w58Inits = 0u;
        s_w58RcUse = s_w58RcMiss = s_w58CcUse = s_w58CcMiss = 0u;
    }
    c.r[3] = foundAny;
}

// ---- Wave 23: GXLoadLightObjImm, Frustum Cull Sphere, LandTable Draw Loop ----

// 0x80102AE0: GXLoadLightObjImm (3.2 % in City Escape heavy, 6.8 % in eventD).
// Emits XF light block (0x600 + id*16: 3 zero words + 52 raw BE bytes from obj+0xC) in one
// fast FIFO write instead of 17 MMIO writes.
HLE(sa2bGXLoadLightObjImm) {
    u32 idx = 0u;
    switch (c.r[4]) {
    case 0x01u: idx = 0u; break;
    case 0x02u: idx = 1u; break;
    case 0x04u: idx = 2u; break;
    case 0x08u: idx = 3u; break;
    case 0x10u: idx = 4u; break;
    case 0x20u: idx = 5u; break;
    case 0x40u: idx = 6u; break;
    case 0x80u: idx = 7u; break;
    default: idx = 0u; break;
    }
    const u32 xfHdr = 0x000F0000u | (0x600u + (idx << 4));
    const u8* src = hostp(c.r[3]) + 0xCu;
    u8* p = g_gxFastCur;
    if (p && p + 69u <= g_gxFastEnd) [[likely]] {
        p[0] = 0x10u;
        storeBe32(p + 1, xfHdr);
        std::memset(p + 5, 0, 12);
        std::memcpy(p + 17, src, 52);
        g_gxFastCur = p + 69u;
    } else {
        u8 buf[64];
        std::memset(buf, 0, 12);
        std::memcpy(buf + 12, src, 52);
        gxEmitXfWords(xfHdr, buf, 64u);
    }
    const u32 gx = rd32_mem(g_mem, c.r[13] + 0xFFFF8380u);
    storeBe16(hostp(gx) + 2u, 1u);
}

namespace {
struct FrustumCache {
    float m[3][4];
    float fFar, fNear, fRight, fLeft, fTop, fBottom;
    float scaleX, scaleY;
};

inline void loadFrustumCache(FrustumCache& fc, u32 r13) {
    const u32 mtxAddr = rd32_mem(g_mem, r13 + 0xFFFF8E04u);
    loadMtx(hostp(mtxAddr), fc.m);
    const u8* fr = hostp(0x803578C0u);
    fc.fFar    = loadF32(fr + 0x0u);
    fc.fNear   = loadF32(fr + 0x4u);
    fc.fRight  = loadF32(fr + 0x8u);
    fc.fLeft   = loadF32(fr + 0xCu);
    fc.fTop    = loadF32(fr + 0x10u);
    fc.fBottom = loadF32(fr + 0x14u);
    fc.scaleX  = loadF32(hostp(0x803578E8u));
    fc.scaleY  = loadF32(hostp(0x803578ECu));
}

// Returns 1 if culled, 0 if visible; writes view-space z to outZ.
inline u32 frustumCullInline(const FrustumCache& fc, const u8* posP, float rad, float& outZ) {
    const float x = loadF32(posP + 0u);
    const float y = loadF32(posP + 4u);
    const float z = loadF32(posP + 8u);
    const float vz = fc.m[2][0] * x + fc.m[2][1] * y + fc.m[2][2] * z + fc.m[2][3];
    outZ = vz;
    const float negZ = -vz;
    const float zp = negZ + rad;
    if (zp <= fc.fNear) return 1u;
    if (negZ - rad > fc.fFar) return 1u;
    const float vx = fc.m[0][0] * x + fc.m[0][1] * y + fc.m[0][2] * z + fc.m[0][3];
    if (fc.scaleX * (vx - rad) > fc.fRight * zp) return 1u;
    if (fc.scaleX * (vx + rad) < fc.fLeft * zp) return 1u;
    const float vy = fc.m[1][0] * x + fc.m[1][1] * y + fc.m[1][2] * z + fc.m[1][3];
    if (fc.scaleY * (vy + rad) > fc.fTop * zp) return 1u;
    if (fc.scaleY * (vy - rad) < fc.fBottom * zp) return 1u;
    return 0u;
}
}  // namespace

// 0x8003295C: Sphere frustum cull (r3 = posPtr, r4 = optional outZPtr, f1 = radius).
HLE(sa2bFrustumCullSphere) {
    wideClipEnsure();  // Wave 63
    FrustumCache fc;
    loadFrustumCache(fc, c.r[13]);
    float vz;
    const u32 culled = frustumCullInline(fc, hostp(c.r[3]), float(c.f[1]), vz);
    if (c.r[4] != 0u) storeF32(hostp(c.r[4]), vz);
    c.r[3] = culled;
}

// 0x80030854: Stage LandTable cull & draw loop (2.9 % in heavy City Escape).
// Inlines sphere frustum culling with cached top-of-stack matrix + frustum planes across all
// culled chunks, and calls the exact game draw/queue helpers for visible chunks.
HLE(sa2bDrawLandTable) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u32 hdrAddr = c.r[3];
    const u32 arrAddr = c.r[4];

    const s8 visMode = s8(rd8_m(m, 0x801CC1A5u));
    const s32 curPlayer = s32(rd32_mem(m, r13 + 0xFFFF8810u));
    if ((visMode == 1 && curPlayer == 0) || (visMode == 2 && curPlayer == 1) || visMode == 3) return;
    wideClipEnsure();  // Wave 63

    guestCall(c, 0x8002B2E8u, {0x2400u});
    wr8_mem(m, r13 + 0xFFFF8E79u, 1u);  // inline f_8011C2B0
    guestCall(c, 0x8011C310u);
    wr32_mem(m, r13 + 0xFFFF8EECu, 1u);  // inline f_8012297C(1)

    const u32 visMask = (s32(rd32_mem(m, r13 + 0xFFFF8810u)) == 0)
                            ? rd32_m(m, 0x801CC210u)
                            : rd32_m(m, 0x801CC214u);
    const u8* const hdrP = hostp(hdrAddr);
    const s32 count = s32(s16(loadBe16(hdrP + 0u)));
    const float clipDist = loadF32(hdrP + 0xCu) * g_vitaDrawDistScale;

    guestCall(c, 0x80116098u);
    guestCall(c, 0x80116E18u, {loadBe32(hdrP + 0x1Cu)});

    // Wave 24: keep baseMtx & frustum cache across chunks, inline NEON PSMTXConcat + GetMatrix +
    // Pop/Push restore directly instead of 4-6 guestCalls per visible chunk.
    const u32 baseMtxAddr = rd32_mem(m, r13 + 0xFFFF8E04u);
    u8* const baseMtxP = hostp(baseMtxAddr);
    u8 baseMtxRaw[48];
    std::memcpy(baseMtxRaw, baseMtxP, 48);
    const float32x4_t a0 = loadBeF32x4(baseMtxRaw + 0);
    const float32x4_t a1 = loadBeF32x4(baseMtxRaw + 16);
    const float32x4_t a2 = loadBeF32x4(baseMtxRaw + 32);
    static const float kZeroT[4] = {0.f, 0.f, 0.f, 1.f};
    const float32x4_t maskW = vld1q_f32(kZeroT);

    static GuestFn s_fn11C310 = nullptr, s_fn121BDC = nullptr;
    static GuestFn s_fn06666C = nullptr, s_fn066820 = nullptr, s_fn0665A4 = nullptr, s_fn06648C = nullptr;
    if (!s_fn121BDC) [[unlikely]] {
        s_fn11C310 = dispatchLookup(0x8011C310u);
        s_fn121BDC = dispatchLookup(0x80121BDCu);
        s_fn06666C = dispatchLookup(0x8006666Cu);
        s_fn066820 = dispatchLookup(0x80066820u);
        s_fn0665A4 = dispatchLookup(0x800665A4u);
        s_fn06648C = dispatchLookup(0x8006648Cu);
    }

    FrustumCache fc;
    loadFrustumCache(fc, r13);

    auto drawVisibleChunk = [&](u32 entry, const u8* ep, u32 flags, float radius, float zVal) {
        const float sortZ = zVal - radius;
        const u32 obj = loadBe32(ep + 0x30u);
        const u32 mdl = loadBe32(hostp(obj + 4u));
        // Inline f_80115CE0(0, entry): PSMTXConcat(baseMtx, entry, curMtx)
        {
            const float32x4_t b0 = loadBeF32x4(ep + 0);
            const float32x4_t b1 = loadBeF32x4(ep + 16);
            const float32x4_t b2 = loadBeF32x4(ep + 32);
            float32x4_t r0 = vmulq_lane_f32(b0, vget_low_f32(a0), 0);
            r0 = vmlaq_lane_f32(r0, b1, vget_low_f32(a0), 1);
            r0 = vmlaq_lane_f32(r0, b2, vget_high_f32(a0), 0);
            r0 = vmlaq_lane_f32(r0, maskW, vget_high_f32(a0), 1);
            float32x4_t r1 = vmulq_lane_f32(b0, vget_low_f32(a1), 0);
            r1 = vmlaq_lane_f32(r1, b1, vget_low_f32(a1), 1);
            r1 = vmlaq_lane_f32(r1, b2, vget_high_f32(a1), 0);
            r1 = vmlaq_lane_f32(r1, maskW, vget_high_f32(a1), 1);
            float32x4_t r2 = vmulq_lane_f32(b0, vget_low_f32(a2), 0);
            r2 = vmlaq_lane_f32(r2, b1, vget_low_f32(a2), 1);
            r2 = vmlaq_lane_f32(r2, b2, vget_high_f32(a2), 0);
            r2 = vmlaq_lane_f32(r2, maskW, vget_high_f32(a2), 1);
            storeBeF32x4(baseMtxP + 0, r0);
            storeBeF32x4(baseMtxP + 16, r1);
            storeBeF32x4(baseMtxP + 32, r2);
        }
        if (flags & 0x400000u) {
            wr8_mem(m, r13 + 0xFFFF8E79u, 0u);  // inline f_8011C2BC
            callDirectKeepProf(s_fn11C310, c);
        }

        if (loadBe32(hostp(mdl + 0xCu)) != 0u) {
            const s32 qCnt = s32(rd32_mem(m, r13 + 0xFFFF86C0u));
            const s32 qMax = s32(rd32_mem(m, r13 + 0xFFFF86C4u));
            if (qCnt < qMax) {
                const u32 qBase = rd32_mem(m, r13 + 0xFFFF86B8u);
                const u32 qPtrs = rd32_mem(m, r13 + 0xFFFF86BCu);
                const u32 slot = qBase + u32(qCnt) * 0x74u;
                wr32_m(m, qPtrs + (u32(qCnt) << 2), slot);
                u8* sp = hostp(slot);
                std::memcpy(sp + 0xCu, baseMtxP, 48);  // inline f_80114F6C(slot + 0xC)
                storeF32(sp + 0x0u, sortZ);
                storeBe32(sp + 0x4u, mdl);
                storeBe32(sp + 0x8u, 0u);
                std::memcpy(sp + 0x3Cu, hostp(rd32_mem(m, r13 + 0xFFFF8DD8u)), 44u);
                storeBe16(sp + 0x6Cu, 0u);
                storeBe16(sp + 0x6Eu, 0u);
                storeBe32(sp + 0x68u, 0xFFFFFFFFu);
                u32 qFlags = ((rd32_mem(m, r13 + 0xFFFF8E28u) & 0x400u) != 0u &&
                              (flags & 0x8000u) == 0u) ? 2u : 0u;
                if (s8(rd8_mem(m, r13 + 0xFFFF8E79u)) == 0) qFlags |= 1u;
                storeBe32(sp + 0x70u, qFlags);
                wr32_mem(m, r13 + 0xFFFF86C0u, u32(qCnt + 1));
            }
        }

        if (loadBe32(hostp(mdl + 0x8u)) != 0u) {
            if (flags & 0x8000u) {
                c.r[3] = mdl;
                callDirectKeepProf(s_fn121BDC, c);
            } else {
                if (s32(rd32_mem(m, r13 + 0xFFFF86DCu)) != 0) {
                    c.f[1] = double(radius);
                    c.f[2] = double(loadF32(ep + 0x50u) + loadF32(hostp(r13 + 0xFFFF8144u)));
                    c.f[3] = double(loadF32(ep + 0x4Cu));
                    c.r[3] = 0xFFu;
                    c.r[4] = entry + 0x34u;
                    callDirectKeepProf(s_fn06666C, c);
                } else {
                    c.f[1] = double(radius);
                    c.r[3] = 0xFFu;
                    c.r[4] = entry + 0x34u;
                    callDirectKeepProf(s_fn066820, c);
                }
                // Wave 31: both f_800665A4 and f_8006648C immediately return when s16(r13-0x788E) <= 0
                // (~95% of chunks have no active projected shadows). Skip both guest calls inline.
                if (s16(rd16_mem(m, r13 + 0xFFFF8772u)) > 0) [[unlikely]] {
                    c.r[3] = obj + 0x8u;
                    c.r[4] = obj + 0x14u;
                    callDirectKeepProf(s_fn0665A4, c);
                }
                c.r[3] = mdl;
                callDirectKeepProf(s_fn121BDC, c);
                if (s16(rd16_mem(m, r13 + 0xFFFF8772u)) > 0) [[unlikely]] {
                    callDirectKeepProf(s_fn06648C, c);
                }
            }
        }

        if (flags & 0x400000u) {
            wr8_mem(m, r13 + 0xFFFF8E79u, 1u);  // inline f_8011C2B0
            callDirectKeepProf(s_fn11C310, c);
        }
        // Restore base matrix directly (equivalent to PopMatrix + PushMatrix).
        std::memcpy(baseMtxP, baseMtxRaw, 48);
    };

    // Wave 30: L1D-resident NEON 4-wide SoA4 frustum culling cache for LandTable bounding spheres.
    // Flags & emask are re-read live on every passing chunk so dynamic stage switches remain 100% exact.
    static constexpr u32 kLtCap = 2048u;
    struct alignas(16) LtSphere4 {
        float cx[4], cy[4], cz[4], rad[4];
        u32   noClip[4];  // ~0u if (flags & 0x800000u) != 0, else 0u
    };
    static LtSphere4 s_ltSph[kLtCap / 4u];
    static u32 s_ltArr = 0u, s_ltCount = 0u, s_ltSig0 = 0u, s_ltSig1 = 0u, s_ltSig2 = 0u;

    if (count > 0 && u32(count) <= kLtCap) [[likely]] {
        const u32 uCnt = u32(count);
        const u8* const arrP = hostp(arrAddr);
        const u32 mid = uCnt >> 1;
        const u32 s0 = loadBe32(arrP + 0x34u) ^ loadBe32(arrP + 0x48u);
        const u32 s1 = loadBe32(arrP + mid * 0x54u + 0x34u) ^ loadBe32(arrP + mid * 0x54u + 0x48u);
        const u32 s2 = loadBe32(arrP + (uCnt - 1u) * 0x54u + 0x34u) ^ loadBe32(arrP + (uCnt - 1u) * 0x54u + 0x48u);
        if (s_ltArr != arrAddr || s_ltCount != uCnt || s_ltSig0 != s0 || s_ltSig1 != s1 || s_ltSig2 != s2) [[unlikely]] {
            s_ltArr = arrAddr; s_ltCount = uCnt; s_ltSig0 = s0; s_ltSig1 = s1; s_ltSig2 = s2;
            const u32 nPk = (uCnt + 3u) >> 2;
            for (u32 pk = 0u; pk < nPk; pk++) {
                LtSphere4& dst = s_ltSph[pk];
                for (u32 ln = 0u; ln < 4u; ln++) {
                    const u32 idx = pk * 4u + ln;
                    if (idx < uCnt) {
                        const u8* ep = arrP + idx * 0x54u;
                        dst.cx[ln] = loadF32(ep + 0x34u);
                        dst.cy[ln] = loadF32(ep + 0x38u);
                        dst.cz[ln] = loadF32(ep + 0x3Cu);
                        dst.rad[ln] = loadF32(ep + 0x40u);
                        dst.noClip[ln] = (loadBe32(ep + 0x48u) & 0x800000u) ? ~0u : 0u;
                    } else {
                        dst.cx[ln] = 0.f; dst.cy[ln] = 0.f; dst.cz[ln] = 0.f;
                        dst.rad[ln] = -1e30f; dst.noClip[ln] = 0u;
                    }
                }
            }
        }

        const float32x4_t m20 = vdupq_n_f32(fc.m[2][0]), m21 = vdupq_n_f32(fc.m[2][1]);
        const float32x4_t m22 = vdupq_n_f32(fc.m[2][2]), m23 = vdupq_n_f32(fc.m[2][3]);
        const float32x4_t m00 = vdupq_n_f32(fc.m[0][0]), m01 = vdupq_n_f32(fc.m[0][1]);
        const float32x4_t m02 = vdupq_n_f32(fc.m[0][2]), m03 = vdupq_n_f32(fc.m[0][3]);
        const float32x4_t m10 = vdupq_n_f32(fc.m[1][0]), m11 = vdupq_n_f32(fc.m[1][1]);
        const float32x4_t m12 = vdupq_n_f32(fc.m[1][2]), m13 = vdupq_n_f32(fc.m[1][3]);
        const float32x4_t vNear = vdupq_n_f32(fc.fNear), vFar = vdupq_n_f32(fc.fFar);
        const float32x4_t vClip = vdupq_n_f32(clipDist);
        const float32x4_t vSx = vdupq_n_f32(fc.scaleX), vSy = vdupq_n_f32(fc.scaleY);
        const float32x4_t vR = vdupq_n_f32(fc.fRight), vL = vdupq_n_f32(fc.fLeft);
        const float32x4_t vT = vdupq_n_f32(fc.fTop), vB = vdupq_n_f32(fc.fBottom);

        const u32 nPk = (uCnt + 3u) >> 2;
        for (u32 pk = 0u; pk < nPk; pk++) {
            if ((pk & 15u) == 0u) [[unlikely]] c.poll();
            const LtSphere4& sp = s_ltSph[pk];
            __builtin_prefetch(&s_ltSph[pk + 4u], 0, 0);
            const float32x4_t vcx = vld1q_f32(sp.cx);
            const float32x4_t vcy = vld1q_f32(sp.cy);
            const float32x4_t vcz = vld1q_f32(sp.cz);
            const float32x4_t vrad = vld1q_f32(sp.rad);

            // 1) Z + near/far + draw-distance clip reject (eliminates ~70% of packs before X/Y!)
            float32x4_t zVal = vmlaq_f32(m23, m20, vcx);
            zVal = vmlaq_f32(zVal, m21, vcy);
            zVal = vmlaq_f32(zVal, m22, vcz);
            const float32x4_t negZ = vnegq_f32(zVal);
            const float32x4_t zp = vaddq_f32(negZ, vrad);
            uint32x4_t ok = vandq_u32(vcgtq_f32(zp, vNear), vcleq_f32(vsubq_f32(negZ, vrad), vFar));
            const uint32x4_t clipOk = vorrq_u32(vld1q_u32(sp.noClip), vcgtq_f32(zVal, vnegq_f32(vaddq_f32(vClip, vrad))));
            ok = vandq_u32(ok, clipOk);
            const uint32x2_t zOr = vorr_u32(vget_low_u32(ok), vget_high_u32(ok));
            if (vget_lane_u32(vpmax_u32(zOr, zOr), 0) == 0u) [[likely]] continue;

            // 2) X frustum reject
            float32x4_t vx = vmlaq_f32(m03, m00, vcx);
            vx = vmlaq_f32(vx, m01, vcy);
            vx = vmlaq_f32(vx, m02, vcz);
            ok = vandq_u32(ok, vcleq_f32(vmulq_f32(vSx, vsubq_f32(vx, vrad)), vmulq_f32(vR, zp)));
            ok = vandq_u32(ok, vcgeq_f32(vmulq_f32(vSx, vaddq_f32(vx, vrad)), vmulq_f32(vL, zp)));
            const uint32x2_t xOr = vorr_u32(vget_low_u32(ok), vget_high_u32(ok));
            if (vget_lane_u32(vpmax_u32(xOr, xOr), 0) == 0u) [[likely]] continue;

            // 3) Y frustum reject
            float32x4_t vy = vmlaq_f32(m13, m10, vcx);
            vy = vmlaq_f32(vy, m11, vcy);
            vy = vmlaq_f32(vy, m12, vcz);
            ok = vandq_u32(ok, vcleq_f32(vmulq_f32(vSy, vaddq_f32(vy, vrad)), vmulq_f32(vT, zp)));
            ok = vandq_u32(ok, vcgeq_f32(vmulq_f32(vSy, vsubq_f32(vy, vrad)), vmulq_f32(vB, zp)));
            const uint32x2_t yOr = vorr_u32(vget_low_u32(ok), vget_high_u32(ok));
            if (vget_lane_u32(vpmax_u32(yOr, yOr), 0) == 0u) [[likely]] continue;

            u32 mask4[4];
            float z4[4];
            vst1q_u32(mask4, ok);
            vst1q_f32(z4, zVal);
            for (u32 ln = 0u; ln < 4u; ln++) {
                if (mask4[ln] == 0u) continue;
                const u32 idx = pk * 4u + ln;
                if (idx >= uCnt) break;
                const u32 entry = arrAddr + idx * 0x54u;
                const u8* ep = arrP + idx * 0x54u;
                const u32 flags = loadBe32(ep + 0x48u);
                if ((flags & 0x80000000u) == 0u) continue;
                const u32 emask = loadBe32(ep + 0x44u);
                if (emask != 0u && (emask & visMask) == 0u) continue;
                drawVisibleChunk(entry, ep, flags, sp.rad[ln], z4[ln]);
            }
        }
    } else {
        u32 entry = arrAddr;
        for (s32 left = count; left != 0; left--, entry += 0x54u) {
            if ((u32(left) & 63u) == 0u) [[unlikely]] c.poll();
            const u8* ep = hostp(entry);
            __builtin_prefetch(ep + 252, 0, 0);
            const u32 flags = loadBe32(ep + 0x48u);
            if ((flags & 0x80000000u) == 0u) continue;
            const u32 emask = loadBe32(ep + 0x44u);
            if (emask != 0u && (emask & visMask) == 0u) continue;

            const float radius = loadF32(ep + 0x40u);
            const float cx = loadF32(ep + 0x34u);
            const float cy = loadF32(ep + 0x38u);
            const float cz = loadF32(ep + 0x3Cu);
            const float zVal = fc.m[2][0] * cx + fc.m[2][1] * cy + fc.m[2][2] * cz + fc.m[2][3];
            const float negZ = -zVal;
            const float zp = negZ + radius;
            if (zp <= fc.fNear || (negZ - radius) > fc.fFar) continue;
            if ((flags & 0x800000u) == 0u) {
                if (!(zVal > -(clipDist + radius))) continue;
            }
            const float vx = fc.m[0][0] * cx + fc.m[0][1] * cy + fc.m[0][2] * cz + fc.m[0][3];
            if (fc.scaleX * (vx - radius) > fc.fRight * zp || fc.scaleX * (vx + radius) < fc.fLeft * zp) continue;
            const float vy = fc.m[1][0] * cx + fc.m[1][1] * cy + fc.m[1][2] * cz + fc.m[1][3];
            if (fc.scaleY * (vy + radius) > fc.fTop * zp || fc.scaleY * (vy - radius) < fc.fBottom * zp) continue;
            drawVisibleChunk(entry, ep, flags, radius, zVal);
        }
    }

    guestCall(c, 0x801160E4u);
    guestCall(c, 0x8002B2D8u, {0x2400u});
    wr32_mem(m, r13 + 0xFFFF8EECu, 3u);  // inline f_8012297C(3)
    wr8_mem(m, r13 + 0xFFFF8E79u, 1u);   // inline f_8011C2B0
    guestCall(c, 0x8011C310u);
}

// ---- Wave 25: hot matrix-stack & GX state HLEs (0 visual change) ----

// 0x8011616C: in-place translation of top-of-stack 3x4 matrix by vec3 {x, y, z}.
// Bit-for-bit identical float32 reduction order to PPC paired-singles: (m2*z + m0*x) + (m3 + m1*y).
HLE(sa2bTranslateMatrix) {
    const u8* const vp = hostp(c.r[3]);
    u8* const mp = hostp(loadBe32(hostp(0x803AE0C4u)));
    const float v4[4] = {loadF32(vp + 0u), loadF32(vp + 4u), loadF32(vp + 8u), 1.0f};
    const float32x4_t v = vld1q_f32(v4);

    const float32x4_t p0 = vmulq_f32(loadBeF32x4(mp + 0u), v);
    const float32x2_t s0 = vadd_f32(vget_high_f32(p0), vget_low_f32(p0));
    storeF32(mp + 0xCu, vget_lane_f32(vpadd_f32(s0, s0), 0));

    const float32x4_t p1 = vmulq_f32(loadBeF32x4(mp + 16u), v);
    const float32x2_t s1 = vadd_f32(vget_high_f32(p1), vget_low_f32(p1));
    storeF32(mp + 0x1Cu, vget_lane_f32(vpadd_f32(s1, s1), 0));

    const float32x4_t p2 = vmulq_f32(loadBeF32x4(mp + 32u), v);
    const float32x2_t s2 = vadd_f32(vget_high_f32(p2), vget_low_f32(p2));
    storeF32(mp + 0x2Cu, vget_lane_f32(vpadd_f32(s2, s2), 0));
}

// 0x8011610C: in-place scale of top-of-stack 3x4 matrix columns 0..2 by vec3 {sx, sy, sz}.
HLE(sa2bScaleMatrix) {
    const u8* const vp = hostp(c.r[3]);
    u8* const mp = hostp(loadBe32(hostp(0x803AE0C4u)));
    const float sv[4] = {loadF32(vp + 0u), loadF32(vp + 4u), loadF32(vp + 8u), 1.0f};
    const float32x4_t scale = vld1q_f32(sv);
    static const u32 kMaskXYZ[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u};
    const uint32x4_t mask = vld1q_u32(kMaskXYZ);

    const float32x4_t r0 = loadBeF32x4(mp + 0u);
    const float32x4_t r1 = loadBeF32x4(mp + 16u);
    const float32x4_t r2 = loadBeF32x4(mp + 32u);
    storeBeF32x4(mp + 0u,  vbslq_f32(mask, vmulq_f32(r0, scale), r0));
    storeBeF32x4(mp + 16u, vbslq_f32(mask, vmulq_f32(r1, scale), r1));
    storeBeF32x4(mp + 32u, vbslq_f32(mask, vmulq_f32(r2, scale), r2));
}

// 0x80102F44: GXSetChanCtrl (packs XF 0x100E..0x1011 lighting channel control register).
HLE(sa2bGXSetChanCtrl) {
    const u32 chan = c.r[3];
    const u32 idx = (chan == 4u) ? 0u : ((chan == 5u) ? 1u : chan);
    const u32 enable = c.r[4];
    const u32 ambSrc = c.r[5];
    const u32 matSrc = c.r[6];
    const u32 lightMask = c.r[7];
    const u32 attnFn = c.r[9];
    const u32 diffFn = (attnFn == 0u) ? 0u : c.r[8];

    u32 reg = ((enable << 1) & 0x1FEu) | matSrc;
    reg = (reg & 0xFFFFFFBFu) | ((ambSrc << 6) & 0xFFFFFFC0u);
    reg = (reg & 0xFFFF87C3u) | ((lightMask & 0xFu) << 2) | ((lightMask & 0xF0u) << 7);
    reg = (reg & 0xFFFFFE7Fu) | ((diffFn << 7) & 0xFFFFFF80u);
    reg = (reg & 0xFFFFFDFFu) | (attnFn != 2u ? (1u << 9) : 0u);
    reg = (reg & 0xFFFFFBFFu) | (attnFn != 0u ? (1u << 10) : 0u);

    const u32 hdr0 = 0x100Eu + idx;
    const bool dual = (chan == 4u || chan == 5u);
    const u32 need = dual ? 18u : 9u;
    u8* p = g_gxFastCur;
    if (p && p + need <= g_gxFastEnd) [[likely]] {
        p[0] = 0x10u;
        storeBe32(p + 1, hdr0);
        storeBe32(p + 5, reg);
        if (dual) {
            p[9] = 0x10u;
            storeBe32(p + 10, (chan == 4u) ? 0x1010u : 0x1011u);
            storeBe32(p + 14, reg);
        }
        g_gxFastCur = p + need;
    } else {
        gxWrite(0x10u, 1);
        gxWrite(hdr0, 4);
        gxWrite(reg, 4);
        if (dual) {
            gxWrite(0x10u, 1);
            gxWrite((chan == 4u) ? 0x1010u : 0x1011u, 4);
            gxWrite(reg, 4);
        }
    }
    u8* const gxp = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    storeBe16(gxp + 2u, 1u);
}

// 0x80105494: GXCallDisplayList (~1700-2100 calls/frame in City Escape).
static inline void gxCallDisplayListImpl(Ctx& c, u32 listAddr, u32 listBytes) {
    if (g_frameFirstBeginUs == 0) [[unlikely]] g_frameFirstBeginUs = sceKernelGetProcessTimeWide();
    u8* const gxp = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    if (loadBe32(gxp + 0x4F0u) != 0u) [[unlikely]] {
        gxFlushDirtyStateNative(c.r[13], gxp);
    }
    if (loadBe32(gxp + 0x0u) == 0u) {
        storeBe16(gxp + 2u, 1u);  // equivalent to __GXSendFlushPrim
    }
    u8* p = g_gxFastCur;
    if (p && p + 9 <= g_gxFastEnd) [[likely]] {
        p[0] = 0x40u;
        storeBe32(p + 1, listAddr);
        storeBe32(p + 5, listBytes);
        g_gxFastCur = p + 9;
    } else {
        gxWrite(0x40u, 1);
        gxWrite(listAddr, 4);
        gxWrite(listBytes, 4);
    }
}
HLE(sa2bGXCallDisplayList) { gxCallDisplayListImpl(c, c.r[3], c.r[4]); }

// Wave 26: 0x801011D8 GXSetTexCoordGen2 (already named in names.txt -> 0 DOL regen).
// Inlines __GXSetMatrixIndex (0x80105C34) and emits all 33 FIFO bytes in a single fast-buffer burst.
HLE(GXSetTexCoordGen2) {
    const u32 dst = c.r[3];
    const s32 func = s32(c.r[4]);
    const u32 src = c.r[5];
    const u32 mtx = c.r[6];
    const u32 norm = c.r[7];
    const u32 postMtx = c.r[8];

    static constexpr struct { u8 row, form; } kSrcInfo[21] = {
        {0, 1}, {1, 1}, {3, 1}, {4, 1},
        {5, 0}, {6, 0}, {7, 0}, {8, 0}, {9, 0}, {10, 0}, {11, 0}, {12, 0},
        {5, 0}, {5, 0}, {5, 0}, {5, 0}, {5, 0}, {5, 0}, {5, 0},
        {2, 0}, {2, 0},
    };
    u32 row = 5u, form = 0u;
    if (src <= 20u) {
        row = kSrcInfo[src].row;
        form = kSrcInfo[src].form;
    }

    u32 reg = 0u;
    if (func == 1) {
        reg = (form << 2) | (row << 7);
    } else if (func == 0) {
        reg = (form << 2) | 0x2u | (row << 7);
    } else if (func >= 2 && func <= 9) {
        reg = (form << 2) | 0x10u | (row << 7);
        reg = (reg & 0xFFFF8FFFu) | (((src - 12u) << 12) & 0xFFFFF000u);
        reg = (reg & 0xFFFC7FFFu) | (((u32(func) - 2u) << 15) & 0xFFFF8000u);
    } else if (func == 10) {
        reg = (form << 2) | ((src == 19u) ? 0x20u : 0x30u) | 0x100u;
    }

    const u32 dualReg = ((postMtx - 0x40u) & 0xFFFFFEFFu) | ((norm << 8) & 0xFF00u);
    u8* const gxp = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));

    u32 matIdxVal;
    const bool isMatA = (s32(dst + 1u) < 5);
    switch (dst) {
    case 0u:
        matIdxVal = (loadBe32(gxp + 0x80u) & 0xFFFFF03Fu) | ((mtx << 6) & 0xFFFFFFC0u);
        storeBe32(gxp + 0x80u, matIdxVal);
        break;
    case 1u:
        matIdxVal = (loadBe32(gxp + 0x80u) & 0xFFFC0FFFu) | ((mtx << 12) & 0xFFFFF000u);
        storeBe32(gxp + 0x80u, matIdxVal);
        break;
    case 2u:
        matIdxVal = (loadBe32(gxp + 0x80u) & 0xFF03FFFFu) | ((mtx << 18) & 0xFFFC0000u);
        storeBe32(gxp + 0x80u, matIdxVal);
        break;
    case 3u:
        matIdxVal = (loadBe32(gxp + 0x80u) & 0xC0FFFFFFu) | ((mtx << 24) & 0xFF000000u);
        storeBe32(gxp + 0x80u, matIdxVal);
        break;
    case 4u:
        matIdxVal = (loadBe32(gxp + 0x84u) & 0xFFFFFFC0u) | mtx;
        storeBe32(gxp + 0x84u, matIdxVal);
        break;
    case 5u:
        matIdxVal = (loadBe32(gxp + 0x84u) & 0xFFFFF03Fu) | ((mtx << 6) & 0xFFFFFFC0u);
        storeBe32(gxp + 0x84u, matIdxVal);
        break;
    case 6u:
        matIdxVal = (loadBe32(gxp + 0x84u) & 0xFFFC0FFFu) | ((mtx << 12) & 0xFFFFF000u);
        storeBe32(gxp + 0x84u, matIdxVal);
        break;
    default:
        matIdxVal = (loadBe32(gxp + 0x84u) & 0xFF03FFFFu) | ((mtx << 18) & 0xFFFC0000u);
        storeBe32(gxp + 0x84u, matIdxVal);
        break;
    }

    const u32 emitMatVal = isMatA ? loadBe32(gxp + 0x80u) : loadBe32(gxp + 0x84u);
    const u8 cpReg = isMatA ? 0x30u : 0x40u;
    const u32 xfMatAddr = isMatA ? 0x1018u : 0x1019u;
    u8* p = g_gxFastCur;
    if (p && p + 33 <= g_gxFastEnd) [[likely]] {
        p[0] = 0x10u;  storeBe32(p + 1,  0x1040u + dst); storeBe32(p + 5,  reg);
        p[9] = 0x10u;  storeBe32(p + 10, 0x1050u + dst); storeBe32(p + 14, dualReg);
        p[18] = 0x08u; p[19] = cpReg;                    storeBe32(p + 20, emitMatVal);
        p[24] = 0x10u; storeBe32(p + 25, xfMatAddr);     storeBe32(p + 29, emitMatVal);
        g_gxFastCur = p + 33;
    } else {
        gxWrite(0x10u, 1); gxWrite(0x1040u + dst, 4); gxWrite(reg, 4);
        gxWrite(0x10u, 1); gxWrite(0x1050u + dst, 4); gxWrite(dualReg, 4);
        gxWrite(0x08u, 1); gxWrite(cpReg, 1);         gxWrite(emitMatVal, 4);
        gxWrite(0x10u, 1); gxWrite(xfMatAddr, 4);     gxWrite(emitMatVal, 4);
    }
    storeBe16(gxp + 2u, 1u);
}

// ============================================================================
// Wave 27: Native REL hook for eventD.rel:0x0100A760 (cutscene timeline scan).
// Scans 8 timeline tables (~3,840+ entries) every cutscene frame looking for
// entries satisfying (prevTime < float(entry.frame) && float(entry.frame) <= curTime).
// On ~95-98% of frames zero entries fire (or curTime/prevTime bracket no integer),
// so we scan raw big-endian frame words directly and run the post-loop fade/light
// updates natively, falling back to m80_0100A760_orig(c) whenever any entry fires.
// ============================================================================
REL_HLE(eventD_00A760) {
    const u32 sec1 = g_relBase[80][1];
    const u32 sec4 = g_relBase[80][4];
    const u32 sec5 = g_relBase[80][5];
    const u32 sec6 = g_relBase[80][6];
    if (!sec1 || !sec4 || !sec5 || !sec6) [[unlikely]] return false;

    const u32 tblBase = rd32(sec5 + 0x1B78u);
    const u32 tblOff = phys(tblBase);
    if ((tblBase & 0xFE000000u) != 0x80000000u || (tblBase & 3u) != 0u ||
        tblOff + 0x3A800u > kHostMemSize) [[unlikely]] {
        return false;
    }

    const u32 subHdr = rd32(sec6 + 0x14B8u);
    u32 count1 = 0u;
    if (subHdr != 0u) {
        const s32 n1 = s32(rd32(subHdr + 8u));
        if (n1 > 0) {
            if (u32(n1) > 0x4000u || tblOff + u32(n1) * 8u > kHostMemSize) [[unlikely]] return false;
            count1 = u32(n1);
        }
    }

    const float curTime = float(rdf32(sec6 + 0x14B0u));
    const float prevTime = float(rdf32(sec6 + 0x14A8u));

    // Wave 33: cache a 2 KB frame-present bitset (frames 0..16383) + overflow list for the 8 static
    // cutscene timeline tables (0x3A800 bytes), dropping the 3,840-cache-line scan from 336us -> ~1us!
    static u32 s_evCalls = 0u, s_evFast = 0u, s_evSkip = 0u, s_evFallback = 0u;
    static u64 s_evUs = 0u;
    const u64 t0 = sceKernelGetProcessTimeWide();

    if (curTime > prevTime) {
        if (!(prevTime >= -1e7f && curTime <= 1e7f)) [[unlikely]] {
            s_evCalls++; s_evFallback++;
            return false;
        }
        const s32 lo = s32(std::floor(prevTime)) + 1;
        const s32 hi = s32(std::floor(curTime));
        if (lo <= hi) {
            const u8* const tbl = g_mem + tblOff;
            static constexpr u32 kMaxBitFrame = 16384u;
            static u32 s_cSec1 = 0u, s_cTbl = 0u, s_cCount1 = 0u, s_cHash = 0u;
            static bool s_cValid = false;
            static u32 s_frameBits[kMaxBitFrame / 32u];
            static std::vector<s32> s_overflowFrames;

            auto sampleHash = [&]() -> u32 {
                static constexpr u32 kOffs[8] = {0x0u, 0x800u, 0x9800u, 0xA800u,
                                                 0x26800u, 0x37800u, 0x38820u, 0x39800u};
                u32 h = 0x811C9DC5u ^ count1;
                for (u32 k = 0u; k < 8u; k++) {
                    u32 w0, w1;
                    std::memcpy(&w0, tbl + kOffs[k], 4);
                    std::memcpy(&w1, tbl + kOffs[k] + 0x40u, 4);
                    h = (h ^ w0) * 16777619u;
                    h = (h ^ w1) * 16777619u;
                }
                return h;
            };
            const u32 curHash = sampleHash();
            if (!s_cValid || s_cSec1 != sec1 || s_cTbl != tblBase || s_cCount1 != count1 ||
                s_cHash != curHash || prevTime <= 0.f) [[unlikely]] {
                std::memset(s_frameBits, 0, sizeof(s_frameBits));
                s_overflowFrames.clear();
                auto indexTable = [](const u8* base, u32 count, u32 stride) {
                    const u8* p = base;
                    for (u32 i = 0; i < count; i++, p += stride) {
                        const s32 f = s32(loadBe32(p));
                        if (f >= 0 && u32(f) < kMaxBitFrame) {
                            s_frameBits[u32(f) >> 5] |= (1u << (u32(f) & 31u));
                        } else {
                            s_overflowFrames.push_back(f);
                        }
                    }
                };
                if (count1) indexTable(tbl + 0x0u, count1, 0x8u);
                indexTable(tbl + 0x800u, 0x200u, 0x48u);
                indexTable(tbl + 0x9800u, 0x40u, 0x40u);
                indexTable(tbl + 0xA800u, 0x800u, 0x38u);
                indexTable(tbl + 0x26800u, 0x400u, 0x44u);
                indexTable(tbl + 0x37800u, 0x40u, 0x40u);
                indexTable(tbl + 0x38820u, 0x40u, 0x40u);
                indexTable(tbl + 0x39800u, 0x40u, 0x40u);
                s_cSec1 = sec1; s_cTbl = tblBase; s_cCount1 = count1; s_cHash = curHash;
                s_cValid = true;
            }

            bool hit = false;
            if (lo >= 0 && u32(hi) < kMaxBitFrame) [[likely]] {
                for (s32 f = lo; f <= hi; f++) {
                    if ((s_frameBits[u32(f) >> 5] & (1u << (u32(f) & 31u))) != 0u) [[unlikely]] {
                        hit = true;
                        break;
                    }
                }
            } else {
                for (s32 f = lo; f <= hi; f++) {
                    if (f >= 0 && u32(f) < kMaxBitFrame) {
                        if ((s_frameBits[u32(f) >> 5] & (1u << (u32(f) & 31u))) != 0u) { hit = true; break; }
                    }
                }
                if (!hit) {
                    for (s32 f : s_overflowFrames) {
                        if (f >= lo && f <= hi) { hit = true; break; }
                    }
                }
            }
            if (hit) {
                s_evCalls++;
                s_evFallback++;
                return false;
            }
        } else {
            s_evSkip++;
        }
    } else {
        s_evSkip++;
    }

    // No timeline entry triggered! Reproduce exact post-loop side effects of m80_0100A760:
    // 1. Post-Loop-3 copy of stack slot (sp_orig - 0xE8 + 0x74) -> 0x801CC168 + 0x7C
    wr32(0x801CC1E4u, rd32(c.r[1] - 0x74u));

    // 2. Post-Loop-5 active light interpolation: for j in 0..3, if state[j] == 2 call m80_0100C03C(j, &light[j])
    static u32 s_fnC03CSec1 = 0u;
    static GuestFn s_fnC03C = nullptr;
    for (u32 j = 0; j < 4u; j++) {
        if (s32(rd32(sec6 + 0x1F10u + j * 4u)) == 2) {
            if (s_fnC03CSec1 != sec1 || !s_fnC03C) [[unlikely]] {
                s_fnC03C = dispatchLookup(sec1 + 0xC03Cu);
                s_fnC03CSec1 = sec1;
            }
            if (!s_fnC03C) [[unlikely]] {
                s_evCalls++; s_evFallback++;
                return false;
            }
            c.r[3] = j;
            c.r[4] = sec6 + 0x13B4u + j * 0x28u;
            callDirectKeepProf(s_fnC03C, c);
        }
    }

    // 3. Post-Loop-8 subtitle/skip trigger check
    if (s32(rd32(sec6 + 0x145Cu)) >= 0) {
        const u32 p1 = rd32(sec6 + 0x14BCu);
        const u32 idx = rd32(sec6 + 0x14A0u);
        const u32 p2 = rd32(p1 + ((idx << 5) & 0xFFFFFFE0u) + 0x18u);
        if (s32(rd32(p2 + 0x8u)) != 0 && s32(rd32(sec6 + 0x1458u)) != 1 &&
            (rd32(0x801E5448u) & 0x4u) != 0u) {
            wr32(sec6 + 0x1458u, 1u);
            wrf32(sec6 + 0x1460u, rdf32(sec4 + 0x184u));
        }
    }

    // 4. Tail calls: m80_0100BEC0 & m80_0100BF7C (step 4 RGBA bytes toward target by +/-3); m80_0100C038 is no-op
    auto stepFade4 = [](u32 base) {
        u8* p = hostp(base);
        for (u32 k = 0; k < 4u; k++) {
            const u8 cur = p[k];
            const u8 tgt = p[k + 4u];
            if (cur < tgt) {
                const s32 v = s32(cur) + 3;
                p[k] = u8(v > s32(tgt) ? s32(tgt) : v);
            } else if (cur > tgt) {
                const s32 v = s32(cur) - 3;
                p[k] = u8(v < s32(tgt) ? s32(tgt) : v);
            }
        }
    };
    stepFade4(sec6 + 0x13ACu);
    stepFade4(sec6 + 0x13A4u);

    s_evUs += (sceKernelGetProcessTimeWide() - t0);
    s_evFast++;
    s_evCalls++;
    if ((s_evCalls % 600u) == 0u) {
        log("[hle] eventD_00A760: calls=%u fast=%u (skipEmpty=%u) fallback=%u avgFast=%.1fus\n",
            s_evCalls, s_evFast, s_evSkip, s_evFallback,
            s_evFast ? double(s_evUs) / double(s_evFast) : 0.0);
    }
    return true;
}

// ============================================================================
// Wave 32: Native REL hook for eventD.rel:0x0100705C (cutscene per-item object matcher).
// Original runs an O(N * 64) nested loop checking 64 slots at sec6+0x1F30 against N scene items
// with a c.poll() on every iteration (3.8-5.1% Core 1 in eventD). Almost all 64 slots are inactive
// (active != 1), and even active slots rarely match. Collect active slots once; return true
// immediately when 0 slots are active or 0 items match (exact zero side effects), and fall back
// verbatim to m80_0100705C on any match.
// ============================================================================
REL_HLE(eventD_00705C) {
    const u32 sec5 = g_relBase[80][5];
    const u32 sec6 = g_relBase[80][6];
    if (!sec5 || !sec6) [[unlikely]] return false;

    const u32 sceneTable = rd32(sec6 + 0x14BCu);
    if ((sceneTable & 0xFE000000u) != 0x80000000u) [[unlikely]] return false;
    const u32 sceneOff = (c.r[3] << 5) & 0xFFFFFFE0u;
    const s32 numItems = s32(rd32(sceneTable + sceneOff + 4u));
    if (numItems <= 0) return true;

    const u8* const slotBase = hostp(sec6 + 0x1F30u);
    const u32 kOneBe = __builtin_bswap32(1u);
    u8 activeIdx[64];
    u32 nActive = 0u;
    for (u32 j = 0u; j < 64u; j++) {
        u32 act;
        std::memcpy(&act, slotBase + (j << 4), 4);
        if (act == kOneBe) activeIdx[nActive++] = u8(j);
    }

    static u32 s_calls = 0u, s_fast = 0u, s_zeroAct = 0u, s_fb = 0u;
    s_calls++;
    if (nActive == 0u) [[likely]] {
        s_fast++;
        s_zeroAct++;
        if ((s_calls % 600u) == 0u) {
            log("[hle] eventD_00705C: calls=%u fast=%u (zeroAct=%u) fallback=%u\n",
                s_calls, s_fast, s_zeroAct, s_fb);
        }
        return true;
    }

    const u32 objHdr = rd32(sec5 + 0x288u);
    if ((objHdr & 0xFE000000u) != 0x80000000u) [[unlikely]] { s_fb++; return false; }
    const u32 objList = rd32(objHdr + 0x14u);
    const u32 itemList = rd32(sceneTable + sceneOff);
    if ((objList & 0xFE000000u) != 0x80000000u || (itemList & 0xFE000000u) != 0x80000000u) [[unlikely]] {
        s_fb++;
        return false;
    }

    const u8* const objBase = hostp(objList);
    u32 activeObjBe[64];
    for (u32 k = 0u; k < nActive; k++) {
        std::memcpy(&activeObjBe[k], objBase + (u32(activeIdx[k]) << 2), 4);
    }

    const u8* itemP = hostp(itemList);
    for (s32 i = 0; i < numItems; i++, itemP += 0x2Cu) {
        u32 ptrBe;
        std::memcpy(&ptrBe, itemP, 4);
        for (u32 k = 0u; k < nActive; k++) {
            if (ptrBe == activeObjBe[k]) [[unlikely]] {
                s_fb++;
                return false;
            }
        }
    }

    s_fast++;
    if ((s_calls % 600u) == 0u) {
        log("[hle] eventD_00705C: calls=%u fast=%u (zeroAct=%u) fallback=%u\n",
            s_calls, s_fast, s_zeroAct, s_fb);
    }
    return true;
}

// ============================================================================
// Wave 28: 5 Native Gameplay DOL HLEs
// ============================================================================

// 0x8012F560: CRI ADX 4-bit ADPCM stereo decoder (1.5-2.0% of Core 1 in gameplay & cutscenes).
HLE(sa2bAdxDecodeStereo) {
    u32 srcAddr = c.r[3];
    const s32 nBlocks = s32(c.r[4]);
    u32 outLAddr = c.r[5];
    const u32 histLAddr = c.r[6];
    u32 outRAddr = c.r[7];
    const u32 histRAddr = c.r[8];
    const float f0 = float(s32(s16(c.r[9])) << 4) * (1.f / 65536.f);
    const float f1 = float(s32(s16(c.r[10])) << 4) * (1.f / 65536.f);

    u8* const hL = hostp(histLAddr);
    u8* const hR = hostp(histRAddr);
    float s1L = float(s32(s16(loadBe16(hL + 0u))) << 16);
    float s2L = float(s32(s16(loadBe16(hL + 2u))) << 16);
    float s1R = float(s32(s16(loadBe16(hR + 0u))) << 16);
    float s2R = float(s32(s16(loadBe16(hR + 2u))) << 16);

    static constexpr float kNibScale[16] = {
        0.f, 65536.f, 131072.f, 196608.f, 262144.f, 327680.f, 393216.f, 458752.f,
        -524288.f, -458752.f, -393216.f, -327680.f, -262144.f, -196608.f, -131072.f, -65536.f
    };

    const s32 pairs = nBlocks / 2;
    for (s32 blk = 0; blk < pairs; blk++) {
        const u8* const src = hostp(srcAddr);
        const u16 hdrL = loadBe16(src);
        if (hdrL & 0x8000u) [[unlikely]] {
            c.r[3] = u32(blk << 1);
            return;
        }
        const float scL = float(s32(hdrL & 0x1FFFu) + 1);
        const u16 hdrR = loadBe16(src + 0x12u);
        if (hdrR & 0x8000u) [[unlikely]] {
            c.r[3] = u32(blk << 1);
            return;
        }
        const float scR = float(s32(hdrR & 0x1FFFu) + 1);

        const u8* pL = src + 2u;
        const u8* pR = src + 0x14u;
        u8* oL = hostp(outLAddr);
        u8* oR = hostp(outRAddr);
        for (int i = 0; i < 16; i++) {
            const u8 bL = pL[i];
            const u8 bR = pR[i];
            const float predL0 = float(double(f0) * double(s1L) + double(float(f1 * s2L)));
            const float predR0 = float(double(f0) * double(s1R) + double(float(f1 * s2R)));
            s2L = float(double(kNibScale[bL >> 4]) * double(scL) + double(predL0));
            s2R = float(double(kNibScale[bR >> 4]) * double(scR) + double(predR0));
            storeBe16(oL + 0u, u16(s16(s32(Ctx::fctiw(double(s2L), true)) >> 16)));
            storeBe16(oR + 0u, u16(s16(s32(Ctx::fctiw(double(s2R), true)) >> 16)));

            const float predL1 = float(double(f0) * double(s2L) + double(float(f1 * s1L)));
            const float predR1 = float(double(f0) * double(s2R) + double(float(f1 * s1R)));
            s1L = float(double(kNibScale[bL & 0xFu]) * double(scL) + double(predL1));
            s1R = float(double(kNibScale[bR & 0xFu]) * double(scR) + double(predR1));
            storeBe16(oL + 2u, u16(s16(s32(Ctx::fctiw(double(s1L), true)) >> 16)));
            storeBe16(oR + 2u, u16(s16(s32(Ctx::fctiw(double(s1R), true)) >> 16)));
            oL += 4u;
            oR += 4u;
        }
        srcAddr += 0x24u;
        outLAddr += 64u;
        outRAddr += 64u;
    }

    storeBe16(hL + 0u, u16(s16(s32(Ctx::fctiw(double(s1L), true)) >> 16)));
    storeBe16(hL + 2u, u16(s16(s32(Ctx::fctiw(double(s2L), true)) >> 16)));
    storeBe16(hR + 0u, u16(s16(s32(Ctx::fctiw(double(s1R), true)) >> 16)));
    storeBe16(hR + 2u, u16(s16(s32(Ctx::fctiw(double(s2R), true)) >> 16)));
    c.r[3] = u32(nBlocks);
}

// 0x800C4B20: Camera trigger volume scan (Wave 29b: L1D SoA + NEON 4-wide sphere reject +
// SA2B 65536-entry njSin/njCos LUT for exact OBB & plane-gate inverse rotation).
HLE(sa2bCameraTriggerScan) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u32 listIdx = c.r[3];
    const u32 playerIdx = c.r[4];
    const u32 camBase = 0x801FF424u + playerIdx * 0x24D8u;
    const u32 curCam = rd32(camBase + 0x254u);
    const u32 curCamObjAddr = camBase + curCam * 0x114u + 0x268u;
    u32 curCamObj = rd32(curCamObjAddr);

    const u32 listHdr = 0x80175368u + (listIdx << 2);
    const u32 basePtr = rd32(listHdr);
    u32 end = rd32(listHdr + 4u);
    if (basePtr >= end) return;
    const u32 playerTwSlot = 0x801E7768u + (playerIdx << 2);
    u32 playerTw = rd32(playerTwSlot);
    const u8* pPos = hostp(playerTw + 0x14u);
    float px = loadF32(pPos + 0u), py = loadF32(pPos + 4u), pz = loadF32(pPos + 8u);

    const u8* const scTbl = hostp(0x802D7758u);
    auto lutSinCos = [scTbl](s32 ang, float& s, float& cs) {
        const u8* q = scTbl + ((u32(ang) << 3) & 0x7FFF8u);
        s = loadF32(q + 0u);
        cs = loadF32(q + 4u);
    };

    bool prevLoaded = false;
    float ppx = 0.f, ppy = 0.f, ppz = 0.f;
    auto loadPrevPos = [&]() {
        if (!prevLoaded) {
            const u32 ringIdx = (u32(rd8_m(m, r13 + 0xFFFF86F0u + playerIdx)) - 1u) & 0xFFu;
            const u32 ringBase = rd32_mem(m, r13 + 0xFFFF86F8u);
            const u8* pp = hostp(ringBase + (((playerIdx << 8) + ringIdx) * 12u));
            ppx = loadF32(pp + 0u);
            ppy = loadF32(pp + 4u);
            ppz = loadF32(pp + 8u);
            prevLoaded = true;
        }
    };

    static GuestFn s_fn38008 = nullptr, s_fnC4EF4 = nullptr;
    static GuestFn s_fnC39E8 = nullptr, s_fnC3740 = nullptr, s_fnC382C = nullptr;
    if (!s_fnC4EF4) [[unlikely]] {
        s_fn38008 = dispatchLookup(0x80038008u);
        s_fnC4EF4 = dispatchLookup(0x800C4EF4u);
        s_fnC39E8 = dispatchLookup(0x800C39E8u);
        s_fnC3740 = dispatchLookup(0x800C3740u);
        s_fnC382C = dispatchLookup(0x800C382Cu);
    }

    auto testOne = [&](u32 ptr) -> bool {
        const u8* const tp = hostp(ptr);
        const s32 mode = s32(loadBe32(tp + 0x0u));
        if (mode == 0 || mode == 0x11 || mode == 0x1B) return false;
        if (ptr == curCamObj) return false;

        const s32 shape = s32(loadBe32(tp + 0xCu));
        bool hit = false;
        if (shape == 1) {
            const float dx = px - loadF32(tp + 0x10u);
            const float dy = py - loadF32(tp + 0x14u);
            const float dz = pz - loadF32(tp + 0x18u);
            const float d2 = dx * dx + dy * dy + dz * dz;
            hit = (d2 < loadF32(tp + 0x30u));
        } else if (shape == 2) {
            const float cx = loadF32(tp + 0x10u);
            const float cy = loadF32(tp + 0x14u);
            const float cz = loadF32(tp + 0x18u);
            const float dx = cx - px, dy = cy - py, dz = cz - pz;
            const float rx = loadF32(tp + 0x28u), ry = loadF32(tp + 0x2Cu);
            if (dx * dx + dy * dy + dz * dz > rx * rx + ry * ry) return false;

            loadPrevPos();
            const s32 ax = s32(loadBe32(tp + 0x1Cu));
            const s32 ay = s32(loadBe32(tp + 0x20u));
            const s32 az = s32(loadBe32(tp + 0x24u));
            float curX = px - cx, curY = py - cy, curZ = pz - cz;
            float prvX = ppx - cx, prvY = ppy - cy, prvZ = ppz - cz;
            if (az & 0xFFFF) {
                float s, cs; lutSinCos(az, s, cs);
                float nx = cs * curX + s * curY, ny = -s * curX + cs * curY; curX = nx; curY = ny;
                nx = cs * prvX + s * prvY; ny = -s * prvX + cs * prvY; prvX = nx; prvY = ny;
            }
            if (ax & 0xFFFF) {
                float s, cs; lutSinCos(ax, s, cs);
                float ny = cs * curY + s * curZ, nz = -s * curY + cs * curZ; curY = ny; curZ = nz;
                ny = cs * prvY + s * prvZ; nz = -s * prvY + cs * prvZ; prvY = ny; prvZ = nz;
            }
            if (ay & 0xFFFF) {
                float s, cs; lutSinCos(ay, s, cs);
                curZ = s * curX + cs * curZ;
                prvZ = s * prvX + cs * prvZ;
            }
            if ((prvZ < -1e-2f && curZ < -1e-2f) || (prvZ > 1e-2f && curZ > 1e-2f)) return false;

            const u32 sp = c.r[1] - 0x40u;
            c.r[1] = sp;
            wr32(sp + 0x28u, ptr + 0x10u);
            wr32(sp + 0x2Cu, ptr + 0x28u);
            wr32(sp + 0x30u, ptr + 0x1Cu);
            wr32(sp + 0x34u, playerTw + 0x14u);
            c.r[3] = playerIdx; c.r[4] = 1u; c.r[5] = sp + 0x1Cu; c.r[6] = 0u;
            callDirectKeepProf(s_fn38008, c);
            wr32(sp + 0x38u, sp + 0x1Cu);
            c.r[3] = sp + 0x28u;
            callDirectKeepProf(s_fnC4EF4, c);
            c.r[1] = sp + 0x40u;
            hit = (s32(c.r[3]) != 0);
        } else if (shape == 3) {
            const float cx = loadF32(tp + 0x10u);
            const float cy = loadF32(tp + 0x14u);
            const float cz = loadF32(tp + 0x18u);
            const float dx = cx - px, dy = cy - py, dz = cz - pz;
            const float bx = loadF32(tp + 0x28u), by = loadF32(tp + 0x2Cu), bz = loadF32(tp + 0x30u);
            if (dx * dx + dy * dy + dz * dz > bx * bx + by * by + bz * bz) return false;

            const s32 ax = s32(loadBe32(tp + 0x1Cu));
            const s32 ay = s32(loadBe32(tp + 0x20u));
            const s32 az = s32(loadBe32(tp + 0x24u));
            float lx = px - cx, ly = py - cy, lz = pz - cz;
            if (az & 0xFFFF) {
                float s, cs; lutSinCos(az, s, cs);
                const float nx = cs * lx + s * ly, ny = -s * lx + cs * ly;
                lx = nx; ly = ny;
            }
            if (ax & 0xFFFF) {
                float s, cs; lutSinCos(ax, s, cs);
                const float ny = cs * ly + s * lz, nz = -s * ly + cs * lz;
                ly = ny; lz = nz;
            }
            if (ay & 0xFFFF) {
                float s, cs; lutSinCos(ay, s, cs);
                const float nx = cs * lx - s * lz, nz = s * lx + cs * lz;
                lx = nx; lz = nz;
            }
            hit = (lx <= bx && lx >= -bx && ly <= by && ly >= -by && lz <= bz && lz >= -bz);
        } else {
            return false;
        }

        if (hit) [[unlikely]] {
            const u32 prio = loadBe32(tp + 0x8u);
            const u32 param4 = loadBe32(tp + 0x4u);
            c.r[3] = playerIdx; c.r[4] = prio; c.r[5] = u32(mode); c.r[6] = u32(shape);
            callDirectKeepProf(s_fnC39E8, c);
            c.r[3] = playerIdx; c.r[4] = prio; c.r[5] = ptr;
            callDirectKeepProf(s_fnC3740, c);
            c.r[3] = playerIdx; c.r[4] = prio; c.r[5] = param4;
            callDirectKeepProf(s_fnC382C, c);
            curCamObj = rd32(curCamObjAddr);
            end = rd32(listHdr + 4u);
            playerTw = rd32(playerTwSlot);
            pPos = hostp(playerTw + 0x14u);
            px = loadF32(pPos + 0u); py = loadF32(pPos + 4u); pz = loadF32(pPos + 8u);
            prevLoaded = false;
            return true;
        }
        return false;
    };

    // Wave 30: fix ceiling count ((end - base + 0x97) / 0x98, matching f_800C13D0; 0x10000 % 0x98 == 24!),
    // compact active-only triggers into L1D NEON SoA4, skip curCamObj + test only matching lanes,
    // and run a rolling 1/4th slot verification to catch any dynamic stage trigger edits.
    static constexpr u32 kCamCacheMax = 1024u;
    struct CamTrigCache {
        u32 base = 0u, end = 0u, count = 0u, activeCount = 0u;
        u32 objList = 0u, auditPhase = 0u;
        bool valid = false;
        alignas(16) float cx[kCamCacheMax];
        alignas(16) float cy[kCamCacheMax];
        alignas(16) float cz[kCamCacheMax];
        alignas(16) float r2[kCamCacheMax];
        u32 origPtr[kCamCacheMax];
        u32 rawMode[kCamCacheMax];
        u32 rawCxBits[kCamCacheMax];
        u16 slotToAct[kCamCacheMax];
    };
    static CamTrigCache s_camCache[4];

    const u32 count = (end - basePtr + 0x97u) / 0x98u;
    if (listIdx < 4u && count > 0u && count <= kCamCacheMax) [[likely]] {
        const SceUInt64 camT0 = sceKernelGetProcessTimeWide();
        CamTrigCache& cc = s_camCache[listIdx];
        const u32 objListPtr0 = rd32_mem(m, r13 + 0xFFFF876Cu);
        const u32 curObjList = objListPtr0 ? rd32_m(m, objListPtr0 + 0x4u) : 0u;
        bool needRebuild = (!cc.valid || cc.base != basePtr || cc.end != end || cc.objList != curObjList);
        if (!needRebuild) {
            const u32 aBeg = (cc.auditPhase * count) >> 2;
            const u32 aEnd = ((cc.auditPhase + 1u) * count) >> 2;
            cc.auditPhase = (cc.auditPhase + 1u) & 3u;
            const u8* tp = hostp(basePtr + aBeg * 0x98u);
            for (u32 i = aBeg; i < aEnd; i++, tp += 0x98u) {
                const u32 md = loadBe32(tp + 0x0u);
                if (md != cc.rawMode[i]) [[unlikely]] {
                    needRebuild = true;
                    break;
                }
                const u32 cxB = (md != 0u) ? loadBe32(tp + 0x10u) : 0u;
                if (cxB != cc.rawCxBits[i]) [[unlikely]] {
                    // Wave 36: update moving trigger position in-place in O(1) instead of rebuilding 1024 slots.
                    cc.rawCxBits[i] = cxB;
                    const u16 ai = cc.slotToAct[i];
                    if (ai != 0xFFFFu) {
                        cc.cx[ai] = loadF32(tp + 0x10u);
                        cc.cy[ai] = loadF32(tp + 0x14u);
                        cc.cz[ai] = loadF32(tp + 0x18u);
                    }
                }
            }
        }
        static u32 s_camCalls = 0u, s_camRebuilds = 0u;
        static u64 s_camUs = 0u, s_camTotAct = 0u, s_camTotHits = 0u;
        if (needRebuild) [[unlikely]] {
            s_camRebuilds++;
            cc.base = basePtr; cc.end = end; cc.count = count; cc.objList = curObjList;
            cc.auditPhase = 0u;
            u32 act = 0u;
            const u8* tp = hostp(basePtr);
            for (u32 i = 0u; i < count; i++, tp += 0x98u) {
                const u32 md = loadBe32(tp + 0x0u);
                cc.rawMode[i] = md;
                cc.rawCxBits[i] = (md != 0u) ? loadBe32(tp + 0x10u) : 0u;
                cc.slotToAct[i] = 0xFFFFu;
                if (md == 0u || md == 0x11u || md == 0x1Bu) continue;
                const s32 sh = s32(loadBe32(tp + 0xCu));
                float r2Val = -1.0f;
                if (sh == 1) {
                    r2Val = loadF32(tp + 0x30u);
                } else if (sh == 2) {
                    const float rx = loadF32(tp + 0x28u), ry = loadF32(tp + 0x2Cu);
                    r2Val = rx * rx + ry * ry;
                } else if (sh == 3) {
                    const float bx = loadF32(tp + 0x28u), by = loadF32(tp + 0x2Cu), bz = loadF32(tp + 0x30u);
                    r2Val = bx * bx + by * by + bz * bz;
                } else {
                    continue;
                }
                cc.slotToAct[i] = u16(act);
                cc.cx[act] = loadF32(tp + 0x10u);
                cc.cy[act] = loadF32(tp + 0x14u);
                cc.cz[act] = loadF32(tp + 0x18u);
                cc.r2[act] = r2Val;
                cc.origPtr[act] = basePtr + i * 0x98u;
                act++;
            }
            // Pad trailing lanes up to multiple of 4 with r2 = -1.f so NEON never matches them.
            const u32 padded = (act + 3u) & ~3u;
            for (u32 i = act; i < padded; i++) {
                cc.cx[i] = 0.f; cc.cy[i] = 0.f; cc.cz[i] = 0.f; cc.r2[i] = -1.0f; cc.origPtr[i] = 0u;
            }
            cc.activeCount = act;
            cc.valid = true;
        }
        float32x4_t vPx = vdupq_n_f32(px);
        float32x4_t vPy = vdupq_n_f32(py);
        float32x4_t vPz = vdupq_n_f32(pz);
        const u32 actN = cc.activeCount;
        u32 sphHits = 0u;
        for (u32 i = 0u; i < actN; i += 4u) {
            const float32x4_t dx = vsubq_f32(vPx, vld1q_f32(&cc.cx[i]));
            const float32x4_t dy = vsubq_f32(vPy, vld1q_f32(&cc.cy[i]));
            const float32x4_t dz = vsubq_f32(vPz, vld1q_f32(&cc.cz[i]));
            const float32x4_t d2 = vaddq_f32(vaddq_f32(vmulq_f32(dx, dx), vmulq_f32(dy, dy)), vmulq_f32(dz, dz));
            const uint32x4_t msk = vcleq_f32(d2, vld1q_f32(&cc.r2[i]));
            const uint32x2_t mOr = vorr_u32(vget_low_u32(msk), vget_high_u32(msk));
            if (vget_lane_u32(vpmax_u32(mOr, mOr), 0) != 0u) [[unlikely]] {
                u32 laneMsk[4];
                vst1q_u32(laneMsk, msk);
                for (u32 k = 0u; k < 4u; k++) {
                    if (laneMsk[k] == 0u) continue;
                    const u32 p = cc.origPtr[i + k];
                    if (p == curCamObj || p >= end) continue;
                    sphHits++;
                    if (testOne(p)) {
                        vPx = vdupq_n_f32(px);
                        vPy = vdupq_n_f32(py);
                        vPz = vdupq_n_f32(pz);
                    }
                }
            }
        }
        s_camUs += sceKernelGetProcessTimeWide() - camT0;
        s_camTotAct += actN;
        s_camTotHits += sphHits;
        if (++s_camCalls == 1200u) {
            log("[hle] camscan: %.1f us/call (avg act=%u sphHits=%u rebuilds=%u/1200)\n",
                double(s_camUs) / 1200.0, u32(s_camTotAct / 1200u), u32(s_camTotHits / 1200u), s_camRebuilds);
            s_camCalls = 0u; s_camRebuilds = 0u; s_camUs = 0u; s_camTotAct = 0u; s_camTotHits = 0u;
        }
        c.poll();
        return;
    }

    for (u32 ptr = basePtr, iter = 0u; ptr < end; ptr += 0x98u, iter++) {
        if ((iter & 63u) == 0u) [[unlikely]] c.poll();
        testOne(ptr);
    }
}

// Wave 31: 0x800C6020 (second camera scan over 0x80175368, filtering ONLY mode == 0x11 / 0x1B).
// Compacts active 0x11/0x1B volumes into an L1D NEON SoA4 cache and tests conservative bounding
// spheres against camPos (0x801FF3F0) and tgtPos (0x801FF414). Returns 0 immediately when none
// overlap; falls back verbatim to f_800C6020_orig on any conservative hit (100% bit-exact).
HLE(sa2bCameraColScan) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u32 listIdx = c.r[3];
    const u32 listHdr = 0x80175368u + (listIdx << 2);
    const u32 basePtr = rd32(listHdr);
    const u32 end = rd32(listHdr + 4u);
    if (basePtr >= end) {
        c.r[3] = 0u;
        return;
    }

    static constexpr u32 kCamColMax = 1024u;
    struct CamColCache {
        u32 base = 0u, end = 0u, count = 0u, activeCount = 0u;
        u32 objList = 0u, auditPhase = 0u;
        bool valid = false;
        alignas(16) float cx[kCamColMax];
        alignas(16) float cy[kCamColMax];
        alignas(16) float cz[kCamColMax];
        alignas(16) float r2[kCamColMax];
        u32 is1B[kCamColMax];  // ~0u if mode == 0x1B (also tests tgtPos), 0u if mode == 0x11
        u32 rawMode[kCamColMax];
        u32 rawCxBits[kCamColMax];
    };
    static CamColCache s_colCache[4];

    const u32 count = (end - basePtr + 0x97u) / 0x98u;
    if (listIdx < 4u && count > 0u && count <= kCamColMax) [[likely]] {
        CamColCache& cc = s_colCache[listIdx];
        const u32 objListPtr0 = rd32_mem(m, r13 + 0xFFFF876Cu);
        const u32 curObjList = objListPtr0 ? rd32_m(m, objListPtr0 + 0x4u) : 0u;
        bool needRebuild = (!cc.valid || cc.base != basePtr || cc.end != end || cc.objList != curObjList);
        if (!needRebuild) {
            const u32 aBeg = (cc.auditPhase * count) >> 2;
            const u32 aEnd = ((cc.auditPhase + 1u) * count) >> 2;
            cc.auditPhase = (cc.auditPhase + 1u) & 3u;
            const u8* tp = hostp(basePtr + aBeg * 0x98u);
            for (u32 i = aBeg; i < aEnd; i++, tp += 0x98u) {
                const u32 md = loadBe32(tp + 0x0u);
                const u32 cxB = (md == 0x11u || md == 0x1Bu) ? loadBe32(tp + 0x10u) : 0u;
                if (md != cc.rawMode[i] || cxB != cc.rawCxBits[i]) [[unlikely]] {
                    needRebuild = true;
                    break;
                }
            }
        }
        if (needRebuild) [[unlikely]] {
            cc.base = basePtr; cc.end = end; cc.count = count; cc.objList = curObjList;
            cc.auditPhase = 0u;
            u32 act = 0u;
            const u8* tp = hostp(basePtr);
            for (u32 i = 0u; i < count; i++, tp += 0x98u) {
                const u32 md = loadBe32(tp + 0x0u);
                cc.rawMode[i] = md;
                cc.rawCxBits[i] = (md == 0x11u || md == 0x1Bu) ? loadBe32(tp + 0x10u) : 0u;
                if (md != 0x11u && md != 0x1Bu) continue;
                const s32 sh = s32(loadBe32(tp + 0xCu));
                float r2Val = -1.0f;
                if (sh == 1) {
                    r2Val = loadF32(tp + 0x30u) + 1.0f;
                } else if (sh == 3) {
                    const float bx = loadF32(tp + 0x28u), by = loadF32(tp + 0x2Cu), bz = loadF32(tp + 0x30u);
                    r2Val = bx * bx + by * by + bz * bz + 1.0f;
                } else {
                    continue;
                }
                cc.cx[act] = loadF32(tp + 0x10u);
                cc.cy[act] = loadF32(tp + 0x14u);
                cc.cz[act] = loadF32(tp + 0x18u);
                cc.r2[act] = r2Val;
                cc.is1B[act] = (md == 0x1Bu) ? ~0u : 0u;
                act++;
            }
            const u32 padded = (act + 3u) & ~3u;
            for (u32 i = act; i < padded; i++) {
                cc.cx[i] = 0.f; cc.cy[i] = 0.f; cc.cz[i] = 0.f; cc.r2[i] = -1.0f; cc.is1B[i] = 0u;
            }
            cc.activeCount = act;
            cc.valid = true;
        }

        static u32 s_ccCalls = 0u, s_ccFallbacks = 0u;
        static u64 s_ccTotAct = 0u;
        s_ccTotAct += cc.activeCount;
        bool anyHit = false;
        const u32 actN = cc.activeCount;
        if (actN > 0u) {
            const u8* camP = hostp(0x801FF3F0u);
            const u8* tgtP = hostp(0x801FF414u);
            const float32x4_t vCx = vdupq_n_f32(loadF32(camP + 0u));
            const float32x4_t vCy = vdupq_n_f32(loadF32(camP + 4u));
            const float32x4_t vCz = vdupq_n_f32(loadF32(camP + 8u));
            const float32x4_t vTx = vdupq_n_f32(loadF32(tgtP + 0u));
            const float32x4_t vTy = vdupq_n_f32(loadF32(tgtP + 4u));
            const float32x4_t vTz = vdupq_n_f32(loadF32(tgtP + 8u));
            for (u32 i = 0u; i < actN; i += 4u) {
                const float32x4_t x = vld1q_f32(&cc.cx[i]);
                const float32x4_t y = vld1q_f32(&cc.cy[i]);
                const float32x4_t z = vld1q_f32(&cc.cz[i]);
                const float32x4_t vr2 = vld1q_f32(&cc.r2[i]);

                const float32x4_t dcx = vsubq_f32(vCx, x);
                const float32x4_t dcy = vsubq_f32(vCy, y);
                const float32x4_t dcz = vsubq_f32(vCz, z);
                const float32x4_t d2c = vaddq_f32(vaddq_f32(vmulq_f32(dcx, dcx), vmulq_f32(dcy, dcy)), vmulq_f32(dcz, dcz));
                uint32x4_t msk = vcleq_f32(d2c, vr2);

                const uint32x4_t v1B = vld1q_u32(&cc.is1B[i]);
                const uint32x2_t bOr = vorr_u32(vget_low_u32(v1B), vget_high_u32(v1B));
                if (vget_lane_u32(vpmax_u32(bOr, bOr), 0) != 0u) {
                    const float32x4_t dtx = vsubq_f32(vTx, x);
                    const float32x4_t dty = vsubq_f32(vTy, y);
                    const float32x4_t dtz = vsubq_f32(vTz, z);
                    const float32x4_t d2t = vaddq_f32(vaddq_f32(vmulq_f32(dtx, dtx), vmulq_f32(dty, dty)), vmulq_f32(dtz, dtz));
                    msk = vorrq_u32(msk, vandq_u32(v1B, vcleq_f32(d2t, vr2)));
                }
                const uint32x2_t mOr = vorr_u32(vget_low_u32(msk), vget_high_u32(msk));
                if (vget_lane_u32(vpmax_u32(mOr, mOr), 0) != 0u) [[unlikely]] {
                    anyHit = true;
                    break;
                }
            }
        }
        if (++s_ccCalls == 1200u) {
            log("[hle] camcol: avg act=%u fallbacks=%u/1200\n", u32(s_ccTotAct / 1200u), s_ccFallbacks);
            s_ccCalls = 0u; s_ccFallbacks = 0u; s_ccTotAct = 0u;
        }
        if (!anyHit) [[likely]] {
            c.r[3] = 0u;
            c.poll();
            return;
        }
        s_ccFallbacks++;
    }

    static const GuestFn s_orig = originalOf("sa2bCameraColScan");
    callOrigKeepProf(s_orig, c);
}

namespace {
inline void colPairHitNative(Ctx& c, u32 objA, u32 objB, u32 twA, u32 twB, u32 colA, u32 colB,
                             float d2, bool inSphere) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u8* const colAP = hostp(colA);
    const u8* const colBP = hostp(colB);

    // Inline f_8000F3E0(twA, twB, d2): register homing-attack / radar target within 100 units
    if (d2 < 10000.0f && loadBe16(colAP + 0u) == 0u && (loadBe16(colBP + 4u) & 0x40u) != 0u) [[unlikely]] {
        const u32 p0Tw = rd32_m(m, 0x801E7768u);
        u32 dst = 0u;
        bool writeIt = false;
        if (twA == p0Tw) {
            if (rd8_m(m, twB + 2u) == 0x11u) {
                const u32 cnt = rd16_mem(m, r13 + 0xFFFF84F8u);
                if (cnt < 0x100u) {
                    wr16_mem(m, r13 + 0xFFFF84F8u, cnt + 1u);
                    dst = 0x801DE600u + (cnt << 3) + 0x2D20u;
                    writeIt = true;
                }
            } else {
                const u32 cnt = rd16_mem(m, r13 + 0xFFFF84FAu);
                if (cnt < 0x290u) {
                    wr16_mem(m, r13 + 0xFFFF84FAu, cnt + 1u);
                    dst = 0x801DE600u + (cnt << 3) + 0x3528u;
                    writeIt = true;
                }
            }
        } else {
            const u32 p1Tw = rd32_m(m, 0x801E776Cu);
            if (twA != p1Tw) {
                dst = twA;
                writeIt = true;
            } else if (rd8_m(m, twB + 2u) == 0x11u) {
                const u32 cnt = rd16_mem(m, r13 + 0xFFFF84F4u);
                if (cnt < 0x100u) {
                    wr16_mem(m, r13 + 0xFFFF84F4u, cnt + 1u);
                    dst = 0x801DE600u + (cnt << 3) + 0x1090u;
                    writeIt = true;
                }
            } else {
                const u32 cnt = rd16_mem(m, r13 + 0xFFFF84F6u);
                if (cnt < 0x290u) {
                    wr16_mem(m, r13 + 0xFFFF84F6u, cnt + 1u);
                    dst = 0x801DE600u + (cnt << 3) + 0x1898u;
                    writeIt = true;
                }
            }
        }
        if (writeIt) {
            u8* dp = hostp(dst);
            storeBe32(dp + 0u, twB);
            storeF32(dp + 4u, d2);
            storeBe32(dp + 8u, 0u);
        }
    }

    if (!inSphere) return;

    // Wave 81: Direct narrow-phase dispatcher (replaces f_800075C0) with conservative float32
    // early-reject for the 8 hottest shape pairs (eliminating ~95%+ of PPC matrix/shape calls).
    static GuestFn s_fn75C0 = nullptr;
    static GuestFn s_fnA6C0 = nullptr, s_fnA054 = nullptr, s_fnDF50 = nullptr;
    static GuestFn s_fn987C = nullptr, s_fn90E8 = nullptr, s_fn88DC = nullptr;
    static GuestFn s_fnC964 = nullptr, s_fnD0C8 = nullptr;
    static bool s_colFnsInit = false;
    if (!s_colFnsInit) [[unlikely]] {
        s_fn75C0 = dispatchLookup(0x800075C0u);
        s_fnA6C0 = dispatchLookup(0x8000A6C0u);
        s_fnA054 = dispatchLookup(0x8000A054u);
        s_fnDF50 = dispatchLookup(0x8000DF50u);
        s_fn987C = dispatchLookup(0x8000987Cu);
        s_fn90E8 = dispatchLookup(0x800090E8u);
        s_fn88DC = dispatchLookup(0x800088DCu);
        s_fnC964 = dispatchLookup(0x8000C964u);
        s_fnD0C8 = dispatchLookup(0x8000D0C8u);
        s_colFnsInit = true;
    }

    const u8* const scTbl = hostp(0x802D7758u);
    const u32 gravDir = rd32_mem(m, r13 + 0xFFFF84F0u);
    const float k8044 = loadF32(hostp(c.r[2] + 0xFFFF8044u));
    const float k8098 = loadF32(hostp(c.r[2] + 0xFFFF8098u));

    static u64 s_w81ColRej = 0u, s_w81ColHit = 0u, s_w81ColNoop = 0u, s_w81ColFb = 0u;
    static u64 s_w81ColLastLog = 0u;

    auto dispatchPair = [&](u32 oA, u32 tA, u32 cA, u32 ea,
                            u32 oB, u32 tB, u32 cB, u32 eb) -> bool {
        (void)cB;
        const u8* const eAP = hostp(ea);
        const u8* const eBP = hostp(eb);
        const u8 formA = eAP[1];
        const u8 formB = eBP[1];
        const u8* const twAP = hostp(tA);
        const u8* const twBP = hostp(tB);

        auto invoke = [&](GuestFn fn, u32 p0, u32 p1, u32 p2, u32 p3) -> bool {
            s_w81ColHit++;
            c.r[3] = p0; c.r[4] = p1; c.r[5] = p2; c.r[6] = p3;
            callDirectKeepProf(fn, c);
            return true;
        };

        switch (formA) {
            case 0u:
                switch (formB) {
                    case 0u:
                        if (w81::rejectSphereSphere(scTbl, twAP, eAP, twBP, eBP)) { s_w81ColRej++; return false; }
                        return invoke(s_fnA6C0, oA, ea, oB, eb);
                    case 1u:
                        if (w81::rejectSphereUprightCyl(scTbl, twAP, eAP, twBP, eBP)) { s_w81ColRej++; return false; }
                        return invoke(s_fnA054, oA, ea, oB, eb);
                    case 2u:
                        if (w81::rejectSphereRotCyl(scTbl, twAP, eAP, twBP, eBP, true)) { s_w81ColRej++; return false; }
                        return invoke(s_fn987C, oA, ea, oB, eb);
                    case 3u:
                        if (w81::rejectSphereBoxY(scTbl, k8044, twAP, eAP, twBP, eBP)) { s_w81ColRej++; return false; }
                        return invoke(s_fn90E8, oA, ea, oB, eb);
                    case 6u:
                        if (w81::rejectSphereRotCyl(scTbl, twAP, eAP, twBP, eBP, true)) { s_w81ColRej++; return false; }
                        return invoke(s_fn88DC, oA, ea, oB, eb);
                    default:
                        s_w81ColNoop++;
                        return false;
                }
            case 7u:
                switch (formB) {
                    case 0u:
                        if (w81::rejectSphereSphere(scTbl, twAP, eAP, twBP, eBP)) { s_w81ColRej++; return false; }
                        return invoke(s_fnA6C0, oA, ea, oB, eb);
                    case 1u:
                        if (eBP[2] & 1u) {
                            if (w81::rejectCylUprightCyl(scTbl, gravDir, k8044, twAP, eAP, twBP, eBP)) { s_w81ColRej++; return false; }
                            return invoke(s_fnDF50, oA, ea, oB, eb);
                        }
                        if (w81::rejectSphereUprightCyl(scTbl, twAP, eAP, twBP, eBP)) { s_w81ColRej++; return false; }
                        return invoke(s_fnA054, oA, ea, oB, eb);
                    case 2u:
                        if (w81::rejectCylRotCyl(scTbl, twAP, eAP, twBP, eBP)) { s_w81ColRej++; return false; }
                        return invoke(s_fnC964, oA, ea, oB, eb);
                    case 3u: {
                        const bool isPlayer = (rd16_m(m, cA) == 0u);
                        if (w81::rejectCylBoxY(scTbl, gravDir, k8044, k8098, isPlayer, twAP, eAP, twBP, eBP)) { s_w81ColRej++; return false; }
                        return invoke(s_fnD0C8, oA, ea, oB, eb);
                    }
                    case 6u:
                        if (w81::rejectSphereRotCyl(scTbl, twAP, eAP, twBP, eBP, true)) { s_w81ColRej++; return false; }
                        return invoke(s_fn88DC, oA, ea, oB, eb);
                    case 8u:
                        s_w81ColNoop++;
                        return false;
                    default:
                        if (formB > 9u) { s_w81ColNoop++; return false; }
                        s_w81ColFb++;
                        c.r[3] = oA; c.r[4] = ea; c.r[5] = oB; c.r[6] = eb;
                        callDirectKeepProf(s_fn75C0, c);
                        return true;
                }
            case 1u:
                if (formB == 0u) {
                    if (w81::rejectSphereUprightCyl(scTbl, twBP, eBP, twAP, eAP)) { s_w81ColRej++; return false; }
                    return invoke(s_fnA054, oB, eb, oA, ea);
                }
                if (formB == 1u || formB == 3u) {
                    s_w81ColFb++;
                    c.r[3] = oA; c.r[4] = ea; c.r[5] = oB; c.r[6] = eb;
                    callDirectKeepProf(s_fn75C0, c);
                    return true;
                }
                s_w81ColNoop++;
                return false;
            case 2u:
                if (formB == 0u) {
                    if (w81::rejectSphereRotCyl(scTbl, twBP, eBP, twAP, eAP, true)) { s_w81ColRej++; return false; }
                    return invoke(s_fn987C, oB, eb, oA, ea);
                }
                s_w81ColNoop++;
                return false;
            case 3u:
                if (formB == 0u) {
                    if (w81::rejectSphereBoxY(scTbl, k8044, twBP, eBP, twAP, eAP)) { s_w81ColRej++; return false; }
                    return invoke(s_fn90E8, oB, eb, oA, ea);
                }
                s_w81ColNoop++;
                return false;
            case 4u:
            case 5u:
            case 6u:
                s_w81ColNoop++;
                return false;
            case 8u:
                if (formB == 0u || formB == 7u) {
                    s_w81ColFb++;
                    c.r[3] = oA; c.r[4] = ea; c.r[5] = oB; c.r[6] = eb;
                    callDirectKeepProf(s_fn75C0, c);
                    return true;
                }
                s_w81ColNoop++;
                return false;
            default:
                s_w81ColNoop++;
                return false;
        }
    };

    // Hoist masks/arrays outside inner eB loop; reload only if a guest hit function actually runs.
    u32 curTwA = twA, curTwB = twB, curCA = colA, curCB = colB;
    u32 maskA = rd32_m(m, 0x8017BD74u + (rd16_m(m, curCA) << 2));
    u32 maskB = rd32_m(m, 0x8017BD74u + (rd16_m(m, curCB) << 2));
    const u32 cntA = loadBe16(colAP + 6u);
    const u32 arrA = loadBe32(colAP + 0xCu);
    const u32 endA = arrA + cntA * 0x30u;
    for (u32 eA = arrA; eA < endA; eA += 0x30u) {
        u32 fA = rd32_m(m, eA + 4u);
        if ((fA & 0x10u) != 0u || (fA & maskB) != 0u) continue;
        const u32 cntB = rd16_m(m, curCB + 6u);
        const u32 arrB = rd32_m(m, curCB + 0xCu);
        const u32 endB = arrB + cntB * 0x30u;
        for (u32 eB = arrB; eB < endB; eB += 0x30u) {
            const u32 fB = rd32_m(m, eB + 4u);
            if ((fB & 0x10u) != 0u || (fB & maskA) != 0u) continue;
            if (dispatchPair(objA, curTwA, curCA, eA, objB, curTwB, curCB, eB)) {
                curTwA = rd32_m(m, objA + 0x34u);
                curTwB = rd32_m(m, objB + 0x34u);
                curCA = rd32_m(m, curTwA + 0x2Cu);
                curCB = rd32_m(m, curTwB + 0x2Cu);
                maskA = rd32_m(m, 0x8017BD74u + (rd16_m(m, curCA) << 2));
                maskB = rd32_m(m, 0x8017BD74u + (rd16_m(m, curCB) << 2));
                fA = rd32_m(m, eA + 4u);
                if ((fA & 0x10u) != 0u || (fA & maskB) != 0u) break;
            }
        }
    }

    const u64 tot = s_w81ColRej + s_w81ColHit + s_w81ColNoop + s_w81ColFb;
    if ((tot & 0x7FFFu) == 0u && tot > 0u) [[unlikely]] {
        const u64 now = sceKernelGetProcessTimeWide();
        if (s_w81ColLastLog == 0u) {
            s_w81ColLastLog = now;
        } else if (now - s_w81ColLastLog >= 5000000u) {
            log("[hle] col-w81: rej=%llu hit=%llu noop=%llu fb=%llu (%.1f%% fast)\n",
                (unsigned long long)s_w81ColRej, (unsigned long long)s_w81ColHit,
                (unsigned long long)s_w81ColNoop, (unsigned long long)s_w81ColFb,
                100.0 * double(s_w81ColRej + s_w81ColNoop) / double(tot));
            s_w81ColRej = s_w81ColHit = s_w81ColNoop = s_w81ColFb = 0u;
            s_w81ColLastLog = now;
        }
    }
}
}  // namespace

// 0x80007458: Entity-to-entity collision pair check (0.8-2.5% of Core 1 across all stages).
// Inlines f_800D2470 (squared distance), f_8000F3E0 (homing target list), and mask-filtered collider pairs.
HLE(sa2bColPairCheck) {
    u8* const m = g_mem;
    const u32 objA = c.r[3];
    const u32 objB = c.r[4];
    const u32 twA = rd32_m(m, objA + 0x34u);
    const u32 twB = rd32_m(m, objB + 0x34u);
    const u32 colA = rd32_m(m, twA + 0x2Cu);
    const u32 colB = rd32_m(m, twB + 0x2Cu);

    const u8* const pA = hostp(twA + 0x14u);
    const u8* const pB = hostp(twB + 0x14u);
    const float dx = loadF32(pA + 0u) - loadF32(pB + 0u);
    const float dy = loadF32(pA + 4u) - loadF32(pB + 4u);
    const float dz = loadF32(pA + 8u) - loadF32(pB + 8u);
    const float d2 = dx * dx + dy * dy + dz * dz;

    const u8* const colAP = hostp(colA);
    const u8* const colBP = hostp(colB);
    const float rSum = loadF32(colAP + 8u) + loadF32(colBP + 8u);
    const bool inSphere = (d2 < rSum * rSum);
    if (!inSphere && !(d2 < 10000.0f && loadBe16(colAP + 0u) == 0u && (loadBe16(colBP + 4u) & 0x40u) != 0u)) {
        return;
    }
    colPairHitNative(c, objA, objB, twA, twB, colA, colB, d2, inSphere);
}

// 0x80115DF4: njCalcPoint (3x4 current matrix * 3D point, r3=src, r4=dst).
HLE(sa2bCalcPoint) {
    const u8* const s = hostp(c.r[3]);
    const float x = loadF32(s + 0u);
    const float y = loadF32(s + 4u);
    const float z = loadF32(s + 8u);
    const u8* const m = hostp(rd32(0x803AE0C4u));
    const float ox = (loadF32(m + 0u) * x + loadF32(m + 8u) * z) + (loadF32(m + 4u) * y + loadF32(m + 12u));
    const float oy = (loadF32(m + 16u) * x + loadF32(m + 24u) * z) + (loadF32(m + 20u) * y + loadF32(m + 28u));
    const float oz = (loadF32(m + 32u) * x + loadF32(m + 40u) * z) + (loadF32(m + 36u) * y + loadF32(m + 44u));
    u8* const d = hostp(c.r[4]);
    storeF32(d + 0u, ox);
    storeF32(d + 4u, oy);
    storeF32(d + 8u, oz);
}

// 0x8011C03C: sa2bSetTexture (init + load GXTexObj from current texture list).
HLE(sa2bSetTexture) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u32 texIdx = c.r[3];
    const u32 wrapS = c.r[4];
    const u32 wrapT = c.r[5];
    const u32 mapSlot = c.r[6];

    const u32 ctx = rd32_mem(m, r13 + 0xFFFF8DD8u);
    const u32 list = rd32_m(m, rd32_m(m, ctx + 0x20u));
    const u32 ent = rd32_m(m, list + texIdx * 0xCu + 8u);
    const u32 hdr = rd32_m(m, ent + 0xCu) + 4u;
    wr32_mem(m, r13 + 0xFFFF8E8Cu, hdr);

    const u8* const hp = hostp(hdr);
    const u32 flags = loadBe32(hp + 0x18u);
    const u32 mip = (flags & 0x80000000u) ? 1u : 0u;

    static GuestFn s_fnInitCI = nullptr, s_fnInit = nullptr, s_fnLoad = nullptr;
    if (!s_fnLoad) [[unlikely]] {
        s_fnInitCI = dispatchLookup(0x801035C0u);
        s_fnInit   = dispatchLookup(0x8010334Cu);
        s_fnLoad   = dispatchLookup(0x8010394Cu);
    }

    c.r[3] = 0x80357F90u;
    c.r[4] = loadBe32(hp + 0x1Cu);
    c.r[5] = loadBe32(hp + 0xCu) & 0xFFFFu;
    c.r[6] = loadBe32(hp + 0x10u) & 0xFFFFu;
    c.r[7] = loadBe32(hp + 0x0u);
    c.r[8] = wrapS;
    c.r[9] = wrapT;
    c.r[10] = mip;
    if (flags & 0x8000u) {
        const u32 sp = c.r[1] - 0x20u;
        c.r[1] = sp;
        wr32_mem(m, sp + 8u, rd32_m(m, ent + 8u));
        callDirectKeepProf(s_fnInitCI, c);
        c.r[1] = sp + 0x20u;
    } else {
        callDirectKeepProf(s_fnInit, c);
    }
    c.r[3] = 0x80357F90u;
    c.r[4] = rd32_m(m, 0x801D5220u + (mapSlot << 2));
    callDirectKeepProf(s_fnLoad, c);
}

// ============================================================================
// Wave 29: Maximum Gameplay Core 1 Push (3 New DOL HLEs)
// ============================================================================

// 0x80006B00: Full entity-to-entity collision broadphase (replaces f_80006B00 + f_8000723C +
// f_800070D0 + f_80006ED8 + f_80006DA0 + ~99% of sa2bColPairCheck calls).
// Extracts compact SoA (x, y, z, r) once per non-empty list and runs NEON 4-wide sphere rejection
// on every O(N^2) pair, invoking colPairHitNative only for the <1% overlapping/homing pairs.
HLE(sa2bColRunAll) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u32 base = 0x801DE600u;

    // 1. Reset hit/homing headers (exact match to f_80006B00 preamble)
    u8* const baseP = hostp(base);
    storeBe32(baseP + 0x1080u, 0u);
    storeBe32(baseP + 0x1084u, 0u);
    storeBe32(baseP + 0x1088u, 0xFFFFFFFFu);
    storeBe32(baseP + 0x108Cu, 0xFFFFFFFFu);
    wr16_mem(m, r13 + 0xFFFF84FAu, 0u);
    wr16_mem(m, r13 + 0xFFFF84F8u, 0u);
    wr16_mem(m, r13 + 0xFFFF84F6u, 0u);
    wr16_mem(m, r13 + 0xFFFF84F4u, 0u);
    storeBe32(baseP + 0x3528u, 0u);
    storeBe32(baseP + 0x2D20u, 0u);
    storeBe32(baseP + 0x1898u, 0u);
    storeBe32(baseP + 0x1090u, 0u);

    // 2. Push matrix stack inline (f_80116098)
    {
        const u32 curMtx = rd32_m(m, 0x803AE0C4u);
        const u32 nxtMtx = curMtx + 0x30u;
        std::memcpy(hostp(nxtMtx), hostp(curMtx), 0x30u);
        wr32_m(m, 0x803AE0C4u, nxtMtx);
    }

    // 3. Extract compact SoA for all 10 collision lists
    static constexpr u32 kListOffs[10] = {
        0x0000u, 0x0040u, 0x0240u, 0x0640u, 0x0840u,
        0x0A40u, 0x0C40u, 0x1040u, 0x49B0u, 0x4BB0u,
    };
    static constexpr u32 kCntOffs[10] = {
        0xFFFF84E0u, 0xFFFF84E2u, 0xFFFF84E4u, 0xFFFF84E6u, 0xFFFF84E8u,
        0xFFFF84EAu, 0xFFFF84ECu, 0xFFFF84EEu, 0xFFFF8500u, 0xFFFF8502u,
    };
    static constexpr u32 kColMax = 256u;
    struct ColListSoA {
        alignas(16) float x[kColMax];
        alignas(16) float y[kColMax];
        alignas(16) float z[kColMax];
        alignas(16) float r[kColMax];
        u32 obj[kColMax];
        u32 tw[kColMax];
        u32 col[kColMax];
        u16 id[kColMax];
        u16 flags[kColMax];
        u32 n;
        bool anyFlag40;
    };
    static ColListSoA s_lists[10];
    const PerfLoopTimer loopTimer(PERF_LOOP_COLLISIONS);

    bool overflow = false;
    for (u32 li = 0u; li < 10u; li++) {
        const u32 n = rd16_mem(m, r13 + kCntOffs[li]);
        if (n > kColMax) [[unlikely]] {
            overflow = true;
            break;
        }
        ColListSoA& L = s_lists[li];
        const u8* ptrs = baseP + kListOffs[li];
        L.n = n;
        bool f40 = false;
        for (u32 i = 0u; i < n; i++) {
            const u32 o = loadBe32(ptrs + (i << 2));
            const u32 tw = rd32_m(m, o + 0x34u);
            const u32 col = rd32_m(m, tw + 0x2Cu);
            const u8* const twP = hostp(tw + 0x14u);
            const u8* const colP = hostp(col);
            L.x[i] = loadF32(twP + 0u);
            L.y[i] = loadF32(twP + 4u);
            L.z[i] = loadF32(twP + 8u);
            L.r[i] = loadF32(colP + 8u);
            L.obj[i] = o;
            L.tw[i] = tw;
            L.col[i] = col;
            L.id[i] = loadBe16(colP + 0u);
            const u16 fl = loadBe16(colP + 4u);
            L.flags[i] = fl;
            if (fl & 0x40u) f40 = true;
        }
        L.anyFlag40 = f40;
    }

    if (overflow) [[unlikely]] {
        // Pop matrix stack before falling back to original (which pushes again)
        const u32 curMtx = rd32_mem(m, r13 + 0xFFFF8E04u) - 0x30u;
        if (curMtx >= rd32_mem(m, r13 + 0xFFFF8E00u)) wr32_mem(m, r13 + 0xFFFF8E04u, curMtx);
        static const GuestFn s_orig = originalOf("sa2bColRunAll");
        callOrigKeepProf(s_orig, c);
        return;
    }

    const float32x4_t v10k = vdupq_n_f32(10000.0f);
    auto checkOne = [&](const ColListSoA& A, u32 i, const ColListSoA& B, u32 j) {
        const float dx = A.x[i] - B.x[j];
        const float dy = A.y[i] - B.y[j];
        const float dz = A.z[i] - B.z[j];
        const float d2 = dx * dx + dy * dy + dz * dz;
        const float rs = A.r[i] + B.r[j];
        const bool inSph = (d2 < rs * rs);
        if (inSph || (d2 < 10000.0f && A.id[i] == 0u && (B.flags[j] & 0x40u) != 0u)) [[unlikely]] {
            colPairHitNative(c, A.obj[i], B.obj[j], A.tw[i], B.tw[j], A.col[i], B.col[j], d2, inSph);
        }
    };

    auto checkRange = [&](const ColListSoA& A, u32 i, const ColListSoA& B, u32 jStart) {
        const u32 nB = B.n;
        if (jStart >= nB) return;
        const float32x4_t vAx = vdupq_n_f32(A.x[i]);
        const float32x4_t vAy = vdupq_n_f32(A.y[i]);
        const float32x4_t vAz = vdupq_n_f32(A.z[i]);
        const float32x4_t vAr = vdupq_n_f32(A.r[i]);
        const bool checkHom = (A.id[i] == 0u && B.anyFlag40);
        u32 j = jStart;
        for (; j + 4u <= nB; j += 4u) {
            const float32x4_t dx = vsubq_f32(vAx, vld1q_f32(&B.x[j]));
            const float32x4_t dy = vsubq_f32(vAy, vld1q_f32(&B.y[j]));
            const float32x4_t dz = vsubq_f32(vAz, vld1q_f32(&B.z[j]));
            const float32x4_t d2 = vaddq_f32(vaddq_f32(vmulq_f32(dx, dx), vmulq_f32(dy, dy)), vmulq_f32(dz, dz));
            const float32x4_t rs = vaddq_f32(vAr, vld1q_f32(&B.r[j]));
            uint32x4_t mask = vcltq_f32(d2, vmulq_f32(rs, rs));
            if (checkHom) mask = vorrq_u32(mask, vcltq_f32(d2, v10k));
            const uint32x2_t mOr = vorr_u32(vget_low_u32(mask), vget_high_u32(mask));
            if (vget_lane_u32(vpmax_u32(mOr, mOr), 0) != 0u) [[unlikely]] {
                if (vgetq_lane_u32(mask, 0)) checkOne(A, i, B, j + 0u);
                if (vgetq_lane_u32(mask, 1)) checkOne(A, i, B, j + 1u);
                if (vgetq_lane_u32(mask, 2)) checkOne(A, i, B, j + 2u);
                if (vgetq_lane_u32(mask, 3)) checkOne(A, i, B, j + 3u);
            }
        }
        for (; j < nB; j++) checkOne(A, i, B, j);
    };

    auto checkSelf = [&](u32 li) {
        const ColListSoA& A = s_lists[li];
        if (A.n < 2u) return;
        for (u32 i = 0u; i + 1u < A.n; i++) {
            if ((i & 15u) == 0u) [[unlikely]] c.poll();
            checkRange(A, i, A, i + 1u);
        }
    };

    auto checkPair = [&](u32 liA, u32 liB) {
        const ColListSoA& A = s_lists[liA];
        const ColListSoA& B = s_lists[liB];
        if (A.n == 0u || B.n == 0u) return;
        for (u32 i = 0u; i < A.n; i++) {
            if ((i & 15u) == 0u) [[unlikely]] c.poll();
            checkRange(A, i, B, 0u);
        }
    };

    // Exact collision schedule: f_8000723C -> f_800070D0 -> f_80006ED8 -> f_80006DA0 -> f_80006B00
    // f_8000723C: L0 self, then for each a in L0: L9, L8, L2, L3, L4, L5, L6, L7
    checkSelf(0u);
    if (s_lists[0u].n != 0u) {
        for (u32 i = 0u; i < s_lists[0u].n; i++) {
            static constexpr u32 kTargets723C[8] = {9u, 8u, 2u, 3u, 4u, 5u, 6u, 7u};
            for (u32 t : kTargets723C) checkRange(s_lists[0u], i, s_lists[t], 0u);
        }
    }
    // f_800070D0: for each a in L1: L0, L9, L8, L2, L3, L7
    if (s_lists[1u].n != 0u) {
        for (u32 i = 0u; i < s_lists[1u].n; i++) {
            if ((i & 15u) == 0u) [[unlikely]] c.poll();
            static constexpr u32 kTargets70D0[6] = {0u, 9u, 8u, 2u, 3u, 7u};
            for (u32 t : kTargets70D0) checkRange(s_lists[1u], i, s_lists[t], 0u);
        }
    }
    // f_80006ED8: L7 self, then for each a in L7: L9, L8, L2, L3, L4, L5
    checkSelf(7u);
    if (s_lists[7u].n != 0u) {
        for (u32 i = 0u; i < s_lists[7u].n; i++) {
            static constexpr u32 kTargets6ED8[6] = {9u, 8u, 2u, 3u, 4u, 5u};
            for (u32 t : kTargets6ED8) checkRange(s_lists[7u], i, s_lists[t], 0u);
        }
    }
    // f_80006DA0: L8 self, then for each a in L8: L2, L3
    checkSelf(8u);
    if (s_lists[8u].n != 0u) {
        for (u32 i = 0u; i < s_lists[8u].n; i++) {
            if ((i & 15u) == 0u) [[unlikely]] c.poll();
            checkRange(s_lists[8u], i, s_lists[2u], 0u);
            checkRange(s_lists[8u], i, s_lists[3u], 0u);
        }
    }
    // f_80006B00 tail: L2 vs L3, then L3 self
    checkPair(2u, 3u);
    checkSelf(3u);

    // 4. Pop matrix stack inline (f_801160E4)
    {
        const u32 curMtx = rd32_mem(m, r13 + 0xFFFF8E04u) - 0x30u;
        if (curMtx >= rd32_mem(m, r13 + 0xFFFF8E00u)) {
            wr32_mem(m, r13 + 0xFFFF8E04u, curMtx);
        }
    }

    // 5. Preserve previous L9/L8 counts and clear all 10 list counts
    const u32 prevN9 = rd16_mem(m, r13 + 0xFFFF8502u);
    const u32 prevN8 = rd16_mem(m, r13 + 0xFFFF8500u);
    wr16_mem(m, r13 + 0xFFFF84FEu, prevN9);
    wr16_mem(m, r13 + 0xFFFF84FCu, prevN8);
    for (u32 li = 0u; li < 10u; li++) {
        wr16_mem(m, r13 + kCntOffs[li], 0u);
    }
}

// 0x800CFE6C: 6-axis dynamic triangle raycast (sister of sa2bColRaycastList 0x800D05D0).
// Tests +/-Z (XY projection), +/-X (YZ projection), and +/-Y (XZ projection) against a linked
// list of dynamic collision triangles, rejecting ~99% via 220-unit squared-distance check.
HLE(sa2bColRaycast6Axis) {
    u8* const m = g_mem;
    const u32 info = c.r[3];
    const u32 key = c.r[4];
    const u32 r2 = c.r[2];

    u8* const infoP = hostp(info);
    storeBe32(infoP + 0x0Cu, 0u);
    storeBe32(infoP + 0x2Cu, 0u);
    storeBe32(infoP + 0x4Cu, 0u);
    storeBe32(infoP + 0x6Cu, 0u);
    storeBe32(infoP + 0x8Cu, 0u);
    storeBe32(infoP + 0xACu, 0u);

    const float px = loadF32(infoP + 0x0u);
    const float py = loadF32(infoP + 0x4u);
    const float pz = loadF32(infoP + 0x8u);
    const float kRange = loadF32(hostp(r2 + 0xFFFF9F70u));
    storeF32(infoP + 0x1Cu, kRange + px);
    storeF32(infoP + 0x3Cu, px - kRange);
    storeF32(infoP + 0x5Cu, kRange + py);
    storeF32(infoP + 0x7Cu, py - kRange);
    storeF32(infoP + 0x9Cu, kRange + pz);
    storeF32(infoP + 0xBCu, pz - kRange);

    u32 node = rd32_mem(m, c.r[13] + 0xFFFF88C8u);
    bool foundNode = false;
    while (node != 0u) {
        if (rd32_m(m, node + 0x8u) == key) {
            foundNode = true;
            break;
        }
        node = rd32_m(m, node + 0x0u);
    }
    if (!foundNode) {
        c.r[3] = 0u;
        return;
    }

    const u8* const np = hostp(node);
    u32 tri = loadBe32(np + 0x10u);
    const u32 nodeVal = loadBe32(np + 0xCu);
    const float kZero = loadF32(hostp(r2 + 0xFFFF9F50u));
    const float kOne = loadF32(hostp(r2 + 0xFFFF9F58u));
    const double kBams = rdf64_mem(m, r2 + 0xFFFF9F60u);
    const float kRadSq = loadF32(hostp(r2 + 0xFFFF9F98u));
    const float kEpsSq = loadF32(hostp(r2 + 0xFFFF9F54u));

    static GuestFn s_fnLen = nullptr, s_fnNorm = nullptr, s_fnAtan2 = nullptr, s_fnAsin = nullptr;
    if (!s_fnLen) [[unlikely]] {
        s_fnLen   = dispatchLookup(0x801151F4u);
        s_fnNorm  = dispatchLookup(0x80115D24u);
        s_fnAtan2 = dispatchLookup(0x80111168u);
        s_fnAsin  = dispatchLookup(0x80111058u);
    }

    u32 foundAny = 0u;
    auto recordHit = [&](u32 slotOff, float hitCoord, float nx, float ny, float nz) {
        c.r[1] -= 0x20u;
        const u32 vecAddr = c.r[1] + 0x8u;
        u8* const vp = hostp(vecAddr);
        storeF32(vp + 0u, nx);
        storeF32(vp + 4u, ny);
        storeF32(vp + 8u, nz);
        c.r[3] = vecAddr;
        callDirectKeepProf(s_fnLen, c);
        if (float(c.f[1]) == kZero) {
            storeF32(vp + 0u, kZero);
            storeF32(vp + 4u, kOne);
            storeF32(vp + 8u, kZero);
        } else {
            c.r[3] = vecAddr;
            callDirectKeepProf(s_fnNorm, c);
        }
        const float nnx = loadF32(vp + 0u);
        const float nny = loadF32(vp + 4u);
        const float nnz = loadF32(vp + 8u);
        c.r[1] += 0x20u;

        u8* const sp = infoP + slotOff;
        storeBe32(sp + 0x0u, 1u);
        foundAny = 1u;
        storeBe32(sp + 0x4u, nodeVal);
        storeF32(sp + 0x10u, hitCoord);
        storeF32(sp + 0x14u, nnx);
        storeF32(sp + 0x18u, nny);
        storeF32(sp + 0x1Cu, nnz);

        c.f[1] = double(nnx);
        c.f[2] = double(nny);
        callDirectKeepProf(s_fnAtan2, c);
        storeBe32(sp + 0xCu, 0u - Ctx::fctiw(kBams * c.f[1], true));
        c.f[1] = double(nnz);
        callDirectKeepProf(s_fnAsin, c);
        storeBe32(sp + 0x8u, Ctx::fctiw(kBams * c.f[1], true));
    };

    u32 pollCnt = 0u;
    while (tri != 0u) {
        if ((++pollCnt & 63u) == 0u) [[unlikely]] c.poll();
        const u8* const tp = hostp(tri);
        const u32 nextTri = loadBe32(tp + 0u);

        const float v0x = loadF32(tp + 0x18u);
        const float dx0 = px - v0x;
        float d2 = dx0 * dx0;
        if (d2 > kRadSq) { tri = nextTri; continue; }
        const float v0z = loadF32(tp + 0x20u);
        const float dz0 = pz - v0z;
        d2 = dz0 * dz0 + d2;
        if (d2 > kRadSq) { tri = nextTri; continue; }
        const float v0y = loadF32(tp + 0x1Cu);
        const float dy0 = py - v0y;
        d2 = dy0 * dy0 + d2;
        if (d2 > kRadSq) { tri = nextTri; continue; }

        const float v1x = loadF32(tp + 0x24u);
        const float v1y = loadF32(tp + 0x28u);
        const float v1z = loadF32(tp + 0x2Cu);
        const float v2x = loadF32(tp + 0x30u);
        const float v2y = loadF32(tp + 0x34u);
        const float v2z = loadF32(tp + 0x38u);

        // Pass 1: XY plane -> Z ray (+0x8C if < pz, +0xAC if >= pz)
        {
            const float e0x = v1x - v0x, e0y = v1y - v0y;
            const float e1x = v2x - v1x, e1y = v2y - v1y;
            const float c0 = e0x * (py - v0y) - e0y * (px - v0x);
            const float c1 = e1x * (py - v1y) - e1y * (px - v1x);
            if (!(c0 * c1 < kZero)) {
                const float e2x = v0x - v2x, e2y = v0y - v2y;
                const float c2 = e2x * (py - v2y) - e2y * (px - v2x);
                if (!(c1 * c2 < kZero) && !(c2 * c0 < kZero)) {
                    const float e0z = v1z - v0z, e2z = v0z - v2z;
                    const float nz = float(double(e2x) * double(e0y) - double(float(e2y * e0x)));
                    if (!(nz * nz < kEpsSq)) {
                        const float ny = float(double(e2z) * double(e0x) - double(float(e2x * e0z)));
                        const float nx = float(double(e2y) * double(e0z) - double(float(e2z * e0y)));
                        const float d0 = float(double(nx) * double(v0x) + double(float(ny * v0y)));
                        const float dPlane = float(-(double(nz) * double(v0z) + double(d0)));
                        const float pDot = float(double(nx) * double(px) + double(float(ny * py)));
                        const float zHit = -float(dPlane + pDot) / nz;
                        u32 slotOff = 0u;
                        if (zHit < pz) {
                            if (loadBe32(infoP + 0x8Cu) == 0u || zHit > loadF32(infoP + 0x9Cu)) slotOff = 0x8Cu;
                        } else {
                            if (loadBe32(infoP + 0xACu) == 0u || zHit < loadF32(infoP + 0xBCu)) slotOff = 0xACu;
                        }
                        if (slotOff != 0u) recordHit(slotOff, zHit, nx, ny, nz);
                    }
                }
            }
        }

        // Pass 2: YZ plane -> X ray (+0x0C if < px, +0x2C if >= px)
        {
            const float e0z = v1z - v0z, e0y = v1y - v0y;
            const float e1z = v2z - v1z, e1y = v2y - v1y;
            const float c0 = e0y * (pz - v0z) - e0z * (py - v0y);
            const float c1 = e1y * (pz - v1z) - e1z * (py - v1y);
            if (!(c0 * c1 < kZero)) {
                const float e2z = v0z - v2z, e2y = v0y - v2y;
                const float c2 = e2y * (pz - v2z) - e2z * (py - v2y);
                if (!(c1 * c2 < kZero) && !(c2 * c0 < kZero)) {
                    const float e0x = v1x - v0x, e2x = v0x - v2x;
                    const float nx = float(double(e2y) * double(e0z) - double(float(e2z * e0y)));
                    if (!(nx * nx < kEpsSq)) {
                        const float nz = float(double(e2x) * double(e0y) - double(float(e2y * e0x)));
                        const float ny = float(double(e2z) * double(e0x) - double(float(e2x * e0z)));
                        const float d0 = float(double(nx) * double(v0x) + double(float(ny * v0y)));
                        const float dPlane = float(-(double(nz) * double(v0z) + double(d0)));
                        const float pDot = float(double(ny) * double(py) + double(float(nz * pz)));
                        const float xHit = -float(dPlane + pDot) / nx;
                        u32 slotOff = 0u;
                        if (xHit < px) {
                            if (loadBe32(infoP + 0x0Cu) == 0u || xHit > loadF32(infoP + 0x1Cu)) slotOff = 0x0Cu;
                        } else {
                            if (loadBe32(infoP + 0x2Cu) == 0u || xHit < loadF32(infoP + 0x3Cu)) slotOff = 0x2Cu;
                        }
                        if (slotOff != 0u) recordHit(slotOff, xHit, nx, ny, nz);
                    }
                }
            }
        }

        // Pass 3: XZ plane -> Y ray (+0x4C if < py, +0x6C if >= py)
        {
            const float e0x = v1x - v0x, e0z = v1z - v0z;
            const float e1x = v2x - v1x, e1z = v2z - v1z;
            const float c0 = e0z * (px - v0x) - e0x * (pz - v0z);
            const float c1 = e1z * (px - v1x) - e1x * (pz - v1z);
            if (!(c0 * c1 < kZero)) {
                const float e2x = v0x - v2x, e2z = v0z - v2z;
                const float c2 = e2z * (px - v2x) - e2x * (pz - v2z);
                if (!(c1 * c2 < kZero) && !(c2 * c0 < kZero)) {
                    const float e0y = v1y - v0y, e2y = v0y - v2y;
                    const float ny = float(double(e2z) * double(e0x) - double(float(e2x * e0z)));
                    if (!(ny * ny < kEpsSq)) {
                        const float nx = float(double(e2y) * double(e0z) - double(float(e2z * e0y)));
                        const float nz = float(double(e2x) * double(e0y) - double(float(e2y * e0x)));
                        const float d0 = float(double(nx) * double(v0x) + double(float(ny * v0y)));
                        const float dPlane = float(-(double(nz) * double(v0z) + double(d0)));
                        const float pDot = float(double(nz) * double(pz) + double(float(nx * px)));
                        const float yHit = -float(dPlane + pDot) / ny;
                        u32 slotOff = 0u;
                        if (yHit < py) {
                            if (loadBe32(infoP + 0x4Cu) == 0u || yHit > loadF32(infoP + 0x5Cu)) slotOff = 0x4Cu;
                        } else {
                            if (loadBe32(infoP + 0x6Cu) == 0u || yHit < loadF32(infoP + 0x7Cu)) slotOff = 0x6Cu;
                        }
                        if (slotOff != 0u) recordHit(slotOff, yHit, nx, ny, nz);
                    }
                }
            }
        }

        tri = nextTri;
    }
    c.r[3] = foundAny;
}

// 0x80028D94: Character quill/spine/ear/wing/dreadlock procedural vertex jiggle.
// Native float32 fast paths for Sonic/Shadow (18, 19), Rouge (13, 14, 17), and Knuckles/common (0, 1, 2, 3, 16),
// with exact fallback to originalOf("sa2bCharJiggle") for all other types.
HLE(sa2bCharJiggle) {
    u8* const m = g_mem;
    const u32 arg = c.r[3];
    const s32 type = s32(s8(rd8_m(m, arg + 0u)));
    if (type != 18 && type != 19 && type != 17 && type != 16 &&
        type != 13 && type != 14 && type != 0 && type != 1 && type != 2 && type != 3) [[unlikely]] {
        static u32 s_jiggleSeenMask = 0u;
        if (type >= 0 && type < 32 && !(s_jiggleSeenMask & (1u << u32(type)))) {
            s_jiggleSeenMask |= (1u << u32(type));
            log("[hle] jiggle-fallback: type=%d count=%d\n", type, s32(s16(rd16_m(m, arg + 2u))));
        }
        static const GuestFn s_orig = originalOf("sa2bCharJiggle");
        callOrigKeepProf(s_orig, c);
        return;
    }

    const u32 r2 = c.r[2];
    const u32 r13 = c.r[13];
    const u8* const argP = hostp(arg);
    const u32 srcVList = rd32_m(m, rd32_m(m, loadBe32(argP + 0x14u) + 4u));
    const u32 dstVList = rd32_m(m, rd32_m(m, loadBe32(argP + 0x18u) + 4u));
    const u32 srcBase = srcVList + 8u;
    const u32 dstBase = dstVList + 8u;
    const s32 count = s32(s16(loadBe16(argP + 2u)));

    const u8* const scTbl = hostp(0x802D7758u);
    auto njSin = [scTbl](u32 ang) -> float { return loadF32(scTbl + ((ang << 3) & 0x7FFF8u)); };
    auto njCos = [scTbl](u32 ang) -> float { return loadF32(scTbl + ((ang << 3) & 0x7FFF8u) + 4u); };
    auto r2f = [r2](u32 off) -> float { return loadF32(hostp(r2 + off)); };
    auto gameRand = [m, r13]() -> s32 {
        const u32 s = rd32_mem(m, r13 + 0xFFFF83E0u) * 1103515245u + 12345u;
        wr32_mem(m, r13 + 0xFFFF83E0u, s);
        return s32((s >> 16) & 0x7FFFu);
    };

    // Wave 81: Native Knuckles & common jiggle types 0 (99 v), 1/3 (56 v), 2 (56 v), 16 (446 v).
    if (type == 0) {
        const s32 oldPhase = s32(loadBe32(argP + 0xCu));
        storeBe32(hostp(arg + 0xCu), u32(oldPhase) + loadBe32(argP + 0x10u));
        const float f27 = loadF32(argP + 4u);
        const float f28 = r2f(0xFFFF8724u) - f27;
        const float f23 = loadF32(hostp(rd32_m(m, loadBe32(argP + 0x18u) + 4u) + 0x14u));
        const float phaseF = float(oldPhase);
        const float stepF = float(s32(loadBe32(argP + 8u)));
        const u8* sp = hostp(srcBase);
        u8* dp = hostp(dstBase);
        for (s32 i = 0; i < count; i++, sp += 24u, dp += 24u) {
            const float vx = loadF32(sp + 0u), vy = loadF32(sp + 4u), vz = loadF32(sp + 8u);
            const float dy = vy - f23;
            const u32 ang = u32(s32(Ctx::fctiw(double(dy * stepF + phaseF), true)));
            const float s = f28 * njSin(ang) + f27;
            storeF32(dp + 0u, vx * s);
            storeF32(dp + 4u, dy * s + f23);
            storeF32(dp + 8u, vz * s);
        }
        return;
    }

    if (type == 1 || type == 3 || type == 2) {
        const s32 oldPhase = s32(loadBe32(argP + 0xCu));
        const float f3 = r2f(0xFFFF875Cu) * float(gameRand()) + r2f(0xFFFF8758u);
        const float f2 = float(s32(loadBe32(argP + 0x10u))) * f3;
        const u32 newPhase = u32(s32(Ctx::fctiw(double(r2f(0xFFFF8754u) * f2 + float(oldPhase)), true)));
        storeBe32(hostp(arg + 0xCu), newPhase);
        const float f26 = loadF32(argP + 4u);
        const float f27 = r2f(0xFFFF8724u) - f26;
        const float phaseF = float(oldPhase);
        const float stepF = float(s32(loadBe32(argP + 8u)));
        const u8* sp = hostp(srcBase);
        u8* dp = hostp(dstBase);
        if (type == 2) {
            const float kY = r2f(0xFFFF8760u);
            const float kX = r2f(0xFFFF86F0u);
            for (s32 i = 0; i < count; i++, sp += 24u, dp += 24u) {
                const float vx = loadF32(sp + 0u), vy = loadF32(sp + 4u), vz = loadF32(sp + 8u);
                const u32 ang = u32(s32(Ctx::fctiw(double(vy * stepF + phaseF), true)));
                const float sn = njSin(ang);
                const float s = f27 * sn + f26;
                storeF32(dp + 0u, vx * s);
                if (vy < kY) {
                    storeF32(dp + 4u, vy);
                    storeF32(dp + 8u, (vx > kX) ? (vz + sn) : (vz - sn));
                } else {
                    storeF32(dp + 4u, vy * s);
                    storeF32(dp + 8u, vz * s);
                }
            }
        } else {
            for (s32 i = 0; i < count; i++, sp += 24u, dp += 24u) {
                const float vx = loadF32(sp + 0u), vy = loadF32(sp + 4u), vz = loadF32(sp + 8u);
                const u32 ang = u32(s32(Ctx::fctiw(double(vy * stepF + phaseF), true)));
                const float s = f27 * njSin(ang) + f26;
                storeF32(dp + 0u, vx * s);
                storeF32(dp + 4u, vy * s);
                storeF32(dp + 8u, vz * s);
            }
        }
        return;
    }

    if (type == 16) {
        storeBe32(hostp(arg + 8u), 0x78u);
        const u32 src1CBase = rd32_m(m, rd32_m(m, loadBe32(argP + 0x1Cu) + 4u)) + 8u;
        const float rndF = r2f(0xFFFF875Cu) * float(gameRand());
        const float kD8 = r2f(0xFFFF87D8u);
        const s32 oldP = s32(loadBe32(argP + 0xCu));
        const u32 phase = u32(s32(Ctx::fctiw(double(float(oldP) + (kD8 * rndF + kD8)), true)));
        storeBe32(hostp(arg + 0xCu), phase);

        const float k40 = r2f(0xFFFF8740u);
        const double kBams = rdf64_mem(m, r2 + 0xFFFF87B0u);
        auto waveSC = [&](u32 p, float& outS, float& outC) {
            const u32 a = u32(s32(Ctx::fctiw(kBams * double(std::atan(njSin(p) * k40)), true)));
            outS = njSin(a);
            outC = std::fabs(njCos(a));
        };
        float s0, c0, s1, c1, s2, c2, s3, c3;
        waveSC(phase, s0, c0);
        waveSC(phase + 0xFFFFF000u, s1, c1);
        waveSC(phase + 0xFFFFE000u, s2, c2);
        waveSC(phase + 0xFFFFD000u, s3, c3);
        if (count <= 0) return;

        const float kBC = r2f(0xFFFF87BCu), k9C = r2f(0xFFFF879Cu), kDC = r2f(0xFFFF87DCu);
        const float k38 = r2f(0xFFFF8738u), kD4 = r2f(0xFFFF87D4u);
        const float k68 = r2f(0xFFFF8768u), k88 = r2f(0xFFFF8788u);
        const float kCC = r2f(0xFFFF87CCu), k8C = r2f(0xFFFF878Cu);
        const float kAC = r2f(0xFFFF87ACu), kA8 = r2f(0xFFFF87A8u);
        const float kE0 = r2f(0xFFFF87E0u), kD0 = r2f(0xFFFF87D0u);
        const float kF0 = r2f(0xFFFF86F0u), k58 = r2f(0xFFFF8758u);
        const float kC0 = r2f(0xFFFF87C0u), k98 = r2f(0xFFFF8798u);
        const float k0C = r2f(0xFFFF870Cu), k48 = r2f(0xFFFF8748u);

        const float ox2 = k9C * s2, oy2 = k9C * c2;
        const float ox1 = kBC * s1, oy1 = kBC * c1;
        const float ox0 = kDC * s0, oy0 = kDC * c0;
        const float bx2 = k40 * s2, by2 = k40 * c2;
        const float bx1 = kD4 * s1, by1 = kD4 * c1;
        const float bx0 = k38 * s0, by0 = k38 * c0;

        const u8* sp = hostp(src1CBase);
        u8* dp = hostp(dstBase);
        for (s32 i = 0; i < count; i++, sp += 24u, dp += 24u) {
            if ((u32(i) & 127u) == 0u) [[unlikely]] c.poll();
            const float vx = loadF32(sp + 0u), vy = loadF32(sp + 4u), vz = loadF32(sp + 8u);
            if (vy < k68 && vy > k88 && vx < kCC && vx > k8C && (vz < kAC || vz > kA8)) {
                float nx, ny;
                if (vy > kF0) {
                    nx = (((-(vy * s3 - vx)) - ox2) - ox1) - ox0;
                    ny = float(double(oy0 + (oy1 + (vy * c3 + oy2))) - double(k38));
                } else if (vy > k98) {
                    const float t = vy - k98;
                    nx = ((-(t * s2 - vx)) - ox1) - ox0;
                    ny = float(double(oy0 + (t * c2 + oy1)) - double(k38));
                } else if (vy > kC0) {
                    const float t = vy - kC0;
                    nx = (-(t * s1 - vx)) - ox0;
                    ny = (t * c1 + oy0) - k38;
                } else {
                    const float t = k38 + vy;
                    nx = -(t * s0 - vx);
                    ny = t * c0 - k38;
                }
                storeF32(dp + 0u, k0C * loadF32(dp + 0u) + k48 * nx);
                storeF32(dp + 4u, k0C * loadF32(dp + 4u) + k48 * ny);
                storeF32(dp + 8u, vz);
            } else if (vy < k68 && vy > kE0 && vx < kF0 && vx > kD0) {
                float nx, ny;
                if (vy > k58) {
                    const float t = vy - k58;
                    nx = (((-(t * s3 - vx)) - bx2) - bx1) - bx0;
                    ny = (by0 + (by1 + (t * c3 + by2))) - k38;
                } else if (vy > kD4) {
                    const float t = vy - kD4;
                    nx = ((-(t * s2 - vx)) - bx1) - bx0;
                    ny = (by0 + (t * c2 + by1)) - k38;
                } else if (vy > kF0) {
                    nx = (-(vy * s1 - vx)) - bx0;
                    ny = (vy * c1 + by0) - k38;
                } else {
                    const float t = k38 + vy;
                    nx = -(t * s0 - vx);
                    ny = t * c0 - k38;
                }
                storeF32(dp + 0u, k0C * loadF32(dp + 0u) + k48 * nx);
                storeF32(dp + 4u, k0C * loadF32(dp + 4u) + k48 * ny);
                storeF32(dp + 8u, vz);
            } else {
                storeF32(dp + 0u, vx);
                storeF32(dp + 4u, vy);
                storeF32(dp + 8u, vz);
            }
        }
        return;
    }

    // Wave 38: Native Rouge types 13 (136 verts), 14 (40 verts), and 17 (478 verts).
    if (type == 13 || type == 14) {
        const u32 oldPhase = loadBe32(argP + 0xCu);
        storeBe32(hostp(arg + 0xCu), oldPhase + rd32_mem(m, r13 + 0xFFFF8100u));
        const float rawAmp = loadF32(argP + 4u);
        const float thresh = loadF32(hostp(r13 + 0xFFFF8104u));
        const float decay = loadF32(hostp(r13 + (std::fabs(rawAmp) > thresh ? 0xFFFF8108u : 0xFFFF810Cu)));
        float newAmp = rawAmp * decay;
        if (std::fabs(newAmp) < loadF32(hostp(r13 + 0xFFFF8110u))) newAmp = r2f(0xFFFF86F0u);
        storeF32(hostp(arg + 4u), newAmp);

        float amp = rawAmp;
        const float clampV = loadF32(hostp(r13 + 0xFFFF8114u));
        if (amp > clampV) amp = clampV;
        else if (amp < -clampV) amp = -clampV;

        const float sVal = amp * njSin(oldPhase + loadBe32(argP + 8u));
        const u8* sp = hostp(srcBase);
        u8* dp = hostp(dstBase);
        u32 pAddr = srcVList;
        u32 stride = 24u;

        if (type == 13) {
            const float f31 = std::fabs(r2f(0xFFFF8748u) * sVal);
            const float f3  = std::fabs(r2f(0xFFFF876Cu) * sVal);
            const float f4  = r2f(0xFFFF8754u) * sVal;
            const float f5  = r2f(0xFFFF8740u) * sVal;
            const float k2  = r2f(0xFFFF876Cu), k25 = r2f(0xFFFF8768u), k24 = r2f(0xFFFF86F0u);
            const float k13 = r2f(0xFFFF8724u), k12 = r2f(0xFFFF8780u), k23 = r2f(0xFFFF8788u);
            const float k1  = r2f(0xFFFF877Cu), k27 = r2f(0xFFFF8710u), k0  = r2f(0xFFFF8770u);
            const float k30 = r2f(0xFFFF8774u), k29 = r2f(0xFFFF874Cu), k28 = r2f(0xFFFF8778u);
            const float k26 = r2f(0xFFFF8784u), k22 = r2f(0xFFFF878Cu);

            for (;;) {
                const u32 hdr = rd32_m(m, pAddr); pAddr += 4u;
                const u32 cmd = hdr & 0xFFu;
                if (cmd == 0xFFu) break;
                const u32 chunkSz = (hdr >> 16) & 0xFFFFu;
                const u32 vCount = (rd32_m(m, pAddr) >> 16) & 0xFFFFu; pAddr += 4u;
                if (cmd == 0x29u) stride = 24u;
                else if (cmd == 0x2Cu) stride = 28u;
                else if (cmd == 0x2Au) stride = 16u;
                for (u32 i = 0u; i < vCount; i++, sp += stride, dp += stride) {
                    float vx = loadF32(sp + 0u), vy = loadF32(sp + 4u), vz = loadF32(sp + 8u);
                    if (vy < k0 && vy > k30 && vx < k13 && vx > k29 && vz < k2 && vz > k28) {
                        // unchanged
                    } else if (vy < k1 && vy > k27 && vx < k13 && vx > k1 && vz < k0 && vz > k12) {
                        const float dx = std::fabs(f4 * vy);
                        const float dy = std::fabs(sVal * vy);
                        vz = vz * f31 + vz;
                        vx = vx + dx;
                        vy = k26 * dy + vy;
                    } else if (vy < k25 && vy > k24 && vx < k13 && vx > k12 && vz < k13 && vz > k23) {
                        const float dx = std::fabs(f5 * vy);
                        const float dy = std::fabs(sVal * vy);
                        vz = vz * f3 + vz;
                        vx = vx + dx;
                        vy = k22 * dy + vy;
                    }
                    storeF32(dp + 0u, vx); storeF32(dp + 4u, vy); storeF32(dp + 8u, vz);
                }
                pAddr += (chunkSz - 1u) * 4u;
                sp += 8u; dp += 8u;
            }
        } else {
            const float f0  = std::fabs(r2f(0xFFFF876Cu) * sVal);
            const float f1  = r2f(0xFFFF8740u) * sVal;
            const float k13 = r2f(0xFFFF8768u), k12 = r2f(0xFFFF8790u), k11 = r2f(0xFFFF8770u);
            const float k10 = r2f(0xFFFF8794u), k9  = r2f(0xFFFF8798u), k8  = r2f(0xFFFF879Cu);
            const float k31 = r2f(0xFFFF878Cu);

            for (;;) {
                const u32 hdr = rd32_m(m, pAddr); pAddr += 4u;
                const u32 cmd = hdr & 0xFFu;
                if (cmd == 0xFFu) break;
                const u32 chunkSz = (hdr >> 16) & 0xFFFFu;
                const u32 vCount = (rd32_m(m, pAddr) >> 16) & 0xFFFFu; pAddr += 4u;
                if (cmd == 0x29u) stride = 24u;
                else if (cmd == 0x2Cu) stride = 28u;
                else if (cmd == 0x2Au) stride = 16u;
                for (u32 i = 0u; i < vCount; i++, sp += stride, dp += stride) {
                    float vx = loadF32(sp + 0u), vy = loadF32(sp + 4u), vz = loadF32(sp + 8u);
                    if (vy < k13 && vy > k12 && vx < k11 && vx > k10 && vz < k9 && vz > k8) {
                        const float dx = std::fabs(f1 * vy);
                        const float dy = std::fabs(sVal * vy);
                        vz = vz * f0 + vz;
                        vx = vx + dx;
                        vy = k31 * dy + vy;
                    }
                    storeF32(dp + 0u, vx); storeF32(dp + 4u, vy); storeF32(dp + 8u, vz);
                }
                pAddr += (chunkSz - 1u) * 4u;
                sp += 8u; dp += 8u;
            }
        }
        return;
    }

    if (type == 17) {
        const u32 oldPhase = loadBe32(argP + 0xCu);
        storeBe32(hostp(arg + 0xCu), oldPhase + 0x800u);
        float amp = loadF32(argP + 4u);
        const float ampDecay = amp * r2f(0xFFFF87E4u);
        storeF32(hostp(arg + 4u), (std::fabs(ampDecay) < r2f(0xFFFF87A4u)) ? r2f(0xFFFF86F0u) : ampDecay);

        const float kMax = r2f(0xFFFF87C8u);
        const float kMin = r2f(0xFFFF87E8u);
        if (amp > kMax) amp = kMax;
        else if (amp < kMin) amp = kMin;

        const float atanIn = (amp * njSin(oldPhase)) / r2f(0xFFFF8798u);
        const double kBams = rdf64_mem(m, r2 + 0xFFFF87B0u);
        const s32 baseAng = s32(Ctx::fctiw(kBams * double(std::atan(atanIn)), true));
        const u32 a0 = u32(baseAng >> 2);
        const u32 a1 = u32(baseAng >> 1);
        const u32 a2 = u32(baseAng);
        const u32 a3 = u32(s32(u32(baseAng) + u32(baseAng)) >> 1);

        const float s0 = njSin(a0), s1 = njSin(a1), s2 = njSin(a2), s3 = njSin(a3);
        const float c0 = std::fabs(njCos(a0)), c1 = std::fabs(njCos(a1));
        const float c2 = std::fabs(njCos(a2)), c3 = std::fabs(njCos(a3));
        if (count <= 0) return;

        const float kEC = r2f(0xFFFF87ECu), k94 = r2f(0xFFFF8794u), kAC = r2f(0xFFFF87ACu);
        const float f7  = kEC * s2, f8  = k94 * s1, f9  = kAC * s0;
        const float f10 = kEC * c2, f11 = k94 * c1, f12 = kAC * c0;
        const float kFC = r2f(0xFFFF87FCu), kD0 = r2f(0xFFFF87D0u), kF8 = r2f(0xFFFF87F8u);
        const float k4C = r2f(0xFFFF874Cu), k38 = r2f(0xFFFF8738u), kE0 = r2f(0xFFFF87E0u);
        const float kF0 = r2f(0xFFFF87F0u), kF4 = r2f(0xFFFF87F4u);

        const u8* sp = hostp(srcBase);
        u8* dp = hostp(dstBase);
        for (s32 i = 0; i < count; i++, sp += 24u, dp += 24u) {
            if ((u32(i) & 127u) == 0u) [[unlikely]] c.poll();
            float vx = loadF32(sp + 0u), vy = loadF32(sp + 4u);
            const float vz = loadF32(sp + 8u);
            if (vy < k4C && vy > kD0 && vx < k38 && vx > kE0 && (vz > kF0 || vz < kF4)) {
                if (vy < kF8) {
                    const float t = vy - kF8;
                    vx = (((-(t * s3 - vx)) - f7) - f8) - f9;
                    vy = f12 + (f11 + (t * c3 + f10));
                } else if (vy < kFC) {
                    const float t = vy - kFC;
                    vx = ((-(t * s2 - vx)) - f8) - f9;
                    vy = f12 + (t * c2 + f11);
                } else if (vy < kAC) {
                    const float tx = vy - kFC;
                    const float ty = vy - kAC;
                    vx = (-(tx * s1 - vx)) - f9;
                    vy = ty * c1 + f12;
                } else {
                    vx = -(vy * s0 - vx);
                    vy = vy * c0;
                }
            } else if (vy < kFC && vy > kD0) {
                if (vy < kF8) {
                    const float t = vy - kF8;
                    vx = (((-(t * s3 - vx)) - f7) - f8) - f9;
                    vy = f12 + (f11 + (t * c3 + f10));
                } else if (vy < kFC) {
                    const float t = vy - kFC;
                    vx = ((-(t * s2 - vx)) - f8) - f9;
                    vy = f12 + (t * c2 + f11);
                }
            }
            storeF32(dp + 0u, vx);
            storeF32(dp + 4u, vy);
            storeF32(dp + 8u, vz);
        }
        return;
    }

    const u32 oldPhase = loadBe32(argP + 0xCu);
    storeBe32(hostp(arg + 0xCu), oldPhase + (type == 18 ? 0x400u : 0x600u));

    float amp = loadF32(argP + 4u);
    const float ampDecay = amp * r2f(type == 18 ? 0xFFFF87A0u : 0xFFFF8818u);
    storeF32(hostp(arg + 4u), (std::fabs(ampDecay) < r2f(0xFFFF87A4u)) ? r2f(0xFFFF86F0u) : ampDecay);

    const float kOne = r2f(0xFFFF8724u);
    const float kNegOne = r2f(0xFFFF8788u);
    if (amp > kOne) amp = kOne;
    else if (amp < kNegOne) amp = kNegOne;

    const float sOld = amp * njSin(oldPhase);
    const float atanIn = (type == 18) ? (sOld / r2f(0xFFFF87D4u)) : (sOld * r2f(0xFFFF8740u));
    const double kBams = rdf64_mem(m, r2 + 0xFFFF87B0u);
    const s32 baseAng = s32(Ctx::fctiw(kBams * double(std::atan(atanIn)), true));
    const u32 a0 = u32(baseAng >> 2);
    const u32 a1 = u32(baseAng >> 1);
    const u32 a2 = u32(baseAng);
    const u32 a3 = u32(s32(u32(baseAng) + u32(baseAng)) >> 1);

    const float s0 = njSin(a0), s1 = njSin(a1), s2 = njSin(a2), s3 = njSin(a3);
    const float c0 = std::fabs(njCos(a0)), c1 = std::fabs(njCos(a1));
    const float c2 = std::fabs(njCos(a2)), c3 = std::fabs(njCos(a3));

    const s32 timer = s32(loadBe32(argP + 8u));
    float blend;
    if (timer <= 0) {
        storeBe32(hostp(arg + 8u), 0u);
        blend = r2f(0xFFFF8748u);
    } else {
        storeBe32(hostp(arg + 8u), u32(timer - 1));
        blend = r2f(0xFFFF870Cu);
    }
    if (count <= 0) return;

    const float invBlend = kOne - blend;
    const u8* sp = hostp(srcBase);
    u8* dp = hostp(dstBase);

    if (type == 18) {
        const float k8800 = r2f(0xFFFF8800u);
        const float k8780 = r2f(0xFFFF8780u);
        const float k879C = r2f(0xFFFF879Cu);
        const float k878C = r2f(0xFFFF878Cu);
        const float k8804 = r2f(0xFFFF8804u);
        const float k8814 = r2f(0xFFFF8814u);
        const float k8810 = r2f(0xFFFF8810u);
        const float k880C = r2f(0xFFFF880Cu);
        const float k8808 = r2f(0xFFFF8808u);

        const float aS2 = k8800 * s2, aC2 = k8800 * c2;
        const float aS1 = k8780 * s1, aC1 = k8780 * c1;
        const float aS0 = k8804 * s0, aC0 = k8804 * c0;
        const float bS2 = kNegOne * s2, bC2 = kNegOne * c2;
        const float bS1 = kNegOne * s1, bC1 = kNegOne * c1;
        const float bS0 = k879C * s0, bC0 = k879C * c0;

        for (s32 i = 0; i < count; i++, sp += 24u, dp += 24u) {
            if ((u32(i) & 63u) == 0u) [[unlikely]] c.poll();
            float vx = loadF32(sp + 0u);
            float vy = loadF32(sp + 4u);
            const float vz = loadF32(sp + 8u);
            if (vx < kNegOne && (vz < kNegOne || vz > kOne)) {
                if (vx < k8808) {
                    const float t = vx - k8808;
                    const float ty = -(t * s3 - vy);
                    const float tx = t * c3 + aC2;
                    vx = aC0 + (aC1 + tx);
                    vy = ((ty - aS2) - aS1) - aS0;
                } else if (vx < k880C) {
                    const float t = vx - k880C;
                    const float ty = -(t * s2 - vy);
                    const float tx = t * c2 + aC1;
                    vx = aC0 + tx;
                    vy = (ty - aS1) - aS0;
                } else if (vx < k8804) {
                    const float t = vx - k8804;
                    vy = -(t * s1 - vy) - aS0;
                    vx = t * c1 + aC0;
                } else {
                    vy = -(vx * s0 - vy);
                    vx = vx * c0;
                }
            } else if (vx < k878C) {
                if (vx < k8810) {
                    const float t = vx - k8810;
                    const float ty = -(t * s3 - vy);
                    const float tx = t * c3 + bC2;
                    vx = bC0 + (bC1 + tx);
                    vy = ((ty - bS2) - bS1) - bS0;
                } else if (vx < k8814) {
                    const float t = vx - k8814;
                    const float ty = -(t * s2 - vy);
                    const float tx = t * c2 + bC1;
                    vx = bC0 + tx;
                    vy = (ty - bS1) - bS0;
                } else if (vx < k879C) {
                    const float t = vx - k879C;
                    vy = -(t * s1 - vy) - bS0;
                    vx = t * c1 + bC0;
                } else {
                    vy = -(vx * s0 - vy);
                    vx = vx * c0;
                }
            }
            const float ox = loadF32(dp + 0u) * blend + vx * invBlend;
            const float oy = loadF32(dp + 4u) * blend + vy * invBlend;
            storeF32(dp + 0u, ox);
            storeF32(dp + 4u, oy);
            storeF32(dp + 8u, vz);
        }
    } else {
        // type == 19 (0x13)
        const float k87C0 = r2f(0xFFFF87C0u);
        const float k881C = r2f(0xFFFF881Cu);
        const float k87C4 = r2f(0xFFFF87C4u);
        const float k8810 = r2f(0xFFFF8810u);
        const float k8820 = r2f(0xFFFF8820u);
        const float k87E8 = r2f(0xFFFF87E8u);
        const float k86F0 = r2f(0xFFFF86F0u);
        const float k8804 = r2f(0xFFFF8804u);
        const float k8828 = r2f(0xFFFF8828u);
        const float k8760 = r2f(0xFFFF8760u);
        const float k8814 = r2f(0xFFFF8814u);
        const float k879C = r2f(0xFFFF879Cu);
        const float k882C = r2f(0xFFFF882Cu);
        const float k8798 = r2f(0xFFFF8798u);
        const float k8824 = r2f(0xFFFF8824u);
        const float k8758 = r2f(0xFFFF8758u);

        const float pS0 = k87C0 * s0, pC0 = k87C0 * c0;
        const float pS1 = k881C * s1, pC1 = k881C * c1;
        const float pS2 = k87C4 * s2, pC2 = k87C4 * c2;
        const float qS2 = k8810 * s2, qC2 = k8810 * c2;
        const float qS1 = k8820 * s1, qC1 = k8820 * c1;
        const float qS0 = k87E8 * s0, qC0 = k87E8 * c0;

        for (s32 i = 0; i < count; i++, sp += 24u, dp += 24u) {
            if ((u32(i) & 63u) == 0u) [[unlikely]] c.poll();
            float vx = loadF32(sp + 0u);
            float vy = loadF32(sp + 4u);
            float vz = loadF32(sp + 8u);
            if (vz < k879C || vz > k8798) {
                if (vz > k8758) {
                    const float t = vz - k8758;
                    vx = ((-(t * s3 - vx) - pS2) - pS1) - pS0;
                    vz = pC0 + (pC1 + (t * c3 + pC2));
                } else if (vz < k8760) {
                    const float t = k8758 + vz;
                    vx = (((t * s3 + vx) - pS2) - pS1) - pS0;
                    vz = ((t * c3 - pC2) - pC1) - pC0;
                } else if (vz > k8824) {
                    const float t = vz - k8824;
                    vx = (-(t * s2 - vx) - pS1) - pS0;
                    vz = pC0 + (t * c2 + pC1);
                } else if (vz < k8828) {
                    const float t = k8824 + vz;
                    vx = ((t * s2 + vx) - pS1) - pS0;
                    vz = (t * c2 - pC1) - pC0;
                } else if (vz > k87C0) {
                    const float t = vz - k87C0;
                    vx = -(t * s1 - vx) - pS0;
                    vz = t * c1 + pC0;
                } else if (vz < k8804) {
                    const float t = k87C0 + vz;
                    vx = (t * s1 + vx) - pS0;
                    vz = t * c1 - pC0;
                } else if (vz > k86F0) {
                    vx = -(vz * s0 - vx);
                    vz = vz * c0;
                } else {
                    vx = vz * s0 + vx;
                    vz = vz * c0;
                }
                const float ox = loadF32(dp + 0u) * blend + vx * invBlend;
                const float oz = loadF32(dp + 8u) * blend + vz * invBlend;
                storeF32(dp + 0u, ox);
                storeF32(dp + 4u, vy);
                storeF32(dp + 8u, oz);
            } else {
                if (vx < kNegOne) {
                    if (vx < k882C) {
                        const float t = vx - k882C;
                        const float ty = -(t * s3 - vy);
                        const float tx = t * c3 + qC2;
                        vx = qC0 + (qC1 + tx);
                        vy = ((ty - qS2) - qS1) - qS0;
                    } else if (vx < k8814) {
                        const float t = vx - k8814;
                        const float ty = -(t * s2 - vy);
                        const float tx = t * c2 + qC1;
                        vx = qC0 + tx;
                        vy = (ty - qS1) - qS0;
                    } else if (vx < k87E8) {
                        const float t = vx - k87E8;
                        vy = -(t * s1 - vy) - qS0;
                        vx = t * c1 + qC0;
                    } else {
                        vy = -(vx * s0 - vy);
                        vx = vx * c0;
                    }
                }
                const float ox = loadF32(dp + 0u) * blend + vx * invBlend;
                const float oy = loadF32(dp + 4u) * blend + vy * invBlend;
                storeF32(dp + 0u, ox);
                storeF32(dp + 4u, oy);
                storeF32(dp + 8u, vz);
            }
        }
    }
}

// ============================================================================
// Wave 29b: Final Core 1 Gameplay Polish (11 Native DOL HLEs)
// ============================================================================

namespace {
inline void colCalcCenterNative(u32 twAddr, u32 colEntAddr, float& ox, float& oy, float& oz) {
    const u8* const ep = hostp(colEntAddr);
    const u32 flags = loadBe32(ep + 4u);
    const float lx = loadF32(ep + 8u);
    const float ly = loadF32(ep + 12u);
    const float lz = loadF32(ep + 16u);
    if (flags & 0x20u) {
        ox = lx; oy = ly; oz = lz;
        return;
    }
    const u8* const twp = hostp(twAddr);
    const float px = loadF32(twp + 0x14u);
    const float py = loadF32(twp + 0x18u);
    const float pz = loadF32(twp + 0x1Cu);
    if ((flags & 0x8000u) || (lx == 0.f && ly == 0.f && lz == 0.f)) {
        ox = px + lx; oy = py + ly; oz = pz + lz;
        return;
    }
    const u8* const scTbl = hostp(0x802D7758u);
    auto rotX = [scTbl](float& x, float& y, float& z, u32 ang) {
        (void)x;
        if ((ang & 0xFFFFu) == 0u) return;
        const u8* q = scTbl + ((ang << 3) & 0x7FFF8u);
        const float s = loadF32(q), cs = loadF32(q + 4u);
        const float ny = cs * y - s * z, nz = s * y + cs * z;
        y = ny; z = nz;
    };
    auto rotY = [scTbl](float& x, float& y, float& z, u32 ang) {
        (void)y;
        if ((ang & 0xFFFFu) == 0u) return;
        const u8* q = scTbl + ((ang << 3) & 0x7FFF8u);
        const float s = loadF32(q), cs = loadF32(q + 4u);
        const float nx = cs * x + s * z, nz = -s * x + cs * z;
        x = nx; z = nz;
    };
    auto rotZ = [scTbl](float& x, float& y, float& z, u32 ang) {
        (void)z;
        if ((ang & 0xFFFFu) == 0u) return;
        const u8* q = scTbl + ((ang << 3) & 0x7FFF8u);
        const float s = loadF32(q), cs = loadF32(q + 4u);
        const float nx = cs * x - s * y, ny = s * x + cs * y;
        x = nx; y = ny;
    };
    const u32 ax = loadBe32(twp + 0x08u);
    const u32 ay = loadBe32(twp + 0x0Cu);
    const u32 az = loadBe32(twp + 0x10u);
    float vx = lx, vy = ly, vz = lz;
    if (flags & 0x200u) {
        // M = T(p) * Ry(ay) * Rz(az) * Rx(ax) -> apply Rx, then Rz, then Ry
        rotX(vx, vy, vz, ax);
        rotZ(vx, vy, vz, az);
        rotY(vx, vy, vz, ay);
    } else {
        // M = T(p) * Rz(az) * Rx(ax) * Ry(ay) -> apply Ry, then Rx, then Rz
        rotY(vx, vy, vz, ay);
        rotX(vx, vy, vz, ax);
        rotZ(vx, vy, vz, az);
    }
    ox = px + vx; oy = py + vy; oz = pz + vz;
}
}  // namespace

// 0x8000ECAC: Collider world-space center calculation (1.8% peak, eliminates 8 matrix-stack calls).
HLE(sa2bColCalcCenter) {
    float ox, oy, oz;
    colCalcCenterNative(c.r[3], c.r[4], ox, oy, oz);
    u8* const dst = hostp(c.r[5]);
    storeF32(dst + 0u, ox);
    storeF32(dst + 4u, oy);
    storeF32(dst + 8u, oz);
    // Preserve f_8000ECAC's matrix-stack side effect (Pop + Push restores top from top - 0x30)
    const u32 flags = rd32(c.r[4] + 4u);
    if ((flags & 0x8020u) == 0u) {
        const u32 r13 = c.r[13];
        const u32 top = rd32_mem(g_mem, r13 + 0xFFFF8E04u);
        const u32 prev = top - 0x30u;
        if (prev >= rd32_mem(g_mem, r13 + 0xFFFF8E00u)) {
            std::memcpy(hostp(top), hostp(prev), 0x30u);
        }
    }
}

// 0x8000A6C0: Sphere-sphere narrow-phase collision (3.3% peak -> fast center + distance reject).
HLE(sa2bColSphereSphere) {
    u8* const m = g_mem;
    const u32 objA = c.r[3], eA = c.r[4], objB = c.r[5], eB = c.r[6];
    const u32 twA = rd32_m(m, objA + 0x34u);
    const u32 twB = rd32_m(m, objB + 0x34u);
    float ax, ay, az, bx, by, bz;
    colCalcCenterNative(twA, eA, ax, ay, az);
    colCalcCenterNative(twB, eB, bx, by, bz);
    const float dx = ax - bx, dy = ay - by, dz = az - bz;
    const float d2 = dx * dx + dy * dy + dz * dz;
    const float rSum = loadF32(hostp(eA + 0x14u)) + loadF32(hostp(eB + 0x14u));
    if (!(d2 < rSum * rSum)) [[likely]] {
        return;
    }
    static const GuestFn s_orig = originalOf("sa2bColSphereSphere");
    callOrigKeepProf(s_orig, c);
}

// 0x8013C2DC: Sound IRQ active-slot counter A (2.1% IRQ -> 64-entry u8 scan, stride 0x14).
HLE(sa2bSndCountActiveA) {
    const u32 base = rd32_mem(g_mem, c.r[13] + 0xFFFF90E4u);
    const u8* p = hostp(base + 0x4350u);
    u32 cnt = 0u;
    for (u32 i = 0u; i < 64u; i++, p += 0x14u) {
        if (*p != 0u) cnt++;
    }
    c.r[3] = cnt;
}

// 0x8013E18C: Sound IRQ active-slot counter B (1.4% IRQ -> 64-entry u32 scan, stride 0x10C).
HLE(sa2bSndCountActiveB) {
    const u32 base = rd32_mem(g_mem, c.r[13] + 0xFFFF90E4u);
    const u8* p = hostp(base + 0x50u);
    u32 cnt = 0u;
    for (u32 i = 0u; i < 64u; i++, p += 0x10Cu) {
        u32 w;
        std::memcpy(&w, p, 4);
        if (w != 0u) cnt++;
    }
    c.r[3] = cnt;
}

// 0x80115828: njRotateY (in-place 12-mul 2D column rotation using 65536-entry LUT at 0x802D7758).
HLE(sa2bRotateY) {
    const u32 ang = c.r[4];
    if ((ang & 0xFFFFu) == 0u) return;
    const u32 dst = c.r[3] ? c.r[3] : rd32_mem(g_mem, c.r[13] + 0xFFFF8E04u);
    const u8* q = hostp(0x802D7758u + ((ang << 3) & 0x7FFF8u));
    const float s = loadF32(q), cs = loadF32(q + 4u);
    u8* mp = hostp(dst);
    for (u32 r = 0u; r < 3u; r++, mp += 16u) {
        const float c0 = loadF32(mp + 0u), c2 = loadF32(mp + 8u);
        storeF32(mp + 0u, cs * c0 - s * c2);
        storeF32(mp + 8u, s * c0 + cs * c2);
    }
}

// 0x801158A8: njRotateZ (in-place 12-mul 2D column rotation using 65536-entry LUT at 0x802D7758).
HLE(sa2bRotateZ) {
    const u32 ang = c.r[4];
    if ((ang & 0xFFFFu) == 0u) return;
    const u32 dst = c.r[3] ? c.r[3] : rd32_mem(g_mem, c.r[13] + 0xFFFF8E04u);
    const u8* q = hostp(0x802D7758u + ((ang << 3) & 0x7FFF8u));
    const float s = loadF32(q), cs = loadF32(q + 4u);
    u8* mp = hostp(dst);
    for (u32 r = 0u; r < 3u; r++, mp += 16u) {
        const float c0 = loadF32(mp + 0u), c1 = loadF32(mp + 4u);
        storeF32(mp + 0u, cs * c0 + s * c1);
        storeF32(mp + 4u, -s * c0 + cs * c1);
    }
}

// 0x80115C60: njRotateX (in-place 12-mul 2D column rotation using 65536-entry LUT at 0x802D7758).
HLE(sa2bRotateX) {
    const u32 ang = c.r[4];
    if ((ang & 0xFFFFu) == 0u) return;
    const u32 dst = c.r[3] ? c.r[3] : rd32_mem(g_mem, c.r[13] + 0xFFFF8E04u);
    const u8* q = hostp(0x802D7758u + ((ang << 3) & 0x7FFF8u));
    const float s = loadF32(q), cs = loadF32(q + 4u);
    u8* mp = hostp(dst);
    for (u32 r = 0u; r < 3u; r++, mp += 16u) {
        const float c1 = loadF32(mp + 4u), c2 = loadF32(mp + 8u);
        storeF32(mp + 4u, cs * c1 + s * c2);
        storeF32(mp + 8u, -s * c1 + cs * c2);
    }
}

// 0x8011538C: njTranslateV (r3 = mtxPtr or 0 for stack top, r4 = vecPtr).
HLE(sa2bTranslateVec) {
    const u32 dst = c.r[3] ? c.r[3] : rd32_mem(g_mem, c.r[13] + 0xFFFF8E04u);
    const u8* vp = hostp(c.r[4]);
    const float tx = loadF32(vp + 0u), ty = loadF32(vp + 4u), tz = loadF32(vp + 8u);
    u8* mp = hostp(dst);
    for (u32 r = 0u; r < 3u; r++, mp += 16u) {
        const float t = loadF32(mp + 0u) * tx + loadF32(mp + 4u) * ty + loadF32(mp + 8u) * tz + loadF32(mp + 12u);
        storeF32(mp + 12u, t);
    }
}

// 0x801153E4: njUnitMatrix (r3 = mtxPtr or 0 for stack top).
HLE(sa2bUnitMatrix) {
    const u32 dst = c.r[3] ? c.r[3] : rd32_mem(g_mem, c.r[13] + 0xFFFF8E04u);
    static constexpr u32 kIdentBe[12] = {
        0x0000803Fu, 0u, 0u, 0u,
        0u, 0x0000803Fu, 0u, 0u,
        0u, 0u, 0x0000803Fu, 0u,
    };
    std::memcpy(hostp(dst), kIdentBe, 48u);
}

// 0x80115D60: njPushMatrix (r3 = srcPtr or 0 for current top).
HLE(sa2bPushMatrixPtr) {
    const u32 r13 = c.r[13];
    const u32 cur = rd32_mem(g_mem, r13 + 0xFFFF8E04u);
    const u32 nxt = cur + 0x30u;
    if (nxt > rd32_mem(g_mem, r13 + 0xFFFF8DFCu)) [[unlikely]] {
        c.r[3] = 0u;
        return;
    }
    const u32 src = c.r[3] ? c.r[3] : cur;
    std::memcpy(hostp(nxt), hostp(src), 0x30u);
    wr32_mem(g_mem, r13 + 0xFFFF8E04u, nxt);
    c.r[3] = 1u;
}

// 0x80114F0C: njCalcPointEx (r3 = mtxPtr or 0 for stack top, r4 = srcVec, r5 = dstVec).
HLE(sa2bMtxMultVec) {
    const u32 mtx = c.r[3] ? c.r[3] : rd32_mem(g_mem, c.r[13] + 0xFFFF8E04u);
    const u8* mp = hostp(mtx);
    const u8* sp = hostp(c.r[4]);
    const float x = loadF32(sp + 0u), y = loadF32(sp + 4u), z = loadF32(sp + 8u);
    const float ox = loadF32(mp + 0u) * x + loadF32(mp + 4u) * y + loadF32(mp + 8u) * z + loadF32(mp + 12u);
    const float oy = loadF32(mp + 16u) * x + loadF32(mp + 20u) * y + loadF32(mp + 24u) * z + loadF32(mp + 28u);
    const float oz = loadF32(mp + 32u) * x + loadF32(mp + 36u) * y + loadF32(mp + 40u) * z + loadF32(mp + 44u);
    u8* dp = hostp(c.r[5]);
    storeF32(dp + 0u, ox);
    storeF32(dp + 4u, oy);
    storeF32(dp + 8u, oz);
}

// ============================================================================
// Wave 32: Native DOL HLEs for MPEG macroblock copy & Chunk shape morphing
// ============================================================================

// 0x8014F1B8: Sofdec MPEG macroblock plane copy (4.9-5.6% Core 1 in eventD MPEG).
// Copies 8x8 Cb, 8x8 Cr, and 16x16 Y with exact GC dcbz semantics when offset is 32-byte aligned,
// eliminating 128 rdf64_m/wrf64_m 64-bit byteswaps + MMIO checks per macroblock.
HLE(sa2bMpegCopyMb) {
    u8* const m = g_mem;
    const u32 offStruct = c.r[3];
    const u32 srcPlanes = c.r[4];
    const u32 dstPlanes = c.r[5];
    const uint8x16_t vZero = vdupq_n_u8(0);

    const u32 cOff = rd32_m(m, offStruct + 0x0u);
    const u32 cStep = u32((s32(s16(rd16_m(m, dstPlanes + 0xCu))) / 8) * 8);
    const bool cDcbz = (cOff & 0x1Fu) == 0u;
    for (u32 p = 0u; p < 2u; p++) {
        u32 sAddr = rd32_m(m, srcPlanes + p * 4u) + cOff;
        u32 dAddr = rd32_m(m, dstPlanes + p * 4u) + cOff;
        if (cDcbz) {
            for (u32 r = 0u; r < 8u; r++, sAddr += cStep, dAddr += cStep) {
                u8* z = hostp(dAddr & ~31u);
                vst1q_u8(z, vZero);
                vst1q_u8(z + 16, vZero);
                vst1_u8(hostp(dAddr), vld1_u8(hostp(sAddr)));
            }
        } else {
            for (u32 r = 0u; r < 8u; r++, sAddr += cStep, dAddr += cStep) {
                vst1_u8(hostp(dAddr), vld1_u8(hostp(sAddr)));
            }
        }
    }

    const u32 yOff = rd32_m(m, offStruct + 0x4u);
    const u32 yStep = u32((s32(s16(rd16_m(m, dstPlanes + 0xEu))) / 8) * 8);
    const bool yDcbz = (yOff & 0x1Fu) == 0u;
    u32 ysAddr = rd32_m(m, srcPlanes + 0x8u) + yOff;
    u32 ydAddr = rd32_m(m, dstPlanes + 0x8u) + yOff;
    if (yDcbz) {
        for (u32 r = 0u; r < 16u; r++, ysAddr += yStep, ydAddr += yStep) {
            if ((ydAddr & 31u) == 0u) [[likely]] {
                u8* dp = hostp(ydAddr);
                vst1q_u8(dp, vld1q_u8(hostp(ysAddr)));
                vst1q_u8(dp + 16, vZero);
            } else {
                u8* z = hostp(ydAddr & ~31u);
                vst1q_u8(z, vZero);
                vst1q_u8(z + 16, vZero);
                vst1q_u8(hostp(ydAddr), vld1q_u8(hostp(ysAddr)));
            }
        }
    } else {
        for (u32 r = 0u; r < 16u; r++, ysAddr += yStep, ydAddr += yStep) {
            vst1q_u8(hostp(ydAddr), vld1q_u8(hostp(ysAddr)));
        }
    }
}

// ============================================================================
// Wave 33: Native MPEG-1 VLC DCT block decoders (0x80150B6C Inter 6.6%, 0x80154CC4 Intra 9.7%).
// Replaces two 4,300-line (~120 KB total) L1I-thrashing unrolled switch decoders with a single
// 1.5 KB L1D-resident 8-bit multi-symbol table (kMpegVlc8) + exact long-code/escape fallback.
// ============================================================================
namespace {
template <bool IsInter>
void mpegVlcDecodeBlock(Ctx& c) {
    u8* const m = g_mem;
    const u32 bsAddr = c.r[3];
    const u32 blkAddr = c.r[4];

    u8* const outBase = hostp(rd32_m(m, blkAddr + 0x1Cu));
    const u8* const qmat = hostp(rd32_m(m, blkAddr + 0x20u));
    const s32 qscale = s32(rd32_m(m, blkAddr + 0x24u));
    const u8* const zzBase = hostp(rd32_m(m, bsAddr + 0x2Cu));
    const u8* const aanBase = hostp(rd32_m(m, bsAddr + 0x34u));

    u32 w0 = rd32_m(m, bsAddr + 0x0u);
    u32 w1 = rd32_m(m, bsAddr + 0x4u);
    u32 bitPos = rd32_m(m, bsAddr + 0x8u);
    const u32 ptrBaseAddr = rd32_m(m, bsAddr + 0xCu);
    const u8* const ptrBase = hostp(ptrBaseAddr);
    const u8* ptr = ptrBase;

    auto peekBits = [&]() __attribute__((always_inline)) -> u32 {
        return (bitPos != 0u) ? (w0 | (w1 >> (32u - bitPos))) : w0;
    };
    auto consumeBits = [&](u32 n) __attribute__((always_inline)) {
        bitPos += n;
        if (bitPos >= 32u) {
            bitPos -= 32u;
            w0 = (bitPos != 0u) ? (w1 << bitPos) : w1;
            w1 = loadBe32(ptr);
            ptr += 4;
        } else {
            w0 <<= n;
        }
    };
    auto storeCoef = [&](s32 zzIdx, s32 absLev, bool neg) __attribute__((always_inline)) {
        const u32 uIdx = u32(zzIdx);
        s32 v;
        if constexpr (IsInter) {
            v = (((2 * absLev + 1) * qscale * s32(qmat[uIdx])) >> 4);
        } else {
            v = (((2 * absLev) * qscale * s32(qmat[uIdx])) >> 4);
        }
        v = (v - 1) | 1;
        if (neg) v = -v;
        storeF32(outBase + (uIdx << 2), float(v) * loadF32(aanBase + (uIdx << 2)));
    };
    auto decodeEscape = [&](u32 p1, s32& outRun, s32& outLev, bool& outNeg, u32& outBits) {
        const s32 t = s32((p1 >> 11) & 0xFFFFu) >> 2;
        outRun = s32(s8(u8(t >> 8)));
        s32 lv = s32(s8(u8(t)));
        u32 nb = 20u;
        if ((lv & 0x7F) == 0) {
            nb = 28u;
            lv = (lv << 1) | s32((p1 >> 5) & 0xFFu);
        }
        if (lv < 0) {
            outNeg = true;
            outLev = -lv;
        } else {
            outNeg = false;
            outLev = lv;
        }
        outBits = nb;
    };

    const u8* zzPtr = zzBase;
    s32 firstIdx = 0;
    s32 lastIdx = 0;

    if constexpr (IsInter) {
        std::memset(outBase, 0, 256);
        const u32 pk = peekBits();
        s32 run = 0, lv = 0;
        bool neg = false;
        u32 nb = 0u;
        if (s32(pk) < 0) {
            run = 0;
            lv = 1;
            neg = ((pk >> 30) & 1u) != 0u;
            nb = 2u;
        } else {
            const u32 p1 = pk << 1;
            const u32 top8 = p1 >> 24;
            if (top8 >= 8u) {
                const u32 tab10 = rd32_m(m, bsAddr + 0x10u);
                const u32 ent = rd32_m(m, tab10 + ((p1 >> 23) & 0x1FCu));
                run = s32(ent & 0xFFu);
                if (run == 0x40) {
                    decodeEscape(p1, run, lv, neg, nb);
                } else {
                    nb = (ent >> 16) & 0xFFFFu;
                    lv = s32(s8(u8(ent >> 8)));
                    neg = ((p1 >> (33u - nb)) & 1u) != 0u;
                }
            } else {
                u32 tabOff = 0u, idx = 0u;
                if (top8 >= 4u) {
                    nb = 11u; tabOff = 0x14u; idx = (p1 >> 22) & 0x3FFu;
                } else if (top8 >= 2u) {
                    nb = 13u; tabOff = 0x18u; idx = (p1 >> 20) & 0xFFFu;
                } else if (top8 == 1u) {
                    nb = 14u; tabOff = 0x1Cu; idx = (p1 >> 19) & 0x1FFFu;
                } else {
                    const u32 p9 = p1 << 8;
                    if (s32(p9) < 0) {
                        nb = 15u; tabOff = 0x20u; idx = (p9 >> 26) & 0x1Fu;
                    } else {
                        const u32 p10 = p9 << 1;
                        if (s32(p10) < 0) {
                            nb = 16u; tabOff = 0x24u; idx = (p10 >> 26) & 0x1Fu;
                        } else {
                            nb = 17u; tabOff = 0x28u; idx = (p10 >> 25) & 0x1Fu;
                        }
                    }
                }
                const u32 tab = rd32_m(m, bsAddr + tabOff);
                const s32 ent = s32(s16(rd16_m(m, tab + (idx & ~1u))));
                run = ent & 0xFF;
                lv = s32(s8(u8(ent >> 8)));
                neg = (idx & 1u) != 0u;
            }
        }
        consumeBits(nb);
        zzPtr = zzBase + run;
        firstIdx = s32(s8(*zzPtr));
        lastIdx = firstIdx;
        storeCoef(firstIdx, lv, neg);
    } else {
        // Intra DC decode
        const u32 pk16 = peekBits() >> 16;
        const u8 dcByte = rd8_m(m, rd32_m(m, blkAddr + 0x2Cu) + (pk16 >> 9));
        const u32 dcSize = dcByte >> 4;
        u32 nb = dcByte & 0xFu;
        s32 dcDiff = 0;
        if (dcSize != 0u) {
            const u32 mask = u32(s32(s16(rd16_m(m, rd32_m(m, bsAddr + 0x30u) + (nb << 1)))));
            nb += dcSize;
            s32 val = s32((pk16 & mask) >> (16u - nb));
            const s32 half = 1 << (dcSize - 1u);
            if ((val & half) == 0) val -= (half << 1) - 1;
            dcDiff = val << 3;
        }
        consumeBits(nb);
        const u32 predPtr = rd32_m(m, blkAddr + 0x28u);
        const s32 dcPred = s32(rd32_m(m, predPtr)) + dcDiff;
        wr32_m(m, predPtr, u32(dcPred));
        storeF32(outBase, float(dcPred) * 0.125f);
        firstIdx = 0;
        lastIdx = 0;
    }

    for (;;) {
        const u32 pk = peekBits();
        const u32 b8 = pk >> 24;
        const MpegVlc8Entry e = kMpegVlc8[b8];
        if (e.nbits != 0u) [[likely]] {
            const u32 nCoefs = e.flags >> 1;
            if (nCoefs >= 1u) {
                zzPtr += e.d0;
                lastIdx = s32(s8(*zzPtr));
                const s32 l0 = e.l0;
                storeCoef(lastIdx, l0 < 0 ? -l0 : l0, l0 < 0);
                if (nCoefs == 2u) {
                    zzPtr += e.d1;
                    lastIdx = s32(s8(*zzPtr));
                    const s32 l1 = e.l1;
                    storeCoef(lastIdx, l1 < 0 ? -l1 : l1, l1 < 0);
                }
            }
            consumeBits(e.nbits);
            if ((e.flags & 1u) != 0u) break;
        } else {
            s32 run = 0, lv = 0;
            bool neg = false;
            u32 nb = 0u;
            if (b8 >= 0x20u) {
                // 0x20..0x27: 9/10-bit table at bsAddr+0x10
                const u32 p1 = pk << 1;
                const u32 tab10 = rd32_m(m, bsAddr + 0x10u);
                const u32 ent = rd32_m(m, tab10 + ((p1 >> 23) & 0x1FCu));
                run = s32(ent & 0xFFu);
                if (run == 0x40) {
                    decodeEscape(p1, run, lv, neg, nb);
                } else {
                    nb = (ent >> 16) & 0xFFFFu;
                    lv = s32(s8(u8(ent >> 8)));
                    neg = ((p1 >> (33u - nb)) & 1u) != 0u;
                }
            } else if (b8 >= 0x04u) {
                // 0x04..0x07: Escape
                decodeEscape(pk << 1, run, lv, neg, nb);
            } else {
                u32 tabOff = 0u, idx = 0u;
                if (b8 >= 0x02u) {
                    nb = 11u; tabOff = 0x14u; idx = (pk >> 21) & 0x3FFu;
                } else if (b8 == 0x01u) {
                    nb = 13u; tabOff = 0x18u; idx = (pk >> 19) & 0xFFFu;
                } else {
                    const u32 p1 = pk << 1;
                    if ((p1 >> 24) != 0u) {
                        nb = 14u; tabOff = 0x1Cu; idx = (p1 >> 19) & 0x1FFFu;
                    } else {
                        const u32 p9 = p1 << 8;
                        if (s32(p9) < 0) {
                            nb = 15u; tabOff = 0x20u; idx = (p9 >> 26) & 0x1Fu;
                        } else {
                            const u32 p10 = p9 << 1;
                            if (s32(p10) < 0) {
                                nb = 16u; tabOff = 0x24u; idx = (p10 >> 26) & 0x1Fu;
                            } else {
                                nb = 17u; tabOff = 0x28u; idx = (p10 >> 25) & 0x1Fu;
                            }
                        }
                    }
                }
                const u32 tab = rd32_m(m, bsAddr + tabOff);
                const s32 ent = s32(s16(rd16_m(m, tab + (idx & ~1u))));
                run = ent & 0xFF;
                lv = s32(s8(u8(ent >> 8)));
                neg = (idx & 1u) != 0u;
            }
            consumeBits(nb);
            zzPtr += run + 1;
            lastIdx = s32(s8(*zzPtr));
            storeCoef(lastIdx, lv, neg);
        }
    }

    wr32_m(m, bsAddr + 0x0u, w0);
    wr32_m(m, bsAddr + 0x4u, w1);
    wr32_m(m, bsAddr + 0x8u, bitPos);
    wr32_m(m, bsAddr + 0xCu, ptrBaseAddr + u32(ptr - ptrBase));
    const s32 ret = (lastIdx == firstIdx) ? lastIdx : -lastIdx;
    wr32_m(m, blkAddr + 0x10u, u32(firstIdx));
    wr32_m(m, blkAddr + 0x14u, u32(ret));
    c.r[3] = u32(ret);
}
}  // namespace

HLE(sa2bMpegVlcInter) { mpegVlcDecodeBlock<true>(c); }
HLE(sa2bMpegVlcIntra) { mpegVlcDecodeBlock<false>(c); }

// 0x80120BB0: Chunk vertex shape morphing (2.0-4.6% Core 1 in eventD).
// Resolves position & normal keyframe pointers via f_801139F8, then blends vertex chunks in
// pure NEON without per-vertex MMIO checks, stack reloads, or c.poll().
HLE(sa2bChunkMorphVerts) {
    u8* const m = g_mem;
    const u32 posAnim = c.r[3];
    const u32 posParam = c.r[4];
    const u32 nrmAnim = c.r[5];
    const u32 nrmParam = c.r[6];
    const u32 srcChunk = c.r[7];
    const u32 outPtrAddr = c.r[8];
    const float frame = float(c.f[1]);

    static GuestFn s_fn1139F8 = nullptr;
    if (!s_fn1139F8) [[unlikely]] s_fn1139F8 = dispatchLookup(0x801139F8u);

    const u32 origR1 = c.r[1];
    u32 p0Addr = 0u, p1Addr = 0u, n0Addr = 0u, n1Addr = 0u;
    float wPos0 = 0.f, tPos = 0.f, wNrm0 = 0.f, tNrm = 0.f;

    if (posAnim != 0u || nrmAnim != 0u) {
        c.r[1] = origR1 - 0x30u;
        wr32_mem(m, c.r[1], origR1);
        if (posAnim != 0u) {
            c.r[3] = posAnim;
            c.r[4] = 8u;
            c.r[5] = posParam;
            c.f[1] = double(frame);
            c.r[6] = c.r[1] + 0x14u;
            c.r[7] = c.r[1] + 0x10u;
            c.r[8] = c.r[1] + 0x18u;
            callDirectKeepProf(s_fn1139F8, c);
            tPos = rdf32f_mem(m, c.r[1] + 0x18u);
            wPos0 = 1.0f - tPos;
            p0Addr = rd32_m(m, rd32_mem(m, c.r[1] + 0x14u) + 4u);
            p1Addr = rd32_m(m, rd32_mem(m, c.r[1] + 0x10u) + 4u);
        }
        if (nrmAnim != 0u) {
            c.r[3] = nrmAnim;
            c.r[4] = 8u;
            c.r[5] = nrmParam;
            c.f[1] = double(frame);
            c.r[6] = c.r[1] + 0x24u;
            c.r[7] = c.r[1] + 0x20u;
            c.r[8] = c.r[1] + 0x28u;
            callDirectKeepProf(s_fn1139F8, c);
            tNrm = rdf32f_mem(m, c.r[1] + 0x28u);
            wNrm0 = 1.0f - tNrm;
            n0Addr = rd32_m(m, rd32_mem(m, c.r[1] + 0x24u) + 4u);
            n1Addr = rd32_m(m, rd32_mem(m, c.r[1] + 0x20u) + 4u);
        }
        c.r[1] = origR1;
    }

    const u32 dstAddr = rd32_mem(m, c.r[13] + 0xFFFF8E08u);
    wr32_m(m, outPtrAddr, dstAddr);

    const u8* src = hostp(srcChunk);
    u8* dst = hostp(dstAddr);
    const u8* p0 = posAnim ? hostp(p0Addr) : nullptr;
    const u8* p1 = posAnim ? hostp(p1Addr) : nullptr;
    const u8* n0 = nrmAnim ? hostp(n0Addr) : nullptr;
    const u8* n1 = nrmAnim ? hostp(n1Addr) : nullptr;

    auto blendVec3 = [](const u8* a, const u8* b, u8* out, float wa, float wb, bool safe16) {
        if (safe16) {
            const float32x4_t va = loadBeF32x4(a);
            const float32x4_t vb = loadBeF32x4(b);
            const float32x4_t r = vaddq_f32(vmulq_n_f32(va, wa), vmulq_n_f32(vb, wb));
            const uint8x16_t be = vrev32q_u8(vreinterpretq_u8_f32(r));
            vst1_u8(out, vget_low_u8(be));
            const u32 z = vgetq_lane_u32(vreinterpretq_u32_u8(be), 2);
            std::memcpy(out + 8, &z, 4);
        } else {
            storeF32(out + 0, loadF32(a + 0) * wa + loadF32(b + 0) * wb);
            storeF32(out + 4, loadF32(a + 4) * wa + loadF32(b + 4) * wb);
            storeF32(out + 8, loadF32(a + 8) * wa + loadF32(b + 8) * wb);
        }
    };

    for (;;) {
        const u32 hdr0 = loadBe32(src);
        const u32 type = hdr0 & 0xFFu;
        if (type == 0xFFu) {
            storeBe32(dst, hdr0);
            return;
        }
        const u32 sizeWords = hdr0 >> 16;
        const u32 hdr1 = loadBe32(src + 4);
        const s32 nVerts = s32(hdr1 >> 16);

        bool hasPos = false, hasNrm = false, hasClr = false, hasExtra = false;
        switch (type) {
            case 0x22u: hasPos = true; break;
            case 0x23u: hasPos = true; hasClr = true; break;
            case 0x24u: hasPos = true; hasExtra = true; break;
            case 0x29u: hasPos = true; hasNrm = true; break;
            case 0x2Au: hasPos = true; hasNrm = true; hasClr = true; break;
            case 0x2Bu:
            case 0x2Cu: hasPos = true; hasNrm = true; hasExtra = true; break;
            default: break;
        }

        storeBe32(dst, hdr0);
        storeBe32(dst + 4, hdr1);
        const u8* curSrc = src + 8;
        dst += 8;

        for (s32 v = 0; v < nVerts; v++) {
            const bool safe16 = (v + 1 < nVerts);
            if (hasPos) {
                if (posAnim != 0u) {
                    blendVec3(p0, p1, dst, wPos0, tPos, safe16);
                    p0 += 12;
                    p1 += 12;
                } else {
                    std::memcpy(dst, curSrc, 12);
                }
                dst += 12;
                curSrc += 12;
            }
            if (hasNrm) {
                if (nrmAnim != 0u) {
                    blendVec3(n0, n1, dst, wNrm0, tNrm, safe16);
                    n0 += 12;
                    n1 += 12;
                } else {
                    std::memcpy(dst, curSrc, 12);
                }
                dst += 12;
                curSrc += 12;
            }
            if (hasClr) {
                std::memcpy(dst, curSrc, 4);
                dst += 4;
                curSrc += 4;
            }
            if (hasExtra) {
                std::memcpy(dst, curSrc, 4);
                dst += 4;
                curSrc += 4;
            }
        }
        src += (sizeWords + 1u) * 4u;
        c.poll();
    }
}

// ============================================================================
// Wave 35: Global DOL HLEs for heavy open/transparent stages (Dry Lagoon, etc.)
// ============================================================================

// 0x800706B0: DisplaySortedObjects (5.6-8.8% Core 1 in Dry Lagoon, #1 hotspot).
// Replaces O(N^2) guest big-endian cocktail shaker sort + 2 guest heap alloc/free
// + per-object f_80114F0C matrix calls with a single-pass inline Z-dot product
// and host std::stable_sort (O(N log N), identical ascending-Z tie order).
HLE(sa2bDisplaySortedObjects) {
    u8* const m = g_mem;
    const u32 listAddr = 0x801FCEB8u + ((c.r[3] << 2) & 0xFFFFFFFCu);
    const u32 head = rd32_mem(m, listAddr);
    if (!head) return;

    struct SortedObj {
        float z;
        u32 obj;
    };
    SortedObj stackBuf[512];
    std::vector<SortedObj> heapBuf;
    SortedObj* arr = stackBuf;
    u32 count = 0u;
    u32 cap = 512u;

    const u32 mtx = rd32_mem(m, c.r[13] + 0xFFFF8E04u);
    const u8* const mp = hostp(mtx);
    const float m20 = loadF32(mp + 32u);
    const float m21 = loadF32(mp + 36u);
    const float m22 = loadF32(mp + 40u);
    const float m23 = loadF32(mp + 44u);

    u32 cur = head;
    const bool light = g_vitaLightLoops;  // Wave 75: the positions' cache misses overlap the list walk
    do {
        const u32 disp2 = rd32_m(m, cur + 0x20u);
        if (disp2) {
            const u32 data1 = rd32_m(m, cur + 0x34u);
            if (data1) {
                if (count == cap) [[unlikely]] {
                    const u32 newCap = cap * 2u;
                    heapBuf.resize(newCap);
                    if (arr == stackBuf) std::memcpy(heapBuf.data(), stackBuf, count * sizeof(SortedObj));
                    arr = heapBuf.data();
                    cap = newCap;
                }
                const u8* const pos = hostp(data1 + 0x14u);
                if (light) {
                    __builtin_prefetch(pos);
                    std::memcpy(&arr[count].z, &data1, 4);
                    arr[count++].obj = cur;
                } else {
                    const float z = m20 * loadF32(pos + 0u) + m21 * loadF32(pos + 4u)
                                  + m22 * loadF32(pos + 8u) + m23;
                    arr[count++] = {z, cur};
                }
            }
        }
        cur = rd32_m(m, cur + 0x0u);
        if (light) {
            __builtin_prefetch(hostp(cur));
            __builtin_prefetch(hostp(cur + 0x20u));
        }
    } while (cur != head);

    if (count == 0u) return;
    if (light) {
        for (u32 i = 0u; i < count; i++) {
            u32 data1;
            std::memcpy(&data1, &arr[i].z, 4);
            const u8* const pos = hostp(data1 + 0x14u);
            arr[i].z = m20 * loadF32(pos + 0u) + m21 * loadF32(pos + 4u) + m22 * loadF32(pos + 8u) + m23;
        }
    }

    if (count > 1u) {
        std::stable_sort(arr, arr + count, [](const SortedObj& a, const SortedObj& b) {
            return a.z < b.z;
        });
    }

    static GuestFn s_fnDispChild = nullptr;
    if (!s_fnDispChild) s_fnDispChild = dispatchLookup(0x80071680u);

    const u32 savedProf = g_profCurFn;
    const u32 savedLr = c.lr;
    for (u32 i = 0u; i < count; i++) {
        const u32 obj = arr[i].obj;
        const u32 disp2 = rd32_m(m, obj + 0x20u);
        if (disp2) {
            c.r[3] = obj;
            c.call(disp2);
            g_profCurFn = savedProf;
        }
        if (rd32_m(m, obj + 0xCu) != 0u) {
            c.r[3] = obj;
            callDirectKeepProf(s_fnDispChild, c);
        }
        if ((i & 31u) == 31u) c.poll();
    }
    c.lr = savedLr;
    g_profCurFn = savedProf;
}

// 0x80065498: CheckRangeOut (1.7-2.6% Core 1 across all stages).
// Wave 38: direct hostp() reads throughout (0 MMIO checks, 0 sub-calls, 0 stack spills).
// Wave 63: body shared with the stg18d_idle_fast path (returns the game's r3).
inline u32 checkRangeOutCore(Ctx& c, u32 obj, float rangeSq) {
    u8* const m = g_mem;
    u8* const objP = hostp(obj);

    const u32 setData = loadBe32(objP + 0x30u);
    if (setData && (loadBe16(hostp(setData) + 0x2u) & 0x8u) != 0u) return 0u;
    if (rangeSq == 0.0f) return 0u;

    const u32 data1 = loadBe32(objP + 0x34u);
    const u8* const pos = hostp(data1 + 0x14u);
    const float ox = loadF32(pos + 0u);
    const float oy = loadF32(pos + 4u);
    const float oz = loadF32(pos + 8u);

    auto inRange = [&](u32 entPtr) -> bool {
        if (!entPtr) return false;
        const u8* const p = hostp(entPtr + 0x14u);
        const float dx = ox - loadF32(p + 0u);
        float d2 = dx * dx;
        if (d2 > rangeSq) return false;
        const float dy = oy - loadF32(p + 4u);
        d2 = dy * dy + d2;
        if (d2 > rangeSq) return false;
        const float dz = oz - loadF32(p + 8u);
        d2 = dz * dz + d2;
        return !(d2 > rangeSq);
    };

    if (s8(rd8_mem(m, 0x801CC168u)) == 0) {
        if (inRange(rd32_mem(m, c.r[13] + 0xFFFF8844u))) return 0u;
    }
    if (inRange(rd32_mem(m, 0x801E7768u))) return 0u;
    if (inRange(rd32_mem(m, 0x801E776Cu))) return 0u;

    storeBe32(objP + 0x10u, 0x80071AF0u);
    return 1u;
}

HLE(sa2bCheckRangeOut) { c.r[3] = checkRangeOutCore(c, c.r[3], float(c.f[1])); }

// Wave 63 (stg18d_idle_fast): two Dry Lagoon MainSubs, stg18D 008DE4 (×≈107 per logic step) and
// 00AB00 (×≈90), the same code with other constants: 800655F4 (CheckRangeOut with the SET range),
// then if the object's timer (+0x4C) is 0, "is player 1 in my cylinder?" (0100911C / 0100AE34); only
// then a sound, an effect and the timer start. Measured 2.7-2.9 µs per call in Wave 62b, nearly all
// call overhead. The idle case (timer 0, player outside) is done here; anything else runs the game's
// own function (which redoes the range test: no side effect while in range).
struct W63Var {
    u32 off;           // MainSub offset in the stg18D text section
    u32 aOff, cOff;    // section 4 constants: height below, radius base
    u32 bOff, dOff;    // section 5 values: height scale, radius scale
    u32 tag;
};
constexpr W63Var kW63Var[2] = {
    {0x8DE4u, 0x250u, 0x244u, 0x9001Cu, 0x90020u, 0x12008DE4u},
    {0xAB00u, 0x310u, 0x304u, 0x990C0u, 0x990C4u, 0x1200AB00u},
};
static u32 s_w63Native = 0u, s_w63Game = 0u, s_w63RangeOut = 0u, s_w63Runs = 0u;

// Returns true if the call was fully done here.
inline bool w63Idle(Ctx& c, u32 obj, const W63Var& v) {
    u8* const m = g_mem;
    if (rd32_m(m, obj + 0x4Cu) != 0u) return false;
    g_profCurFn = v.tag;
    // 800655F4: range from the SET entry (+0xC), else the default one (r2-0x71B8).
    const u32 setData = rd32_m(m, obj + 0x30u);
    const float rangeSq = setData ? loadF32(hostp(setData + 0xCu)) : loadF32(hostp(c.r[2] + 0xFFFF8E48u));
    if (checkRangeOutCore(c, obj, rangeSq)) {
        s_w63RangeOut++;
        return true;
    }
    // 0100911C / 0100AE34, same order and float steps.
    const u32 pl = rd32_mem(m, 0x801E7768u);
    if (!pl) return false;
    const u8* const pp = hostp(pl + 0x14u);
    const u8* const d1p = hostp(rd32_m(m, obj + 0x34u));
    const u32 sec4 = g_relBase[18][4], sec5 = g_relBase[18][5];
    const float oy = loadF32(d1p + 0x18u);
    const float py = loadF32(pp + 4u);
    const float lowY = oy - loadF32(hostp(sec4 + v.aOff));
    if (!(lowY <= py)) return true;
    const float f5 = loadF32(hostp(sec4 + v.cOff)) + loadF32(d1p + 0x20u);
    const float hs = loadF32(hostp(sec5 + v.bOff)) * f5;
    const float highY = oy + hs;
    if (!(py <= highY)) return true;
    const float dx = loadF32(pp + 0u) - loadF32(d1p + 0x14u);
    const float dz = loadF32(pp + 8u) - loadF32(d1p + 0x1Cu);
    const float rr = loadF32(hostp(sec5 + v.dOff)) * f5;
    const float dx2 = dx * dx;
    const float dz2 = dz * dz;
    const float d2 = dx2 + dz2;
    const float rr2 = rr * rr;
    if (!(d2 < rr2)) return true;
    return false;  // player inside: the game's own reaction
}

// 0x80071A40: RunObjectListMain (1.3-2.3% Core 1 across all stages).
// Fast circular linked-list dispatch without guest stack spills or per-node poll().
// Wave 58: "[mainsub]" measurement. Every 9th run of each list (8th before Wave 75: in step with the A/B groups) times each MainSub and the
// children run, and every 3 s logs the per-list time and the 16 costliest functions per sampled
// logic step (the data for the next logic wave). config.ini mainsub_profile.
namespace {
struct MainBucket { u32 fn; u32 calls; u32 us; };
constexpr u32 kMainBuckets = 256u;
MainBucket s_mainTab[kMainBuckets];
u32 s_mainSeq[16];
u32 s_mainSampled = 0u;
u32 s_mainListUs[16];
u32 s_mainListObjs[16];
u32 s_mainListN[16];
u64 s_mainLastLogUs = 0u;

inline void mainAccount(u32 fn, u32 us) {
    const u32 h = (fn >> 2) * 2654435761u;
    for (u32 i = 0; i < kMainBuckets; i++) {
        MainBucket& b = s_mainTab[(h + i) & (kMainBuckets - 1u)];
        if (b.fn == fn) { b.calls++; b.us += us; return; }
        if (b.fn == 0u) { b.fn = fn; b.calls = 1u; b.us = us; return; }
    }
}

void mainMaybeLog() {
    const u64 now = sceKernelGetProcessTimeWide();
    if (s_mainLastLogUs == 0u) { s_mainLastLogUs = now; return; }
    if (now - s_mainLastLogUs < 3000000u || s_mainSampled == 0u) return;
    MainBucket all[kMainBuckets];
    u32 nAll = 0u;
    for (u32 i = 0; i < kMainBuckets; i++) {
        if (s_mainTab[i].fn) all[nAll++] = s_mainTab[i];
    }
    const u32 nTop = nAll < 16u ? nAll : 16u;
    std::partial_sort(all, all + nTop, all + nAll,
                      [](const MainBucket& x, const MainBucket& y) { return x.us > y.us; });
    const double f = double(s_mainSampled);
    std::string out;
    char buf[112];
    std::snprintf(buf, sizeof(buf), "[mainsub] %u sampled steps | lists:", s_mainSampled);
    out += buf;
    for (u32 l = 0; l < 16u; l++) {
        if (!s_mainListObjs[l]) continue;
        const double fl = double(s_mainListN[l] ? s_mainListN[l] : 1u);
        std::snprintf(buf, sizeof(buf), " l%u=%.2fms/%.0fobj", l, double(s_mainListUs[l]) / 1000.0 / fl,
                      double(s_mainListObjs[l]) / fl);
        out += buf;
    }
    out += " |";
    for (u32 i = 0; i < nTop; i++) {
        char nm[64];
        if (all[i].fn == 0x800708D8u) std::snprintf(nm, sizeof(nm), "children");
        else vitaFormatGuestFn(all[i].fn, nm, sizeof(nm));
        std::snprintf(buf, sizeof(buf), " %s:%.0fus(x%.1f)", nm, double(all[i].us) / f, double(all[i].calls) / f);
        out += buf;
    }
    out += "\n";
    log("%s", out.c_str());
    std::memset(s_mainTab, 0, sizeof(s_mainTab));
    std::memset(s_mainListUs, 0, sizeof(s_mainListUs));
    std::memset(s_mainListObjs, 0, sizeof(s_mainListObjs));
    std::memset(s_mainListN, 0, sizeof(s_mainListN));
    s_mainSampled = 0u;
    s_mainLastLogUs = now;
}
}  // namespace

HLE(sa2bRunObjectListMain) {
    u8* const m = g_mem;
    const u32 list = c.r[3];
    const u32 listAddr = 0x801FCEB8u + ((c.r[3] << 2) & 0xFFFFFFFCu);
    u32 head = rd32_mem(m, listAddr);
    if (!head) return;
    const bool sample = g_vitaMainSubProf && list < 16u && ((s_mainSeq[list]++ % 9u) == 0u);
    const u32 tList0 = sample ? sceKernelGetProcessTimeLow() : 0u;
    u32 objs = 0u;

    static GuestFn s_fnRunChild = nullptr;
    if (!s_fnRunChild) s_fnRunChild = dispatchLookup(0x800708D8u);

    const u32 curFnSlot = c.r[13] + 0xFFFF8788u;
    const u32 savedProf = g_profCurFn;
    const u32 savedLr = c.lr;
    // Wave 63 (stg18d_idle_fast): the two Dry Lagoon MainSubs handled natively when idle.
    u32 cur_for_w63 = 0u;
    u32 w63Fn0 = 0xFFFFFFFFu, w63Fn1 = 0xFFFFFFFFu;
    if (g_vitaStg18dIdleFast && g_relLinked[18].load(std::memory_order_relaxed) && g_relBase[18][1] &&
        g_relBase[18][4] && g_relBase[18][5]) {
        w63Fn0 = g_relBase[18][1] + kW63Var[0].off;
        w63Fn1 = g_relBase[18][1] + kW63Var[1].off;
    }
    auto runMain = [&](u32 fn) {
        if (fn == w63Fn0 || fn == w63Fn1) [[unlikely]] {
            if (w63Idle(c, cur_for_w63, kW63Var[fn == w63Fn0 ? 0 : 1])) {
                s_w63Native++;
                return;
            }
            s_w63Game++;
            c.r[3] = cur_for_w63;
        }
        if (g_pmuOn && fn == 0x8009F8A0u) [[unlikely]] {  // Wave 72: the player task, counted apart
            PmuScope scope(PMU_MAIN_8009F8A0);
            c.call(fn);
            return;
        }
        c.call(fn);
    };
    const bool light = g_vitaLightLoops;  // Wave 75
    const PerfLoopTimer loopTimer(PERF_LOOP_LOGIC);
    u32 cur = head;
    u32 iter = 0u;
    for (;;) {
        const u32 fn = rd32_m(m, cur + 0x10u);
        const u32 next = rd32_m(m, cur + 0x0u);
        if (light) w75::prefetchNext(next);
        wr32_mem(m, curFnSlot, fn);
        if (fn) {
            c.r[3] = cur;
            cur_for_w63 = cur;
            if (sample) [[unlikely]] {
                const u32 t0 = sceKernelGetProcessTimeLow();
                runMain(fn);
                mainAccount(fn, sceKernelGetProcessTimeLow() - t0);
                objs++;
            } else {
                runMain(fn);
            }
            g_profCurFn = savedProf;
        }
        wr32_mem(m, curFnSlot, 0u);
        if (rd32_m(m, cur + 0xCu) != 0u) {
            c.r[3] = cur;
            if (sample) [[unlikely]] {
                const u32 t0 = sceKernelGetProcessTimeLow();
                callDirectKeepProf(s_fnRunChild, c);
                mainAccount(0x800708D8u, sceKernelGetProcessTimeLow() - t0);
            } else {
                callDirectKeepProf(s_fnRunChild, c);
            }
        }
        if (next == head) break;
        head = rd32_mem(m, listAddr);
        if (!head) break;
        cur = next;
        if ((++iter & 63u) == 0u) c.poll();
    }
    c.lr = savedLr;
    g_profCurFn = savedProf;
    if ((++s_w63Runs % 1440u) == 0u && (s_w63Native | s_w63Game | s_wideFixes)) {
        log("[w63] stg18D idle MainSubs: %u done natively, %u by the game (%u range-outs) | wide_cull: bounds "
            "rewidened %u times, factor %.3f\n",
            s_w63Native, s_w63Game, s_w63RangeOut, s_wideFixes, double(s_wideKApplied));
        s_w63Native = s_w63Game = s_w63RangeOut = s_wideFixes = 0u;
    }
    if (sample) [[unlikely]] {
        s_mainListUs[list] += sceKernelGetProcessTimeLow() - tList0;
        s_mainListObjs[list] += objs;
        if (++s_mainListN[list] > s_mainSampled) s_mainSampled = s_mainListN[list];
        mainMaybeLog();
    }
}

// 0x8000F748: ResetCollisionInfo (1.4-2.0% Core 1 in Dry Lagoon & Iron Gate).
// Direct host-pointer reset of CollisionInfo, CollisionData flags, and 16 hit slots.
HLE(sa2bResetCollisionInfo) {
    u8* const m = g_mem;
    const u32 data1 = rd32_m(m, c.r[3] + 0x34u);
    const u32 colInfo = rd32_m(m, data1 + 0x2Cu);
    u8* const ci = hostp(colInfo);

    const u16 count = u16((u16(ci[6]) << 8) | ci[7]);
    const u32 colArr = (u32(ci[12]) << 24) | (u32(ci[13]) << 16) | (u32(ci[14]) << 8) | ci[15];

    ci[2] = 0u;
    ci[3] = 0u;
    ci[5] &= 0xC0u;  // big-endian u16 at +0x04 &= 0xFFC0
    ci[0xA0] = 0xFFu;
    ci[0xA1] = 0xFFu;
    ci[0xA2] = 0xFFu;
    ci[0xA3] = 0xFFu;
    ci[0xA4] = 0u;
    ci[0xA5] = 0u;
    ci[0xA6] = 0u;
    ci[0xA7] = 0u;

    if (count) {
        u8* p = hostp(colArr);
        for (u32 i = 0u; i < count; i++, p += 0x30u) {
            p[3] &= 0xEFu;
        }
    }

    u8* h = ci + 0x10u;
    if (g_vitaLightLoops) [[likely]] {  // Wave 75
        w75::resetHits(h);
        return;
    }
    for (u32 i = 0u; i < 16u; i++, h += 8u) {
        h[0] = 0xFFu;
        h[1] = 0xFFu;
        h[3] &= 0xFCu;  // big-endian u16 at +0x02 &= 0xFFFC
        h[4] = 0u;
        h[5] = 0u;
        h[6] = 0u;
        h[7] = 0u;
    }
}

// 0x800132C0: VecToAngles (1.3-1.7% Core 1 in Dry Lagoon).
// Wave 37: fastAtan2Bams minimax polynomial + direct sin/cos table lookup.
HLE(sa2bVecToAngles) {
    u8* const m = g_mem;
    const u32 outX = c.r[3];
    const u32 outY = c.r[4];
    const float x = float(c.f[1]);
    const float y = float(c.f[2]);
    const float z = float(c.f[3]);

    const s32 rotY = fastAtan2Bams(x, z);
    wr32_m(m, outY, u32(rotY));

    const u32 tblOff = 0x802D7758u + ((u32(rotY) & 0xFFFFu) << 3);
    float denom;
    s32 rotX;
    if (((u32(rotY) + 0x2000u) & 0x4000u) == 0u) {
        denom = rdf32f_mem(m, tblOff + 4u);  // cos
        rotX = fastAtan2Bams(-y * denom, z);
    } else {
        denom = rdf32f_mem(m, tblOff + 0u);  // sin
        rotX = fastAtan2Bams(-y * denom, x);
    }

    if (denom < 0.0f) {
        rotX = s32(s16(u16(u32(rotX) + 0x8000u)));
    }
    wr32_m(m, outX, u32(rotX));
}

// ============================================================================
// Wave 36: Native DOL Collision Broadphase (0x800D1020) + Dry Lagoon REL HLE
// ============================================================================

// 0x800D1020: CollectDynamicCollisionTris (0.44-1.5% Core 1 across stages).
// Walks dynamic collision meshes' sorted-by-Z linked lists and collects triangles
// overlapping the query sphere into 0x8028F998 (up to 0xC0 = 192 entries).
HLE(sa2bColCollectDynamicTris) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u32 qAddr = c.r[3];
    const u8* const qp = hostp(qAddr);

    wr32_mem(m, r13 + 0xFFFF88A8u, 0u);
    const float vx = loadF32(qp + 0x10u);
    const float vy = loadF32(qp + 0x14u);
    const float vz = loadF32(qp + 0x18u);
    const float qRad = loadF32(qp + 0x0u) + std::sqrt(vx * vx + vy * vy + vz * vz);
    const float qRadSq = qRad * qRad;
    const float qx = loadF32(qp + 0x4u);
    const float qy = loadF32(qp + 0x8u);
    const float qz = loadF32(qp + 0xCu);

    // Call f_80023808(f1=qx, f2=qy, f3=qz, f4=qRad) — updates active broadphase mesh list.
    static GuestFn s_fnColSetup = nullptr;
    if (!s_fnColSetup) s_fnColSetup = dispatchLookup(0x80023808u);
    // Wave 55: measurement only (calls, setup / walk time, nodes visited) for the next collision wave.
    static u32 s_ccCalls = 0u, s_ccSetupUs = 0u, s_ccWalkUs = 0u;
    static u64 s_ccNodes = 0u, s_ccTris = 0u;
    const u32 ccT0 = sceKernelGetProcessTimeLow();
    c.f[1] = double(qx);
    c.f[2] = double(qy);
    c.f[3] = double(qz);
    c.f[4] = double(qRad);
    callDirectKeepProf(s_fnColSetup, c);
    const u32 ccT1 = sceKernelGetProcessTimeLow();
    s_ccSetupUs += ccT1 - ccT0;

    u32 outPtr = 0x8028F998u;
    u32 totalCnt = 0u;
    const s32 activeN = s32(s16(rd16_mem(m, r13 + 0xFFFF865Cu)));
    const u32 activeList = rd32_mem(m, r13 + 0xFFFF860Cu);
    u32 mesh = rd32_mem(m, r13 + 0xFFFF88C8u);
    u32 pollCnt = 0u;

    while (mesh != 0u) {
        u8* const mp = hostp(mesh);
        storeBe32(mp + 0x1Cu, 0u);
        storeBe32(mp + 0x24u, 0u);

        bool matched = false;
        if (activeN > 0) {
            const u32 meshId = loadBe32(mp + 0x8u);
            const u8* ap = hostp(activeList);
            for (s32 i = 0; i < activeN; i++, ap += 0xCu) {
                if (loadBe32(ap + 0x4u) == meshId) {
                    matched = true;
                    break;
                }
            }
        }
        if (!matched) {
            mesh = loadBe32(mp + 0x0u);
            continue;
        }

        const float meshR = loadF32(mp + 0x28u);
        const float zMin = (qz - meshR) - qRad;
        const float zMax = qRad + (qz + meshR);
        const u32 headTri = loadBe32(mp + 0x10u);
        const u32 tailTri = loadBe32(mp + 0x14u);

        auto pushTri = [&](u32 tri) -> bool {
            if (loadBe32(mp + 0x1Cu) == 0u) storeBe32(mp + 0x1Cu, outPtr);
            storeBe32(mp + 0x24u, loadBe32(mp + 0x24u) + 1u);
            wr32_mem(m, outPtr, tri);
            outPtr += 4u;
            totalCnt++;
            wr32_mem(m, r13 + 0xFFFF88A8u, totalCnt);
            return totalCnt == 0xC0u;
        };

        if (g_vitaColLinkFlat) {
            // Wave 58: same walk over the link-time copy (no pointer chasing in cold memory).
            const w58::LinkCopy* lc = w58Copy(mesh);
            if (lc != nullptr && w58::matches(*lc, headTri, tailTri, loadBe32(mp + 0xCu), w58Host())) {
                s_w58CcUse++;
                if (w58::collect(*lc, qx, qy, qz, qRadSq, zMin, zMax, pushTri, pollCnt)) goto done_collect;
                c.poll();
                mesh = loadBe32(mp + 0x0u);
                continue;
            }
            s_w58CcMiss++;
        }

        u32 tri = headTri;
        if (loadF32(hostp(headTri) + 0x10u) < zMin && loadF32(hostp(tailTri) + 0x10u) > zMax) {
            while (tri != 0u && loadF32(hostp(tri) + 0x10u) <= zMin) {
                tri = loadBe32(hostp(tri) + 0x0u);
                if (tri) __builtin_prefetch(hostp(tri), 0, 0);
                if ((++pollCnt & 127u) == 0u) [[unlikely]] c.poll();
            }
        }

        if (tri != 0u && loadF32(hostp(tri) + 0x10u) > zMin) {
            while (tri != 0u) {
                const u8* const tp = hostp(tri);
                if (!(loadF32(tp + 0x10u) < zMax)) break;
                const u32 nextT = loadBe32(tp + 0x0u);
                if (nextT) __builtin_prefetch(hostp(nextT), 0, 0);
                const float rSum = qRadSq + loadF32(tp + 0x14u);
                const float dx = loadF32(tp + 0x8u) - qx;
                float d2 = dx * dx;
                if (!(d2 > rSum)) {
                    const float dy = loadF32(tp + 0xCu) - qy;
                    d2 += dy * dy;
                    if (!(d2 > rSum)) {
                        const float dz = loadF32(tp + 0x10u) - qz;
                        d2 += dz * dz;
                        if (!(d2 > rSum)) {
                            if (pushTri(tri)) goto done_collect;
                        }
                    }
                }
                tri = nextT;
                if ((++pollCnt & 127u) == 0u) [[unlikely]] c.poll();
            }
        } else {
            tri = tailTri;
            while (tri != 0u) {
                const u8* const tp = hostp(tri);
                if (!(loadF32(tp + 0x10u) > zMin)) break;
                const u32 prevT = loadBe32(tp + 0x4u);
                if (prevT) __builtin_prefetch(hostp(prevT), 0, 0);
                const float rSum = qRadSq + loadF32(tp + 0x14u);
                const float dx = loadF32(tp + 0x8u) - qx;
                float d2 = dx * dx;
                if (!(d2 > rSum)) {
                    const float dy = loadF32(tp + 0xCu) - qy;
                    d2 += dy * dy;
                    if (!(d2 > rSum)) {
                        const float dz = loadF32(tp + 0x10u) - qz;
                        d2 += dz * dz;
                        if (!(d2 > rSum)) {
                            if (pushTri(tri)) goto done_collect;
                        }
                    }
                }
                tri = prevT;
                if ((++pollCnt & 127u) == 0u) [[unlikely]] c.poll();
            }
        }
        mesh = loadBe32(mp + 0x0u);
    }

done_collect:
    c.r[3] = totalCnt;
    s_ccWalkUs += sceKernelGetProcessTimeLow() - ccT1;
    s_ccNodes += pollCnt;
    s_ccTris += totalCnt;
    if (++s_ccCalls == 2400u) {
        log("[hle] colcollect: 2400 calls | setup(80023808) %.1f us/call, walk %.1f us/call | nodes %.1f/call, tris %.1f/call\n",
            double(s_ccSetupUs) / 2400.0, double(s_ccWalkUs) / 2400.0, double(s_ccNodes) / 2400.0,
            double(s_ccTris) / 2400.0);
        s_ccCalls = 0u; s_ccSetupUs = 0u; s_ccWalkUs = 0u; s_ccNodes = 0u; s_ccTris = 0u;
    }
}

// stg18D.rel:0x010028EC — Dry Lagoon animated object/oasis-wave node update (3.46% Core 1, #1 hotspot!).
// Replaces 3 njSin + njPushMatrix + njUnitMatrix + njTranslate + njRotateY + njRotateX + njCalcPointEx
// + njPopMatrix + sa2bVecToAngles calls with direct 3D rotation math + native atan2f.
REL_HLE(stg18D_0028EC) {
    const u32 sec4 = g_relBase[18][4];
    if (!sec4) [[unlikely]] return false;

    u8* const m = g_mem;
    const u32 node = c.r[3];
    u8* const np = hostp(node);
    const u32 parent = loadBe32(np + 0x38u);
    const u32 data1 = rd32_m(m, parent + 0x34u);
    const u8* const d1p = hostp(data1);

    const u32 frame = rd32_mem(m, 0x801CC1E4u);
    const u32 t = frame + loadBe32(np + 0x4u);
    const u8* const scTbl = hostp(0x802D7758u);
    auto njSin = [scTbl](u32 ang) -> float { return loadF32(scTbl + ((ang << 3) & 0x7FFF8u)); };

    const float baseY = loadF32(d1p + 0x20u);
    const float s0 = njSin(t * loadBe32(np + 0x24u));
    const float kA4 = loadF32(hostp(sec4 + 0xA4u));
    const float kA0 = loadF32(hostp(sec4 + 0xA0u));
    const float yVal = (kA0 * baseY) + (kA4 * (baseY * s0));

    const float angScale = float(s32(loadBe32(d1p + 0x8u)));
    const u32 angX = u32(s32(angScale * njSin(t * loadBe32(np + 0x28u))));
    const u32 angY = u32(s32(angScale * njSin(t * loadBe32(np + 0x2Cu))));

    const float v = loadF32(hostp(sec4 + 0xA8u));
    const float oldX = loadF32(np + 0x8u);
    const float oldY = loadF32(np + 0xCu);
    const float oldZ = loadF32(np + 0x10u);

    // Direct Translate(d1p+0x14) * RotateY(angY) * RotateX(angX) * (v, yVal, v)
    const u8* const qY = scTbl + ((angY << 3) & 0x7FFF8u);
    const float sy = (angY & 0xFFFFu) ? loadF32(qY) : 0.0f;
    const float cy = (angY & 0xFFFFu) ? loadF32(qY + 4u) : 1.0f;
    const u8* const qX = scTbl + ((angX << 3) & 0x7FFF8u);
    const float sx = (angX & 0xFFFFu) ? loadF32(qX) : 0.0f;
    const float cx = (angX & 0xFFFFu) ? loadF32(qX + 4u) : 1.0f;

    const float tx = loadF32(d1p + 0x14u);
    const float ty = loadF32(d1p + 0x18u);
    const float tz = loadF32(d1p + 0x1Cu);

    const float nx = cy * v + (sx * sy) * yVal + (cx * sy) * v + tx;
    const float ny = cx * yVal - sx * v + ty;
    const float nz = -sy * v + (sx * cy) * yVal + (cx * cy) * v + tz;

    storeF32(np + 0x8u, nx);
    storeF32(np + 0xCu, ny);
    storeF32(np + 0x10u, nz);

    // Inline fastAtan2Bams(node+0x14, node+0x18, nx - oldX, ny - oldY, nz - oldZ)
    const float dx = nx - oldX;
    const float dy = ny - oldY;
    const float dz = nz - oldZ;

    const s32 rotY = fastAtan2Bams(dx, dz);
    storeBe32(np + 0x18u, u32(rotY));

    const u8* const qR = scTbl + ((u32(rotY) << 3) & 0x7FFF8u);
    float denom;
    s32 rotX;
    if (((u32(rotY) + 0x2000u) & 0x4000u) == 0u) {
        denom = loadF32(qR + 4u);  // cos
        rotX = fastAtan2Bams(-dy * denom, dz);
    } else {
        denom = loadF32(qR + 0u);  // sin
        rotX = fastAtan2Bams(-dy * denom, dx);
    }
    if (denom < 0.0f) {
        rotX = s32(s16(u16(u32(rotX) + 0x8000u)));
    }
    storeBe32(np + 0x14u, u32(rotX));
    return true;
}

// ============================================================================
// Wave 38: Dry Lagoon hoisted list HLE (stg18D:01002548) + 200Hz Audio IRQ HLEs
// ============================================================================

// stg18D.rel:0x01002548 — Hoists the entire linked-list walk calling stg18D:0028EC.
// Eliminates per-node cross-module PRX indirect calls, per-node c.poll(), and redundant loads.
REL_HLE(stg18D_002548) {
    const u32 sec4 = g_relBase[18][4];
    if (!sec4) [[unlikely]] return false;

    u8* const m = g_mem;
    const u32 obj = c.r[3];
    u32 node = rd32_m(m, obj + 0x40u);

    static GuestFn s_fnCheckRange = nullptr;
    if (!s_fnCheckRange) s_fnCheckRange = dispatchLookup(0x800655F4u);
    c.r[3] = obj;
    callDirectKeepProf(s_fnCheckRange, c);
    if (s32(c.r[3]) != 0 || node == 0u) return true;

    const u32 frame = rd32_mem(m, 0x801CC1E4u);
    // Wave 39: Purely cosmetic flocking birds/butterflies/fish — update at 30 Hz (matching 30 FPS display).
    if ((frame & 1u) != 0u) return true;
    const u8* const scTbl = hostp(0x802D7758u);
    const float kA4 = loadF32(hostp(sec4 + 0xA4u));
    const float kA0 = loadF32(hostp(sec4 + 0xA0u));
    const float v = loadF32(hostp(sec4 + 0xA8u));

    u32 cnt = 0u;
    while (node != 0u) {
        u8* const np = hostp(node);
        const u32 nextNode = loadBe32(np + 0x34u);
        if (nextNode) __builtin_prefetch(hostp(nextNode), 0, 0);

        const u32 parent = loadBe32(np + 0x38u);
        const u32 data1 = loadBe32(hostp(parent) + 0x34u);
        const u8* const d1p = hostp(data1);

        const u32 t = frame + loadBe32(np + 0x4u);
        const float baseY = loadF32(d1p + 0x20u);
        const float s0 = loadF32(scTbl + (((t * loadBe32(np + 0x24u)) << 3) & 0x7FFF8u));
        const float yVal = (kA0 * baseY) + (kA4 * (baseY * s0));

        const float angScale = float(s32(loadBe32(d1p + 0x8u)));
        const float s1 = loadF32(scTbl + (((t * loadBe32(np + 0x28u)) << 3) & 0x7FFF8u));
        const float s2 = loadF32(scTbl + (((t * loadBe32(np + 0x2Cu)) << 3) & 0x7FFF8u));
        const u32 angX = u32(s32(angScale * s1));
        const u32 angY = u32(s32(angScale * s2));

        const float oldX = loadF32(np + 0x8u);
        const float oldY = loadF32(np + 0xCu);
        const float oldZ = loadF32(np + 0x10u);

        const u8* const qY = scTbl + ((angY << 3) & 0x7FFF8u);
        const float sy = (angY & 0xFFFFu) ? loadF32(qY) : 0.0f;
        const float cy = (angY & 0xFFFFu) ? loadF32(qY + 4u) : 1.0f;
        const u8* const qX = scTbl + ((angX << 3) & 0x7FFF8u);
        const float sx = (angX & 0xFFFFu) ? loadF32(qX) : 0.0f;
        const float cx = (angX & 0xFFFFu) ? loadF32(qX + 4u) : 1.0f;

        const float tx = loadF32(d1p + 0x14u);
        const float ty = loadF32(d1p + 0x18u);
        const float tz = loadF32(d1p + 0x1Cu);

        const float nx = cy * v + (sx * sy) * yVal + (cx * sy) * v + tx;
        const float ny = cx * yVal - sx * v + ty;
        const float nz = -sy * v + (sx * cy) * yVal + (cx * cy) * v + tz;

        storeF32(np + 0x8u, nx);
        storeF32(np + 0xCu, ny);
        storeF32(np + 0x10u, nz);

        const float dx = nx - oldX;
        const float dy = ny - oldY;
        const float dz = nz - oldZ;

        const s32 rotY = fastAtan2Bams(dx, dz);
        storeBe32(np + 0x18u, u32(rotY));

        const u8* const qR = scTbl + ((u32(rotY) << 3) & 0x7FFF8u);
        float denom;
        s32 rotX;
        if (((u32(rotY) + 0x2000u) & 0x4000u) == 0u) {
            denom = loadF32(qR + 4u);
            rotX = fastAtan2Bams(-dy * denom, dz);
        } else {
            denom = loadF32(qR + 0u);
            rotX = fastAtan2Bams(-dy * denom, dx);
        }
        if (denom < 0.0f) {
            rotX = s32(s16(u16(u32(rotX) + 0x8000u)));
        }
        storeBe32(np + 0x14u, u32(rotX));

        node = nextNode;
        if ((++cnt & 63u) == 0u) [[unlikely]] c.poll();
    }
    return true;
}

// 0x8013E8E0: 200Hz audio driver pitch-bias reset (#1 IRQ hotspot, 1.5% Core 1 globally).
HLE(sa2bAudioResetPitchBias) {
    u8* const p = hostp(c.r[3]);
    if (loadBe32(p) == 0u) return;
    u8* ch = p + 0xC0u;
    for (u32 i = 0u; i < 16u; i++, ch += 0x44u) {
        storeBe32(ch + 0xCu, loadBe32(ch) - 0x2000u);
    }
}

// 0x800F9A94: AXSetVoiceMix (0.5-0.7% Core 1 globally in 200Hz AI IRQ).
// Atomic on Core 1 (no poll), replaces 18 rd16_m/wr16_m + OSDisable/RestoreInterrupts.
HLE(AXSetVoiceMix) {
    u8* const m = g_mem;
    u8* const vpb = hostp(c.r[3]);
    const u8* const mix = hostp(c.r[4]);
    std::memcpy(vpb + 0x14Au, mix, 0x24u);

    auto nz = [&](u32 off) -> bool { return (mix[off] | mix[off + 1u]) != 0u; };
    u16 ctrl = 0u;
    if (rd32_mem(m, c.r[13] + 0xFFFF8C44u) == 4u) {
        if (nz(0x08u) || nz(0x0Cu)) ctrl |= 0x1u;
        if (nz(0x10u) || nz(0x14u)) ctrl |= 0x10u;
        if (nz(0x02u) || nz(0x06u) || nz(0x0Au) || nz(0x0Eu) || nz(0x22u) || nz(0x12u) || nz(0x16u)) ctrl |= 0x8u;
    } else {
        if (nz(0x08u) || nz(0x0Cu)) ctrl |= 0x1u;
        if (nz(0x10u) || nz(0x14u)) ctrl |= 0x2u;
        if (nz(0x1Cu) || nz(0x20u) || nz(0x18u)) ctrl |= 0x4u;
        if (nz(0x02u) || nz(0x06u) || nz(0x1Eu) || nz(0x0Au) || nz(0x0Eu) || nz(0x22u) || nz(0x12u) || nz(0x16u) || nz(0x1Au)) ctrl |= 0x8u;
    }
    storeBe16(vpb + 0x144u, ctrl);
    storeBe32(vpb + 0x1Cu, loadBe32(vpb + 0x1Cu) | 0x12u);
}

// 0x8013BA58: 200Hz audio voice pruning pass (0.7-0.9% Core 1 globally in AI IRQ).
// Inlines f_8013B82C linked-list walks natively; calls f_8013B844/f_8013B8F4 only when freeing a finished track.
HLE(sa2bAudioPruneVoices) {
    u8* const m = g_mem;
    const u32 listHead = c.r[3];
    const float kEps = rdf32f_mem(m, c.r[2] + 0xFFFFACD0u);
    static GuestFn s_fnFind = nullptr, s_fnRemove = nullptr;
    if (!s_fnFind) {
        s_fnFind = dispatchLookup(0x8013B844u);
        s_fnRemove = dispatchLookup(0x8013B8F4u);
    }

    for (;;) {
        u32 node = rd32_m(m, listHead);
        bool restarted = false;
        while (node != 0u) {
            const u32 track = loadBe32(hostp(node) + 4u);
            s32 alive = 0;
            if (track != 0u) {
                u32 vNode = rd32_m(m, track + 0x10u);
                while (vNode != 0u) {
                    const u8* const vnp = hostp(vNode);
                    const u32 voice = loadBe32(vnp + 4u);
                    if (voice != 0u) {
                        const u8* const vp = hostp(voice);
                        alive++;
                        const u32 flags = loadBe32(vp + 0x0u);
                        if (((flags & 0x80000003u) + 0x80000000u) == 2u) {
                            const u32 vpb = loadBe32(vp + 0x34u);
                            if (loadBe16(hostp(vpb) + 0x146u) == 0u ||
                                (s32(loadBe32(vp + 0xD8u)) == 5 && loadF32(vp + 0xACu) < kEps)) {
                                alive--;
                            }
                        }
                    }
                    vNode = loadBe32(vnp + 0u);
                }
            }
            if (alive == 0) {
                if (track == 0u) { restarted = true; break; }
                const u32 owner = loadBe32(hostp(track) + 0xCu);
                const u32 ownerList = owner + 0xA0u;
                if (rd32_m(m, ownerList) == 0u) { restarted = true; break; }
                const u32 drv = rd32_mem(m, c.r[13] + 0xFFFF90E4u);
                wr32_m(m, drv + 0xFBFCu, track);
                c.r[3] = ownerList;
                c.r[4] = 0x8013BCD4u;
                callDirectKeepProf(s_fnFind, c);
                if (c.r[3] != 0u) {
                    c.r[4] = ownerList;
                    c.r[5] = 0x8013BD60u;
                    callDirectKeepProf(s_fnRemove, c);
                }
                restarted = true;
                break;
            }
            node = loadBe32(hostp(node) + 0u);
        }
        if (!restarted) break;
    }
}

// 0x8013E824: 200Hz audio track voice update loop (0.6-0.8% Core 1 globally in AI IRQ).
// Inlines f_8013BDB4 & f_8013C924 linked-list walks without stack spills or per-voice poll().
bool vitaAudioUpdateTracks(Ctx& c);  // Wave A1 (vita_audio_fast.cpp): native per-voice update
HLE(sa2bAudioUpdateTracks) {
    if (vitaAudioUpdateTracks(c)) return;  // config.ini audio_native_voice = 0 falls through
    u8* const m = g_mem;
    const u32 seq = c.r[3];
    if (s32(rd32_m(m, seq)) == 0) return;

    static GuestFn s_fnEnv = nullptr, s_fnVol = nullptr, s_fnPitch = nullptr;
    if (!s_fnEnv) {
        s_fnEnv = dispatchLookup(0x8013C6A4u);
        s_fnVol = dispatchLookup(0x8013C9F8u);
        s_fnPitch = dispatchLookup(0x8013C988u);
    }

    const u8* const seqP = hostp(seq);
    u32 tNode = loadBe32(seqP + 0xA0u);
    while (tNode != 0u) {
        const u8* const tnp = hostp(tNode);
        const u32 track = loadBe32(tnp + 4u);
        const u8* const tp = hostp(track);
        const u32 chOff = u32(tp[2]) * 0x44u;
        const u8* const chP = seqP + chOff;

        u32 vNode = loadBe32(tp + 0x10u);
        while (vNode != 0u) {
            const u8* const vnp = hostp(vNode);
            const u32 voice = loadBe32(vnp + 4u);

            c.r[3] = voice;
            callDirectKeepProf(s_fnEnv, c);

            c.r[3] = voice;
            c.r[4] = seq;
            callDirectKeepProf(s_fnVol, c);

            c.r[3] = voice;
            c.r[4] = loadBe32(chP + 0xCCu);
            c.f[1] = double(loadF32(seqP + 0x24u));
            callDirectKeepProf(s_fnPitch, c);

            vNode = loadBe32(vnp + 0u);
        }
        tNode = loadBe32(tnp + 0u);
    }
}

// ============================================================================
// Wave 39: Conservative Swept-Sphere Collision Pre-Filter (0x800CEE08) +
//          Fast-Path MIXUpdateSettings (0x800FD40C)
// ============================================================================

// 0x800CEE08: Dynamic sphere-vs-triangle collision solver (3.89% Core 1 in Dry Lagoon, 1.7% in Iron Gate).
// Pre-filters node->collectedPtr triangles using exact conservative 3D AABB + swept-segment-to-plane
// rejection (eliminates ~85-95% of non-hitting triangles in <1 us) before delegating ONLY surviving
// triangles to f_800CEE08_orig for 100% bit-exact wall/slope/corner collision physics.
HLE(sa2bColSphereSweep) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    const u32 qAddr = c.r[3];
    const u32 targetId = c.r[4];
    const u8* const qp = hostp(qAddr);

    const float qR = loadF32(qp + 0x0u);
    // Zero the 3 global temp floats at 0x80294AEC..0x80294AF4 (0x80210000+0xFFFFC998+0x90000+0xFFFF8154..5C)
    wrf32_mem(m, 0x80294AF4u, 0.0f);
    wrf32_mem(m, 0x80294AF0u, 0.0f);
    wrf32_mem(m, 0x80294AECu, 0.0f);
    if (qR <= 0.0f) {
        c.r[3] = 0u;
        return;
    }

    wr32_mem(m, r13 + 0xFFFF88ACu, 0u);

    u32 node = rd32_mem(m, r13 + 0xFFFF88C8u);
    while (node != 0u) {
        const u8* np = hostp(node);
        if (loadBe32(np + 8u) == targetId) break;
        node = loadBe32(np + 0u);
    }
    if (node == 0u) {
        c.r[3] = 0u;
        return;
    }

    u8* const np = hostp(node);
    const u32 origCnt = loadBe32(np + 0x24u);
    const u32 origPtr = loadBe32(np + 0x1Cu);
    if (origCnt == 0u || origPtr == 0u) {
        c.r[3] = 0u;
        return;
    }

    static u32 s_swCalls = 0u, s_swZero = 0u, s_swNative = 0u, s_swOrigCalls = 0u, s_swUs = 0u;
    static u64 s_swOrigT = 0u, s_swKeptT = 0u;
    s_swCalls++;
    s_swOrigT += origCnt;

    if (origCnt <= 192u) [[likely]] {
        const float p0x = loadF32(qp + 0x4u);
        const float p0y = loadF32(qp + 0x8u);
        const float p0z = loadF32(qp + 0xCu);
        const float p1x = p0x + loadF32(qp + 0x10u);
        const float p1y = p0y + loadF32(qp + 0x14u);
        const float p1z = p0z + loadF32(qp + 0x18u);

        const float rSafe = qR + 0.25f;
        const float rSafeSq = rSafe * rSafe;
        const float sMinX = std::min(p0x, p1x) - rSafe, sMaxX = std::max(p0x, p1x) + rSafe;
        const float sMinY = std::min(p0y, p1y) - rSafe, sMaxY = std::max(p0y, p1y) + rSafe;
        const float sMinZ = std::min(p0z, p1z) - rSafe, sMaxZ = std::max(p0z, p1z) + rSafe;

        u32 origBuf[192];
        u32 keptBuf[192];
        u32 keptCnt = 0u;
        u8* const ptrHost = hostp(origPtr);

        for (u32 i = 0u; i < origCnt; i++) {
            const u32 tri = loadBe32(ptrHost + i * 4u);
            origBuf[i] = tri;
            const u8* const tp = hostp(tri);
            const float v0x = loadF32(tp + 0x18u), v0y = loadF32(tp + 0x1Cu), v0z = loadF32(tp + 0x20u);
            const float v1x = loadF32(tp + 0x24u), v1y = loadF32(tp + 0x28u), v1z = loadF32(tp + 0x2Cu);
            const float v2x = loadF32(tp + 0x30u), v2y = loadF32(tp + 0x34u), v2z = loadF32(tp + 0x38u);

            // 1) Exact conservative 3D AABB rejection
            if (std::max({v0x, v1x, v2x}) < sMinX || std::min({v0x, v1x, v2x}) > sMaxX) continue;
            if (std::max({v0y, v1y, v2y}) < sMinY || std::min({v0y, v1y, v2y}) > sMaxY) continue;
            if (std::max({v0z, v1z, v2z}) < sMinZ || std::min({v0z, v1z, v2z}) > sMaxZ) continue;

            // 2) Exact conservative swept-segment vs triangle-plane rejection (0 sqrt, 0 div)
            const float e1x = v1x - v0x, e1y = v1y - v0y, e1z = v1z - v0z;
            const float e2x = v2x - v0x, e2y = v2y - v0y, e2z = v2z - v0z;
            const float nx = e1y * e2z - e1z * e2y;
            const float ny = e1z * e2x - e1x * e2z;
            const float nz = e1x * e2y - e1y * e2x;
            const float lenSq = nx * nx + ny * ny + nz * nz;
            if (lenSq > 0.0f) {
                const float d0 = nx * (p0x - v0x) + ny * (p0y - v0y) + nz * (p0z - v0z);
                const float d1 = nx * (p1x - v0x) + ny * (p1y - v0y) + nz * (p1z - v0z);
                if (d0 * d1 > 0.0f) {
                    const float ad0 = std::fabs(d0), ad1 = std::fabs(d1);
                    const float dMin = (ad0 < ad1) ? ad0 : ad1;
                    if (dMin * dMin > rSafeSq * lenSq) continue;
                }
                // 3) Wave 43: Exact conservative 3-edge outward-normal plane rejection (prunes coplanar far tris!)
                auto outEdge = [&](float ax, float ay, float az, float ex, float ey, float ez) -> bool {
                    // Outward edge normal = edge x n (for CCW winding, (e1 x n) points outward from e1)
                    const float enx = ey * nz - ez * ny;
                    const float eny = ez * nx - ex * nz;
                    const float enz = ex * ny - ey * nx;
                    const float eLenSq = enx * enx + eny * eny + enz * enz;
                    const float s0 = enx * (p0x - ax) + eny * (p0y - ay) + enz * (p0z - az);
                    if (s0 <= 0.0f) return false;
                    const float s1 = enx * (p1x - ax) + eny * (p1y - ay) + enz * (p1z - az);
                    if (s1 <= 0.0f) return false;
                    const float sm = (s0 < s1) ? s0 : s1;
                    return (sm * sm > rSafeSq * eLenSq);
                };
                if (outEdge(v0x, v0y, v0z, e1x, e1y, e1z)) continue;
                if (outEdge(v1x, v1y, v1z, v2x - v1x, v2y - v1y, v2z - v1z)) continue;
                if (outEdge(v2x, v2y, v2z, -e2x, -e2y, -e2z)) continue;
            }
            keptBuf[keptCnt++] = tri;
        }

        s_swKeptT += keptCnt;
        if (s_swCalls == 2400u) {
            log("[hle] colsweep: 2400 calls | zero=%u origTris=%.1f keptTris=%.1f (%.0f%% pruned) | native=%u orig=%u "
                "%.1f us/call\n",
                s_swZero, double(s_swOrigT) / 2400.0, double(s_swKeptT) / 2400.0,
                s_swOrigT ? 100.0 * double(s_swOrigT - s_swKeptT) / double(s_swOrigT) : 0.0, s_swNative, s_swOrigCalls,
                (s_swNative + s_swOrigCalls) ? double(s_swUs) / double(s_swNative + s_swOrigCalls) : 0.0);
            s_swCalls = 0u; s_swZero = 0u; s_swOrigT = 0u; s_swKeptT = 0u;
            s_swNative = 0u; s_swOrigCalls = 0u; s_swUs = 0u;
        }

        if (keptCnt == 0u) {
            s_swZero++;
            c.r[3] = 0u;
            return;
        }

        // Wave 54: the solver itself runs natively (vita_w54_kernels.h) on the kept triangles.
        const SceUInt64 swT0 = sceKernelGetProcessTimeWide();
        const w54::Env swEnv{g_mem, kHostMemMask};
        if (g_vitaNativeSweep && !w54::needOrig(swEnv)) [[likely]] {
            const w54::Consts k = w54::loadConsts(swEnv, c.r[2], r13);
            c.r[3] = w54::sweep(swEnv, k, r13, qAddr, keptBuf, s32(keptCnt), c.r[6]);
            s_swNative++;
            s_swUs += u32(sceKernelGetProcessTimeWide() - swT0);
            return;
        }
        s_swOrigCalls++;

        static const GuestFn s_orig = originalOf("sa2bColSphereSweep");
        if (keptCnt < origCnt) {
            for (u32 i = 0u; i < keptCnt; i++) storeBe32(ptrHost + i * 4u, keptBuf[i]);
            storeBe32(np + 0x24u, keptCnt);
            callOrigKeepProf(s_orig, c);
            for (u32 i = 0u; i < origCnt; i++) storeBe32(ptrHost + i * 4u, origBuf[i]);
            storeBe32(np + 0x24u, origCnt);
        } else {
            callOrigKeepProf(s_orig, c);
        }
        s_swUs += u32(sceKernelGetProcessTimeWide() - swT0);
        return;
    }

    static const GuestFn s_orig = originalOf("sa2bColSphereSweep");
    callOrigKeepProf(s_orig, c);
}

// ============================================================================
// Waves 67b/67c: music / voice / effects volumes + music ducking under voices.
// The game mixes its music loud: on the Vita speakers the characters are hard to hear.
// - Every sound goes through the SDK MIX library: 64 channels at 0x802D33E0 (stride 0x58). +0x08 is the
//   input level and +0x1C the fader, both in 0.1 dB. The game sets the input (ADX: f_800FD348); only
//   MIXInitChannel (f_800FC86C) writes the fader, so the fader is ours to offset per category.
// - Categories come from the game's sound manager (work at r13-0x7AF0): its music ADXT at +0x10 and its two
//   voice ADXT at +0x34 / +0x50 (f_800125D8: StartAfs on event_adx_e.afs). ADXT +0x0C is the ADX renderer,
//   renderer +0x02 its channel count and +0x08[] its voice handles, handle +0x18 the MIX channel index
//   (f_80138184 -> f_800FD348). Every other channel (sound effects, movies) counts as effects.
// - Ducking: while a voice ADXT plays (status adxt+1 = 3 playing or 4 decode end), music goes down by N dB
//   in 50 ms, holds 0.3 s after the voice, then comes back in ~0.6 s.
// A changed offset is written as base fader + offset and flagged 0x40000000 (MIX recomputes the mix).
// ============================================================================
std::atomic<int> g_vitaMixMusicDb10{0};  // 0.1 dB offsets (0 = game level)
std::atomic<int> g_vitaMixVoiceDb10{0};
std::atomic<int> g_vitaMixSfxDb10{0};
std::atomic<int> g_vitaMixDuckDb10{0};   // ducking depth, 0 = off

static int mixPctToDb10(int pct) {
    if (pct >= 100) return 0;
    if (pct <= 0) return -960;
    return int(std::lround(200.0 * std::log10(double(pct) / 100.0)));
}

void vitaMixSetLevels(int musicPct, int voicePct, int sfxPct, int duckDb) {
    g_vitaMixMusicDb10.store(mixPctToDb10(std::clamp(musicPct, 0, 100)), std::memory_order_relaxed);
    g_vitaMixVoiceDb10.store(mixPctToDb10(std::clamp(voicePct, 0, 100)), std::memory_order_relaxed);
    g_vitaMixSfxDb10.store(mixPctToDb10(std::clamp(sfxPct, 0, 100)), std::memory_order_relaxed);
    g_vitaMixDuckDb10.store(std::clamp(duckDb, 0, 20) * 10, std::memory_order_relaxed);
}

namespace {
struct MixCatState {
    u32 vpb[64]{};
    s32 base[64]{};
    s32 applied[64]{};
    bool known[64]{};
    bool anyApplied = false;
    s32 duck = 0;      // current duck, 0.1 dB (<= 0)
    u32 hold = 0;      // AI ticks left at full duck after the voice
    u32 duckTicks = 0, ticks = 0, changes = 0;
};
MixCatState s_mixCat;

inline bool mixGuestPtrOk(u32 a) { return a >= 0x80000000u && a < 0x81800000u && (a & 3u) == 0u; }

// Runs at the start of every MIXUpdateSettings (AI interrupt, 200 Hz). Flags changed channels 0x40000000.
void mixApplyCategoryLevels(u8* const m, u32 r13) {
    MixCatState& st = s_mixCat;
    const s32 music = g_vitaMixMusicDb10.load(std::memory_order_relaxed);
    const s32 voice = g_vitaMixVoiceDb10.load(std::memory_order_relaxed);
    const s32 sfx = g_vitaMixSfxDb10.load(std::memory_order_relaxed);
    const s32 duckDepth = g_vitaMixDuckDb10.load(std::memory_order_relaxed);
    if (music == 0 && voice == 0 && sfx == 0 && duckDepth == 0 && !st.anyApplied && st.duck == 0) return;

    u8 cls[64] = {};  // 0 effects, 1 music, 2 voice
    bool voicePlaying = false;
    const u32 work = rd32_mem(m, r13 + 0xFFFF8510u);
    auto markAdxt = [&](u32 adxt, u8 k) {
        if (!mixGuestPtrOk(adxt)) return;
        const u32 rna = rd32_mem(m, adxt + 0xCu);
        if (!mixGuestPtrOk(rna)) return;
        const u32 nch = std::min<u32>(rd8_mem(m, rna + 0x2u), 8u);
        for (u32 i = 0; i < nch; i++) {
            const u32 h = rd32_mem(m, rna + 0x8u + i * 4u);
            if (!mixGuestPtrOk(h)) continue;
            const u32 idx = rd32_mem(m, h + 0x18u);
            if (idx < 64u) cls[idx] = k;
        }
    };
    if (mixGuestPtrOk(work)) {
        markAdxt(rd32_mem(m, work + 0x10u), 1u);
        for (u32 k = 0; k < 2u; k++) {
            const u32 adxt = rd32_mem(m, work + 0x34u + k * 0x1Cu);
            if (!mixGuestPtrOk(adxt)) continue;
            markAdxt(adxt, 2u);
            const s32 stat = s8(rd8_mem(m, adxt + 0x1u));
            if (stat == 3 || stat == 4) voicePlaying = true;
        }
    }

    // Ducking ramp (0.1 dB per tick units; one tick = one AI interrupt, 5 ms).
    st.ticks++;
    if (duckDepth > 0 && voicePlaying) st.hold = 60u;  // 0.3 s
    const bool duckOn = duckDepth > 0 && (voicePlaying || st.hold > 0u);
    if (!voicePlaying && st.hold > 0u) st.hold--;
    const s32 duckTarget = duckOn ? -duckDepth : 0;
    if (st.duck > duckTarget) st.duck = std::max(duckTarget, st.duck - 12);   // down: 6 dB in 25 ms
    else if (st.duck < duckTarget) st.duck = std::min(duckTarget, st.duck + 1);  // up: 6 dB in 0.3 s
    if (st.duck != 0) st.duckTicks++;

    u8* vp = hostp(0x802D33E0u);
    bool any = false;
    for (u32 i = 0; i < 64u; i++, vp += 0x58u) {
        const u32 vpb = loadBe32(vp + 0x0u);
        if (vpb == 0u) {
            st.known[i] = false;
            continue;
        }
        const s32 fader = s32(loadBe32(vp + 0x1Cu));
        if (!st.known[i] || st.vpb[i] != vpb || fader != st.base[i] + st.applied[i]) {
            st.known[i] = true;  // new channel or MIXInitChannel wrote the fader again
            st.vpb[i] = vpb;
            st.base[i] = fader;
            st.applied[i] = 0;
        }
        const s32 want = cls[i] == 1u ? music + st.duck : cls[i] == 2u ? voice : sfx;
        if (want != st.applied[i]) {
            storeBe32(vp + 0x1Cu, u32(st.base[i] + want));
            storeBe32(vp + 0x4u, loadBe32(vp + 0x4u) | 0x40000000u);
            st.applied[i] = want;
            st.changes++;
        }
        if (st.applied[i] != 0) any = true;
    }
    st.anyApplied = any;

    if (st.ticks >= 12000u) {  // 60 s
        log("[mix] levels music %+.1f voice %+.1f effects %+.1f dB, ducking %d dB (%.0f%% of the time), %u channel updates\n",
            double(music) / 10.0, double(voice) / 10.0, double(sfx) / 10.0, int(duckDepth / 10),
            100.0 * double(st.duckTicks) / double(st.ticks), st.changes);
        st.ticks = st.duckTicks = st.changes = 0u;
    }
}
}  // namespace

// 0x800FD40C: MIXUpdateSettings (1.37% Core 1 globally in 200Hz AI IRQ — #1 remaining IRQ hotspot).
// Fast-scans all 64 MIX voice slots via direct hostp(); handles clean & ramp-completion frames
// natively (zero c.poll(), zero MMIO checks) and falls back verbatim when dB recompute or master
// volume ramping is active.
HLE(sa2bMixUpdateSettings) {
    u8* const m = g_mem;
    const u32 r13 = c.r[13];
    static u32 s_mixCalls = 0u, s_mixFast = 0u, s_mixFall = 0u;
    mixApplyCategoryLevels(m, r13);  // Waves 67b/67c

    const s32 masterTarget = s32(rd32_mem(m, r13 + 0xFFFF8CB4u));
    const s32 masterCur = s32(rd32_mem(m, r13 + 0xFFFF8CB0u));
    bool needFallback = (masterTarget != masterCur);

    u8* const base = hostp(0x802D33E0u);
    if (!needFallback) {
        u8* vp = base;
        for (u32 i = 0u; i < 64u; i++, vp += 0x58u) {
            if (loadBe32(vp + 0x0u) == 0u) continue;
            if ((loadBe32(vp + 0x4u) & 0x50000000u) != 0u) {
                needFallback = true;
                break;
            }
        }
    }

    s_mixCalls++;
    if (needFallback) {
        s_mixFall++;
        static const GuestFn s_orig = originalOf("sa2bMixUpdateSettings");
        callOrigKeepProf(s_orig, c);
    } else {
        s_mixFast++;
        u8* vp = base;
        for (u32 i = 0u; i < 64u; i++, vp += 0x58u) {
            const u32 vpbAddr = loadBe32(vp + 0x0u);
            if (vpbAddr == 0u) continue;
            u32 flags = loadBe32(vp + 0x4u);
            if ((flags & 0xA0000000u) == 0u) continue;
            u8* const vpb = hostp(vpbAddr);

            if (flags & 0x20000000u) {
                const u16 tIn = loadBe16(vp + 0x32u);
                storeBe16(vp + 0x30u, tIn);
                flags &= ~0x20000000u;
                storeBe32(vp + 0x4u, flags);
                storeBe16(vpb + 0x19Cu, tIn);
                storeBe16(vpb + 0x19Eu, 0u);
                storeBe32(vpb + 0x1Cu, loadBe32(vpb + 0x1Cu) | 0x200u);
            }
            if (flags & 0x80000000u) {
                static constexpr u32 kSrcOff[9] = {0x36u, 0x3Au, 0x3Eu, 0x42u, 0x46u, 0x4Au, 0x4Eu, 0x52u, 0x56u};
                u16 v[9];
                for (u32 k = 0u; k < 9u; k++) {
                    v[k] = loadBe16(vp + kSrcOff[k]);
                    storeBe16(vp + kSrcOff[k] - 2u, v[k]);
                }
                flags &= ~0x80000000u;
                storeBe32(vp + 0x4u, flags);

                // Write MIX pairs (cur = target, delta = 0) into VPB mix struct (+0x14A..+0x16C)
                // Exact order from dol_16.cpp:690-780: v[0], v[1], v[3], v[4], v[6], v[7], v[8], v[2], v[5]
                static constexpr u32 kOrder[9] = {0u, 1u, 3u, 4u, 6u, 7u, 8u, 2u, 5u};
                u8* mp = vpb + 0x14Au;
                for (u32 k = 0u; k < 9u; k++, mp += 4u) {
                    storeBe16(mp + 0u, v[kOrder[k]]);
                    storeBe16(mp + 2u, 0u);
                }
                u16 ctrl = 0u;
                if (v[3] || v[4] || v[5]) ctrl |= 0x1u;
                if (v[6] || v[7] || v[8]) ctrl |= 0x2u;
                if (v[2] || v[5] || v[8]) ctrl |= 0x4u;
                storeBe16(vpb + 0x144u, ctrl);
                storeBe32(vpb + 0x1Cu, loadBe32(vpb + 0x1Cu) | 0x12u);
            }
        }
    }

    if (s_mixCalls == 2400u) {
        log("[hle] mix: 2400 calls | fast=%u fallback=%u\n", s_mixFast, s_mixFall);
        s_mixCalls = 0u; s_mixFast = 0u; s_mixFall = 0u;
    }
}

// ============================================================================
//  Wave 42: 10 Global GX / Chunk Display HLEs (~10-12% Core 1 across all stages)
// ============================================================================

// 0x80102EF8: GXSetNumChans
HLE(sa2bGXSetNumChans) {
    u8* const gxP = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    const u32 ch = c.r[3] & 0xFFu;
    const u32 oldG = loadBe32(gxP + 0x204u);
    storeBe32(gxP + 0x204u, (oldG & 0xFFFFFF8Fu) | ((c.r[3] << 4) & 0xFF0u));
    u8* p = g_gxFastCur;
    if (p && p + 9u <= g_gxFastEnd) [[likely]] {
        p[0] = 0x10u;
        const u32 hdrBe = __builtin_bswap32(0x00001009u);
        const u32 chBe = __builtin_bswap32(ch);
        std::memcpy(p + 1, &hdrBe, 4);
        std::memcpy(p + 5, &chBe, 4);
        g_gxFastCur = p + 9u;
    } else {
        const u32 chBe = __builtin_bswap32(ch);
        gxEmitXfWords(0x00001009u, reinterpret_cast<const u8*>(&chBe), 4u);
    }
    storeBe32(gxP + 0x4F0u, loadBe32(gxP + 0x4F0u) | 4u);
}

// 0x80105C34: GXSetCurrentMtx / __GXSetMatrixIndex
HLE(sa2bGXSetCurrentMtx) {
    u8* const gxP = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    const bool lo = (s32(c.r[3]) < 5);
    const u8 cpReg = lo ? 0x30u : 0x40u;
    const u32 xfAddr = lo ? 0x1018u : 0x1019u;
    const u8* const valPtr = gxP + (lo ? 0x80u : 0x84u);
    u8* p = g_gxFastCur;
    if (p && p + 15u <= g_gxFastEnd) [[likely]] {
        p[0] = 0x08u;
        p[1] = cpReg;
        std::memcpy(p + 2, valPtr, 4);
        p[6] = 0x10u;
        const u32 xfBe = __builtin_bswap32(xfAddr);
        std::memcpy(p + 7, &xfBe, 4);
        std::memcpy(p + 11, valPtr, 4);
        g_gxFastCur = p + 15u;
    } else {
        const u32 val = loadBe32(valPtr);
        gxWrite(0x08u, 1);
        gxWrite(cpReg, 1);
        gxWrite(val, 4);
        gxWrite(0x10u, 1);
        gxWrite(xfAddr, 4);
        gxWrite(val, 4);
    }
    storeBe16(gxP + 2u, 1u);
}

// 0x8010464C: GXSetTevColorIn
HLE(sa2bGXSetTevColorIn) {
    u8* const gxP = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    u8* const rp = gxP + 0x130u + ((c.r[3] << 2) & 0xFFFFFFFCu);
    u32 v = loadBe32(rp);
    v = (v & 0xFFFF0FFFu) | ((c.r[4] << 12) & 0xFFFFF000u);
    v = (v & 0xFFFFF0FFu) | ((c.r[5] << 8)  & 0xFFFFFF00u);
    v = (v & 0xFFFFFF0Fu) | ((c.r[6] << 4)  & 0xFFFFFFF0u);
    v = (v & 0xFFFFFFF0u) | c.r[7];
    storeBe32(rp, v);
    gxEmitBp(v);
    storeBe16(gxP + 2u, 0u);
}

// 0x801046CC: GXSetTevAlphaIn
HLE(sa2bGXSetTevAlphaIn) {
    u8* const gxP = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    u8* const rp = gxP + 0x170u + ((c.r[3] << 2) & 0xFFFFFFFCu);
    u32 v = loadBe32(rp);
    v = (v & 0xFFFF1FFFu) | ((c.r[4] << 13) & 0xFFFFE000u);
    v = (v & 0xFFFFE3FFu) | ((c.r[5] << 10) & 0xFFFFFC00u);
    v = (v & 0xFFFFFC7Fu) | ((c.r[6] << 7)  & 0xFFFFFF80u);
    v = (v & 0xFFFFFF8Fu) | ((c.r[7] << 4)  & 0xFFFFFFF0u);
    storeBe32(rp, v);
    gxEmitBp(v);
    storeBe16(gxP + 2u, 0u);
}

static inline void gxSetTevOpImpl(Ctx& c, u32 tableOff) {
    u8* const gxP = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8380u));
    u8* const rp = gxP + tableOff + ((c.r[3] << 2) & 0xFFFFFFFCu);
    u32 v = (loadBe32(rp) & 0xFFFBFFFFu) | ((c.r[4] << 18) & 0x40000u);
    if (s32(c.r[4]) <= 1) {
        v = (v & 0xFFCFFFFFu) | ((c.r[6] << 20) & 0xFFF00000u);
        v = (v & 0xFFFCFFFFu) | ((c.r[5] << 16) & 0xFFFF0000u);
    } else {
        v = (v & 0xFFCFFFFFu) | ((c.r[4] << 19) & 0x300000u);
        v = (v & 0xFFFCFFFFu) | 0x30000u;
    }
    v = (v & 0xFFF7FFFFu) | ((c.r[7] << 19) & 0x7F80000u);
    v = (v & 0xFF3FFFFFu) | ((c.r[8] << 22) & 0xFFC00000u);
    storeBe32(rp, v);
    gxEmitBp(v);
    storeBe16(gxP + 2u, 0u);
}

// 0x80104750: GXSetTevColorOp
HLE(sa2bGXSetTevColorOp) { gxSetTevOpImpl(c, 0x130u); }

// 0x80104810: GXSetTevAlphaOp
HLE(sa2bGXSetTevAlphaOp) { gxSetTevOpImpl(c, 0x170u); }

// 0x80104B74: GXSetTevOrder
HLE(sa2bGXSetTevOrder) {
    u8* const m = g_mem;
    u8* const gxP = hostp(rd32_mem(m, c.r[13] + 0xFFFF8380u));
    const u32 stage = c.r[3];
    u32 coord = c.r[4];
    const u32 map = c.r[5];
    const u32 col = c.r[6];
    storeBe32(gxP + 0x49Cu + ((stage << 2) & 0xFFFFFFFCu), map);
    const u32 mNoDis = map & ~0x100u;
    const u32 tmap = (mNoDis < 8u) ? mNoDis : 0u;
    if (s32(coord) >= 8) coord = 0u;
    const u32 cId = (s32(col) == 0xFF) ? 7u : rd32_m(m, 0x801D2AC0u + ((col << 2) & 0xFFFFFFFCu));
    const u32 texEn = (s32(map) != 0xFF && (map & 0x100u) == 0u) ? 1u : 0u;

    const u32 pairIdx = u32(s32(stage) / 2);
    u8* const rp = gxP + 0x100u + ((pairIdx << 2) & 0xFFFFFFFCu);
    u32 v = loadBe32(rp);
    if (stage & 1u) {
        v = (v & 0xFFFF8FFFu) | ((tmap << 12) & 0xFFFFF000u);
        v = (v & 0xFFFC7FFFu) | ((coord << 15) & 0xFFFF8000u);
        v = (v & 0xFFC7FFFFu) | ((cId << 19) & 0xFFF80000u);
        v = (v & 0xFFFBFFFFu) | ((texEn << 18) & 0xFFFC0000u);
    } else {
        v = (v & 0xFFFFFFF8u) | tmap;
        v = (v & 0xFFFFFFC7u) | ((coord << 3) & 0xFFFFFFF8u);
        v = (v & 0xFFFFFC7Fu) | ((cId << 7) & 0xFFFFFF80u);
        v = (v & 0xFFFFFFBFu) | ((texEn << 6) & 0xFFFFFFC0u);
    }
    storeBe32(rp, v);
    gxEmitBp(v);
    storeBe16(gxP + 2u, 0u);
    storeBe32(gxP + 0x4F0u, loadBe32(gxP + 0x4F0u) | 1u);
}

// 0x8011C140: 3x4 matrix transpose (12 raw 32-bit words, zero byte-swapping or PSQ emulation)
HLE(sa2bTransposeMtx3x4) {
    u32 s[12];
    std::memcpy(s, hostp(c.r[5]), 48);
    const u32 d[12] = {
        s[0], s[4], s[8],
        s[1], s[5], s[9],
        s[2], s[6], s[10],
        s[3], s[7], s[11],
    };
    std::memcpy(hostp(c.r[6]), d, 48);
}

// 0x8011C628: Chunk material diffuse color -> GXSetChanMatColor(4, rgba)
HLE(sa2bChunkSetMatDiffuse) {
    if ((((c.r[3] & 0xFFu) - 0x10u) & 1u) == 0u) return;
    u8* const m = g_mem;
    const u8* const dp = hostp(c.r[4]);
    const u16 w0 = loadBe16(dp);
    const u16 w1 = loadBe16(dp + 2);
    u32 r = w1 & 0xFFu;
    u32 g = (w0 >> 8) & 0xFFu;
    u32 b = w0 & 0xFFu;
    u32 a = (w1 >> 8) & 0xFFu;

    const u32 ctrl = rd32_mem(m, c.r[13] + 0xFFFF8E28u);
    auto toU8 = [](float x) -> u32 {
        const int iv = int(x * 256.f);
        return u32(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
    };
    if (ctrl & 0x10u) {
        const u8* const mp = hostp(0x803578B0u);
        a = toU8(loadF32(mp + 0));
        r = toU8(loadF32(mp + 4));
        g = toU8(loadF32(mp + 8));
        b = toU8(loadF32(mp + 12));
    } else if (ctrl & 0x20u) {
        const u8* const mp = hostp(0x803578B0u);
        constexpr float kInv256 = 1.f / 256.f;
        a = toU8(float(a) * kInv256 + loadF32(mp + 0));
        r = toU8(float(r) * kInv256 + loadF32(mp + 4));
        g = toU8(float(g) * kInv256 + loadF32(mp + 8));
        b = toU8(float(b) * kInv256 + loadF32(mp + 12));
    }
    u8* const gxP = hostp(rd32_mem(m, c.r[13] + 0xFFFF8380u));
    gxEmitChanMatColorIdx(gxP, 0u, (r << 24) | (g << 16) | (b << 8) | a);
}

// 0x8011E5E0: 2D textured/colored polygon strip drawer (eliminates 3 PPC calls + 6 MMIO writes per vertex)
HLE(sa2bDrawPolygon2DStrip) {
    u8* const m = g_mem;
    const u32 vtxAddr = c.r[3];
    const s32 count = s32(c.r[4]);
    const s32 textured = s32(c.r[5]);

    // Wave 84: Suppress SA2B's red GameCube B-button quad (0x8017C230, written by f_80010510) at the
    // source when Modern Split + HUD PS Icons are active, and attach the exact per-frame PS icon
    // (coords + live alpha + fade-out hold) directly to the GX FIFO stream (CMD_HUD_PROMPT).
    // The Action Window banner & action text next to it remain 100% untouched!
    if (vtxAddr == kAddrActBtnX0 && count == 4 && textured != 0) [[unlikely]] {
        static uint8_t s_lastHudBtn = kHudBtnNone;
        const VitaControlsConfig ctrlCfg = g_vitaControlsLive.snapshot();
        if (ctrlCfg.controlPreset == 1 && ctrlCfg.controlHints) {
            const u32 gs = rd32_m(m, kAddrGameState);
            const s16 lvl = s16(rd16_m(m, kAddrCurrentLevel));
            const u8 ctrlEn = rd8_m(m, kAddrControllerEnabled);
            const u32 obj1 = rd32_m(m, kAddrMainCharObj1);
            const u32 obj2 = rd32_m(m, kAddrMainCharObj2);
            if (isStageEligibleForControls(gs, lvl, obj1, obj2, ctrlEn)) {
                VitaGameContext ctx{};
                ctx.inActiveStage = true;
                ctx.inChaoWorld = (lvl == 90);
                ctx.charId = rd8_m(m, obj2 + 0x01u);
                const s8 rawCnt = s8(rd8_m(m, obj2 + 0x0Cu));
                const u8 cnt = (rawCnt > 0) ? u8(rawCnt > 8 ? 8 : rawCnt) : 0u;
                ctx.windowCount = cnt;
                ctx.windowSelected = rd8_m(m, obj2 + 0x0Du);
                for (u8 i = 0; i < cnt; ++i) ctx.windowItems[i] = rd8_m(m, obj2 + 0x04u + i);

                const float fx0 = loadF32(hostp(kAddrActBtnX0));
                const float fy0 = loadF32(hostp(kAddrActBtnY0));
                const float fx1 = loadF32(hostp(kAddrActBtnX1));
                const float fy1 = loadF32(hostp(kAddrActBtnY1));
                const float fw = fx1 - fx0;
                const float fh = fy1 - fy0;
                if (fx0 >= 120.f && fx0 <= 624.f && fy0 >= 4.f && fy0 <= 440.f &&
                    fw >= 16.f && fw <= 80.f && fh >= 16.f && fh <= 80.f) {
                    ctx.hudBtnX0 = uint16_t(fx0 + 0.5f);
                    ctx.hudBtnY0 = uint16_t(fy0 + 0.5f);
                    ctx.hudBtnW  = uint8_t(fw + 0.5f);
                    ctx.hudBtnH  = uint8_t(fh + 0.5f);
                    ctx.hudBtnAlpha = uint8_t(rd32_m(m, kAddrActBtnColor) >> 24);
                } else {
                    ctx.hudBtnX0 = 592u; ctx.hudBtnY0 = 40u;
                    ctx.hudBtnW = 32u;   ctx.hudBtnH = 32u;
                    ctx.hudBtnAlpha = uint8_t(rd32_m(m, kAddrActBtnColor) >> 24);
                }
                const uint8_t hudBtn = resolveSyncedHudButton(ctx, ctrlCfg, s_lastHudBtn);
                if (hudBtn != kHudBtnNone) {
                    vitaGxEmitHudPrompt(packVitaPromptAtomWithBtn(ctx, hudBtn));
                    return;
                }
            } else {
                s_lastHudBtn = kHudBtnNone;
            }
        } else {
            s_lastHudBtn = kHudBtnNone;
        }
    }

    const u32 savedLr = c.lr;

    static GuestFn s_fnSetup = nullptr, s_fnTexOn = nullptr, s_fnTexOff = nullptr, s_fnRestore = nullptr;
    if (!s_fnSetup) [[unlikely]] {
        s_fnSetup   = dispatchLookup(0x8011F57Cu);
        s_fnTexOn   = dispatchLookup(0x8011F6FCu);
        s_fnTexOff  = dispatchLookup(0x8011F6D8u);
        s_fnRestore = dispatchLookup(0x8011F720u);
    }
    callDirectKeepProf(s_fnSetup, c);
    callDirectKeepProf(textured ? s_fnTexOn : s_fnTexOff, c);

    u8* const gxP = hostp(rd32_mem(m, c.r[13] + 0xFFFF8380u));
    if (loadBe32(gxP + 0x4F0u) != 0u) [[unlikely]] {
        gxFlushDirtyStateNative(c.r[13], gxP);
    }
    if (loadBe32(gxP + 0x0u) == 0u) storeBe16(gxP + 2u, 1u);

    const u16 nv16 = u16(count & 0xFFFF);
    const size_t nEmit = (count > 0) ? size_t(count) : 0u;
    const size_t need = 3u + nEmit * 24u;
    u8* dst = g_gxFastCur;
    if (!dst || dst + need > g_gxFastEnd) [[unlikely]] {
        dst = gxReserveFast(need);
    }
    const float kScale = loadF32(hostp(c.r[2] + 0xFFFFAAB0u));
    const u8* vp = hostp(vtxAddr);
    if (dst) [[likely]] {
        dst[0] = 0x98u;
        dst[1] = u8(nv16 >> 8);
        dst[2] = u8(nv16 & 0xFFu);
        dst += 3;
        for (size_t i = 0; i < nEmit; i++, vp += 24u, dst += 24u) {
            const float z = kScale / loadF32(vp + 8u);
            storeF32(dst + 0u, loadF32(vp + 0u) * z);
            storeF32(dst + 4u, loadF32(vp + 4u) * z);
            storeF32(dst + 8u, z);
            // ARGB -> RGBA (rotl 8)
            dst[12] = vp[21]; dst[13] = vp[22]; dst[14] = vp[23]; dst[15] = vp[20];
            std::memcpy(dst + 16u, vp + 12u, 8u);
        }
        g_gxFastCur = dst;
    } else {
        gxWrite(0x98u, 1);
        gxWrite(nv16, 2);
        for (size_t i = 0; i < nEmit; i++, vp += 24u) {
            const float z = kScale / loadF32(vp + 8u);
            auto emitF = [](float f) { u32 u; std::memcpy(&u, &f, 4); gxWrite(u, 4); };
            emitF(loadF32(vp + 0u) * z);
            emitF(loadF32(vp + 4u) * z);
            emitF(z);
            const u32 argb = loadBe32(vp + 20u);
            gxWrite((argb << 8) | (argb >> 24), 4);
            gxWrite(loadBe32(vp + 12u), 4);
            gxWrite(loadBe32(vp + 16u), 4);
        }
    }

    callDirectKeepProf(s_fnRestore, c);
    c.lr = savedLr;
}

// ============================================================================
// Wave 50: Dry Lagoon sprite list + drifting particles natively, object display histogram
// ============================================================================

namespace {
u32 s_w50SprCalls = 0u, s_w50SprDrawn = 0u, s_w50SprCulled = 0u;
u32 s_w50DriftCalls = 0u, s_w50DriftParts = 0u;
u64 s_w50LastLogUs = 0u;

void w50MaybeLog() {
    const u64 now = sceKernelGetProcessTimeWide();
    if (s_w50LastLogUs == 0u) { s_w50LastLogUs = now; return; }
    if (now - s_w50LastLogUs < 3000000u) return;
    const double secs = double(now - s_w50LastLogUs) / 1e6;
    log("[hle] sprites: %.0f calls/s drawn=%.0f/s culled=%.0f/s | drift: %.0f calls/s parts=%.0f/s\n",
        double(s_w50SprCalls) / secs, double(s_w50SprDrawn) / secs, double(s_w50SprCulled) / secs,
        double(s_w50DriftCalls) / secs, double(s_w50DriftParts) / secs);
    s_w50SprCalls = s_w50SprDrawn = s_w50SprCulled = 0u;
    s_w50DriftCalls = s_w50DriftParts = 0u;
    s_w50LastLogUs = now;
}
}  // namespace

// 0x80033CE4: view-space billboard sprite list (Dry Lagoon sand/dust: up to 13 % Core 1 self).
// The original runs sa2bMtxMultVec + GXBegin + 24 single-word FIFO stores per sprite; this builds
// the same 99-byte primitive per visible sprite (w50::spriteBuild) and writes it in one go.
// Args: r3 = points (12-byte stride), r4 = count, r5 = ARGB, r6 = flags (0x10 flip U, 0x20 flip V,
// 0x40 top-anchored), f1 = z offset, f2 = half width, f3 = half height.
HLE(sa2bDrawSpriteList) {
    const u32 count = c.r[4];
    if (count > 0x10000u) [[unlikely]] {
        static GuestFn s_orig = nullptr;
        if (!s_orig) s_orig = originalOf("sa2bDrawSpriteList");
        callOrigKeepProf(s_orig, c);
        return;
    }
    u8* const m = g_mem;
    w50::SpriteConsts k;
    k.kZero = loadF32(hostp(c.r[2] + 0xFFFF896Cu));
    k.kOne = loadF32(hostp(c.r[2] + 0xFFFF8980u));
    k.kRatio = loadF32(hostp(c.r[2] + 0xFFFF8968u));
    k.zOff = float(c.f[1]);
    k.halfW = float(c.f[2]);
    k.halfH = float(c.f[3]);
    k.rgba = (c.r[5] << 8) | (c.r[5] >> 24);
    k.flags = c.r[6];
    float mtx[12];
    {
        const u8* mp = hostp(rd32_mem(m, c.r[13] + 0xFFFF8E04u));
        for (int i = 0; i < 12; i++) mtx[i] = loadF32(mp + 4 * i);
    }
    const u8* src = hostp(c.r[3]);
    bool begun = false;
    u32 drawn = 0u;
    alignas(4) u8 tmp[w50::kSpriteBytes];
    for (u32 i = 0; i < count; i++, src += 12u) {
        if (((i + 1u) & 31u) == 0u) [[unlikely]] c.poll();
        if (!w50::spriteBuild(k, mtx, src, tmp)) continue;
        if (!begun) {
            // Same as the first sa2bGXBegin of the original (later ones find the state clean).
            if (g_frameFirstBeginUs == 0) [[unlikely]] g_frameFirstBeginUs = sceKernelGetProcessTimeWide();
            u8* const gxp = hostp(rd32_mem(m, c.r[13] + 0xFFFF8380u));
            if (loadBe32(gxp + 0x4F0u) != 0u) [[unlikely]] gxFlushDirtyStateNative(c.r[13], gxp);
            if (loadBe32(gxp + 0x0u) == 0u) storeBe16(gxp + 2u, 1u);
            begun = true;
        }
        u8* dst = g_gxFastCur;
        if (!dst || dst + w50::kSpriteBytes > g_gxFastEnd) [[unlikely]] dst = gxReserveFast(w50::kSpriteBytes);
        if (dst) [[likely]] {
            std::memcpy(dst, tmp, w50::kSpriteBytes);
            g_gxFastCur = dst + w50::kSpriteBytes;
        } else {
            gxWriteRawBytes(tmp, w50::kSpriteBytes);
        }
        drawn++;
    }
    s_w50SprCalls++;
    s_w50SprDrawn += drawn;
    s_w50SprCulled += count - drawn;
    w50MaybeLog();
}

// Wave 81: 0x800339B0 -> 0x80032E44 -> 0x80033F44 delayed particle billboard renderer
// (4.8% avg, 11.0% peak Core 1 in Pumpkin Hill). Eliminates ~25 redundant GX API calls per
// same-texture particle, culls behind-camera particles before GX state setup, and writes each
// 99-byte quad directly to g_gxFastCur.
namespace {
void sa2bParticleDisplay800339B0(Ctx& c) {
    u8* const m = g_mem;
    const u32 r2 = c.r[2];
    const u32 r13 = c.r[13];

    static GuestFn s_fn11C2BC = nullptr, s_fn11C2B0 = nullptr, s_fn11C310 = nullptr;
    static GuestFn s_fn1179F8 = nullptr, s_fn116E18 = nullptr, s_fn116E34 = nullptr;
    static GuestFn s_fn105850 = nullptr, s_fn1058CC = nullptr;
    static GuestFn s_fn11F6FC = nullptr, s_fn11F6D8 = nullptr, s_fn332E8 = nullptr;
    static bool s_partInit = false;
    if (!s_partInit) [[unlikely]] {
        s_fn11C2BC = dispatchLookup(0x8011C2BCu);
        s_fn11C2B0 = dispatchLookup(0x8011C2B0u);
        s_fn11C310 = dispatchLookup(0x8011C310u);
        s_fn1179F8 = dispatchLookup(0x801179F8u);
        s_fn116E18 = dispatchLookup(0x80116E18u);
        s_fn116E34 = dispatchLookup(0x80116E34u);
        s_fn105850 = dispatchLookup(0x80105850u);
        s_fn1058CC = dispatchLookup(0x801058CCu);
        s_fn11F6FC = dispatchLookup(0x8011F6FCu);
        s_fn11F6D8 = dispatchLookup(0x8011F6D8u);
        s_fn332E8  = dispatchLookup(0x800332E8u);
        s_partInit = true;
    }

    u32 emitter = rd32_mem(m, r13 + 0xFFFF86A8u);
    callDirectKeepProf(s_fn11C2BC, c);
    callDirectKeepProf(s_fn11C310, c);

    const float kZero  = loadF32(hostp(r2 + 0xFFFF896Cu));
    const float kHalf  = loadF32(hostp(r2 + 0xFFFF8978u));
    const float kOne   = loadF32(hostp(r2 + 0xFFFF8980u));
    const float kRatio = loadF32(hostp(r2 + 0xFFFF8968u));
    const u8* const scTbl = hostp(0x802D7758u);

    float mtx[12];
    {
        const u8* const mp = hostp(rd32_mem(m, r13 + 0xFFFF8E04u));
        for (int i = 0; i < 12; i++) mtx[i] = loadF32(mp + 4 * i);
    }

    static constexpr u32 kIdentBe[12] = {
        0x0000803Fu, 0u, 0u, 0u,
        0u, 0x0000803Fu, 0u, 0u,
        0u, 0u, 0x0000803Fu, 0u,
    };

    static u64 s_partDrawn = 0u, s_partCulled = 0u, s_partGxSet = 0u;
    static u32 s_partFrames = 0u;
    u32 fDrawn = 0u, fCulled = 0u, fGxSet = 0u;

    alignas(4) u8 tmp[w81::kParticleQuadBytes];
    u32 iter = 0u;
    while (emitter != 0u) {
        if ((++iter & 15u) == 0u) [[unlikely]] c.poll();
        u32 p = rd32_m(m, emitter + 0x30u);
        if (p != 0u) {
            u32 flags = rd32_m(m, emitter + 0x0u);
            if (loadF32(hostp(emitter + 0x24u)) <= kZero) flags |= 0x400u;

            const u32 blendMode = flags & 3u;
            if (blendMode == 1u) {
                c.r[3] = 0u; c.r[4] = 8u;  callDirectKeepProf(s_fn1179F8, c);
                c.r[3] = 1u; c.r[4] = 10u; callDirectKeepProf(s_fn1179F8, c);
                callDirectKeepProf(s_fn11C2BC, c);
                callDirectKeepProf(s_fn11C310, c);
            } else if (blendMode == 2u) {
                c.r[3] = 0u; c.r[4] = 8u;  callDirectKeepProf(s_fn1179F8, c);
                c.r[3] = 1u; c.r[4] = 6u;  callDirectKeepProf(s_fn1179F8, c);
                callDirectKeepProf(s_fn11C2B0, c);
                callDirectKeepProf(s_fn11C310, c);
            } else {
                callDirectKeepProf(s_fn11C2BC, c);
                callDirectKeepProf(s_fn11C310, c);
            }

            c.r[3] = rd32_m(m, emitter + 4u);
            callDirectKeepProf(s_fn116E18, c);

            const bool texFlag = (flags & 8u) == 0u;
            const bool hasTint = (flags & 0x80u) != 0u;
            const bool hasZOff = (flags & 0x100u) != 0u;

            s32 lastTex = -1;
            bool stateReady = false;
            u32 pIter = 0u;
            while (p != 0u) {
                if ((++pIter & 31u) == 0u) [[unlikely]] c.poll();
                const u8* const pp = hostp(p);
                const s32 texIdx = s32(Ctx::fctiw(double(loadF32(pp + 0x18u)), true));
                if (texIdx >= 0) {
                    const float zVal = hasZOff ? loadF32(pp + 0x38u) : kZero;
                    const float zOff = (hasZOff && zVal != kZero) ? zVal : kZero;
                    const float halfSz = kHalf * loadF32(pp + 0x4u);
                    const u32 angle = loadBe32(pp + 0x0u);
                    u32 argb = loadBe32(pp + 0x14u);

                    // Quick behind-camera check before color tint or GX state setup
                    const float px = loadF32(pp + 8u), py = loadF32(pp + 12u), pz = loadF32(pp + 16u);
                    const float oz = mtx[8] * px + mtx[9] * py + mtx[10] * pz + mtx[11];
                    if (oz > kZero) {
                        fCulled++;
                    } else {
                        if (hasTint) {
                            c.r[3] = argb;
                            c.r[4] = rd32_mem(m, r13 + 0xFFFF8140u);
                            callDirectKeepProf(s_fn332E8, c);
                            argb = c.r[3];
                        }
                        if (w81::particleQuadBuild(scTbl, mtx, kZero, kOne, kRatio,
                                                   pp + 8u, angle, argb, flags,
                                                   zOff, halfSz, halfSz, tmp)) {
                            if (!stateReady || (texFlag && texIdx != lastTex)) {
                                c.r[3] = u32(texIdx);
                                callDirectKeepProf(s_fn116E34, c);
                                if (!stateReady) {
                                    const u32 savedSp = c.r[1];
                                    const u32 mtxAddr = savedSp - 0x40u;
                                    c.r[1] = mtxAddr - 0x10u;
                                    std::memcpy(hostp(mtxAddr), kIdentBe, 48u);
                                    c.r[3] = mtxAddr; c.r[4] = 0u;
                                    callDirectKeepProf(s_fn105850, c);
                                    c.r[1] = savedSp;
                                    c.r[3] = 0u;
                                    callDirectKeepProf(s_fn1058CC, c);
                                }
                                callDirectKeepProf(texFlag ? s_fn11F6FC : s_fn11F6D8, c);
                                if (g_frameFirstBeginUs == 0) [[unlikely]] g_frameFirstBeginUs = sceKernelGetProcessTimeWide();
                                u8* const gxp = hostp(rd32_mem(m, r13 + 0xFFFF8380u));
                                if (loadBe32(gxp + 0x4F0u) != 0u) [[unlikely]] gxFlushDirtyStateNative(r13, gxp);
                                if (loadBe32(gxp + 0x0u) == 0u) storeBe16(gxp + 2u, 1u);
                                stateReady = true;
                                lastTex = texIdx;
                                fGxSet++;
                            }
                            u8* dst = g_gxFastCur;
                            if (!dst || dst + w81::kParticleQuadBytes > g_gxFastEnd) [[unlikely]] {
                                dst = gxReserveFast(w81::kParticleQuadBytes);
                            }
                            if (dst) [[likely]] {
                                std::memcpy(dst, tmp, w81::kParticleQuadBytes);
                                g_gxFastCur = dst + w81::kParticleQuadBytes;
                            } else {
                                gxWriteRawBytes(tmp, w81::kParticleQuadBytes);
                            }
                            fDrawn++;
                        }
                    }
                }
                p = loadBe32(pp + 0x30u);
            }
        }
        emitter = rd32_m(m, emitter + 0x34u);
    }

    c.r[3] = 0u; c.r[4] = 8u; callDirectKeepProf(s_fn1179F8, c);
    c.r[3] = 1u; c.r[4] = 6u; callDirectKeepProf(s_fn1179F8, c);
    callDirectKeepProf(s_fn11C2B0, c);
    callDirectKeepProf(s_fn11C310, c);

    s_partDrawn += fDrawn;
    s_partCulled += fCulled;
    s_partGxSet += fGxSet;
    if (++s_partFrames >= 180u && (s_partDrawn + s_partCulled) > 0u) {
        log("[hle] part-w81: %u frames | drawn=%llu culled=%llu gxSet=%llu\n",
            s_partFrames, (unsigned long long)s_partDrawn,
            (unsigned long long)s_partCulled, (unsigned long long)s_partGxSet);
        s_partDrawn = s_partCulled = s_partGxSet = 0u;
        s_partFrames = 0u;
    }
}

void w81RegisterParticleHookOnce() {
    static bool s_done = false;
    if (!s_done) [[unlikely]] {
        s_done = true;
        dispatchRegister(0x800339B0u, &sa2bParticleDisplay800339B0);
    }
}
}  // namespace

// stg18D.rel:0x0100193C — Dry Lagoon drifting particle field update (2-6 % Core 1 self).
// Keeps the guest "inside the active box" test (0x01001B60) and runs the per-particle loop
// natively (w50::driftRun: the game's LCG rand, njSin/njCos table, same float ops).
REL_HLE(stg18D_00193C) {
    const u32 sec1 = g_relBase[18][1];
    const u32 sec4 = g_relBase[18][4];
    const u32 sec5 = g_relBase[18][5];
    if (!sec1 || !sec4 || !sec5) [[unlikely]] return false;
    GuestFn boxTest = dispatchLookup(sec1 + 0x1B60u);
    if (!boxTest) [[unlikely]] return false;

    u8* const m = g_mem;
    const u32 obj = c.r[3];
    const u32 data1 = rd32_m(m, obj + 0x34u);
    c.r[3] = obj;
    const u32 savedLr = c.lr;
    c.lr = sec1 + 0x1960u;
    callDirectKeepProf(boxTest, c);
    c.lr = savedLr;
    const u32 inside = c.r[3];
    const u32 d1 = rd32_m(m, obj + 0x34u);
    if (inside == 0u) {
        wr8_m(m, d1, 1u);
        return true;
    }
    wr8_m(m, d1, 0u);

    const u32 p = rd32_m(m, obj + 0x38u);
    const s32 n = s32(rd32_m(m, p + 0x4u));
    s_w50DriftCalls++;
    if (n > 0) {
        w50::DriftConsts k;
        k.K14 = loadF32(hostp(sec4 + 0x14u));
        k.K694 = loadF32(hostp(sec5 + 0x694u));
        k.K698 = loadF32(hostp(sec5 + 0x698u));
        k.K69C = loadF32(hostp(sec5 + 0x69Cu));
        k.K6A0 = loadF32(hostp(sec5 + 0x6A0u));
        k.K0C = loadF32(hostp(sec4 + 0xCu));
        const u32 parent = rd32_m(m, obj + 0x8u);
        k.R = loadF32(hostp(rd32_m(m, parent + 0x34u) + 0x24u));
        const u32 ang = rd32_m(m, data1 + 0xCu);
        const u8* const q = hostp(0x802D7758u + ((ang << 3) & 0x7FFF8u));
        k.sinA = loadF32(q);
        k.cosA = loadF32(q + 4u);
        u8* const pos = hostp(rd32_m(m, p + 0x0u));
        u8* const arr = hostp(rd32_m(m, p + 0xCu));
        u8* const seed = hostp(c.r[13] + 0xFFFF83E0u);
        w50::driftRun(k, seed, pos, arr, n, [&c] { c.poll(); });
        s_w50DriftParts += u32(n);
    }
    w50MaybeLog();
    return true;
}

// 0x80071998: per-object DisplaySub loop of one object list (≈26 % Core 1 inclusive in slow
// Dry Lagoon views). Same walk as the original; every 9th call per list it times each DisplaySub
// and logs a "[dispsub]" histogram (the data for a whitelisted display culling wave).
namespace {
struct DispBucket { u32 fn; u32 calls; u32 us; };
constexpr u32 kDispBuckets = 256u;
DispBucket s_dispTab[kDispBuckets];
u32 s_dispSeq[16];
u32 s_dispSampledFrames = 0u;
u32 s_dispListUs[8];
u32 s_dispListObjs[8];
u64 s_dispLastLogUs = 0u;

inline void dispAccount(u32 fn, u32 us) {
    u32 h = (fn >> 2) * 2654435761u;
    for (u32 i = 0; i < kDispBuckets; i++) {
        DispBucket& b = s_dispTab[(h + i) & (kDispBuckets - 1u)];
        if (b.fn == fn) { b.calls++; b.us += us; return; }
        if (b.fn == 0u) { b.fn = fn; b.calls = 1u; b.us = us; return; }
    }
}

// ---------------------------------------------------------------------------------------------
// Wave 52 — whitelisted object display culling.
// A whitelisted DisplaySub is skipped when a sphere around its object (pivot = data1+0x14) that
// contains every model it drew on its last full run is outside the view (w52::sphereOutside).
// - Learning: during a full run, the 4 model draw entries (Chunk 8011D414/8011D484/8011D4EC, Ginja
//   80121BDC) record each model's view-space sphere before the game's own clip, so models the
//   game culled that time still count.
// - Refresh: a skipped object gets a full run again at least every 8th display frame.
// - Guard: if a full run writes GX FIFO bytes outside those 4 draw calls, the function draws by
//   some other path, so it is disabled for the session (logged once).
// - The children list (80071900) always runs; skipped calls still update r13-0x7878.
// ---------------------------------------------------------------------------------------------
struct W52Rec {
    bool on = false;
    bool bad = false;
    u32 depth = 0u;
    u32 models = 0u;
    u64 hookBytes = 0u;
    float pvx = 0.f, pvy = 0.f, pvz = 0.f;
    float reach = 0.f;
};
W52Rec s_w52Rec;

struct W52Ent {
    u32 obj, fn, d1;
    u32 lastFull;
    float reach;
    u32 learned;
};
constexpr u32 kW52EntBits = 12u;  // Wave 57: 2048 -> 4096 (all list 1-3 objects learn now)
W52Ent s_w52Tab[1u << kW52EntBits];

struct W52Fn {
    u32 off;  // offset in the stg18D text section
    bool unsafe;
    u32 calls, skipped, learned;
};
// Reviewed: only Ninja matrix ops, njSetTexture (80116E18), paired render-flag set/clear, the
// REL's own pure helpers and the 4 recorded draw entries; no object or game-state writes.
W52Fn s_w52Fns[] = {
    {0x00AC18u, false, 0u, 0u, 0u},  // ×150-190 per frame (Ginja / motion decorations)
    {0x008B0Cu, false, 0u, 0u, 0u},  // ×17-23 (Ginja)
    {0x0419F0u, false, 0u, 0u, 0u},  // ×12-16 (Chunk + Ginja, own distance fade)
    {0x00A2B4u, false, 0u, 0u, 0u},  // ×2-3 (Ginja, paired 8002B2D8/8002B2E8 flags)
    {0x02C300u, false, 0u, 0u, 0u},  // ×3-5 (Chunk motion, paired 8011C2B0/8011C2BC flag)
};
constexpr u32 kW52ModStg18D = 18u;
constexpr u32 kW52RefreshFrames = 8u;
u32 s_w52Frame = 0u;
u32 s_w52PlanesFrame = 0xFFFFFFFFu;
w52::CullPlanes s_w52Planes;

inline void w52LoadMtx(Ctx& c, float out[12]) {
    const u8* mp = hostp(rd32_mem(g_mem, c.r[13] + 0xFFFF8E04u));
    for (int i = 0; i < 12; i++) out[i] = loadF32(mp + 4 * i);
}

inline void w52RecordModel(Ctx& c, u32 centre, u32 radius) {
    float mtx[12];
    w52LoadMtx(c, mtx);
    const u8* cp = hostp(centre);
    const float reach = w52::modelReach(mtx, loadF32(cp), loadF32(cp + 4u), loadF32(cp + 8u),
                                        loadF32(hostp(radius)), s_w52Rec.pvx, s_w52Rec.pvy, s_w52Rec.pvz);
    if (reach < 0.f) s_w52Rec.bad = true;
    else if (reach > s_w52Rec.reach) s_w52Rec.reach = reach;
    s_w52Rec.models++;
}

inline W52Fn* w52Find(u32 disp) {
    if (!g_vitaObjectCull || !g_relLinked[kW52ModStg18D].load(std::memory_order_relaxed)) return nullptr;
    const u32 base = g_relBase[kW52ModStg18D][1];
    if (base == 0u || disp < base) return nullptr;
    const u32 off = disp - base;
    for (W52Fn& f : s_w52Fns) {
        if (f.off == off) return f.unsafe ? nullptr : &f;
    }
    return nullptr;
}

void w52LogAndReset() {
    u32 calls = 0u, skipped = 0u;
    for (const W52Fn& f : s_w52Fns) { calls += f.calls; skipped += f.skipped; }
    if (calls == 0u) return;
    std::string out;
    char buf[96];
    std::snprintf(buf, sizeof(buf), "[cull] objects: %u calls, %u skipped (%.0f%%) |", calls, skipped,
                  100.0 * double(skipped) / double(calls));
    out += buf;
    for (W52Fn& f : s_w52Fns) {
        if (f.calls == 0u && !f.unsafe) continue;
        std::snprintf(buf, sizeof(buf), " %06X:%u/%u%s", f.off, f.skipped, f.calls, f.unsafe ? "(off)" : "");
        out += buf;
        f.calls = f.skipped = f.learned = 0u;
    }
    std::snprintf(buf, sizeof(buf), " | planes=%d wide=%.2f\n", s_w52Planes.nSide,
                  double(vitaGxWideCullFactor()));
    out += buf;
    log("%s", out.c_str());
}

// Wave 57: object draw distance. A learned object (every model sphere recorded through the 4 draw
// hooks, nothing else written to the GX FIFO) whose whole reach lies beyond `object_draw_distance`
// from the camera is not drawn. Only small objects (reach <= kW57SmallReach): sky / sea / big terrain
// pieces whose pivot is far but which cover the view are never touched.
constexpr float kW57SmallReach = 120.f;
u32 s_w57DistSkips = 0u;
inline bool w57Far(const W52Ent& e, float pvx, float pvy, float pvz) {
    const float D = g_vitaObjDrawDist;
    if (D <= 0.f || e.reach > kW57SmallReach) return false;
    const float lim = D + e.reach * 1.25f + 2.0f;
    return pvx * pvx + pvy * pvy + pvz * pvz > lim * lim;
}

// Runs (or skips) one whitelisted DisplaySub. Returns the time spent in the call for sampling.
u32 w52Display(Ctx& c, W52Fn& f, u32 obj, u32 disp, bool sample) {
    u8* const m = g_mem;
    const u32 d1 = rd32_m(m, obj + 0x34u);
    f.calls++;
    float mtx[12];
    w52LoadMtx(c, mtx);
    float pvx = 0.f, pvy = 0.f, pvz = 0.f;
    if (d1 != 0u) {
        const u8* pp = hostp(d1 + 0x14u);
        w52::mulPoint(mtx, loadF32(pp), loadF32(pp + 4u), loadF32(pp + 8u), pvx, pvy, pvz);
    }
    if (s_w52PlanesFrame != s_w52Frame) {
        wideClipEnsure();  // Wave 63
        const u8* cp = hostp(0x803578C0u);
        float clip[6];
        for (int i = 0; i < 6; i++) clip[i] = loadF32(cp + 4 * i);
        // 5 % extra on both axes for any small mismatch between the game's planes and the GPU view.
        // Wave 63: the bounds may already carry the widescreen factor (wide_cull): same total width.
        w52::buildPlanes(clip, loadF32(hostp(0x803578E8u)), loadF32(hostp(0x803578ECu)),
                         vitaGxWideCullFactor() * 1.05f / (g_vitaWideCull ? s_wideKApplied : 1.0f), 1.05f,
                         s_w52Planes);
        s_w52PlanesFrame = s_w52Frame;
    }
    W52Ent& e = s_w52Tab[((obj >> 3) * 2654435761u) >> (32u - kW52EntBits)];
    const bool same = e.learned && e.obj == obj && e.fn == disp && e.d1 == d1 && d1 != 0u;
    if (same && w57Far(e, pvx, pvy, pvz)) {  // Wave 57: far objects skip the refresh too (no flash)
        f.skipped++;
        s_w57DistSkips++;
        return 0u;
    }
    if (same && s_w52Frame - e.lastFull < kW52RefreshFrames &&
        w52::sphereOutside(s_w52Planes, pvx, pvy, pvz, e.reach * 1.25f + 2.0f)) {
        f.skipped++;
        return 0u;
    }
    s_w52Rec = W52Rec{};
    s_w52Rec.on = d1 != 0u;
    s_w52Rec.pvx = pvx; s_w52Rec.pvy = pvy; s_w52Rec.pvz = pvz;
    const u64 b0 = vitaGxBytesWritten();
    const u32 t0 = sample ? sceKernelGetProcessTimeLow() : 0u;
    c.r[3] = obj;
    c.lr = 0x800719FCu;
    c.call(disp);
    const u32 us = sample ? sceKernelGetProcessTimeLow() - t0 : 0u;
    s_w52Rec.on = false;
    const u64 total = vitaGxBytesWritten() - b0;
    if (total > s_w52Rec.hookBytes) {
        f.unsafe = true;
        log("[cull] stg18D:%06X disabled: %llu GX bytes outside model draws (%llu inside, %u models)\n", f.off,
            (unsigned long long)(total - s_w52Rec.hookBytes), (unsigned long long)s_w52Rec.hookBytes,
            s_w52Rec.models);
    } else if (d1 != 0u && s_w52Rec.models > 0u && !s_w52Rec.bad) {
        e.reach = same ? std::max(e.reach, s_w52Rec.reach) : s_w52Rec.reach;
        e.obj = obj;
        e.fn = disp;
        e.d1 = d1;
        e.lastFull = s_w52Frame;
        e.learned = 1u;
        f.learned++;
    }
    return us;
}

// Wave 57: any other list 1-3 DisplaySub (DOL or REL). Distance skip only (no frustum skip), same
// learning and the same GX guard as Wave 52: a function that writes GX bytes outside the 4 model
// draw entries is disabled for the session. Learned objects are re-learned on every full run.
struct W57Fn {
    u32 fn;
    bool unsafe;
    u32 calls, skipped;
};
constexpr u32 kW57FnCap = 512u;
W57Fn s_w57Fns[kW57FnCap];
u32 s_w57Disabled = 0u;

W57Fn* w57Find(u32 disp) {
    u32 h = (disp * 2654435761u) >> 23;  // 9 bits
    for (u32 i = 0u; i < kW57FnCap; i++, h = (h + 1u) & (kW57FnCap - 1u)) {
        W57Fn& f = s_w57Fns[h];
        if (f.fn == disp) return f.unsafe ? nullptr : &f;
        if (f.fn == 0u) {
            f.fn = disp;
            return &f;
        }
    }
    return nullptr;  // table full: draw normally
}

u32 w57Display(Ctx& c, W57Fn& f, u32 obj, u32 disp, bool sample) {
    u8* const m = g_mem;
    const u32 d1 = rd32_m(m, obj + 0x34u);
    f.calls++;
    float pvx = 0.f, pvy = 0.f, pvz = 0.f;
    const bool hasPivot = d1 >= 0x80000000u && d1 < 0x81800000u;
    if (hasPivot) {
        float mtx[12];
        w52LoadMtx(c, mtx);
        const u8* pp = hostp(d1 + 0x14u);
        w52::mulPoint(mtx, loadF32(pp), loadF32(pp + 4u), loadF32(pp + 8u), pvx, pvy, pvz);
    }
    W52Ent& e = s_w52Tab[((obj >> 3) * 2654435761u) >> (32u - kW52EntBits)];
    const bool same = hasPivot && e.learned && e.obj == obj && e.fn == disp && e.d1 == d1;
    if (same && w57Far(e, pvx, pvy, pvz)) {
        f.skipped++;
        s_w57DistSkips++;
        return 0u;
    }
    if (same && s_w52Frame - e.lastFull < kW52RefreshFrames) {
        // Learned less than 8 display frames ago: plain call, no recording (and no guard check:
        // the guard already ran on this function's learning calls).
        const u32 t0 = sample ? sceKernelGetProcessTimeLow() : 0u;
        c.r[3] = obj;
        c.lr = 0x800719FCu;
        c.call(disp);
        return sample ? sceKernelGetProcessTimeLow() - t0 : 0u;
    }
    s_w52Rec = W52Rec{};
    s_w52Rec.on = hasPivot;
    s_w52Rec.pvx = pvx; s_w52Rec.pvy = pvy; s_w52Rec.pvz = pvz;
    const u64 b0 = vitaGxBytesWritten();
    const u32 t0 = sample ? sceKernelGetProcessTimeLow() : 0u;
    c.r[3] = obj;
    c.lr = 0x800719FCu;
    c.call(disp);
    const u32 us = sample ? sceKernelGetProcessTimeLow() - t0 : 0u;
    s_w52Rec.on = false;
    const u64 total = vitaGxBytesWritten() - b0;
    if (total > s_w52Rec.hookBytes) {
        f.unsafe = true;
        s_w57Disabled++;
        if (same) e.learned = 0u;
    } else if (hasPivot && s_w52Rec.models > 0u && !s_w52Rec.bad) {
        e.reach = same ? std::max(e.reach, s_w52Rec.reach) : s_w52Rec.reach;
        e.obj = obj;
        e.fn = disp;
        e.d1 = d1;
        e.lastFull = s_w52Frame;
        e.learned = 1u;
    }
    return us;
}

void w57LogAndReset() {
    if (g_vitaObjDrawDist <= 0.f) return;
    u32 calls = 0u, skipped = 0u;
    W57Fn* top[8] = {};
    for (W57Fn& f : s_w57Fns) {
        if (f.fn == 0u) continue;
        calls += f.calls;
        skipped += f.skipped;
        for (u32 k = 0u; k < 8u; k++) {
            if (!top[k] || f.skipped > top[k]->skipped) {
                for (u32 j = 7u; j > k; j--) top[j] = top[j - 1u];
                top[k] = &f;
                break;
            }
        }
    }
    std::string out;
    char buf[96];
    std::snprintf(buf, sizeof(buf), "[dist] D=%.0f | %u far skips (all lists) | other fns: %u calls, %u skipped |",
                  double(g_vitaObjDrawDist), s_w57DistSkips, calls, skipped);
    out += buf;
    for (W57Fn* f : top) {
        if (!f || f->skipped == 0u) continue;
        char nm[64];
        vitaFormatGuestFn(f->fn, nm, sizeof(nm));
        std::snprintf(buf, sizeof(buf), " %s:%u/%u", nm, f->skipped, f->calls);
        out += buf;
    }
    std::snprintf(buf, sizeof(buf), " | disabled fns=%u\n", s_w57Disabled);
    out += buf;
    log("%s", out.c_str());
    for (W57Fn& f : s_w57Fns) f.calls = f.skipped = 0u;
    s_w57DistSkips = 0u;
}

// Wave 56 (measurement): DisplaySub time by camera distance of the object pivot (data1 + 0x14,
// through the view matrix current at the call), sampled frames only. Says what an object draw
// distance limit could save before anything is skipped.
constexpr u32 kDistBuckets = 6u;
constexpr float kDistEdges[kDistBuckets - 1u] = {150.f, 300.f, 500.f, 800.f, 1200.f};
u32 s_distUs[kDistBuckets], s_distN[kDistBuckets];
inline u32 dispDistBucket(u32 obj) {
    u8* const m = g_mem;
    const u32 d1 = rd32_m(m, obj + 0x34u);
    if (d1 < 0x80000000u || d1 >= 0x81800000u) return kDistBuckets - 1u;
    const u8* const pp = hostp(d1 + 0x14u);
    const float x = loadF32(pp), y = loadF32(pp + 4u), z = loadF32(pp + 8u);
    const u8* const mp = hostp(rd32_m(m, 0x803AE0C4u));
    const float vx = loadF32(mp + 0u) * x + loadF32(mp + 4u) * y + loadF32(mp + 8u) * z + loadF32(mp + 12u);
    const float vy = loadF32(mp + 16u) * x + loadF32(mp + 20u) * y + loadF32(mp + 24u) * z + loadF32(mp + 28u);
    const float vz = loadF32(mp + 32u) * x + loadF32(mp + 36u) * y + loadF32(mp + 40u) * z + loadF32(mp + 44u);
    const float d2 = vx * vx + vy * vy + vz * vz;
    u32 b = 0u;
    while (b < kDistBuckets - 1u && d2 >= kDistEdges[b] * kDistEdges[b]) b++;
    return b;
}

void dispMaybeLog() {
    const u64 now = sceKernelGetProcessTimeWide();
    if (s_dispLastLogUs == 0u) { s_dispLastLogUs = now; return; }
    if (now - s_dispLastLogUs < 3000000u || s_dispSampledFrames == 0u) return;
    DispBucket all[kDispBuckets];
    u32 nAll = 0u;
    for (u32 i = 0; i < kDispBuckets; i++) {
        if (s_dispTab[i].fn) all[nAll++] = s_dispTab[i];
    }
    const u32 nTop = nAll < 16u ? nAll : 16u;
    std::partial_sort(all, all + nTop, all + nAll,
                      [](const DispBucket& x, const DispBucket& y) { return x.us > y.us; });
    const DispBucket* top = all;
    const double f = double(s_dispSampledFrames);
    std::string out;
    char buf[112];
    std::snprintf(buf, sizeof(buf), "[dispsub] %u sampled frames | lists:", s_dispSampledFrames);
    out += buf;
    for (u32 l = 0; l < 8u; l++) {
        if (!s_dispListObjs[l]) continue;
        std::snprintf(buf, sizeof(buf), " l%u=%.2fms/%.0fobj", l, double(s_dispListUs[l]) / 1000.0 / f,
                      double(s_dispListObjs[l]) / f);
        out += buf;
    }
    std::snprintf(buf, sizeof(buf), " |");
    out += buf;
    for (u32 i = 0; i < nTop; i++) {
        char nm[64];
        if (top[i].fn == 0x80071900u) std::snprintf(nm, sizeof(nm), "children");
        else vitaFormatGuestFn(top[i].fn, nm, sizeof(nm));
        std::snprintf(buf, sizeof(buf), " %s:%.0fus/f(x%.1f)", nm, double(top[i].us) / f,
                      double(top[i].calls) / f);
        out += buf;
    }
    out += "\n";
    log("%s", out.c_str());
    {
        std::string d = "[dispdist] l1-l3 DisplaySubs by camera distance:";
        for (u32 b = 0; b < kDistBuckets; b++) {
            if (b + 1u < kDistBuckets) std::snprintf(buf, sizeof(buf), " <%.0f", double(kDistEdges[b]));
            else std::snprintf(buf, sizeof(buf), " >=%.0f", double(kDistEdges[kDistBuckets - 2u]));
            d += buf;
            std::snprintf(buf, sizeof(buf), "=%.2fms/%.0fobj", double(s_distUs[b]) / 1000.0 / f, double(s_distN[b]) / f);
            d += buf;
        }
        d += " (per sampled frame)\n";
        log("%s", d.c_str());
        std::memset(s_distUs, 0, sizeof(s_distUs));
        std::memset(s_distN, 0, sizeof(s_distN));
    }
    std::memset(s_dispTab, 0, sizeof(s_dispTab));
    std::memset(s_dispListUs, 0, sizeof(s_dispListUs));
    std::memset(s_dispListObjs, 0, sizeof(s_dispListObjs));
    s_dispSampledFrames = 0u;
    s_dispLastLogUs = now;
    w52LogAndReset();
    w57LogAndReset();
}
}  // namespace

// Wave 96: King Boom Boo, shadow of the hidden ghost (why and geometry: vita_bogy_shadow.h). Runs right
// after the boss DisplaySub, which returns at once in that state. The land is already drawn (list 0).
namespace {
constexpr u32 kBogyRel = 85u;            // boss_bigbogyD.rel
constexpr u32 kBogyDisp = 0x77BCu;       // 1: DisplaySub of the boss
constexpr u32 kBogyShadowObj = 0x12FC0u; // 5: shadow model, what 1:8010 draws
constexpr u32 kBogyShadowMot = 0x1FFC4u; // 5: its motion
constexpr u32 kBogyPushMatrix = 0x80116098u;

void bogyShadowDraw(Ctx& c, u32 task) {
    u8* const m = g_mem;
    static bool s_hidden = false;
    const u32 ent = rd32_m(m, task + 0x34u), work = rd32_m(m, task + 0x38u), holder = rd32_m(m, task + 0x40u);
    if (ent == 0u || work == 0u || holder == 0u) return;
    const u32 state = rd32_m(m, holder + 0x10u);
    if (state == 0u || hostp(state)[1] != 2u) {
        s_hidden = false;
        return;
    }
    const u8* const e = hostp(ent);
    const float x = loadF32(e + 0x14u), y = loadF32(e + 0x18u), z = loadF32(e + 0x1Cu);
    const float scale = loadF32(e + 0x20u), ground = loadF32(hostp(work + 0xD8u));
    const bool floor = rd32_m(m, ent + 8u) == 0u;
    float local[12];
    if (floor) {
        const u8* const lut = hostp(0x802D7758u + ((rd32_m(m, ent + 0x10u) << 3) & 0x7FFF8u));
        bogyShadowFloor(local, x, ground, z, loadF32(lut), loadF32(lut + 4u), scale);
    } else if (!bogyShadowTower(local, x, y, z, scale)) {
        return;
    }
    if (!s_hidden) {  // one line per dive: proves in boot_play.log that the shadow was drawn
        s_hidden = true;
        log("[bogy] hidden ghost: shadow on the %s at (%.0f, %.0f, %.0f) scale %.2f\n", floor ? "floor" : "tower",
            double(x), double(floor ? ground : y), double(z), double(scale));
    }
    u8 material[16];
    std::memcpy(material, hostp(0x803578B0u), sizeof(material));
    guestCall(c, 0x8002B304u);              // save control flags
    guestCall(c, 0x8002B35Cu);              // save strip attributes
    guestCall(c, 0x8002B2D8u, {0x224u});    // no offset material, no clip
    guestCall(c, 0x8002B2E8u, {0x810u});    // constant material, constant attributes
    guestCall(c, 0x801218C8u, {0xFFu, 0xF00u});  // unlit, translucent
    c.f[1] = 0.75;  // the game's own silhouette alpha (0xC0)
    c.f[2] = c.f[3] = c.f[4] = 0.0;
    guestCall(c, 0x800156FCu);
    guestCall(c, kBogyPushMatrix, {0u});
    u8* const cur = hostp(rd32_m(m, c.r[13] + 0xFFFF8E04u));
    float view[12], out[12];
    for (u32 i = 0u; i < 12u; i++) view[i] = loadF32(cur + i * 4u);
    bogyMul(out, view, local);
    for (u32 i = 0u; i < 12u; i++) storeF32(cur + i * 4u, out[i]);
    c.f[1] = double(loadF32(hostp(work + 0xD0u)));  // animation frame
    guestCall(c, 0x8011E214u, {g_relBase[kBogyRel][5] + kBogyShadowObj, g_relBase[kBogyRel][5] + kBogyShadowMot});
    guestCall(c, 0x801160E4u, {1u});
    std::memcpy(hostp(0x803578B0u), material, sizeof(material));
    guestCall(c, 0x8002B348u);
    guestCall(c, 0x8002B2F8u);
}
}  // namespace

HLE(sa2bRunObjectListDisplay) {
    u8* const m = g_mem;
    const u32 list = c.r[3];
    const u32 head = rd32_m(m, 0x801FCEB8u + ((list << 2) & 0xFFFFFFFCu));
    if (head == 0u) return;
    static GuestFn s_children = nullptr;
    if (!s_children) [[unlikely]] s_children = dispatchLookup(0x80071900u);
    const bool sample = list < 16u && ((s_dispSeq[list]++ % 9u) == 0u);
    if (list == 0u) s_w52Frame++;
    const u32 tList0 = sample ? sceKernelGetProcessTimeLow() : 0u;
    u32 objs = 0u;
    u32 obj = head;
    const u32 bogyDisp = g_relLinked[kBogyRel].load(std::memory_order_relaxed) ? g_relBase[kBogyRel][1] + kBogyDisp : 0u;
    const bool light = g_vitaLightLoops;  // Wave 75
    for (;;) {
        const u32 disp = rd32_m(m, obj + 0x14u);
        const u32 next = rd32_m(m, obj + 0x0u);
        if (light) w75::prefetchNext(next);
        wr32_mem(m, c.r[13] + 0xFFFF8788u, disp);
        W52Fn* const cullFn = disp != 0u ? w52Find(disp) : nullptr;
        const bool distSample = sample && list >= 1u && list <= 3u && disp != 0u;
        const u32 distB = distSample ? dispDistBucket(obj) : 0u;
        W57Fn* const distFn = (!cullFn && disp != 0u && g_vitaObjDrawDist > 0.f && list >= 1u && list <= 3u)
                                  ? w57Find(disp) : nullptr;
        if (cullFn) {
            const u32 us = w52Display(c, *cullFn, obj, disp, sample);
            if (sample) [[unlikely]] dispAccount(disp, us);
            if (distSample) { s_distUs[distB] += us; s_distN[distB]++; }
            g_profCurFn = 0x80071998u;
        } else if (distFn) {
            const u32 us = w57Display(c, *distFn, obj, disp, sample);
            if (sample) [[unlikely]] dispAccount(disp, us);
            if (distSample) { s_distUs[distB] += us; s_distN[distB]++; }
            g_profCurFn = 0x80071998u;
        } else if (disp != 0u) {
            c.r[3] = obj;
            c.lr = 0x800719FCu;
            if (sample) [[unlikely]] {
                const u32 t0 = sceKernelGetProcessTimeLow();
                c.call(disp);
                const u32 us = sceKernelGetProcessTimeLow() - t0;
                dispAccount(disp, us);
                if (distSample) { s_distUs[distB] += us; s_distN[distB]++; }
            } else if (g_pmuOn && (disp == 0x8002437Cu || disp == 0x80098280u)) [[unlikely]] {
                PmuScope scope(disp == 0x8002437Cu ? PMU_DISP_8002437C : PMU_DISP_80098280);  // Wave 72
                c.call(disp);
            } else {
                c.call(disp);
            }
            g_profCurFn = 0x80071998u;
        }
        if (bogyDisp != 0u && disp == bogyDisp) [[unlikely]] bogyShadowDraw(c, obj);  // Wave 96
        wr32_mem(m, c.r[13] + 0xFFFF8788u, 0u);
        if (rd32_m(m, obj + 0xCu) != 0u) {
            c.r[3] = obj;
            c.lr = 0x80071A14u;
            if (sample) [[unlikely]] {
                const u32 t0 = sceKernelGetProcessTimeLow();
                s_children(c);
                dispAccount(0x80071900u, sceKernelGetProcessTimeLow() - t0);
            } else {
                s_children(c);
            }
            g_profCurFn = 0x80071998u;
        }
        objs++;
        obj = next;
        if (next == head) break;
        c.poll();
    }
    if (sample) {
        if (list < 8u) {
            s_dispListUs[list] += sceKernelGetProcessTimeLow() - tList0;
            s_dispListObjs[list] += objs;
        }
        if (list == 0u) s_dispSampledFrames++;
        dispMaybeLog();
    }
}

// Wave 52 — model draw entries, hooked only to record each model's sphere while a whitelisted
// DisplaySub is learning (s_w52Rec.on). Otherwise they run the translated body unchanged.
// Chunk: NJS_CNK_MODEL centre +8, radius +0x14. Ginja: centre +0x14, radius +0x20 (same offsets
// as the game's own clips 8012192C / 80121A48).
// Wave 73: outside that learning, the Chunk entries run the native draw of vita_w73_kernels.h.
// Wave 74: same for Ginja models, vita_w74_kernels.h.
#include "vita/vita_w73_kernels.h"
#include "vita/vita_w74_kernels.h"
namespace {
struct ChunkOps {
    template <int Mode>
    static inline void strips(Ctx& c, u32 strip, u32 vtx, u32 packed, u32 uv1024) {
        c.r[3] = strip;
        c.r[4] = vtx;
        c.r[5] = packed;
        c.r[6] = uv1024;
        emitChunkStrips<Mode>(c);
    }
    static void stripsMulti(Ctx& c) { hle_sa2bEmitStripMultiUV(c); }
    static void guest(Ctx& c, u32 addr) { c.call(addr); }
    static void skin(u32 type, u32 dst, u32 count, u32 src, const float* g) { skinRecDeferG(u8(type), dst, count, src, g); }
    static void skinWeighted(Ctx& c) { hle_sa2bSkinVertsPsq3(c); }
    static void skinVnD8(Ctx& c) { hle_sa2bSkinVertsVnD8(c); }
    static inline void prof(u32 tag) { g_profCurFn = tag; }
    // Brings in the cached description of the mesh (slot as in emitChunkStrips) while the state
    // bytes are written, instead of waiting for it afterwards.
    static inline void prefetchStrip(u32 type, u32 flags, u32 strip, u32 packed, u32 uv1024, u32 kind) {
        u32 mode;
        if (type == 0x40u) mode = ((flags & 0x40u) == 0u && (kind & 2u) != 0u) ? 3u : 0u;
        else if (type <= 0x42u) mode = (flags & 0x40u) ? 1u : (kind & 2u) ? 4u : 2u;
        else return;
        const u32 uvBit = (mode == 2u || mode == 4u) ? uv1024 : 0u;
        const u32 packedMode = (packed & 0xFFFFu) | (mode << 16) | (uvBit << 20);
        const u32 slot = ((strip ^ (packedMode * 2654435761u)) >> 2) & (kSharedChunkMetaCap - 1u);
        const u8* const sm = reinterpret_cast<const u8*>(&s_sharedChunkMeta[slot]);
        __builtin_prefetch(sm);
        __builtin_prefetch(sm + sizeof(SharedChunkMeta) - 1u);
    }
    static bool clip(u32 model) {
        wideClipEnsure();  // Wave 63
        float mtx[12];
        const u8* const mp = hostp(rd32_mem(g_mem, 0x803AE0C4u));
        for (int i = 0; i < 12; i++) mtx[i] = loadF32(mp + 4 * i);
        return w50::modelClip(mtx, hostp(model), hostp(0x803578C0u), hostp(0x803578E8u)) != 0u;
    }
    static void envFull(Ctx& c) {
        static const GuestFn s_orig = originalOf("sa2bCnkDrawEnvSetup");
        s_orig(c);
    }
};
struct GinjaOps : ChunkOps {
    static void original(Ctx& c) {
        static const GuestFn s_orig = originalOf("sa2bGjDrawObject");
        s_orig(c);
    }
    static inline void displayList(Ctx& c, u32 addr, u32 size) { gxCallDisplayListImpl(c, addr, size); }
    static void setArray(Ctx& c) { c.call(0x8010113Cu); }
    static void vtxAttrFmt(Ctx& c) { c.call(0x80100D44u); }
    static void texGen(Ctx& c) { hle_GXSetTexCoordGen2(c); }
    static void setTexture(Ctx& c) { hle_sa2bSetTexture(c); }
};
}  // namespace

#define W52_DRAW_HOOK(NAME, COFF, ROFF, NATIVE)                               \
    HLE(NAME) {                                                               \
        static const GuestFn s_orig = originalOf(#NAME);                      \
        if (!s_w52Rec.on) [[likely]] {                                        \
            NATIVE                                                            \
            s_orig(c);                                                        \
            return;                                                           \
        }                                                                     \
        w52RecordModel(c, c.r[3] + (COFF), c.r[3] + (ROFF));                  \
        const bool outer = s_w52Rec.depth++ == 0u;                            \
        const u64 b0 = outer ? vitaGxBytesWritten() : 0u;                     \
        s_orig(c);                                                            \
        if (outer) s_w52Rec.hookBytes += vitaGxBytesWritten() - b0;           \
        s_w52Rec.depth--;                                                     \
    }
W52_DRAW_HOOK(sa2bCnkDrawModelRaw, 0x8u, 0x14u,       // 8011D414
              if (g_vitaChunkNative) { w73::drawModel<ChunkOps>(c, c.r[3]); return; })
W52_DRAW_HOOK(sa2bCnkDrawModelClip, 0x8u, 0x14u, )    // 8011D484
W52_DRAW_HOOK(sa2bCnkDrawModelClipEnv, 0x8u, 0x14u,   // 8011D4EC
              if (g_vitaChunkNative) { w73::drawModelClipEnv<ChunkOps>(c); return; })
W52_DRAW_HOOK(sa2bGjDrawObject, 0x14u, 0x20u,         // 80121BDC
              if (g_vitaGinjaNative) { w74::drawObject<GinjaOps>(c); return; })
#undef W52_DRAW_HOOK

// Wave 52b — 0x8011D2F4: Chunk draw environment setup (3 GXSetVtxAttrFmt, GXSetNumChans, pos/nrm
// matrix loads, env texmtx 0x2A). GX state only, no geometry, so its FIFO bytes count as "inside"
// for the culling guard (it runs from 8011D554 before the tree walk; it disabled stg18D:0419F0).
HLE(sa2bCnkDrawEnvSetup) {
    static const GuestFn s_orig = originalOf("sa2bCnkDrawEnvSetup");
    if (!s_w52Rec.on) [[likely]] {
        s_orig(c);
        return;
    }
    const bool outer = s_w52Rec.depth++ == 0u;
    const u64 b0 = outer ? vitaGxBytesWritten() : 0u;
    s_orig(c);
    if (outer) s_w52Rec.hookBytes += vitaGxBytesWritten() - b0;
    s_w52Rec.depth--;
}

// Wave 51 — 0x8012192C: Chunk model sphere clip, run for every Chunk model draw (8011D484 /
// 8011D4EC; 0.8-1.2 % Core 1 self + its sa2bMtxMultVec call). Same math as the original
// (w50::modelClip, verified against the generated body).
HLE(sa2bChunkModelClip) {
    wideClipEnsure();  // Wave 63
    u8* const m = g_mem;
    float mtx[12];
    const u8* mp = hostp(rd32_mem(m, c.r[13] + 0xFFFF8E04u));
    for (int i = 0; i < 12; i++) mtx[i] = loadF32(mp + 4 * i);
    c.r[3] = w50::modelClip(mtx, hostp(c.r[3]), hostp(0x803578C0u), hostp(0x803578E8u));
}

}  // namespace rt
