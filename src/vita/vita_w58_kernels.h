// Wave 58 — flat copies of the dynamic collision meshes, taken when the game links them.
//
// main.dol 0x800D0904 (once per player physics step) frees and rebuilds every moving collision
// mesh (flag 0x8000000), then 0x800D2298 links its bucket-sorted triangles into one list (node
// +0x10 head, +0x14 tail). The raycast (0x800D05D0, Wave 53) took a flat copy of such a mesh on
// its first call of each frame, by walking that list in cold memory (≈290 ns per triangle on
// Core 1, ≈5 % of the frame in heavy Dry Lagoon views), and colcollect (0x800D1020) walked it too.
//
// Here the copy is taken right after 0x800D2298, while the triangles the game just wrote are
// still in cache. It holds the raycast triangles (w53::Tri, list order) and, for colcollect, each
// triangle's address, centre (+0x8..+0x10) and radius² (+0x14). A copy is used only while the
// node's head, tail and nodeVal and the 3-triangle vertex hash still match; the node free
// (0x800D24B4) and pool init (0x800D2560) hooks drop it. Pure code (Mac-testable).
#pragma once

#include "vita_w53_kernels.h"

namespace w58 {

using u8 = w53::u8;
using u32 = w53::u32;
using s32 = w53::s32;
using w53::ld32;
using w53::ldf;

// colcollect view of one triangle (list order).
struct CcTri {
    u32 addr;
    float cx, cy, cz, rSq;
};

struct LinkCopy {
    bool valid = false;
    u32 head = 0u, tail = 0u, nodeVal = 0u, hash = 0u;
    w53::FlatMesh fm;
    std::vector<CcTri> cc;
};

// Same as hashTri3 in the raycast HLE: v0 raw words of three triangles.
template <class HostP>
inline u32 hashTri3(u32 a, u32 b, u32 d, HostP hostp) {
    auto h1 = [&](u32 addr) -> u32 {
        if (!addr) return 0u;
        const u8* p = hostp(addr + 0x18u);
        u32 w0, w1, w2;
        std::memcpy(&w0, p + 0u, 4);
        std::memcpy(&w1, p + 4u, 4);
        std::memcpy(&w2, p + 8u, 4);
        return (w0 * 2654435761u) ^ (w1 * 2246822519u) ^ (w2 * 3266489917u);
    };
    return h1(a) ^ (h1(b) * 16777619u) ^ (h1(d) * 374761393u);
}

// Builds lc from the list at headTri (one walk). Same box/finite/mid rules as w53::flatten.
// Returns false (lc invalid) when the list is longer than maxTris.
template <class HostP, class Poll>
inline bool build(u32 headTri, u32 tailTri, u32 nodeVal, u32 maxTris, LinkCopy& lc, HostP hostp, Poll poll) {
    lc.valid = false;
    lc.fm.tris.clear();
    lc.cc.clear();
    lc.fm.finite = true;
    if (headTri == 0u) return false;
    float mnX = INFINITY, mxX = -INFINITY, mnZ = INFINITY, mxZ = -INFINITY;
    u32 n = 0u, slow = headTri;
    for (u32 t = headTri; t != 0u;) {
        if (++n > maxTris) return false;
        if ((n & 1u) == 0u) slow = ld32(hostp(slow));
        const u8* tp = hostp(t);
        const u32 next = ld32(tp);
        if (next) __builtin_prefetch(hostp(next), 0, 0);
        w53::Tri tr;
        tr.v0x = ldf(tp + 0x18u); tr.v0y = ldf(tp + 0x1Cu); tr.v0z = ldf(tp + 0x20u);
        tr.v1x = ldf(tp + 0x24u); tr.v1y = ldf(tp + 0x28u); tr.v1z = ldf(tp + 0x2Cu);
        tr.v2x = ldf(tp + 0x30u); tr.v2y = ldf(tp + 0x34u); tr.v2z = ldf(tp + 0x38u);
        lc.fm.tris.push_back(tr);
        lc.cc.push_back(CcTri{t, ldf(tp + 0x8u), ldf(tp + 0xCu), ldf(tp + 0x10u), ldf(tp + 0x14u)});
        const float xs[3] = {tr.v0x, tr.v1x, tr.v2x}, zs[3] = {tr.v0z, tr.v1z, tr.v2z};
        for (int i = 0; i < 3; i++) {
            if (!std::isfinite(xs[i]) || !std::isfinite(zs[i])) lc.fm.finite = false;
            if (xs[i] < mnX) mnX = xs[i];
            if (xs[i] > mxX) mxX = xs[i];
            if (zs[i] < mnZ) mnZ = zs[i];
            if (zs[i] > mxZ) mxZ = zs[i];
        }
        if ((n & 255u) == 0u) poll();
        t = next;
    }
    lc.fm.minX = mnX; lc.fm.maxX = mxX; lc.fm.minZ = mnZ; lc.fm.maxZ = mxZ;
    lc.fm.midTri = slow;
    lc.head = headTri;
    lc.tail = tailTri;
    lc.nodeVal = nodeVal;
    lc.hash = hashTri3(headTri, slow, tailTri, hostp);
    lc.valid = true;
    return true;
}

template <class HostP>
inline bool matches(const LinkCopy& lc, u32 headTri, u32 tailTri, u32 nodeVal, HostP hostp) {
    return lc.valid && lc.head == headTri && lc.tail == tailTri && lc.nodeVal == nodeVal &&
           hashTri3(headTri, lc.fm.midTri, tailTri, hostp) == lc.hash;
}

// colcollect triangle walk of one mesh over the copy: the same comparisons, in the same order, as
// the list walk in sa2bColCollectDynamicTris (index i+1 = next, i-1 = prev). push(addr) returns
// true when the output is full (the caller stops). steps counts the triangles visited, like the
// list walk's poll counter. Returns true when push asked to stop.
template <class Push>
inline bool collect(const LinkCopy& lc, float qx, float qy, float qz, float qRadSq, float zMin, float zMax,
                    Push push, u32& steps) {
    const CcTri* const a = lc.cc.data();
    const s32 n = s32(lc.cc.size());
    auto test = [&](const CcTri& t) -> bool {
        const float rSum = qRadSq + t.rSq;
        const float dx = t.cx - qx;
        float d2 = dx * dx;
        if (!(d2 > rSum)) {
            const float dy = t.cy - qy;
            d2 += dy * dy;
            if (!(d2 > rSum)) {
                const float dz = t.cz - qz;
                d2 += dz * dz;
                if (!(d2 > rSum)) return push(t.addr);
            }
        }
        return false;
    };
    s32 i = 0;
    if (a[0].cz < zMin && a[n - 1].cz > zMax) {
        while (i < n && a[i].cz <= zMin) {
            i++;
            steps++;
        }
    }
    if (i < n && a[i].cz > zMin) {
        for (; i < n; i++) {
            if (!(a[i].cz < zMax)) break;
            if (test(a[i])) return true;
            steps++;
        }
    } else {
        for (s32 j = n - 1; j >= 0; j--) {
            if (!(a[j].cz > zMin)) break;
            if (test(a[j])) return true;
            steps++;
        }
    }
    return false;
}

}  // namespace w58
