#pragma once
// Wave 96: light of the cached meshes computed while their vertices are copied.
//
// A GPU-lit draw (kCgVertLitSrc) carries its own matrix and its own light directions (object space), so
// the opaque merge of Wave 78 could not take it: Iron Gate (stg11) sent ~1100 draws a frame, 70 % of
// them lit, and Core 0 spends ~37 us on each (boot_play 2026-12-19: 21-28 fps). The vertices are read
// and written once anyway: the same pass now also does the transform and the light. The result is a
// plain eye-space coloured vertex that batches and merges like the unlit ones.
//
// Same formula as kCgVertLitSrc, on the same 8-bit normals (tools/vita/tests/run_w96.sh).
#include <arm_neon.h>

#include <cstdint>
#include <cstring>

namespace rt {

struct LitBake {
    float amb[4], dir0[4], col0[4], dir1[4], col1[4];  // object-space directions; 4th lane 0
    float mul[4], add[4];                              // material x TEV; lane 3 of add = alpha
    uint32_t diffFn;                                   // 0: light not shaded, 1: signed, 2: clamped
};

// V: {float x, y, z, u, v; u8 r, g, b, a}, 24 bytes; r, g, b = signed normal, a = 0. dst may be src.
// Positions: same operations in the same order as copyTransformVertsNeon.
template <uint32_t DiffFn, class V>
inline void bakeLitVertsT(V* dst, const V* src, size_t count, const float* mv, const LitBake& L) {
    static_assert(sizeof(V) == 24u);
    const float32x4_t c0 = vld1q_f32(mv), c1 = vld1q_f32(mv + 4), c2 = vld1q_f32(mv + 8), c3 = vld1q_f32(mv + 12);
    const float32x4_t amb = vld1q_f32(L.amb), dir0 = vld1q_f32(L.dir0), col0 = vld1q_f32(L.col0);
    const float32x4_t dir1 = vld1q_f32(L.dir1), col1 = vld1q_f32(L.col1), mul = vld1q_f32(L.mul), add = vld1q_f32(L.add);
    const float32x4_t zero = vdupq_n_f32(0.f), one = vdupq_n_f32(1.f), k255 = vdupq_n_f32(255.f), half = vdupq_n_f32(0.5f);
    static const float kUp[4] = {0.f, 0.f, 1.f, 0.f};
    const float32x4_t up = vld1q_f32(kUp);
    for (size_t i = 0; i < count; i++) {
        __builtin_prefetch(src + i + 10);
        __builtin_prefetch(dst + i + 10, 1);
        const float32x4_t p = vld1q_f32(&src[i].x);
        const float32x2_t uv = vld1_f32(&src[i].u);
        uint32_t raw;
        std::memcpy(&raw, &src[i].r, 4);

        float32x4_t pos = vmlaq_lane_f32(c3, c0, vget_low_f32(p), 0);
        pos = vmlaq_lane_f32(pos, c1, vget_low_f32(p), 1);
        pos = vmlaq_lane_f32(pos, c2, vget_high_f32(p), 0);

        float32x4_t acc;
        if constexpr (DiffFn == 0u) {
            acc = vaddq_f32(vaddq_f32(amb, col0), col1);
        } else {
            float32x4_t n = vcvtq_f32_s32(vmovl_s16(vget_low_s16(vmovl_s8(vreinterpret_s8_u32(vdup_n_u32(raw))))));
            if ((raw & 0xFFFFFFu) == 0u) [[unlikely]] n = up;
            // Lanes: n.n, n.dir0, n.dir1
            const float32x4_t nn = vmulq_f32(n, n), n0 = vmulq_f32(n, dir0), n1 = vmulq_f32(n, dir1);
            const float32x2_t a = vpadd_f32(vget_low_f32(nn), vget_high_f32(nn));
            const float32x2_t b = vpadd_f32(vget_low_f32(n0), vget_high_f32(n0));
            const float32x2_t d = vpadd_f32(vget_low_f32(n1), vget_high_f32(n1));
            const float32x2_t n2 = vpadd_f32(a, a);
            float32x2_t dots = vpadd_f32(b, d);
            float32x2_t e = vrsqrte_f32(n2);
            e = vmul_f32(e, vrsqrts_f32(vmul_f32(n2, e), e));
            e = vmul_f32(e, vrsqrts_f32(vmul_f32(n2, e), e));
            dots = vmul_f32(dots, e);
            if constexpr (DiffFn == 2u) dots = vmax_f32(dots, vget_low_f32(zero));
            acc = vmlaq_lane_f32(amb, col0, dots, 0);
            acc = vmlaq_lane_f32(acc, col1, dots, 1);
        }
        acc = vminq_f32(vmaxq_f32(acc, zero), one);
        acc = vmlaq_f32(add, acc, mul);
        acc = vminq_f32(vmaxq_f32(acc, zero), one);
        const uint32x4_t c = vcvtq_u32_f32(vmlaq_f32(half, acc, k255));
        const uint16x4_t c16 = vmovn_u32(c);
        const uint8x8_t c8 = vmovn_u16(vcombine_u16(c16, c16));

        vst1q_f32(&dst[i].x, pos);  // lane 3 is u, written next
        vst1_f32(&dst[i].u, uv);
        vst1_lane_u32(reinterpret_cast<uint32_t*>(&dst[i].r), vreinterpret_u32_u8(c8), 0);
    }
}

template <class V>
inline void bakeLitVerts(V* dst, const V* src, size_t count, const float* mv, const LitBake& L) {
    if (L.diffFn == 2u) bakeLitVertsT<2u>(dst, src, count, mv, L);
    else if (L.diffFn == 1u) bakeLitVertsT<1u>(dst, src, count, mv, L);
    else bakeLitVertsT<0u>(dst, src, count, mv, L);
}

}  // namespace rt
