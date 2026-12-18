#pragma once

// Wave 89 (drafted earlier, first used there): native NEON Sofdec MPEG-1 kernels for 640x480 B-frame (.sfd) video cutscenes.
// Pure ARMv7/ARM64 NEON helpers (no Vita-only headers) so they can be bit-exact tested
// on Mac arm64 before building for PS Vita.

#include <arm_neon.h>
#include <cstdint>
#include <cstring>

namespace sa2b_mpeg {

using u8 = uint8_t;
using u16 = uint16_t;
using u32 = uint32_t;
using s16 = int16_t;
using s32 = int32_t;

// ---------------------------------------------------------------------------
// 1. Bidirectional B-frame block reconstruction (0x8014F800)
// Matches PowerPC GQR4 (u8, scale 0) + GQR5 (LD s16 scale -1 -> *2; ST u8 scale -1 -> /2)
// with +1.0f bias:
//   uncoded: dst = (fwd + bwd + 1) >> 1                     = vrhadd_u8(fwd, bwd)
//   coded:   dst = clamp_u8(((fwd + bwd + 1) >> 1) + resid) = vqmovun_s16(vqaddq_s16(resid, avg))
// Note: resid is stored big-endian s16 in guest memory (matching mpegidct::run output).
// When aligned32 is true, matches PowerPC dcbz(rowDst) by zeroing bytes [8..31] of the
// 32-byte cache line (bytes [0..7] are immediately written by the 8 output pixels).
// ---------------------------------------------------------------------------
inline void blockReconBidir8x8(u8* __restrict dst, u32 stride,
                               const u8* __restrict predFwd,
                               const u8* __restrict predBwd,
                               const u8* __restrict residBe16,
                               bool coded, bool aligned32) {
    const uint8x8_t vZero8 = vdup_n_u8(0);
    const uint8x16_t vZero16 = vdupq_n_u8(0);
    if (!coded) {
        for (u32 r = 0u; r < 8u; r++, dst += stride) {
            if (aligned32) {
                vst1_u8(dst + 8, vZero8);
                vst1q_u8(dst + 16, vZero16);
            }
            const uint8x8_t f = vld1_u8(predFwd + r * 8u);
            const uint8x8_t b = vld1_u8(predBwd + r * 8u);
            vst1_u8(dst, vrhadd_u8(f, b));
        }
    } else {
        for (u32 r = 0u; r < 8u; r++, dst += stride) {
            if (aligned32) {
                vst1_u8(dst + 8, vZero8);
                vst1q_u8(dst + 16, vZero16);
            }
            const uint8x8_t avg = vrhadd_u8(vld1_u8(predFwd + r * 8u), vld1_u8(predBwd + r * 8u));
            const int16x8_t res = vreinterpretq_s16_u8(vrev16q_u8(vld1q_u8(residBe16 + r * 16u)));
            const int16x8_t pr = vreinterpretq_s16_u16(vmovl_u8(avg));
            vst1_u8(dst, vqmovun_s16(vqaddq_s16(res, pr)));
        }
    }
}

// ---------------------------------------------------------------------------
// 2. Motion compensation kernels (replaces 0x801500E4 + all 8 Sofdec MC funcs):
//   Chroma 8x8: 0x8014C580 (0,0), 0x8014BC34 (1,0), 0x8014C030 (0,1), 0x8014BB04 (1,1)
//   Luma 16x16: 0x801597B0 (0,0), 0x80158DBC (1,0), 0x80159228 (0,1), 0x80158B90 (1,1)
// Luma output layout matches Sofdec: 4 contiguous 8x8 blocks:
//   TL = dst+0x00, TR = dst+0x40, BL = dst+0x80, BR = dst+0xC0.
// When fastMode == 1 and (hx == 1 && hy == 1), Sofdec calls the V-avg kernel with
// src2 = src1 + stride + 1 (diagonal 2-tap average).
// ---------------------------------------------------------------------------
inline void mcChroma8x8(u8* __restrict dst, const u8* __restrict src1, s32 stride,
                        u32 hx, u32 hy, u32 fastMode) {
    const u32 sel = (hy << 1) | hx;
    if (sel == 0u) {
        for (u32 r = 0u; r < 8u; r++, src1 += stride, dst += 8u) {
            __builtin_prefetch(src1 + 2 * stride, 0, 0);
            vst1_u8(dst, vld1_u8(src1));
        }
    } else if (sel == 1u) {
        for (u32 r = 0u; r < 8u; r++, src1 += stride, dst += 8u) {
            __builtin_prefetch(src1 + 2 * stride, 0, 0);
            vst1_u8(dst, vrhadd_u8(vld1_u8(src1), vld1_u8(src1 + 1)));
        }
    } else if (sel == 2u || fastMode != 0u) {
        const u8* src2 = src1 + stride + ((sel == 3u) ? 1 : 0);
        for (u32 r = 0u; r < 8u; r++, src1 += stride, src2 += stride, dst += 8u) {
            __builtin_prefetch(src2 + 2 * stride, 0, 0);
            vst1_u8(dst, vrhadd_u8(vld1_u8(src1), vld1_u8(src2)));
        }
    } else {
        // Exact 4-tap HV average: (p00 + p01 + p10 + p11 + 2) >> 2, reusing row sums.
        uint16x8_t prev = vaddl_u8(vld1_u8(src1), vld1_u8(src1 + 1));
        src1 += stride;
        for (u32 r = 0u; r < 8u; r++, src1 += stride, dst += 8u) {
            __builtin_prefetch(src1 + 2 * stride, 0, 0);
            const uint16x8_t cur = vaddl_u8(vld1_u8(src1), vld1_u8(src1 + 1));
            vst1_u8(dst, vrshrn_n_u16(vaddq_u16(prev, cur), 2));
            prev = cur;
        }
    }
}

inline void mcLuma16x16(u8* __restrict dst, const u8* __restrict src1, s32 stride,
                        u32 hx, u32 hy, u32 fastMode) {
    const u32 sel = (hy << 1) | hx;
    if (sel == 0u) {
        for (u32 half = 0u; half < 2u; half++) {
            u8* dL = dst + half * 0x80u;
            u8* dR = dL + 0x40u;
            for (u32 r = 0u; r < 8u; r++, src1 += stride, dL += 8u, dR += 8u) {
                __builtin_prefetch(src1 + 2 * stride, 0, 0);
                const uint8x16_t v = vld1q_u8(src1);
                vst1_u8(dL, vget_low_u8(v));
                vst1_u8(dR, vget_high_u8(v));
            }
        }
    } else if (sel == 1u) {
        for (u32 half = 0u; half < 2u; half++) {
            u8* dL = dst + half * 0x80u;
            u8* dR = dL + 0x40u;
            for (u32 r = 0u; r < 8u; r++, src1 += stride, dL += 8u, dR += 8u) {
                __builtin_prefetch(src1 + 2 * stride, 0, 0);
                const uint8x16_t v = vrhaddq_u8(vld1q_u8(src1), vld1q_u8(src1 + 1));
                vst1_u8(dL, vget_low_u8(v));
                vst1_u8(dR, vget_high_u8(v));
            }
        }
    } else if (sel == 2u || fastMode != 0u) {
        const u8* src2 = src1 + stride + ((sel == 3u) ? 1 : 0);
        for (u32 half = 0u; half < 2u; half++) {
            u8* dL = dst + half * 0x80u;
            u8* dR = dL + 0x40u;
            for (u32 r = 0u; r < 8u; r++, src1 += stride, src2 += stride, dL += 8u, dR += 8u) {
                __builtin_prefetch(src2 + 2 * stride, 0, 0);
                const uint8x16_t v = vrhaddq_u8(vld1q_u8(src1), vld1q_u8(src2));
                vst1_u8(dL, vget_low_u8(v));
                vst1_u8(dR, vget_high_u8(v));
            }
        }
    } else {
        // Exact 4-tap HV average: (p00 + p01 + p10 + p11 + 2) >> 2, reusing row sums.
        uint8x16_t r0 = vld1q_u8(src1);
        uint8x16_t r1 = vld1q_u8(src1 + 1);
        uint16x8_t prevL = vaddl_u8(vget_low_u8(r0), vget_low_u8(r1));
        uint16x8_t prevR = vaddl_u8(vget_high_u8(r0), vget_high_u8(r1));
        src1 += stride;
        for (u32 half = 0u; half < 2u; half++) {
            u8* dL = dst + half * 0x80u;
            u8* dR = dL + 0x40u;
            for (u32 r = 0u; r < 8u; r++, src1 += stride, dL += 8u, dR += 8u) {
                __builtin_prefetch(src1 + 2 * stride, 0, 0);
                const uint8x16_t c0 = vld1q_u8(src1);
                const uint8x16_t c1 = vld1q_u8(src1 + 1);
                const uint16x8_t curL = vaddl_u8(vget_low_u8(c0), vget_low_u8(c1));
                const uint16x8_t curR = vaddl_u8(vget_high_u8(c0), vget_high_u8(c1));
                vst1_u8(dL, vrshrn_n_u16(vaddq_u16(prevL, curL), 2));
                vst1_u8(dR, vrshrn_n_u16(vaddq_u16(prevR, curR), 2));
                prevL = curL;
                prevR = curR;
            }
        }
    }
}

// ---------------------------------------------------------------------------
// 3. 2-tile-wide (8x4 = 32 px/iter) pure-NEON YUV420 -> linear RGB565 converter.
// Bit-identical to the Wave 86 4x4 fixed-point Q15/Q6 kernel, but eliminates all
// ARM->NEON vcreate_u8 pipeline stalls and processes 8 pixels per row with vst1q_u16.
// ---------------------------------------------------------------------------
template <class Poll>
inline void yuv420ToRgb565Neon8(u16* __restrict snap,
                                const u8* __restrict yBase, u32 yRow1, u32 yNext,
                                const u8* __restrict cbBase, const u8* __restrict crBase,
                                u32 cRow1, u32 cNext,
                                s32 nCols, s32 nRows,
                                s16 cY, s16 cR, s16 cB2, s16 cGr, s16 cGb,
                                Poll&& poll) {
    const u32 snapW = u32(nCols) * 4u;
    const u32 yRow2 = yRow1 * 2u;
    const u32 yRow3 = yRow2 + yRow1;
    const int16x8_t vYBias = vdupq_n_s16(16);
    const int16x8_t vCBiasQ = vdupq_n_s16(128);
    const int16x4_t vCBias = vdup_n_s16(128);

    auto convertRow8 = [&](const u8* yRowPtr, u16* outRow,
                           int16x8_t rOff, int16x8_t gOff, int16x8_t bOff) __attribute__((always_inline)) {
        const uint8x8_t y8 = vld1_u8(yRowPtr);
        const int16x8_t y7 = vshlq_n_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(y8)), vYBias), 7);
        const int16x8_t yQ6 = vqrdmulhq_n_s16(y7, cY);
        const uint8x8_t r8 = vqshrun_n_s16(vqaddq_s16(yQ6, rOff), 6);
        const uint8x8_t g8 = vqshrun_n_s16(vqaddq_s16(yQ6, gOff), 6);
        const uint8x8_t b8 = vqshrun_n_s16(vqaddq_s16(yQ6, bOff), 6);
        uint16x8_t p565 = vshll_n_u8(r8, 8);
        p565 = vsriq_n_u16(p565, vshll_n_u8(g8, 8), 5);
        p565 = vsriq_n_u16(p565, vshll_n_u8(b8, 8), 11);
        vst1q_u16(outRow, p565);
    };

    const u8* yRowStart = yBase;
    const u8* cbRowStart = cbBase;
    const u8* crRowStart = crBase;

    for (s32 row = 0; row < nRows; row++) {
        const u8* yP = yRowStart;
        const u8* cbP = cbRowStart;
        const u8* crP = crRowStart;
        u16* sp = snap + size_t(row) * 4u * snapW;

        // Safe 8-byte vld1_u8 on cbP+cRow1 requires 4 extra readable bytes after the 4 used chroma bytes.
        // True for every pair except possibly the final pair on the very last tile-row.
        const s32 fastCols = (row + 1 < nRows) ? (nCols & ~1) : ((nCols >= 4) ? ((nCols - 2) & ~1) : 0);

        s32 t = 0;
        for (; t < fastCols; t += 2, yP += 8, cbP += 4, crP += 4, sp += 8) {
            __builtin_prefetch(yP + 64, 0, 0);
            __builtin_prefetch(yP + yRow2 + 64, 0, 0);
            const uint32x2_t cbLo = vreinterpret_u32_u8(vld1_u8(cbP));
            const uint32x2_t cbHi = vreinterpret_u32_u8(vld1_u8(cbP + cRow1));
            const uint32x2_t crLo = vreinterpret_u32_u8(vld1_u8(crP));
            const uint32x2_t crHi = vreinterpret_u32_u8(vld1_u8(crP + cRow1));
            const uint8x8_t cb8 = vreinterpret_u8_u32(vzip_u32(cbLo, cbHi).val[0]);
            const uint8x8_t cr8 = vreinterpret_u8_u32(vzip_u32(crLo, crHi).val[0]);

            const int16x8_t cb7 = vshlq_n_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(cb8)), vCBiasQ), 7);
            const int16x8_t cr7 = vshlq_n_s16(vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(cr8)), vCBiasQ), 7);
            const int16x8_t rOff = vqrdmulhq_n_s16(cr7, cR);
            const int16x8_t bOff = vshlq_n_s16(vqrdmulhq_n_s16(cb7, cB2), 1);
            const int16x8_t gOff = vaddq_s16(vqrdmulhq_n_s16(cr7, cGr), vqrdmulhq_n_s16(cb7, cGb));

            const int16x4x2_t rTop2 = vzip_s16(vget_low_s16(rOff), vget_low_s16(rOff));
            const int16x4x2_t gTop2 = vzip_s16(vget_low_s16(gOff), vget_low_s16(gOff));
            const int16x4x2_t bTop2 = vzip_s16(vget_low_s16(bOff), vget_low_s16(bOff));
            const int16x8_t rTop = vcombine_s16(rTop2.val[0], rTop2.val[1]);
            const int16x8_t gTop = vcombine_s16(gTop2.val[0], gTop2.val[1]);
            const int16x8_t bTop = vcombine_s16(bTop2.val[0], bTop2.val[1]);

            convertRow8(yP,         sp,         rTop, gTop, bTop);
            convertRow8(yP + yRow1, sp + snapW, rTop, gTop, bTop);

            const int16x4x2_t rBot2 = vzip_s16(vget_high_s16(rOff), vget_high_s16(rOff));
            const int16x4x2_t gBot2 = vzip_s16(vget_high_s16(gOff), vget_high_s16(gOff));
            const int16x4x2_t bBot2 = vzip_s16(vget_high_s16(bOff), vget_high_s16(bOff));
            const int16x8_t rBot = vcombine_s16(rBot2.val[0], rBot2.val[1]);
            const int16x8_t gBot = vcombine_s16(gBot2.val[0], gBot2.val[1]);
            const int16x8_t bBot = vcombine_s16(bBot2.val[0], bBot2.val[1]);

            convertRow8(yP + yRow2, sp + 2u * snapW, rBot, gBot, bBot);
            convertRow8(yP + yRow3, sp + 3u * snapW, rBot, gBot, bBot);
        }

        // Exact 4x4 tail for odd nCols or the final 1-2 tiles of the very last row.
        for (; t < nCols; t++, yP += 4, cbP += 2, crP += 2, sp += 4) {
            const u16 cb01 = u16(cbP[0]) | (u16(cbP[1]) << 8);
            const u16 cb23 = u16(cbP[cRow1]) | (u16(cbP[cRow1 + 1u]) << 8);
            const u16 cr01 = u16(crP[0]) | (u16(crP[1]) << 8);
            const u16 cr23 = u16(crP[cRow1]) | (u16(crP[cRow1 + 1u]) << 8);
            const uint8x8_t cPack = vcreate_u8(uint64_t(cb01) | (uint64_t(cb23) << 16) |
                                               (uint64_t(cr01) << 32) | (uint64_t(cr23) << 48));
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

            {
                const int16x8_t y7 = vshlq_n_s16(
                    vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(uint64_t(y0w) | (uint64_t(y1w) << 32)))), vYBias), 7);
                const int16x8_t yQ6 = vqrdmulhq_n_s16(y7, cY);
                const uint8x8_t r8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(rDup.val[0], rDup.val[0])), 6);
                const uint8x8_t g8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(gDup.val[0], gDup.val[0])), 6);
                const uint8x8_t b8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(bDup.val[0], bDup.val[0])), 6);
                uint16x8_t p565 = vshll_n_u8(r8, 8);
                p565 = vsriq_n_u16(p565, vshll_n_u8(g8, 8), 5);
                p565 = vsriq_n_u16(p565, vshll_n_u8(b8, 8), 11);
                vst1_u16(sp, vget_low_u16(p565));
                vst1_u16(sp + snapW, vget_high_u16(p565));
            }
            {
                const int16x8_t y7 = vshlq_n_s16(
                    vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(uint64_t(y2w) | (uint64_t(y3w) << 32)))), vYBias), 7);
                const int16x8_t yQ6 = vqrdmulhq_n_s16(y7, cY);
                const uint8x8_t r8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(rDup.val[1], rDup.val[1])), 6);
                const uint8x8_t g8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(gDup.val[1], gDup.val[1])), 6);
                const uint8x8_t b8 = vqshrun_n_s16(vqaddq_s16(yQ6, vcombine_s16(bDup.val[1], bDup.val[1])), 6);
                uint16x8_t p565 = vshll_n_u8(r8, 8);
                p565 = vsriq_n_u16(p565, vshll_n_u8(g8, 8), 5);
                p565 = vsriq_n_u16(p565, vshll_n_u8(b8, 8), 11);
                vst1_u16(sp + 2u * snapW, vget_low_u16(p565));
                vst1_u16(sp + 3u * snapW, vget_high_u16(p565));
            }
        }

        yRowStart += u32(nCols) * 4u + yNext;
        cbRowStart += cNext;
        crRowStart += cNext;
        if ((u32(row) & 7u) == 0u) poll();
    }
}

}  // namespace sa2b_mpeg
