// Wave 50 — pure kernels shared by the Vita HLEs (vita_hle_fast.cpp) and the Mac self-tests.
// No runtime dependency: guest memory is reached through raw host pointers (big-endian data).
#pragma once

#include <cstdint>
#include <cstring>

namespace w50 {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;

inline u32 ld32(const u8* p) { u32 v; std::memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline void st32(u8* p, u32 v) { v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }
inline float ldf(const u8* p) { return __builtin_bit_cast(float, ld32(p)); }
inline void stf(u8* p, float f) { st32(p, __builtin_bit_cast(u32, f)); }

// ---------------------------------------------------------------------------------------------
// main.dol 0x80033CE4 — view-space billboard sprite list (sand / dust particles in Dry Lagoon).
// Per point: view = CurMtx * p (sa2bMtxMultVec math); skipped when view.z > kZero; otherwise
// GXBegin(GX_TRIANGLESTRIP, fmt 0, 4) + 4 x { f32 pos[3], u32 RGBA, f32 u, f32 v } = 99 bytes.
// ---------------------------------------------------------------------------------------------
struct SpriteConsts {
    float kZero;   // *(r2 - 0x7694)  (0.0f in practice; also the z cull threshold)
    float kOne;    // *(r2 - 0x7680)
    float kRatio;  // *(r2 - 0x7698)  (flag 0x40: top edge = y + kRatio * halfH)
    float zOff;    // f1
    float halfW;   // f2
    float halfH;   // f3
    u32 rgba;      // rotl(r5, 8)
    u32 flags;     // r6
};
constexpr u32 kSpriteBytes = 3u + 4u * 24u;

// mtx: 12 floats (row-major 3x4), host order. Returns false when the sprite is culled.
inline bool spriteBuild(const SpriteConsts& k, const float* mtx, const u8* src, u8* out) {
    const float x = ldf(src + 0u), y = ldf(src + 4u), z = ldf(src + 8u);
    const float ox = mtx[0] * x + mtx[1] * y + mtx[2] * z + mtx[3];
    const float oy = mtx[4] * x + mtx[5] * y + mtx[6] * z + mtx[7];
    const float oz = mtx[8] * x + mtx[9] * y + mtx[10] * z + mtx[11];
    if (oz > k.kZero) return false;
    const float zz = oz + k.zOff;
    const float x0 = ox - k.halfW;
    const float x2 = ox + k.halfW;
    float yA, yB;
    if (k.flags & 0x40u) {
        yA = oy + k.kRatio * k.halfH;
        yB = oy;
    } else {
        yA = oy - k.halfH;
        yB = oy + k.halfH;
    }
    const bool fu = (k.flags & 0x10u) != 0u;
    const bool fv = (k.flags & 0x20u) != 0u;
    const float u01 = fu ? k.kOne : k.kZero;
    const float u23 = fu ? k.kZero : k.kOne;
    const float vEven = fv ? k.kOne : k.kZero;
    const float vOdd = fv ? k.kZero : k.kOne;
    out[0] = 0x98u;
    out[1] = 0x00u;
    out[2] = 0x04u;
    u8* d = out + 3;
    auto vtx = [&](float px, float py, float u, float v) {
        stf(d + 0u, px);
        stf(d + 4u, py);
        stf(d + 8u, zz);
        st32(d + 12u, k.rgba);
        stf(d + 16u, u);
        stf(d + 20u, v);
        d += 24u;
    };
    vtx(x0, yA, u01, vEven);
    vtx(x0, yB, u01, vOdd);
    vtx(x2, yA, u23, vEven);
    vtx(x2, yB, u23, vOdd);
    return true;
}

// ---------------------------------------------------------------------------------------------
// stg18D.rel 0x0100193C — Dry Lagoon drifting particle field (one object, n particles).
// Per particle i: t = K698 + K694 * (K14 * rand());  A[i] -= t;  pos[i].xz += (-t) * (sin, cos)(ang)
// then, when |A[i]| exceeds R (randomly) or R + K6A0 (always): pos[i].xz += (-A[i]) * (sin, cos)(ang)
// and A[i] = K0C. rand() is the game's LCG (main.dol 0x8010DC88) so the RNG stream is unchanged.
// ---------------------------------------------------------------------------------------------
struct DriftConsts {
    float K14, K694, K698, K69C, K6A0, K0C;
    float R;          // *(*(Parent+0x34)+0x24)
    float sinA, cosA; // njSin / njCos of *(Data1+0xC)
};

inline u32 gameRand(u8* seedP) {
    const u32 s = ld32(seedP) * 0x41C64E6Du + 0x3039u;
    st32(seedP, s);
    return (s >> 16) & 0x7FFFu;
}

// pos: 12-byte stride (x at +0, z at +8); arr: 4-byte stride. `poll` runs every 64 particles.
template <class Poll>
inline void driftRun(const DriftConsts& k, u8* seedP, u8* pos, u8* arr, s32 n, Poll&& poll) {
    for (s32 i = 0; i < n; i++, pos += 12u, arr += 4u) {
        const float fr = float(s32(gameRand(seedP)));
        float t = k.K14 * fr;
        t = k.K694 * t;
        t = k.K698 + t;
        const float nt = -t;
        const float a = ldf(arr) + nt;
        stf(arr, a);
        {
            const float dx = nt * k.sinA;
            const float dz = nt * k.cosA;
            stf(pos + 0u, ldf(pos + 0u) + dx);
            stf(pos + 8u, ldf(pos + 8u) + dz);
        }
        const float absA = __builtin_bit_cast(float, __builtin_bit_cast(u32, a) & 0x7FFFFFFFu);
        bool reset = false;
        if (absA > k.R) {
            const float fr2 = float(s32(gameRand(seedP)));
            const float u = k.K14 * fr2;
            if (u < k.K69C) reset = true;
        }
        if (!reset) {
            const float lim = k.R + k.K6A0;
            if (absA > lim) reset = true;
        }
        if (reset) {
            const float na = -a;
            const float dx = na * k.sinA;
            const float dz = na * k.cosA;
            stf(pos + 0u, ldf(pos + 0u) + dx);
            stf(pos + 8u, ldf(pos + 8u) + dz);
            stf(arr, k.K0C);
        }
        if (((u32(i) + 1u) & 63u) == 0u) poll();
    }
}

// ---------------------------------------------------------------------------------------------
// main.dol 0x8012192C — Chunk model sphere clip (Wave 51). model+8 = centre, model+0x14 = radius,
// view = CurMtx * centre (sa2bMtxMultVec math). clip = 0x803578C0: [0] far, [1] near, [2..5] side
// planes; k = 0x803578E8 (x) / 0x803578EC (y) projection factors. Returns 1 when culled.
// ---------------------------------------------------------------------------------------------
inline u32 modelClip(const float* mtx, const u8* model, const u8* clip, const u8* kxy) {
    const float x = ldf(model + 8u), y = ldf(model + 12u), z = ldf(model + 16u);
    const float vx = mtx[0] * x + mtx[1] * y + mtx[2] * z + mtx[3];
    const float vy = mtx[4] * x + mtx[5] * y + mtx[6] * z + mtx[7];
    const float vz = mtx[8] * x + mtx[9] * y + mtx[10] * z + mtx[11];
    const float r = ldf(model + 0x14u);
    const float d = -vz;
    const float dn = d + r;
    if (dn <= ldf(clip + 4u)) return 1u;
    if (d - r > ldf(clip + 0u)) return 1u;
    const float kx = ldf(kxy + 0u);
    if (kx * (vx - r) > ldf(clip + 8u) * dn) return 1u;
    if (kx * (vx + r) < ldf(clip + 12u) * dn) return 1u;
    const float ky = ldf(kxy + 4u);
    if (ky * (vy + r) > ldf(clip + 16u) * dn) return 1u;
    if (ky * (vy - r) < ldf(clip + 20u) * dn) return 1u;
    return 0u;
}

}  // namespace w50
