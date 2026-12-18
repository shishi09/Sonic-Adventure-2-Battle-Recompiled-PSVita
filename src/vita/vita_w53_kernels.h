// Wave 53 — vertical raycast on "dynamic" collision meshes (main.dol 0x800D05D0, sa2bColRaycastList).
//
// The Wave 39/44 HLE keeps a flat grid per collision mesh, but a mesh whose triangle list ever
// changed was marked dynamic for good and every later call walked the big-endian linked list
// (Dry Lagoon slow views: 100 % of ≈3000 calls/s, ≈40 triangles each, one cache miss per node).
//
// Here a dynamic mesh keeps a flat little-endian copy of its triangles (list order kept) plus the
// XZ bounding box, valid while (head, tail, nodeVal, 3-triangle vertex hash) do not change. The
// per-triangle test below is the exact float sequence of the old fallback loop, so results match
// as long as the copy is current. Pure code, no runtime dependency (Mac-testable).
#pragma once

#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace w53 {

using u8 = std::uint8_t;
using u32 = std::uint32_t;
using s32 = std::int32_t;

inline u32 ld32(const u8* p) { u32 v; std::memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline void st32(u8* p, u32 v) { v = __builtin_bswap32(v); std::memcpy(p, &v, 4); }
inline float ldf(const u8* p) { return __builtin_bit_cast(float, ld32(p)); }
inline void stf(u8* p, float f) { st32(p, __builtin_bit_cast(u32, f)); }

// Same as fastAtan2Bams in vita_hle_fast.cpp (copied verbatim).
inline s32 atan2Bams(float y, float x) {
    const float ax = std::fabs(x);
    const float ay = std::fabs(y);
    if (ax == 0.0f && ay == 0.0f) return 0;
    const bool swap = (ay > ax);
    const float z = swap ? (ax / ay) : (ay / ax);
    const float z2 = z * z;
    float b = z * (10428.981f + z2 * (-3445.149f + z2 * (1878.939f + z2 * (-887.970f + z2 * 217.318f))));
    if (swap) b = 16384.0f - b;
    if (x < 0.0f) b = 32768.0f - b;
    if (y < 0.0f) b = -b;
    return s32(b);
}

struct RcK {
    float kZero, kOne, kRadSq, kEpsSq;
};

struct Tri {
    float v0x, v0y, v0z, v1x, v1y, v1z, v2x, v2y, v2z;
};

// One triangle of the fallback loop (vita_hle_fast.cpp, Wave 44), same operations in the same
// order. Updates the info block (floor slot +0xC, ceiling slot +0x2C) and returns true on a write.
inline bool rcTri(const RcK& k, float px, float py, float pz, const Tri& t, u8* infoP, u32 nodeVal) {
    const float v0x = t.v0x;
    const float dx0 = px - v0x;
    float d2 = dx0 * dx0;
    if (d2 > k.kRadSq) return false;
    const float v0z = t.v0z;
    const float dz0 = pz - v0z;
    d2 = dz0 * dz0 + d2;
    if (d2 > k.kRadSq) return false;
    const float v0y = t.v0y;
    const float dy0 = py - v0y;
    d2 = dy0 * dy0 + d2;
    if (d2 > k.kRadSq) return false;

    const float v1x = t.v1x, v1z = t.v1z, v2x = t.v2x, v2z = t.v2z;
    const float e0x = v1x - v0x, e0z = v1z - v0z;
    const float e1x = v2x - v1x, e1z = v2z - v1z;
    const float c0 = e0z * dx0 - e0x * dz0;
    const float c1 = e1z * (px - v1x) - e1x * (pz - v1z);
    if (c0 * c1 < k.kZero) return false;
    const float e2x = v0x - v2x, e2z = v0z - v2z;
    const float c2 = e2z * (px - v2x) - e2x * (pz - v2z);
    if (c1 * c2 < k.kZero) return false;
    if (c2 * c0 < k.kZero) return false;

    const float v1y = t.v1y, v2y = t.v2y;
    const float dy01 = v1y - v0y, dy20 = v0y - v2y;
    const float ny = float(double(e2z) * double(e0x) - double(float(e2x * e0z)));
    if (ny * ny < k.kEpsSq) return false;
    const float nx = float(double(dy20) * double(e0z) - double(float(e2z * dy01)));
    const float nz = float(double(e2x) * double(dy01) - double(float(dy20 * e0x)));

    const float d0 = float(double(nx) * double(v0x) + double(float(ny * v0y)));
    const float dPlane = float(-(double(nz) * double(v0z) + double(d0)));
    const float pDot = float(double(nz) * double(pz) + double(float(nx * px)));
    const float yHit = -float(dPlane + pDot) / ny;

    u32 slotOff = 0u;
    if (yHit < py) {
        if (ld32(infoP + 0xCu) == 0u || yHit > ldf(infoP + 0x1Cu)) slotOff = 0xCu;
    } else {
        if (ld32(infoP + 0x2Cu) == 0u || yHit < ldf(infoP + 0x3Cu)) slotOff = 0x2Cu;
    }
    if (slotOff == 0u) return false;

    const float lenSq = nx * nx + ny * ny + nz * nz;
    float nnx, nny, nnz;
    if (lenSq == k.kZero) { nnx = k.kZero; nny = k.kOne; nnz = k.kZero; }
    else { const float invLen = 1.0f / std::sqrt(lenSq); nnx = nx * invLen; nny = ny * invLen; nnz = nz * invLen; }

    u8* sp = infoP + slotOff;
    st32(sp + 0x0u, 1u);
    st32(sp + 0x4u, nodeVal);
    stf(sp + 0x10u, yHit);
    stf(sp + 0x14u, nnx);
    stf(sp + 0x18u, nny);
    stf(sp + 0x1Cu, nnz);
    st32(sp + 0xCu, u32(-atan2Bams(nnx, nny)));
    const float clZ = (nnz > 1.0f) ? 1.0f : ((nnz < -1.0f) ? -1.0f : nnz);
    st32(sp + 0x8u, u32(atan2Bams(clZ, std::sqrt(1.0f - clZ * clZ))));
    return true;
}

// Flat copy of one mesh's triangle list (guest triangle: next at +0, v0/v1/v2 at +0x18..+0x3B).
struct FlatMesh {
    std::vector<Tri> tris;
    float minX = 0.f, maxX = 0.f, minZ = 0.f, maxZ = 0.f;
    bool finite = true;  // false: some vertex is NaN/Inf, the box reject is not used
    u32 midTri = 0u;
};

// hostp: guest address -> host pointer. Returns false when the list is longer than maxTris.
template <class HostP, class Poll>
inline bool flatten(u32 headTri, u32 maxTris, FlatMesh& fm, HostP hostp, Poll poll) {
    fm.tris.clear();
    fm.finite = true;
    float mnX = INFINITY, mxX = -INFINITY, mnZ = INFINITY, mxZ = -INFINITY;
    u32 n = 0u, slow = headTri;
    for (u32 t = headTri; t != 0u;) {
        if (++n > maxTris) return false;
        if ((n & 1u) == 0u) slow = ld32(hostp(slow));
        const u8* tp = hostp(t);
        const u32 next = ld32(tp);
        if (next) __builtin_prefetch(hostp(next), 0, 0);
        Tri tr;
        tr.v0x = ldf(tp + 0x18u); tr.v0y = ldf(tp + 0x1Cu); tr.v0z = ldf(tp + 0x20u);
        tr.v1x = ldf(tp + 0x24u); tr.v1y = ldf(tp + 0x28u); tr.v1z = ldf(tp + 0x2Cu);
        tr.v2x = ldf(tp + 0x30u); tr.v2y = ldf(tp + 0x34u); tr.v2z = ldf(tp + 0x38u);
        fm.tris.push_back(tr);
        const float xs[3] = {tr.v0x, tr.v1x, tr.v2x}, zs[3] = {tr.v0z, tr.v1z, tr.v2z};
        for (int i = 0; i < 3; i++) {
            if (!std::isfinite(xs[i]) || !std::isfinite(zs[i])) fm.finite = false;
            if (xs[i] < mnX) mnX = xs[i];
            if (xs[i] > mxX) mxX = xs[i];
            if (zs[i] < mnZ) mnZ = zs[i];
            if (zs[i] > mxZ) mxZ = zs[i];
        }
        if ((n & 255u) == 0u) poll();
        t = next;
    }
    fm.minX = mnX; fm.maxX = mxX; fm.minZ = mnZ; fm.maxZ = mxZ;
    fm.midTri = slow;
    return true;
}

// Raycast over the flat copy. A hit needs the point inside a triangle's XZ projection, so a point
// strictly outside the box of all (finite) vertices cannot hit: nothing is written then.
template <class Poll>
inline u32 flatRaycast(const RcK& k, const FlatMesh& fm, float px, float py, float pz, u8* infoP, u32 nodeVal,
                       u32& visited, Poll poll) {
    if (fm.finite && (px < fm.minX || px > fm.maxX || pz < fm.minZ || pz > fm.maxZ)) return 0u;
    u32 found = 0u;
    const u32 n = u32(fm.tris.size());
    for (u32 i = 0; i < n; i++) {
        if (((i + 1u) & 255u) == 0u) poll();
        if (rcTri(k, px, py, pz, fm.tris[i], infoP, nodeVal)) found = 1u;
    }
    visited += n;
    return found;
}

}  // namespace w53
