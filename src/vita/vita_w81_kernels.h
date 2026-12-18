// Wave 81 — pure float32 collision early-reject and particle billboard kernels shared between
// src/vita/vita_hle_fast.cpp and the Mac self-tests (tools/vita/tests/test_w81.cpp).
//
// Every collision reject kernel obeys a strict conservative invariant:
//   returns true  => guaranteed NO hit under ANY branch of the original PPC function (0 side effects)
//   returns false => may intersect (caller invokes the exact original PPC function for hit & push-out)
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>

namespace w81 {

using u8 = std::uint8_t;
using u16 = std::uint16_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;

inline u32 ld32(const u8* p) { u32 v; std::memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline u16 ld16(const u8* p) { u16 v; std::memcpy(&v, p, 2); return __builtin_bswap16(v); }
inline void st32(u8* p, u32 v) { v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }
inline float ldf(const u8* p) { return __builtin_bit_cast(float, ld32(p)); }
inline void stf(u8* p, float f) { st32(p, __builtin_bit_cast(u32, f)); }

inline void rotX(const u8* scTbl, float& x, float& y, float& z, u32 ang) {
    (void)x;
    if ((ang & 0xFFFFu) == 0u) return;
    const u8* q = scTbl + ((ang << 3) & 0x7FFF8u);
    const float s = ldf(q), cs = ldf(q + 4u);
    const float ny = cs * y - s * z, nz = s * y + cs * z;
    y = ny; z = nz;
}

inline void rotY(const u8* scTbl, float& x, float& y, float& z, u32 ang) {
    (void)y;
    if ((ang & 0xFFFFu) == 0u) return;
    const u8* q = scTbl + ((ang << 3) & 0x7FFF8u);
    const float s = ldf(q), cs = ldf(q + 4u);
    const float nx = cs * x + s * z, nz = -s * x + cs * z;
    x = nx; z = nz;
}

inline void rotZ(const u8* scTbl, float& x, float& y, float& z, u32 ang) {
    (void)z;
    if ((ang & 0xFFFFu) == 0u) return;
    const u8* q = scTbl + ((ang << 3) & 0x7FFF8u);
    const float s = ldf(q), cs = ldf(q + 4u);
    const float nx = cs * x - s * y, ny = s * x + cs * y;
    x = nx; y = ny;
}

// Identical to main.dol 0x8000ECAC / 0x8000EB90 / 0x8000EDD0 / 0x8000EAA0.
inline void colCalcCenter(const u8* scTbl, const u8* twp, const u8* ep,
                          float& ox, float& oy, float& oz) {
    const u32 flags = ld32(ep + 4u);
    const float lx = ldf(ep + 8u), ly = ldf(ep + 12u), lz = ldf(ep + 16u);
    if (flags & 0x20u) {
        ox = lx; oy = ly; oz = lz;
        return;
    }
    const float px = ldf(twp + 0x14u), py = ldf(twp + 0x18u), pz = ldf(twp + 0x1Cu);
    if ((flags & 0x8000u) || (lx == 0.f && ly == 0.f && lz == 0.f)) {
        ox = px + lx; oy = py + ly; oz = pz + lz;
        return;
    }
    const u32 ax = ld32(twp + 0x08u);
    const u32 ay = ld32(twp + 0x0Cu);
    const u32 az = ld32(twp + 0x10u);
    float vx = lx, vy = ly, vz = lz;
    if (flags & 0x200u) {
        rotX(scTbl, vx, vy, vz, ax);
        rotZ(scTbl, vx, vy, vz, az);
        rotY(scTbl, vx, vy, vz, ay);
    } else {
        rotY(scTbl, vx, vy, vz, ay);
        rotX(scTbl, vx, vy, vz, ax);
        rotZ(scTbl, vx, vy, vz, az);
    }
    ox = px + vx; oy = py + vy; oz = pz + vz;
}

// Identical to main.dol 0x8000E960: rotates (0, 1, 0) by entity + collider rotation.
inline void colCalcAxisY(const u8* scTbl, const u8* twp, const u8* ep,
                         float& ox, float& oy, float& oz) {
    const u32 flags = ld32(ep + 4u);
    const u32 ex = ld32(ep + 0x24u);
    const u32 ey = ld32(ep + 0x28u);
    const u32 ez = ld32(ep + 0x2Cu);
    float vx = 0.f, vy = 1.f, vz = 0.f;
    if (flags & 0x200u) {
        rotX(scTbl, vx, vy, vz, ex);
        rotZ(scTbl, vx, vy, vz, ez);
        rotY(scTbl, vx, vy, vz, ey);
        if ((flags & 0x8020u) == 0u) {
            rotX(scTbl, vx, vy, vz, ld32(twp + 0x08u));
            rotZ(scTbl, vx, vy, vz, ld32(twp + 0x10u));
            rotY(scTbl, vx, vy, vz, ld32(twp + 0x0Cu));
        }
    } else {
        // rotY on (0, 1, 0) is a no-op
        rotX(scTbl, vx, vy, vz, ex);
        rotZ(scTbl, vx, vy, vz, ez);
        if ((flags & 0x8020u) == 0u) {
            rotY(scTbl, vx, vy, vz, ld32(twp + 0x0Cu));
            rotX(scTbl, vx, vy, vz, ld32(twp + 0x08u));
            rotZ(scTbl, vx, vy, vz, ld32(twp + 0x10u));
        }
    }
    ox = vx; oy = vy; oz = vz;
}

// Identical to main.dol 0x8000EEEC: offsets entity pos by e->0x18 along gravity axis.
inline bool colCalcCenterGravity(u32 gravDir, const u8* twp, const u8* ep,
                                 float& ox, float& oy, float& oz) {
    const float px = ldf(twp + 0x14u), py = ldf(twp + 0x18u), pz = ldf(twp + 0x1Cu);
    const float h = ldf(ep + 0x18u);
    switch (gravDir) {
        case 0u: ox = px - h; oy = py;     oz = pz;     return true;
        case 1u: ox = px + h; oy = py;     oz = pz;     return true;
        case 2u: ox = px;     oy = py - h; oz = pz;     return true;
        case 3u: ox = px;     oy = py + h; oz = pz;     return true;
        case 4u: ox = px;     oy = py;     oz = pz - h; return true;
        case 5u: ox = px;     oy = py;     oz = pz + h; return true;
        default: return false;
    }
}

// Conservative safety margin to ensure float rounding differences never produce a false reject.
constexpr float kColMargin = 1e-3f;

// 0x8000A6C0: Sphere vs Sphere
inline bool rejectSphereSphere(const u8* scTbl, const u8* twA, const u8* eA,
                               const u8* twB, const u8* eB) {
    float ax, ay, az, bx, by, bz;
    colCalcCenter(scTbl, twA, eA, ax, ay, az);
    colCalcCenter(scTbl, twB, eB, bx, by, bz);
    const float dx = ax - bx, dy = ay - by, dz = az - bz;
    const float rSum = ldf(eA + 0x14u) + ldf(eB + 0x14u) + kColMargin;
    return (dx * dx + dy * dy + dz * dz) >= rSum * rSum;
}

// 0x8000987C (Sphere vs Rotated Capsule/Cylinder) & 0x800088DC (variant)
// checkCaps=true for 0x8000987C/0x800088DC (can also hit end caps within rA of P0/P1).
inline bool rejectSphereRotCyl(const u8* scTbl, const u8* twA, const u8* eA,
                               const u8* twB, const u8* eB, bool checkCaps) {
    float ax, ay, az, bx, by, bz, ux, uy, uz;
    colCalcCenter(scTbl, twA, eA, ax, ay, az);
    colCalcAxisY(scTbl, twB, eB, ux, uy, uz);
    colCalcCenter(scTbl, twB, eB, bx, by, bz);
    const float rA = ldf(eA + 0x14u);
    const float rB = ldf(eB + 0x14u);
    const float hB = ldf(eB + 0x18u);
    const float p0x = bx - hB * ux, p0y = by - hB * uy, p0z = bz - hB * uz;
    const float p1x = bx + hB * ux, p1y = by + hB * uy, p1z = bz + hB * uz;
    const float len2 = ux * ux + uy * uy + uz * uz;
    if (!(len2 > 1e-8f)) return false;
    const float t = ((ax - p0x) * ux + (ay - p0y) * uy + (az - p0z) * uz) / len2;
    const float qx = p0x + t * ux, qy = p0y + t * uy, qz = p0z + t * uz;
    const float dx = ax - qx, dy = ay - qy, dz = az - qz;
    const float rSum = rA + rB + kColMargin;
    if ((dx * dx + dy * dy + dz * dz) >= rSum * rSum) return true;
    const float v1x = p1x - qx, v1y = p1y - qy, v1z = p1z - qz;
    const float v0x = p0x - qx, v0y = p0y - qy, v0z = p0z - qz;
    if (v1x * v0x + v1y * v0y + v1z * v0z <= 1e-4f) return false;
    if (!checkCaps) return true;
    const float rAM = rA + kColMargin;
    const float rA2 = rAM * rAM;
    if ((v1x * v1x + v1y * v1y + v1z * v1z) < rA2) return false;
    if ((v0x * v0x + v0y * v0y + v0z * v0z) < rA2) return false;
    return true;
}

// 0x8000C964: Capsule/Cylinder A (form 7) vs Rotated Cylinder B (form 4)
inline bool rejectCylRotCyl(const u8* scTbl, const u8* twA, const u8* eA,
                            const u8* twB, const u8* eB) {
    float ax, ay, az, bx, by, bz, ux, uy, uz;
    colCalcCenter(scTbl, twA, eA, ax, ay, az);
    colCalcAxisY(scTbl, twB, eB, ux, uy, uz);
    colCalcCenter(scTbl, twB, eB, bx, by, bz);
    const float rSum = ldf(eA + 0x14u) + ldf(eB + 0x14u) + kColMargin;
    const float hSum = ldf(eA + 0x18u) + ldf(eB + 0x18u);
    const float p0x = bx - hSum * ux, p0y = by - hSum * uy, p0z = bz - hSum * uz;
    const float p1x = bx + hSum * ux, p1y = by + hSum * uy, p1z = bz + hSum * uz;
    const float len2 = ux * ux + uy * uy + uz * uz;
    if (!(len2 > 1e-8f)) return false;
    const float t = ((ax - p0x) * ux + (ay - p0y) * uy + (az - p0z) * uz) / len2;
    const float qx = p0x + t * ux, qy = p0y + t * uy, qz = p0z + t * uz;
    const float dx = ax - qx, dy = ay - qy, dz = az - qz;
    if ((dx * dx + dy * dy + dz * dz) >= rSum * rSum) return true;
    const float v1x = p1x - qx, v1y = p1y - qy, v1z = p1z - qz;
    const float v0x = p0x - qx, v0y = p0y - qy, v0z = p0z - qz;
    return (v1x * v0x + v1y * v0y + v1z * v0z) > 1e-4f;
}

// 0x800090E8: Sphere A vs Y-Rotated Box B
inline bool rejectSphereBoxY(const u8* scTbl, float k8044,
                             const u8* twA, const u8* eA,
                             const u8* twB, const u8* eB) {
    float ax, ay, az, bx, by, bz;
    colCalcCenter(scTbl, twA, eA, ax, ay, az);
    colCalcCenter(scTbl, twB, eB, bx, by, bz);
    const float rA = ldf(eA + 0x14u);
    const float hx = ldf(eB + 0x14u) + rA + kColMargin;
    const float hy = ldf(eB + 0x18u);
    const float hz = ldf(eB + 0x1Cu) + rA + kColMargin;
    const float yATop = ay + rA, yABot = ay - rA;
    const float yBTop = by + hy, yBBot = by - hy;
    if (yATop <= yBBot - kColMargin) return true;
    if (yABot >= yBTop + kColMargin && yATop >= yBBot + k8044 + kColMargin) return true;
    float lx = ax - bx, ly = ay - by, lz = az - bz;
    const u32 negAngY = 0u - (ld32(twB + 0x0Cu) + ld32(eB + 0x28u));
    rotY(scTbl, lx, ly, lz, negAngY);
    if (std::fabs(lx) >= hx || std::fabs(lz) >= hz) return true;
    return false;
}

// 0x8000D0C8: Cylinder A (form 7) vs Y-Rotated Box B (form 3)
// For player (idA == 0), original also checks previous frame position for wall tunneling;
// use a conservative XZ pad for idA == 0 and exact local XZ bounds for non-player (idA != 0).
inline bool rejectCylBoxY(const u8* scTbl, u32 gravDir, float k8044, float k8098,
                          bool isPlayer, const u8* twA, const u8* eA,
                          const u8* twB, const u8* eB) {
    float ax, ay, az, bx, by, bz;
    if (!colCalcCenterGravity(gravDir, twA, eA, ax, ay, az)) return false;
    colCalcCenter(scTbl, twB, eB, bx, by, bz);
    const float rA = ldf(eA + 0x14u);
    const float hA = ldf(eA + 0x18u);
    const float rASide = ldf(eA + 0x1Cu);
    const float hx = ldf(eB + 0x14u);
    const float hy = ldf(eB + 0x18u);
    const float hz = ldf(eB + 0x1Cu);
    const float yATop = ay + hA, yABot = ay - hA;
    const float yBTop = by + hy, yBBot = by - hy;
    const float yPad = isPlayer ? 32.0f : 0.0f;
    if (yATop <= yBBot - kColMargin - yPad) return true;
    if (yABot >= yBTop + kColMargin && yATop >= yBBot + k8044 + kColMargin) return true;
    const float scaleBot = (k8098 > 1.0f) ? k8098 : 1.0f;
    const float hxBase = (rA > rASide ? rA : rASide) + hx;
    const float hzBase = (rA > rASide ? rA : rASide) + hz;
    const float hxLim = hxBase * scaleBot + kColMargin + (isPlayer ? 32.0f : 0.0f);
    const float hzLim = hzBase * scaleBot + kColMargin + (isPlayer ? 32.0f : 0.0f);
    float lx = ax - bx, ly = ay - by, lz = az - bz;
    const u32 negAngY = 0u - (ld32(twB + 0x0Cu) + ld32(eB + 0x28u));
    rotY(scTbl, lx, ly, lz, negAngY);
    if (std::fabs(lx) >= hxLim || std::fabs(lz) >= hzLim) return true;
    return false;
}

// 0x8000A054: Sphere A vs Upright Cylinder B
inline bool rejectSphereUprightCyl(const u8* scTbl, const u8* twA, const u8* eA,
                                   const u8* twB, const u8* eB) {
    float ax, ay, az, bx, by, bz;
    colCalcCenter(scTbl, twA, eA, ax, ay, az);
    colCalcCenter(scTbl, twB, eB, bx, by, bz);
    const float rA = ldf(eA + 0x14u);
    const float rB = ldf(eB + 0x14u);
    const float dx = ax - bx, dz = az - bz;
    const float rSum = rA + rB + kColMargin;
    if ((dx * dx + dz * dz) >= rSum * rSum) return true;
    const float hB = ldf(eB + 0x18u);
    if (rA >= 0.f && hB >= 0.f) {
        const float yATop = ay + rA, yABot = ay - rA;
        const float yBTop = by + hB, yBBot = by - hB;
        if (yATop <= yBBot - kColMargin || yABot >= yBTop + kColMargin) return true;
    }
    return false;
}

// 0x8000DF50: Cylinder A (form 7) vs Upright Cylinder B (form 1, flags & 1)
inline bool rejectCylUprightCyl(const u8* scTbl, u32 gravDir, float k8044,
                                const u8* twA, const u8* eA,
                                const u8* twB, const u8* eB) {
    float ax, ay, az, bx, by, bz;
    if (!colCalcCenterGravity(gravDir, twA, eA, ax, ay, az)) return false;
    colCalcCenter(scTbl, twB, eB, bx, by, bz);
    const float rA = ldf(eA + 0x14u);
    const float hA = ldf(eA + 0x18u);
    const float rASide = ldf(eA + 0x1Cu);
    const float rB = ldf(eB + 0x14u);
    const float hB = ldf(eB + 0x18u);
    const float yATop = ay + hA, yABot = ay - hA;
    const float yBTop = by + hB, yBBot = by - hB;
    if (yATop <= yBBot - kColMargin) return true;
    if (yABot >= yBTop + kColMargin && yATop >= yBBot + k8044 + kColMargin) return true;
    const float rMax = (rA > rASide ? rA : rASide) + rB + kColMargin;
    const float dx = ax - bx, dz = az - bz;
    if ((dx * dx + dz * dz) >= rMax * rMax) return true;
    return false;
}

// ---------------------------------------------------------------------------------------------
// main.dol 0x80033F44 — Single particle billboard quad (called in a loop from 0x80032E44).
// Exact match to f_80033F44: transforms pos by CurMtx, culls if oz > kZero, computes UVs
// (0x10 flip U, 0x20 flip V — note V default is {1,0,1,0}!), optional 2D Z-rotation by angle,
// and emits 99-byte GX_TRIANGLESTRIP (0x98, 0x00, 0x04 + 4 * {xyz, rgba, uv}).
// ---------------------------------------------------------------------------------------------
constexpr u32 kParticleQuadBytes = 3u + 4u * 24u;

inline bool particleQuadBuild(const u8* scTbl, const float* mtx,
                              float kZero, float kOne, float kRatio,
                              const u8* posPtr, u32 angle, u32 argb, u32 flags,
                              float zOff, float halfW, float halfH, u8* out) {
    const float x = ldf(posPtr + 0u), y = ldf(posPtr + 4u), z = ldf(posPtr + 8u);
    const float ox = mtx[0] * x + mtx[1] * y + mtx[2] * z + mtx[3];
    const float oy = mtx[4] * x + mtx[5] * y + mtx[6] * z + mtx[7];
    const float oz = mtx[8] * x + mtx[9] * y + mtx[10] * z + mtx[11];
    if (oz > kZero) return false;

    const bool fu = (flags & 0x10u) != 0u;
    const bool fv = (flags & 0x20u) != 0u;
    const float u01 = fu ? kOne : kZero;
    const float u23 = fu ? kZero : kOne;
    // Matches L_80033FFC (fv==0 -> {kOne, kZero, kOne, kZero}) and L_80033FD8 (fv!=0 -> {kZero, kOne, kZero, kOne})
    const float v02 = fv ? kZero : kOne;
    const float v13 = fv ? kOne : kZero;

    const u32 rgba = (argb << 8) | (argb >> 24);
    const float zz = oz + zOff;

    float vx0, vy0, vx1, vy1, vx2, vy2, vx3, vy3;
    if ((angle & 0xFFFFu) != 0u) {
        const u8* q = scTbl + ((angle << 3) & 0x7FFF8u);
        const float s = ldf(q), cs = ldf(q + 4u);
        const float cxW = cs * halfW, sxW = s * halfW;
        const float cyH = cs * halfH, syH = s * halfH;
        // Local corners: v0=(-W,-H), v1=(-W,+H), v2=(+W,-H), v3=(+W,+H)
        // RotateZ(angle) * (lx, ly) + (ox, oy) = (cs*lx - s*ly + ox, s*lx + cs*ly + oy)
        vx0 = -cxW + syH + ox;  vy0 = -sxW - cyH + oy;
        vx1 = -cxW - syH + ox;  vy1 = -sxW + cyH + oy;
        vx2 =  cxW + syH + ox;  vy2 =  sxW - cyH + oy;
        vx3 =  cxW - syH + ox;  vy3 =  sxW + cyH + oy;
    } else {
        const float xL = ox - halfW;
        const float xR = ox + halfW;
        float yBot, yTop;
        if (flags & 0x40u) {
            yBot = oy;
            yTop = kRatio * halfH + oy;
        } else {
            yBot = oy - halfH;
            yTop = oy + halfH;
        }
        vx0 = xL; vy0 = yBot;
        vx1 = xL; vy1 = yTop;
        vx2 = xR; vy2 = yBot;
        vx3 = xR; vy3 = yTop;
    }

    out[0] = 0x98u;
    out[1] = 0x00u;
    out[2] = 0x04u;
    u8* d = out + 3;
    auto emit = [&](float px, float py, float u, float v) {
        stf(d + 0u, px);
        stf(d + 4u, py);
        stf(d + 8u, zz);
        st32(d + 12u, rgba);
        stf(d + 16u, u);
        stf(d + 20u, v);
        d += 24u;
    };
    emit(vx0, vy0, u01, v02);
    emit(vx1, vy1, u01, v13);
    emit(vx2, vy2, u23, v02);
    emit(vx3, vy3, u23, v13);
    return true;
}

}  // namespace w81
