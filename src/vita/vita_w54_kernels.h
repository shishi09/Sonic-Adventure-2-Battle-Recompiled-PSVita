// Wave 54 — native swept-sphere vs triangle solver (main.dol 0x800CEE08, sa2bColSphereSweep).
//
// The Wave 39/43 HLE prunes the candidate triangles, then ran the translated game body on the
// survivors: ≈97 µs a call in Dry Lagoon, 5.4-6.3 % of Core 1 inclusive (logic, so paid on every
// game frame). This is the same body, statement for statement, with the stack slots kept in host
// locals and the callees inlined:
//   njUnitMatrix 8011C21C, njRotateX 8011BF0C, njRotateY 8011BF64 (sin/cos table 802D7758),
//   njCalcPoint 80115DF4 (sa2bCalcPoint HLE math), njScalor 801151F4, njUnitVector 80115D24,
//   acos 80111124 / asin 80111058 / atan2 80111168 (atan = sa2bAtanf HLE = std::atan(float)),
//   njInvertMatrix 80114FF8 (PSMTXInverse HLE math), njPushMatrix 80116098, njPopMatrix 801160E4.
// Every expression keeps the generated code's float/double types, so results match it under the
// same compiler flags (Mac test: -ffp-contract=off). Guest-visible writes are all kept: the global
// scratch vectors 0x80294AF8..0x80294B0C, the per-hit triangle list 0x80294B10, the hit records
// 0x8028FC98 (0x9C each), the result list 0x80295D10 (0x58 each), the matrix stack slot, the
// counters at r13-0x77A8/-0x77AC/-0x77B0/-0x7754 and the query block.
// The debug-draw flag (byte 0x801CC16B == 1) is left to the game body (caller checks needOrig()).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace w54 {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;
using u64 = std::uint64_t;

inline u32 ld32(const u8* p) { u32 v; std::memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline void st32(u8* p, u32 v) { v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }
inline void st16(u8* p, u32 v) { const u16 w = __builtin_bswap16(u16(v)); std::memcpy(p, &w, 2); }
inline float ldf(const u8* p) { return __builtin_bit_cast(float, ld32(p)); }
inline void stf(u8* p, float f) { st32(p, __builtin_bit_cast(u32, f)); }
inline double ldd64(const u8* p) {
    u32 hi = ld32(p), lo = ld32(p + 4);
    return __builtin_bit_cast(double, (u64(hi) << 32) | lo);
}
inline float fneg(float v) { return __builtin_bit_cast(float, __builtin_bit_cast(u32, v) ^ 0x80000000u); }
inline double dneg(double v) { return __builtin_bit_cast(double, __builtin_bit_cast(u64, v) ^ 0x8000000000000000ull); }
inline double dabs(double v) { return __builtin_bit_cast(double, __builtin_bit_cast(u64, v) & 0x7FFFFFFFFFFFFFFFull); }

// Ctx::fctiw(v, true)
inline s32 fctiwz(double v) {
    if (v != v) return s32(0x80000000u);
    if (v >= 2147483647.0) return 0x7FFFFFFF;
    if (v <= -2147483648.0) return s32(0x80000000u);
    return s32(v);
}

struct Env {
    u8* mem;
    u32 mask;
    u8* h(u32 a) const { return mem + (a & mask); }
};

constexpr u32 kMtxPtr = 0x803AE0C4u;     // r13 - 0x71FC: current matrix pointer
constexpr u32 kMtxBase = 0x803AE0C0u;    // r13 - 0x7200: matrix stack base
constexpr u32 kSinCos = 0x802D7758u;     // Ninja sin/cos table, 8 bytes per 1/65536 turn
constexpr u32 kDebugFlag = 0x801CC16Bu;  // collision debug draw
constexpr u32 kG0 = 0x80294AECu;         // r30 - 0x7EAC: (0,0,0) origin, zeroed by the HLE prologue
constexpr u32 kE1 = 0x80294AF8u;         // r28: v1 - v0 (then in triangle space)
constexpr u32 kE2 = 0x80294B04u;         // r29: v2 - v0
constexpr u32 kHitTris = 0x80294B10u;    // r21: 9 words per hit
constexpr u32 kHitRec = 0x8028FC98u;     // r27: 0x9C per hit
constexpr u32 kHitOut = 0x80295D10u;     // 0x58 per hit
constexpr u32 kMaxHits = 0x80u;

// The game body draws debug geometry when this byte is 1: keep that case on the original.
inline bool needOrig(const Env& e) { return *e.h(kDebugFlag) == 1u; }

struct Consts {
    double kZero;     // r2-0x60B0 (9F50)
    float kOne;       // 9F58
    double kAng;      // 9F60 (f64)  rad -> BAMS
    float kHalf;      // 9F78
    float kPos;       // 9F7C  +0.99996
    float kEps;       // 9F80  0.002
    float kNegP;      // 9F84  -0.99996
    float kMinus1;    // 9F88
    float kThird;     // 9F8C
    double kMagic;    // 9F90 (f64)
    float aOne;       // A7A4
    float aHalfPi;    // A7AC
    float aZero;      // A7B0
    float aHalf;      // A7B4
    float aThree;     // A7B8
    float aPi;        // A7BC
    float aNaN;       // 0x801D3088
    float aInf;       // 0x801D308C
    float unitOne;    // r13-0x7BAC (njUnitMatrix diagonal)
};

inline Consts loadConsts(const Env& e, u32 r2, u32 r13) {
    Consts k;
    k.kZero = double(ldf(e.h(r2 + 0xFFFF9F50u)));
    k.kOne = ldf(e.h(r2 + 0xFFFF9F58u));
    k.kAng = ldd64(e.h(r2 + 0xFFFF9F60u));
    k.kHalf = ldf(e.h(r2 + 0xFFFF9F78u));
    k.kPos = ldf(e.h(r2 + 0xFFFF9F7Cu));
    k.kEps = ldf(e.h(r2 + 0xFFFF9F80u));
    k.kNegP = ldf(e.h(r2 + 0xFFFF9F84u));
    k.kMinus1 = ldf(e.h(r2 + 0xFFFF9F88u));
    k.kThird = ldf(e.h(r2 + 0xFFFF9F8Cu));
    k.kMagic = ldd64(e.h(r2 + 0xFFFF9F90u));
    k.aOne = ldf(e.h(r2 + 0xFFFFA7A4u));
    k.aHalfPi = ldf(e.h(r2 + 0xFFFFA7ACu));
    k.aZero = ldf(e.h(r2 + 0xFFFFA7B0u));
    k.aHalf = ldf(e.h(r2 + 0xFFFFA7B4u));
    k.aThree = ldf(e.h(r2 + 0xFFFFA7B8u));
    k.aPi = ldf(e.h(r2 + 0xFFFFA7BCu));
    k.aNaN = ldf(e.h(0x801D3088u));
    k.aInf = ldf(e.h(0x801D308Cu));
    k.unitOne = ldf(e.h(r13 + 0xFFFF8454u));
    return k;
}

// ---- inlined Ninja helpers (float) ----

// 801110B4: 1/sqrt(x) by three Newton steps (x > 0), else NaN/Inf constants.
inline float nInvSqrt(const Consts& k, float f1) {
    float f0 = k.aZero;
    if (f1 > f0) {
        float f2 = 1.0f / __builtin_sqrtf(f1);
        const float f4 = k.aHalf;
        const float f3 = k.aThree;
        f0 = f2 * f2;
        f2 = f4 * f2;
        f0 = -(f1 * f0 - f3);
        f2 = f2 * f0;
        f0 = f2 * f2;
        f2 = f4 * f2;
        f0 = -(f1 * f0 - f3);
        f2 = f2 * f0;
        f0 = f2 * f2;
        f2 = f4 * f2;
        f0 = -(f1 * f0 - f3);
        return f2 * f0;
    }
    if (f1 == f0) return k.aInf;
    return k.aNaN;
}
// 80111058: asin
inline float nAsin(const Consts& k, float x) {
    float f1 = -(x * x - k.aOne);
    f1 = nInvSqrt(k, f1);
    f1 = x * f1;
    return std::atan(f1);
}
// 80111124: acos
inline float nAcos(const Consts& k, float x) {
    float f1 = -(x * x - k.aOne);
    f1 = nInvSqrt(k, f1);
    f1 = x * f1;
    f1 = std::atan(f1);
    return k.aHalfPi - f1;
}
// 80111168: atan2(y = f1, x = f2), sign tests on the raw bits.
inline float nAtan2(const Consts& k, float y, float x) {
    const u32 sy = __builtin_bit_cast(u32, y) & 0x80000000u;
    const u32 sx = __builtin_bit_cast(u32, x) & 0x80000000u;
    if (sx == sy) {
        if (sx != 0u) {
            const float r = std::atan(y / x);
            return r - k.aPi;
        }
        if (x == k.aZero) return k.aHalfPi;
        return std::atan(y / x);
    }
    if (x < k.aZero) {
        const float r = std::atan(y / x);
        return k.aPi + r;
    }
    if (x == k.aZero) return __builtin_bit_cast(float, sy + 0x3FC90FDBu);
    return std::atan(y / x);
}

// sa2bCalcPoint math on a host matrix.
inline void calcPoint(const float* m, float x, float y, float z, float& ox, float& oy, float& oz) {
    ox = (m[0] * x + m[2] * z) + (m[1] * y + m[3]);
    oy = (m[4] * x + m[6] * z) + (m[5] * y + m[7]);
    oz = (m[8] * x + m[10] * z) + (m[9] * y + m[11]);
}

// 8011BF0C njRotateX(ang): columns 1/2.
inline void rotX(const Env& e, float* m, u32 ang) {
    const u8* t = e.h(kSinCos + ((ang & 0xFFFFu) << 3));
    const float s = ldf(t), c = ldf(t + 4);
    const float f9 = s, p9 = c;      // ps (sin, cos)
    const float f8 = c, p8 = fneg(s);  // ps (cos, -sin)
    for (int r = 0; r < 3; r++) {
        const float a = m[r * 4 + 1], b = m[r * 4 + 2];
        const float f3 = f8 * a, p3 = p8 * a;
        m[r * 4 + 1] = f9 * b + f3;
        m[r * 4 + 2] = p9 * b + p3;
    }
}
// 8011BF64 njRotateY(ang): columns 0/2.
inline void rotY(const Env& e, float* m, u32 ang) {
    const u8* t = e.h(kSinCos + ((ang & 0xFFFFu) << 3));
    const float s = ldf(t), c = ldf(t + 4);
    const float f8 = c, p8 = s;
    const float f9 = fneg(s), p9 = c;
    for (int r = 0; r < 3; r++) {
        const float a = m[r * 4 + 0], b = m[r * 4 + 2];
        float f0 = f8 * a, p0 = p8 * a;
        const float n0 = f9 * b + f0;
        const float n1 = p9 * b + p0;
        m[r * 4 + 0] = n0;
        m[r * 4 + 2] = n1;
    }
}
// PSMTXInverse HLE math, in place. Returns false (matrix unchanged) when singular.
inline bool invert(float* m) {
    float s[3][4];
    std::memcpy(s, m, 48);
    const float c00 = s[1][1] * s[2][2] - s[2][1] * s[1][2];
    const float c01 = s[2][1] * s[0][2] - s[0][1] * s[2][2];
    const float c02 = s[0][1] * s[1][2] - s[1][1] * s[0][2];
    const float det = s[0][0] * c00 + s[1][0] * c01 + s[2][0] * c02;
    if (det == 0.f) return false;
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
    std::memcpy(m, out, 48);
    return true;
}
// 801151F4 njScalor: 1 / (1 / sqrt(x*x + y*y + z*z)), float.
inline float scalor(float x, float y, float z) {
    float f0 = x * x;
    f0 = (y * y + f0);
    float f1 = (z * z + f0);
    f1 = 1.0f / __builtin_sqrtf(f1);
    return 1.0f / f1;
}
// 80115D24 njUnitVector (in place).
inline void unitVec(float& x, float& y, float& z) {
    float f0 = x * x;
    f0 = (y * y + f0);
    const float f1 = (z * z + f0);
    f0 = 1.0f / __builtin_sqrtf(f1);
    x = f0 * x;
    y = f0 * y;
    z = f0 * z;
}

inline void loadMtxBe(const u8* p, float* m) { for (int i = 0; i < 12; i++) m[i] = ldf(p + 4 * i); }
inline void storeMtxBe(u8* p, const float* m) { for (int i = 0; i < 12; i++) stf(p + 4 * i, m[i]); }

// The game body after the target lookup: `tris` = the triangle pointers it would read from
// node+0x1C (count n), qAddr = r3, flagR6 = r6. r13-0x7754 must already be 0 and the 3 globals at
// 0x80294AEC zeroed (the HLE prologue does both, as the game does). Returns r3.
inline u32 sweep(const Env& e, const Consts& k, u32 r13, u32 qAddr, const u32* tris, s32 n, u32 flagR6) {
    u8* const q = e.h(qAddr);
    const float qR = ldf(q);
    // prologue values (f23 = |vel|, f22 = 0.5 * r)
    const double f23 = double(scalor(ldf(q + 0x10u), ldf(q + 0x14u), ldf(q + 0x18u)));
    const float f22 = float(double(k.kHalf) * double(qR));

    // njPushMatrix (sa2bPushMatrix HLE: no bound check)
    const u32 cur0 = ld32(e.h(kMtxPtr));
    const u32 slot = cur0 + 0x30u;
    st32(e.h(kMtxPtr), slot);
    std::memmove(e.h(slot), e.h(cur0), 48);
    float m[12];
    loadMtxBe(e.h(slot), m);

    const float f27 = float(k.kZero);
    const float f24 = k.kOne, f25 = k.kMinus1, f26 = k.kThird;
    const float f28 = k.kPos, f29 = k.kNegP, f30 = k.kEps;
    const double f31 = k.kAng;

    u8* const g0 = e.h(kG0);
    u8* const e1p = e.h(kE1);
    u8* const e2p = e.h(kE2);
    u32 hitTris = kHitTris;
    u32 rec = kHitRec;

    u8* const cTri = e.h(r13 + 0xFFFF8858u);
    u8* const cEnd = e.h(r13 + 0xFFFF8854u);
    u8* const cHitAll = e.h(r13 + 0xFFFF8850u);
    u8* const cHits = e.h(r13 + 0xFFFF88ACu);

    for (s32 ti = 0; ti < n; ti++) {
        st32(cTri, ld32(cTri) + 1u);
        const u32 tri = tris[ti];
        const u8* const tp = e.h(tri);
        // relative triangle edges
        const double v0x = double(ldf(tp + 0x18u));
        const float v0y = ldf(tp + 0x1Cu);
        const float v0z = ldf(tp + 0x20u);
        float e1x = float(double(ldf(tp + 0x24u)) - v0x);
        float e1y = float(double(ldf(tp + 0x28u)) - double(v0y));
        float e1z = float(double(ldf(tp + 0x2Cu)) - double(v0z));
        float e2x = float(double(ldf(tp + 0x30u)) - v0x);
        float e2y = float(double(ldf(tp + 0x34u)) - double(v0y));
        float e2z = float(double(ldf(tp + 0x38u)) - double(v0z));
        // relative position (S_10C) and velocity (S_100), raw copy of the latter
        float px = float(double(ldf(q + 4u)) - v0x);
        float py = float(double(ldf(q + 8u)) - double(v0y));
        float pz = float(double(ldf(q + 0xCu)) - double(v0z));
        float vx = ldf(q + 0x10u), vy = ldf(q + 0x14u), vz = ldf(q + 0x18u);

        // njUnitMatrix(current)
        {
            const float one = k.unitOne;
            const float z = one - one;
            m[0] = one; m[1] = z; m[2] = z; m[3] = z;
            m[4] = z; m[5] = one; m[6] = z; m[7] = z;
            m[8] = z; m[9] = z; m[10] = one; m[11] = z;
        }
        // normal = cross(e1 - 0, e2 - 0) with the globals at kG0 (all 0 in practice)
        float nx, ny, nz;
        {
            const float g0x = ldf(g0), g0y = ldf(g0 + 4u), g0z = ldf(g0 + 8u);
            const float f4a = g0y;
            const double f3a = double(g0z);
            const float f7 = float(double(e1y) - double(f4a));
            const float f6 = float(double(e1z) - f3a);
            const double f3 = double(float(f3a - double(e2z)));
            const float f5 = float(double(g0x) - double(e2x));
            const float f4 = float(double(f4a) - double(e2y));
            const double d0 = double(float(f3 * double(f7)));
            const float f8 = float(double(e1x) - double(g0x));
            double d1 = double(f5 * f6);
            const double d2 = double(float((double(f4 * f6) - d0)));
            const double d0b = double(f4 * f8);
            d1 = double(float((f3 * double(f8) - d1)));
            const double d0c = double(float((double(f5 * f7) - d0b)));
            nx = float(d2);
            ny = float(d1);
            nz = float(d0c);
        }
        {
            const float len = scalor(nx, ny, nz);
            if (double(f27) == double(len)) {
                nx = f27; ny = f24; nz = f27;
            } else {
                unitVec(nx, ny, nz);
            }
        }
        // angles (S_120 = rotX angle, r22 = rotY angle)
        u32 angX, angY;
        {
            const double d0 = double(ny);
            bool flat = false, flatDown = false;
            if (d0 > double(f28)) {
                flat = true;
            } else if (dabs(double(nz)) < double(f30) && dabs(double(nx)) < double(f30) && d0 > double(f27)) {
                flat = true;
            }
            if (!flat) {
                if (d0 < double(f29)) {
                    flatDown = true;
                } else if (dabs(double(nz)) < double(f30) && dabs(double(nx)) < double(f30) && d0 < double(f27)) {
                    flatDown = true;
                }
            }
            if (flat) {
                angX = 0u;
                angY = 0u;
            } else if (flatDown) {
                angX = 0xFFFF8000u;
                angY = 0xFFFF8000u;
            } else {
                const float ac = nAcos(k, ny);
                angX = 0u - u32(fctiwz(f31 * double(ac)));
                const float at = nAtan2(k, nx, nz);
                angY = 0u - u32(fctiwz(f31 * double(at)));
            }
        }
        rotX(e, m, angX);
        rotY(e, m, angY);
        calcPoint(m, e1x, e1y, e1z, e1x, e1y, e1z);
        calcPoint(m, e2x, e2y, e2z, e2x, e2y, e2z);
        calcPoint(m, px, py, pz, px, py, pz);
        calcPoint(m, vx, vy, vz, vx, vy, vz);
        stf(e1p, e1x); stf(e1p + 4u, e1y); stf(e1p + 8u, e1z);
        stf(e2p, e2x); stf(e2p + 4u, e2y); stf(e2p + 8u, e2z);

        float f21 = qR;
        const u32 r22 = ld32(tp + 0x3Cu) & 0x800000u;
        if (r22 != 0u && double(py) < double(f27)) f21 = f21 * f25;

        // step = unit(vel) * f22
        float sx = vx, sy = vy, sz = vz;
        {
            const float len = scalor(sx, sy, sz);
            if (double(f27) == double(len)) {
                sx = f27; sy = f27; sz = f27;
            } else {
                unitVec(sx, sy, sz);
            }
            sx = float(double(sx) * double(f22));
            sy = float(double(sy) * double(f22));
            sz = float(double(sz) * double(f22));
        }

        // march
        float cx = px, cy = py, cz = pz;
        double f2 = k.kZero;
        bool hit = false;
        // per-step loads of the globals (they never change inside the loop)
        const float G0x = ldf(g0), G0y = ldf(g0 + 4u), G0z = ldf(g0 + 8u);
        for (;;) {
            bool more = true;
            if (!(f2 < f23)) {  // f2 >= f23 or unordered? fcmp: gt || eq
                if (f2 > f23 || f2 == f23) {
                    more = false;
                    st32(cEnd, ld32(cEnd) + 1u);
                    cx = float(double(px) + double(vx));
                    cy = float(double(py) + double(vy));
                    cz = float(double(pz) + double(vz));
                }
            }
            const double d0 = double(cy);
            const double r = double(qR);
            const double a3 = dabs(d0);
            if (a3 < r || a3 == r) {
                bool in = false;
                if (flagR6 != 0u) {
                    const float f5 = G0x, f8 = e1x, f11 = e2x;
                    double d1 = double(f5 + f8);
                    const float f6 = G0y, f9 = e1y, f12 = e2y;
                    double d3 = double(float(double(f11) + d1));
                    d1 = double(f6 + f9);
                    float f7 = G0z;
                    const float f10 = e1z;
                    float f4 = float(double(f26) * d3);
                    d3 = double(float(double(f12) + d1));
                    d1 = double(f7 + f10);
                    const float f13 = e2z;
                    float f20 = f5 - f4;
                    float f5b = float(double(f26) * d3);
                    d3 = double(float(double(f13) + d1));
                    float f8b = f8 - f4;
                    d1 = double(f20 * f20);
                    d3 = double(float(double(f26) * d3));
                    f20 = f6 - f5b;
                    f8b = f8b * f8b;
                    float f6b = f9 - f5b;
                    d1 = double(float((double(f20 * f20) + d1)));
                    f7 = float(double(f7) - d3);
                    f8b = (f6b * f6b + f8b);
                    f6b = float(double(f10) - d3);
                    d1 = double(float((double(f7 * f7) + d1)));
                    f8b = (f6b * f6b + f8b);
                    if (double(f8b) > d1) d1 = double(f8b);
                    const float f6c = f11 - f4;
                    const float f4c = f12 - f5b;
                    d3 = double(float(double(f13) - d3));
                    float f5c = f6c * f6c;
                    f5c = (f4c * f4c + f5c);
                    f5c = float((d3 * d3 + double(f5c)));
                    if (double(f5c) > d1) d1 = double(f5c);
                    // distance of the centre to each vertex against d1
                    const float f4d = cx;
                    const float f5d = cz;
                    auto near = [&](float vxx, float vyy, float vzz) -> bool {
                        double t = double(float(double(vxx) - double(f4d)));
                        float f6d = float(t * t);
                        if (double(f6d) > d1 || double(f6d) == d1) return false;
                        t = double(float(double(vzz) - double(f5d)));
                        f6d = float((t * t + double(f6d)));
                        if (double(f6d) > d1 || double(f6d) == d1) return false;
                        t = double(float(double(vyy) - d0));
                        f6d = float((t * t + double(f6d)));
                        if (double(f6d) > d1 || double(f6d) == d1) return false;
                        return true;
                    };
                    if (near(G0x, G0y, G0z)) in = true;
                    else if (near(e1x, e1y, e1z)) in = true;
                    else if (near(e2x, e2y, e2z)) in = true;
                } else {
                    const float f10 = G0x, f13 = e1x;
                    const double d0b = double(e2x);
                    const double d1 = double(cx);
                    float f6 = f13 - f10;
                    const float f11 = G0z;
                    float f4 = float(d0b - double(f13));
                    float f7 = e1z;
                    const float f12 = cz;
                    const float f20 = e2z;
                    const float f9 = f7 - f11;
                    float f5 = f12 - f11;
                    double d3 = double(f12 - f7);
                    float f8 = float(d1 - double(f10));
                    f5 = f6 * f5;
                    f7 = f20 - f7;
                    f6 = float(d1 - double(f13));
                    d3 = double(float(double(f4) * d3));
                    f8 = (f9 * f8 - f5);
                    f5 = float(double(f10) - d0b);
                    f7 = float((double(f7 * f6) - d3));
                    f4 = f12 - f20;
                    const float f6e = f11 - f20;
                    d3 = double(f8 * f7);
                    double d1b = double(float(d1 - d0b));
                    const double d0c = double(f5 * f4);
                    if (d3 > double(f27) || d3 == double(f27)) {
                        d1b = double(float((double(f6e) * d1b - d0c)));
                        double t = double(float(double(f7) * d1b));
                        if (t > double(f27) || t == double(f27)) {
                            t = double(float(d1b * double(f8)));
                            if (t > double(f27) || t == double(f27)) in = true;
                        }
                    }
                }
                if (in) {
                    st32(cHitAll, ld32(cHitAll) + 1u);
                    hit = true;
                    break;
                }
            }
            if (!more) break;
            f2 = double(float(f2 + double(f22)));
            cx = float(double(cx) + double(sx));
            cy = float(double(cy) + double(sy));
            cz = float(double(cz) + double(sz));
        }
        if (!hit) continue;

        // ---- hit record ----
        u8* const ht = e.h(hitTris);
        std::memcpy(ht, tp + 0x18u, 36);
        hitTris += 0x24u;

        u32 S[22];  // S_54 .. S_A8 (record +0x44 .. +0x98), raw bits
        auto Sf = [&](u32 off) -> float& { return reinterpret_cast<float&>(S[(off - 0x54u) >> 2]); };
        const double d1py = double(py);
        Sf(0xA4) = float(d1py);
        Sf(0x5C) = nx; Sf(0x60) = ny; Sf(0x64) = nz;
        Sf(0xA8) = float(d1py + double(vy));
        if (r22 == 0u || d1py > double(f27) || d1py == double(f27)) {
            Sf(0x68) = nx; Sf(0x6C) = ny; Sf(0x70) = nz;
        } else {
            Sf(0x68) = float(dneg(double(nx)));
            Sf(0x6C) = float(dneg(double(ny)));
            Sf(0x70) = float(dneg(double(nz)));
        }
        {
            const double d0 = double(Sf(0x70));
            bool up = false, down = false;
            if (d0 > double(f28)) up = true;
            else if (dabs(double(Sf(0x68))) < double(f30) && dabs(double(Sf(0x6C))) < double(f30) && d0 > double(f27)) up = true;
            if (!up) {
                if (d0 < double(f29)) down = true;
                else if (dabs(double(Sf(0x68))) < double(f30) && dabs(double(Sf(0x6C))) < double(f30) && d0 < double(f27)) down = true;
            }
            if (up) {
                S[0] = 0x4000u; S[1] = 0u;
            } else if (down) {
                S[0] = 0xC000u; S[1] = 0u;
            } else {
                const float at = nAtan2(k, Sf(0x68), Sf(0x6C));
                S[1] = 0u - u32(fctiwz(f31 * double(at)));
                const float as = nAsin(k, Sf(0x70));
                S[0] = u32(fctiwz(f31 * double(as)));
            }
        }
        invert(m);  // njInvertMatrix(current); unchanged when singular
        const double tv0x = double(ldf(tp + 0x18u)), tv0y = double(ldf(tp + 0x1Cu)), tv0z = double(ldf(tp + 0x20u));
        {
            float ox, oy, oz;
            calcPoint(m, px, f27, pz, ox, oy, oz);
            Sf(0x74) = float(double(ox) + tv0x);
            Sf(0x78) = float(double(oy) + tv0y);
            Sf(0x7C) = float(double(oz) + tv0z);
            calcPoint(m, px, f21, pz, ox, oy, oz);
            Sf(0x80) = float(double(ox) + tv0x);
            Sf(0x84) = float(double(oy) + tv0y);
            Sf(0x88) = float(double(oz) + tv0z);
            calcPoint(m, vx, f27, vz, ox, oy, oz);
            Sf(0x8C) = ox; Sf(0x90) = oy; Sf(0x94) = oz;
            calcPoint(m, f27, vy, f27, ox, oy, oz);
            Sf(0x98) = ox; Sf(0x9C) = oy; Sf(0xA0) = oz;
        }
        u8* const rp = e.h(rec);
        std::memcpy(rp + 4u, tp, 0x40u);
        for (u32 i = 0u; i < 22u; i++) st32(rp + 0x44u + 4u * i, S[i]);
        const u32 hits = ld32(cHits) + 1u;
        st32(cHits, hits);
        rec += 0x9Cu;
        if (hits == kMaxHits) break;  // (the debug flag case is left to the game body)
    }

    // matrix back to memory, then njPopMatrix
    storeMtxBe(e.h(slot), m);
    {
        const u32 cur = ld32(e.h(kMtxPtr));
        const u32 nx = cur - 0x30u;
        if (nx >= ld32(e.h(kMtxBase))) st32(e.h(kMtxPtr), nx);
    }

    const s32 count = s32(ld32(cHits));
    if (count < 1) return 0u;

    // lowest final height
    s32 best = 0;
    {
        double f1 = double(ldf(e.h(kHitRec + 0x98u)));
        for (s32 i = 1; i < count; i++) {
            const double f0 = double(ldf(e.h(kHitRec + u32(i) * 0x9Cu + 0x98u)));
            if (f0 < f1) { f1 = f0; best = i; }
        }
    }
    for (s32 i = 0; i < count; i++) {
        std::memmove(e.h(kHitOut + u32(i) * 0x58u), e.h(kHitRec + u32(i) * 0x9Cu + 0x44u), 0x58u);
    }
    st16(q + 0x28u, u32(count));
    st16(q + 0x2Au, u32(best));
    const u8* const br = e.h(kHitRec + u32(best) * 0x9Cu + 0x44u);
    std::memmove(q + 0x34u, br, 0x20u);          // +0x44 .. +0x60
    std::memmove(q + 0x6Cu, br + 0x38u, 0x18u);  // +0x7C .. +0x90
    if (count == 1) {
        std::memmove(q + 0x54u, br + 0x20u, 0x18u);  // +0x64 .. +0x78
        return 1u;
    }
    std::memmove(q + 0x54u, e.h(kHitRec + 0x64u), 0x18u);
    float acc[6];
    for (int j = 0; j < 6; j++) acc[j] = ldf(q + 0x54u + 4u * j);
    for (s32 i = 1; i < count; i++) {
        const u8* const r = e.h(kHitRec + u32(i) * 0x9Cu + 0x64u);
        for (int j = 0; j < 6; j++) acc[j] = float(double(acc[j]) + double(ldf(r + 4u * j)));
    }
    {
        const double cnt = __builtin_bit_cast(double, (u64(0x43300000u) << 32) | (u32(count) ^ 0x80000000u));
        double f1 = double(float(cnt - k.kMagic));
        f1 = double(float(double(k.kOne) / f1));
        for (int j = 0; j < 6; j++) stf(q + 0x54u + 4u * j, float(double(acc[j]) * f1));
    }
    return 1u;
}

}  // namespace w54
