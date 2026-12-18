// Mac self-test for Wave 81 kernels (src/vita/vita_w81_kernels.h):
//   1. colCalcCenter & colCalcAxisY vs exact 3x4 Ninja matrix-stack reference (20,000 random poses)
//   2. All 7 collision early-reject kernels vs exact PPC geometry tests (0 false rejects on 350,000 pairs)
//   3. particleQuadBuild (0x80033F44) vs exact matrix-stack RotateZ reference (20,000 random particles)
#include "vita/vita_w81_kernels.h"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <random>
#include <vector>

using w81::u8;
using w81::u16;
using w81::u32;
using w81::s32;

namespace {

// Build the exact 65536-entry Ninja sin/cos table (big-endian float pairs)
std::vector<u8> makeSinCosTable() {
    std::vector<u8> tbl(65536u * 8u);
    constexpr double kTwoPi = 6.283185307179586476925286766559;
    for (u32 i = 0; i < 65536u; i++) {
        const double rad = double(i) * (kTwoPi / 65536.0);
        w81::stf(tbl.data() + i * 8u + 0u, float(std::sin(rad)));
        w81::stf(tbl.data() + i * 8u + 4u, float(std::cos(rad)));
    }
    return tbl;
}

// Exact Ninja 3x4 matrix stack reference (matches sa2bRotateX/Y/Z + sa2bTranslateMatrix + sa2bMtxMultVec)
struct Mtx34 {
    float m[3][4];
    static Mtx34 ident() {
        Mtx34 r{};
        r.m[0][0] = 1.f; r.m[1][1] = 1.f; r.m[2][2] = 1.f;
        return r;
    }
    void translate(float tx, float ty, float tz) {
        for (int r = 0; r < 3; r++) {
            m[r][3] += m[r][0] * tx + m[r][1] * ty + m[r][2] * tz;
        }
    }
    void rotY(const u8* scTbl, u32 ang) {
        if ((ang & 0xFFFFu) == 0u) return;
        const float s = w81::ldf(scTbl + ((ang << 3) & 0x7FFF8u));
        const float c = w81::ldf(scTbl + ((ang << 3) & 0x7FFF8u) + 4u);
        for (int r = 0; r < 3; r++) {
            const float c0 = m[r][0], c2 = m[r][2];
            m[r][0] = c * c0 - s * c2;
            m[r][2] = s * c0 + c * c2;
        }
    }
    void rotZ(const u8* scTbl, u32 ang) {
        if ((ang & 0xFFFFu) == 0u) return;
        const float s = w81::ldf(scTbl + ((ang << 3) & 0x7FFF8u));
        const float c = w81::ldf(scTbl + ((ang << 3) & 0x7FFF8u) + 4u);
        for (int r = 0; r < 3; r++) {
            const float c0 = m[r][0], c1 = m[r][1];
            m[r][0] = c * c0 + s * c1;
            m[r][1] = -s * c0 + c * c1;
        }
    }
    void rotX(const u8* scTbl, u32 ang) {
        if ((ang & 0xFFFFu) == 0u) return;
        const float s = w81::ldf(scTbl + ((ang << 3) & 0x7FFF8u));
        const float c = w81::ldf(scTbl + ((ang << 3) & 0x7FFF8u) + 4u);
        for (int r = 0; r < 3; r++) {
            const float c1 = m[r][1], c2 = m[r][2];
            m[r][1] = c * c1 + s * c2;
            m[r][2] = -s * c1 + c * c2;
        }
    }
    void multPt(float x, float y, float z, float& ox, float& oy, float& oz) const {
        ox = m[0][0] * x + m[0][1] * y + m[0][2] * z + m[0][3];
        oy = m[1][0] * x + m[1][1] * y + m[1][2] * z + m[1][3];
        oz = m[2][0] * x + m[2][1] * y + m[2][2] * z + m[2][3];
    }
    void multVec(float x, float y, float z, float& ox, float& oy, float& oz) const {
        ox = m[0][0] * x + m[0][1] * y + m[0][2] * z;
        oy = m[1][0] * x + m[1][1] * y + m[1][2] * z;
        oz = m[2][0] * x + m[2][1] * y + m[2][2] * z;
    }
};

void refCalcCenter(const u8* scTbl, const u8* twp, const u8* ep, float& ox, float& oy, float& oz) {
    const u32 flags = w81::ld32(ep + 4u);
    const float lx = w81::ldf(ep + 8u), ly = w81::ldf(ep + 12u), lz = w81::ldf(ep + 16u);
    if (flags & 0x20u) { ox = lx; oy = ly; oz = lz; return; }
    const float px = w81::ldf(twp + 0x14u), py = w81::ldf(twp + 0x18u), pz = w81::ldf(twp + 0x1Cu);
    if (flags & 0x8000u) { ox = px + lx; oy = py + ly; oz = pz + lz; return; }
    Mtx34 M = Mtx34::ident();
    M.translate(px, py, pz);
    if (flags & 0x200u) {
        M.rotY(scTbl, w81::ld32(twp + 0x0Cu));
        M.rotZ(scTbl, w81::ld32(twp + 0x10u));
        M.rotX(scTbl, w81::ld32(twp + 0x08u));
    } else {
        M.rotZ(scTbl, w81::ld32(twp + 0x10u));
        M.rotX(scTbl, w81::ld32(twp + 0x08u));
        M.rotY(scTbl, w81::ld32(twp + 0x0Cu));
    }
    M.multPt(lx, ly, lz, ox, oy, oz);
}

void refCalcAxisY(const u8* scTbl, const u8* twp, const u8* ep, float& ox, float& oy, float& oz) {
    const u32 flags = w81::ld32(ep + 4u);
    Mtx34 M = Mtx34::ident();
    M.translate(w81::ldf(twp + 0x14u), w81::ldf(twp + 0x18u), w81::ldf(twp + 0x1Cu));
    if (flags & 0x200u) {
        if ((flags & 0x8020u) == 0u) {
            M.rotY(scTbl, w81::ld32(twp + 0x0Cu));
            M.rotZ(scTbl, w81::ld32(twp + 0x10u));
            M.rotX(scTbl, w81::ld32(twp + 0x08u));
        }
        M.rotY(scTbl, w81::ld32(ep + 0x28u));
        M.rotZ(scTbl, w81::ld32(ep + 0x2Cu));
        M.rotX(scTbl, w81::ld32(ep + 0x24u));
    } else {
        if ((flags & 0x8020u) == 0u) {
            M.rotZ(scTbl, w81::ld32(twp + 0x10u));
            M.rotX(scTbl, w81::ld32(twp + 0x08u));
            M.rotY(scTbl, w81::ld32(twp + 0x0Cu));
        }
        M.rotZ(scTbl, w81::ld32(ep + 0x2Cu));
        M.rotX(scTbl, w81::ld32(ep + 0x24u));
        M.rotY(scTbl, w81::ld32(ep + 0x28u));
    }
    M.multVec(0.f, 1.f, 0.f, ox, oy, oz);
}

void fillRandTw(std::mt19937& rng, u8 tw[0x24], float posRange) {
    std::uniform_real_distribution<float> dp(-posRange, posRange);
    std::uniform_int_distribution<u32> da(0, 65535u);
    std::memset(tw, 0, 0x24);
    w81::st32(tw + 0x08u, da(rng));
    w81::st32(tw + 0x0Cu, da(rng));
    w81::st32(tw + 0x10u, da(rng));
    w81::stf(tw + 0x14u, dp(rng));
    w81::stf(tw + 0x18u, dp(rng));
    w81::stf(tw + 0x1Cu, dp(rng));
}

void fillRandEntry(std::mt19937& rng, u8 e[0x30]) {
    static constexpr u32 kFlags[6] = {0u, 0x20u, 0x200u, 0x8000u, 0x8020u, 0x8200u};
    std::uniform_int_distribution<int> df(0, 5);
    std::uniform_real_distribution<float> dc(-8.f, 8.f);
    std::uniform_real_distribution<float> dr(0.5f, 15.f);
    std::uniform_int_distribution<u32> da(0, 65535u);
    std::memset(e, 0, 0x30);
    w81::st32(e + 0x04u, kFlags[df(rng)]);
    w81::stf(e + 0x08u, dc(rng));
    w81::stf(e + 0x0Cu, dc(rng));
    w81::stf(e + 0x10u, dc(rng));
    w81::stf(e + 0x14u, dr(rng));
    w81::stf(e + 0x18u, dr(rng));
    w81::stf(e + 0x1Cu, dr(rng));
    w81::st32(e + 0x24u, da(rng));
    w81::st32(e + 0x28u, da(rng));
    w81::st32(e + 0x2Cu, da(rng));
}

int testColHelpers(const u8* scTbl) {
    std::mt19937 rng(0x8101u);
    float worstCenter = 0.f, worstAxis = 0.f;
    for (int i = 0; i < 20000; i++) {
        u8 tw[0x24], e[0x30];
        fillRandTw(rng, tw, 200.f);
        fillRandEntry(rng, e);
        float rx, ry, rz, gx, gy, gz;
        refCalcCenter(scTbl, tw, e, rx, ry, rz);
        w81::colCalcCenter(scTbl, tw, e, gx, gy, gz);
        float err = std::max({std::fabs(rx - gx), std::fabs(ry - gy), std::fabs(rz - gz)});
        if (err > worstCenter) worstCenter = err;

        refCalcAxisY(scTbl, tw, e, rx, ry, rz);
        w81::colCalcAxisY(scTbl, tw, e, gx, gy, gz);
        err = std::max({std::fabs(rx - gx), std::fabs(ry - gy), std::fabs(rz - gz)});
        if (err > worstAxis) worstAxis = err;
    }
    std::printf("colCalcCenter & colCalcAxisY (20000): worst center=%.6f, axis=%.6f\n", worstCenter, worstAxis);
    if (worstCenter > 1e-4f || worstAxis > 1e-5f) {
        std::printf("FAIL: col helper mismatch!\n");
        return 1;
    }
    return 0;
}

int testColRejects(const u8* scTbl) {
    std::mt19937 rng(0x8102u);
    const float k8044 = 2.0f;
    const float k8098 = 0.8f;
    u32 falseRej = 0u;
    u32 totPairs = 0u, totRej = 0u;

    for (int i = 0; i < 50000; i++) {
        u8 twA[0x24], twB[0x24], eA[0x30], eB[0x30];
        const float spread = (i & 1) ? 18.f : 45.f;
        fillRandTw(rng, twA, spread);
        fillRandTw(rng, twB, spread);
        fillRandEntry(rng, eA);
        fillRandEntry(rng, eB);

        float ax, ay, az, bx, by, bz, ux, uy, uz;
        refCalcCenter(scTbl, twA, eA, ax, ay, az);
        refCalcCenter(scTbl, twB, eB, bx, by, bz);
        refCalcAxisY(scTbl, twB, eB, ux, uy, uz);
        const float rA = w81::ldf(eA + 0x14u), hA = w81::ldf(eA + 0x18u), rAS = w81::ldf(eA + 0x1Cu);
        const float rB = w81::ldf(eB + 0x14u), hB = w81::ldf(eB + 0x18u), hzB = w81::ldf(eB + 0x1Cu);

        // 1. Sphere-Sphere (0x8000A6C0)
        {
            const float dx = ax - bx, dy = ay - by, dz = az - bz;
            const bool refHit = (dx * dx + dy * dy + dz * dz) < (rA + rB) * (rA + rB);
            const bool rej = w81::rejectSphereSphere(scTbl, twA, eA, twB, eB);
            if (refHit && rej) falseRej++;
            totPairs++; if (rej) totRej++;
        }

        // 2. Sphere-RotCyl (0x8000987C)
        {
            const float p0x = bx - hB * ux, p0y = by - hB * uy, p0z = bz - hB * uz;
            const float p1x = bx + hB * ux, p1y = by + hB * uy, p1z = bz + hB * uz;
            const float len2 = ux * ux + uy * uy + uz * uz;
            const float t = ((ax - p0x) * ux + (ay - p0y) * uy + (az - p0z) * uz) / len2;
            const float qx = p0x + t * ux, qy = p0y + t * uy, qz = p0z + t * uz;
            const float dist = std::sqrt((ax - qx) * (ax - qx) + (ay - qy) * (ay - qy) + (az - qz) * (az - qz));
            bool refHit = false;
            if (dist < rA + rB) {
                const float v1x = p1x - qx, v1y = p1y - qy, v1z = p1z - qz;
                const float v0x = p0x - qx, v0y = p0y - qy, v0z = p0z - qz;
                if (v1x * v0x + v1y * v0y + v1z * v0z < 0.f) refHit = true;
                else if (v1x * v1x + v1y * v1y + v1z * v1z < rA * rA) refHit = true;
                else if (v0x * v0x + v0y * v0y + v0z * v0z < rA * rA) refHit = true;
            }
            const bool rej = w81::rejectSphereRotCyl(scTbl, twA, eA, twB, eB, true);
            if (refHit && rej) falseRej++;
            totPairs++; if (rej) totRej++;
        }

        // 3. Cyl-RotCyl (0x8000C964)
        {
            const float hS = hA + hB;
            const float p0x = bx - hS * ux, p0y = by - hS * uy, p0z = bz - hS * uz;
            const float p1x = bx + hS * ux, p1y = by + hS * uy, p1z = bz + hS * uz;
            const float len2 = ux * ux + uy * uy + uz * uz;
            const float t = ((ax - p0x) * ux + (ay - p0y) * uy + (az - p0z) * uz) / len2;
            const float qx = p0x + t * ux, qy = p0y + t * uy, qz = p0z + t * uz;
            const float dist = std::sqrt((ax - qx) * (ax - qx) + (ay - qy) * (ay - qy) + (az - qz) * (az - qz));
            bool refHit = false;
            if (dist < rA + rB) {
                const float v1x = p1x - qx, v1y = p1y - qy, v1z = p1z - qz;
                const float v0x = p0x - qx, v0y = p0y - qy, v0z = p0z - qz;
                if (v1x * v0x + v1y * v0y + v1z * v0z < 0.f) refHit = true;
            }
            const bool rej = w81::rejectCylRotCyl(scTbl, twA, eA, twB, eB);
            if (refHit && rej) falseRej++;
            totPairs++; if (rej) totRej++;
        }

        // 4. Sphere-BoxY (0x800090E8)
        {
            Mtx34 M = Mtx34::ident();
            M.rotY(scTbl, 0u - (w81::ld32(twB + 0x0Cu) + w81::ld32(eB + 0x28u)));
            float lx, ly, lz;
            M.multVec(ax - bx, ay - by, az - bz, lx, ly, lz);
            const float hxT = rB + rA, hzT = hzB + rA;
            const bool inXZ = (lx > -hxT && lx < hxT && lz > -hzT && lz < hzT);
            const float yAT = ay + rA, yAB = ay - rA, yBT = by + hB, yBB = by - hB;
            const bool refTop = (yAB < yBT && yBT < 0.6f * yAB + 0.4f * yAT) && inXZ;
            const bool refBot = (yAT > yBB && yBB + k8044 > yAT) && inXZ;
            const bool refSide = (yAT > yBB && yBT > yAB) && inXZ;
            const bool refHit = refTop || refBot || refSide;
            const bool rej = w81::rejectSphereBoxY(scTbl, k8044, twA, eA, twB, eB);
            if (refHit && rej) falseRej++;
            totPairs++; if (rej) totRej++;
        }

        // 5. Cyl-BoxY (0x8000D0C8, non-player)
        {
            const u32 gravDir = u32(i % 6);
            float gax, gay, gaz;
            w81::colCalcCenterGravity(gravDir, twA, eA, gax, gay, gaz);
            Mtx34 M = Mtx34::ident();
            M.rotY(scTbl, 0u - (w81::ld32(twB + 0x0Cu) + w81::ld32(eB + 0x28u)));
            float lx, ly, lz;
            M.multVec(gax - bx, gay - by, gaz - bz, lx, ly, lz);
            const float yAT = gay + hA, yAB = gay - hA, yBT = by + hB, yBB = by - hB;
            const bool inTopXZ = (std::fabs(lx) < rAS + rB && std::fabs(lz) < rAS + hzB);
            const bool inBotXZ = (std::fabs(lx) < k8098 * (rA + rB) && std::fabs(lz) < k8098 * (rA + hzB));
            const bool inSideXZ = (std::fabs(lx) < rA + rB && std::fabs(lz) < rA + hzB);
            const bool refHit = ((yAB < yBT && yBT < 0.6f * yAB + 0.4f * yAT) && inTopXZ) ||
                                ((yAT > yBB && yBB + k8044 > yAT) && inBotXZ) ||
                                ((yAT > yBB && yBT > yAB) && inSideXZ);
            const bool rej = w81::rejectCylBoxY(scTbl, gravDir, k8044, k8098, false, twA, eA, twB, eB);
            if (refHit && rej) falseRej++;
            totPairs++; if (rej) totRej++;
        }

        // 6. Sphere-UprightCyl (0x8000A054)
        {
            const float dx = ax - bx, dz = az - bz;
            const float yAT = ay + rA, yAB = ay - rA, yBT = by + hB, yBB = by - hB;
            const bool refHit = (dx * dx + dz * dz < (rA + rB) * (rA + rB)) && (yAB < yBT && yAT > yBB);
            const bool rej = w81::rejectSphereUprightCyl(scTbl, twA, eA, twB, eB);
            if (refHit && rej) falseRej++;
            totPairs++; if (rej) totRej++;
        }

        // 7. Cyl-UprightCyl (0x8000DF50)
        {
            const u32 gravDir = u32(i % 6);
            float gax, gay, gaz;
            w81::colCalcCenterGravity(gravDir, twA, eA, gax, gay, gaz);
            const float dx = gax - bx, dz = gaz - bz;
            const float rMax = std::max(rA, rAS) + rB;
            const float yAT = gay + hA, yAB = gay - hA, yBT = by + hB, yBB = by - hB;
            const bool refHit = (dx * dx + dz * dz < rMax * rMax) && (yAT > yBB && (yAB < yBT || yAT < yBB + k8044));
            const bool rej = w81::rejectCylUprightCyl(scTbl, gravDir, k8044, twA, eA, twB, eB);
            if (refHit && rej) falseRej++;
            totPairs++; if (rej) totRej++;
        }
    }
    std::printf("collision early-reject (%u pairs): %u false rejects, %.1f%% rejected\n",
                totPairs, falseRej, 100.0 * double(totRej) / double(totPairs));
    return falseRej == 0u ? 0 : 1;
}

int testParticleQuad(const u8* scTbl) {
    std::mt19937 rng(0x8103u);
    std::uniform_real_distribution<float> dm(-2.f, 2.f);
    std::uniform_real_distribution<float> dp(-50.f, 50.f);
    std::uniform_real_distribution<float> ds(0.5f, 20.f);
    std::uniform_int_distribution<u32> du(0, 0xFFFFFFFFu);

    const float kZero = 0.f, kOne = 1.f, kRatio = 2.f;
    float worstErr = 0.f;
    u32 cullMismatch = 0u, byteMismatch = 0u, drawn = 0u;

    for (int i = 0; i < 20000; i++) {
        float mtx[12];
        for (int j = 0; j < 12; j++) mtx[j] = dm(rng);
        u8 posBuf[12];
        w81::stf(posBuf + 0, dp(rng));
        w81::stf(posBuf + 4, dp(rng));
        w81::stf(posBuf + 8, dp(rng));
        const u32 angle = (i & 1) ? (du(rng) & 0xFFFFu) : 0u;
        const u32 argb = du(rng);
        const u32 flags = (du(rng) & 0x70u);
        const float zOff = dm(rng);
        const float halfW = ds(rng);
        const float halfH = ds(rng);

        // Reference implementation matching f_80033F44 line-for-line
        const float x = w81::ldf(posBuf), y = w81::ldf(posBuf + 4), z = w81::ldf(posBuf + 8);
        const float ox = mtx[0] * x + mtx[1] * y + mtx[2] * z + mtx[3];
        const float oy = mtx[4] * x + mtx[5] * y + mtx[6] * z + mtx[7];
        const float oz = mtx[8] * x + mtx[9] * y + mtx[10] * z + mtx[11];
        const bool refDrawn = !(oz > kZero);

        u8 got[w81::kParticleQuadBytes];
        const bool gotDrawn = w81::particleQuadBuild(scTbl, mtx, kZero, kOne, kRatio,
                                                     posBuf, angle, argb, flags,
                                                     zOff, halfW, halfH, got);
        if (refDrawn != gotDrawn) { cullMismatch++; continue; }
        if (!refDrawn) continue;
        drawn++;

        float refV[4][3];
        if ((angle & 0xFFFFu) != 0u) {
            refV[0][0] = -halfW; refV[0][1] = -halfH; refV[0][2] = zOff;
            refV[1][0] = -halfW; refV[1][1] =  halfH; refV[1][2] = zOff;
            refV[2][0] =  halfW; refV[2][1] = -halfH; refV[2][2] = zOff;
            refV[3][0] =  halfW; refV[3][1] =  halfH; refV[3][2] = zOff;
            Mtx34 M = Mtx34::ident();
            M.translate(ox, oy, oz);
            M.rotZ(scTbl, angle);
            for (int v = 0; v < 4; v++) {
                float nx, ny, nz;
                M.multPt(refV[v][0], refV[v][1], refV[v][2], nx, ny, nz);
                refV[v][0] = nx; refV[v][1] = ny; refV[v][2] = nz;
            }
        } else {
            const float xL = ox - halfW, xR = ox + halfW;
            const float yB = (flags & 0x40u) ? oy : (oy - halfH);
            const float yT = (flags & 0x40u) ? (kRatio * halfH + oy) : (oy + halfH);
            refV[0][0] = xL; refV[0][1] = yB; refV[0][2] = oz + zOff;
            refV[1][0] = xL; refV[1][1] = yT; refV[1][2] = oz + zOff;
            refV[2][0] = xR; refV[2][1] = yB; refV[2][2] = oz + zOff;
            refV[3][0] = xR; refV[3][1] = yT; refV[3][2] = oz + zOff;
        }
        const float u01 = (flags & 0x10u) ? kOne : kZero;
        const float u23 = (flags & 0x10u) ? kZero : kOne;
        const float v02 = (flags & 0x20u) ? kZero : kOne;
        const float v13 = (flags & 0x20u) ? kOne : kZero;
        const float refU[4] = {u01, u01, u23, u23};
        const float refVV[4] = {v02, v13, v02, v13};
        const u32 refRgba = (argb << 8) | (argb >> 24);

        if (got[0] != 0x98u || got[1] != 0x00u || got[2] != 0x04u) byteMismatch++;
        for (int v = 0; v < 4; v++) {
            const u8* p = got + 3 + v * 24;
            for (int k = 0; k < 3; k++) {
                const float e = std::fabs(w81::ldf(p + k * 4) - refV[v][k]);
                if (e > worstErr) worstErr = e;
            }
            if (w81::ld32(p + 12) != refRgba) byteMismatch++;
            if (w81::ldf(p + 16) != refU[v] || w81::ldf(p + 20) != refVV[v]) byteMismatch++;
        }
    }
    std::printf("particleQuadBuild (20000, drawn=%u): cullMismatch=%u byteMismatch=%u worstErr=%.6f\n",
                drawn, cullMismatch, byteMismatch, worstErr);
    return (cullMismatch == 0u && byteMismatch == 0u && worstErr < 1e-4f) ? 0 : 1;
}

}  // namespace

int main() {
    const std::vector<u8> scTbl = makeSinCosTable();
    int rc = 0;
    rc |= testColHelpers(scTbl.data());
    rc |= testColRejects(scTbl.data());
    rc |= testParticleQuad(scTbl.data());
    if (rc == 0) std::printf("W81 ALL OK\n");
    return rc;
}
