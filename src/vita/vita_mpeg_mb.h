#pragma once
// Wave 89: the four macroblock functions of the game's MPEG-1 decoder (Sofdec), native. The game calls
// them by address (method table at 0x8017A27C), so vita_mpeg_fast.cpp swaps them in the dispatch table.
//   0x80150298  prediction from two pictures (B pictures), then 0x8014F800
//   0x80150424  from the past picture, 0x80150370 from the next one, then 0x8014FD4C
//   0x801509E4  no prediction (intra), then 0x801504D8
// They leave the same bytes in guest memory as the game, decoder fields and prediction buffers included
// (tools/vita/tests/test_w89.cpp decodes real cutscenes both ways). Nothing here depends on the Vita.
#include "vita/vita_mpeg_kernels.h"

namespace rt::mpegmb {

// Decoder object, offsets used here.
inline constexpr u32 kMc = 0xC4u;       // parameters of the last motion kernel: +8 dst, +10 stride, +14/+18 sources
inline constexpr u32 kResid = 0xECu;    // -> residuals, 6 x 64 s16 big-endian
inline constexpr u32 kPredFwd = 0xF0u, kPredBwd = 0xF4u;
inline constexpr u32 kDstTab = 0xFCu;   // 6 x {address, stride}
inline constexpr u32 kFast = 0x174u;    // 1 = cheaper diagonal half-pel (SA2B leaves it at 0)
inline constexpr u32 kRefA = 0x1D0u, kRefB = 0x1E0u, kOut = 0x200u;  // {Cb, Cr, Y, s16 chroma / luma stride}
inline constexpr u32 kMvFwd = 0x254u, kMvBwd = 0x278u;               // +18 x, +1C y
inline constexpr u32 kMbAddr = 0x29Cu, kCbp = 0x2A8u, kIntra = 0x2E0u, kMbPos = 0x1268u;

// GQR3 = load s16, store u8; GQR4 = u8 both ways; GQR5 = load s16 x2, store u8 / 2 (80150AA8 sets them).
inline bool quantizersOk(const u32* gqr) {
    return gqr[3] == 0x00070004u && gqr[4] == 0x00040004u && gqr[5] == 0x3F073F04u;
}

struct MbOffsets { u32 chroma, luma; };
inline MbOffsets mbOffsets(const u8* m, u32 ctx, s32 cStride, s32 yStride) {
    const u32 pos = ctx + kMbPos + rd32_m(m, ctx + kMbAddr) * 2u;
    const s32 row = s8(rd8_m(m, pos)), col = s8(rd8_m(m, pos + 1u));
    return {u32(col * 8 + row * 8 * cStride), u32(col * 16 + row * 16 * yStride)};
}

// 0x801500E4: Cb, Cr then Y of one predicted macroblock into `pred`.
inline MbOffsets predict(u8* m, u32 ctx, u32 pred, u32 planes, u32 mv) {
    const s32 cStride = s16(rd16_m(m, planes + 0xCu)), yStride = s16(rd16_m(m, planes + 0xEu));
    const MbOffsets o = mbOffsets(m, ctx, cStride, yStride);
    const u32 fast = rd32_m(m, ctx + kFast);
    const s32 x = s32(rd32_m(m, mv + 0x18u)), y = s32(rd32_m(m, mv + 0x1Cu));
    const s32 cx = x / 2, cy = y / 2;  // towards zero, as the game
    const u32 chx = u32(cx) & 1u, chy = u32(cy) & 1u, lhx = u32(x) & 1u, lhy = u32(y) & 1u;
    const u32 cSrc = o.chroma + u32((cx >> 1) + (cy >> 1) * cStride);
    const u32 ySrc = rd32_m(m, planes + 8u) + o.luma + u32((x >> 1) + (y >> 1) * yStride);
    u8* const d = hostp(pred);
    sa2b_mpeg::mcChroma8x8(d, hostp(rd32_m(m, planes + 0u) + cSrc), cStride, chx, chy, fast);
    sa2b_mpeg::mcChroma8x8(d + 0x40, hostp(rd32_m(m, planes + 4u) + cSrc), cStride, chx, chy, fast);
    sa2b_mpeg::mcLuma16x16(d + 0x80, hostp(ySrc), yStride, lhx, lhy, fast);
    wr32_m(m, ctx + kMc + 0x8u, pred + 0x80u);
    wr32_m(m, ctx + kMc + 0x10u, u32(yStride));
    wr32_m(m, ctx + kMc + 0x14u, ySrc);
    wr32_m(m, ctx + kMc + 0x18u, ySrc + (lhx & fast) + u32(yStride));
    return o;
}

// Where the six blocks go in the output picture.
inline void setTargets(u8* m, u32 ctx, MbOffsets o) {
    const u32 y = rd32_m(m, ctx + kOut + 8u) + o.luma;
    const u32 yLow = y + (u32(s32(s16(rd16_m(m, ctx + kOut + 0xEu)))) << 3);
    wr32_m(m, ctx + kDstTab + 0x00u, rd32_m(m, ctx + kOut + 0u) + o.chroma);
    wr32_m(m, ctx + kDstTab + 0x08u, rd32_m(m, ctx + kOut + 4u) + o.chroma);
    wr32_m(m, ctx + kDstTab + 0x10u, y);
    wr32_m(m, ctx + kDstTab + 0x18u, y + 8u);
    wr32_m(m, ctx + kDstTab + 0x20u, yLow);
    wr32_m(m, ctx + kDstTab + 0x28u, yLow + 8u);
}

// The game clears the 32-byte line (dcbz) before each row of a block that starts on one.
inline void clearRow(u8* d) {
    vst1_u8(d + 8, vdup_n_u8(0));
    vst1q_u8(d + 16, vdupq_n_u8(0));
}
inline int16x8_t residRow(const u8* r) { return vreinterpretq_s16_u8(vrev16q_u8(vld1q_u8(r))); }

template <class Row>  // Row(block, row, coded) -> the 8 pixels
inline void writeBlocks(u8* m, u32 ctx, u32 cbp, Row&& row) {
    for (u32 b = 0; b < 6u; b++, cbp <<= 1) {
        const u32 at = rd32_m(m, ctx + kDstTab + b * 8u);
        const s32 stride = s32(rd32_m(m, ctx + kDstTab + b * 8u + 4u));
        u8* d = hostp(at);
        const bool clear = (at & 31u) == 0u;
        const bool coded = s32(cbp) < 0;
        for (u32 r = 0; r < 8u; r++, d += stride) {
            if (clear) clearRow(d);
            vst1_u8(d, coded ? row(b * 8u + r, true) : row(b * 8u + r, false));
        }
    }
}

inline void both(u8* m, u32 ctx) {  // 0x80150298 + 0x8014F800
    const u32 fwd = rd32_m(m, ctx + kPredFwd), bwd = rd32_m(m, ctx + kPredBwd);
    predict(m, ctx, fwd, ctx + kRefA, ctx + kMvFwd);
    setTargets(m, ctx, predict(m, ctx, bwd, ctx + kRefB, ctx + kMvBwd));
    const u8 *f = hostp(fwd), *b = hostp(bwd), *res = hostp(rd32_m(m, ctx + kResid));
    writeBlocks(m, ctx, rd32_m(m, ctx + kCbp), [=](u32 r, bool coded) __attribute__((always_inline)) {
        const uint8x8_t avg = vrhadd_u8(vld1_u8(f + r * 8u), vld1_u8(b + r * 8u));
        if (!coded) return avg;
        return vqmovun_s16(vqaddq_s16(residRow(res + r * 16u), vreinterpretq_s16_u16(vmovl_u8(avg))));
    });
}

inline void one(u8* m, u32 ctx, u32 planes, u32 mv) {  // 0x80150424 / 0x80150370 + 0x8014FD4C
    const u32 pred = rd32_m(m, ctx + kPredFwd);
    setTargets(m, ctx, predict(m, ctx, pred, planes, mv));
    const u8 *f = hostp(pred), *res = hostp(rd32_m(m, ctx + kResid));
    writeBlocks(m, ctx, rd32_m(m, ctx + kCbp), [=](u32 r, bool coded) __attribute__((always_inline)) {
        const uint8x8_t p = vld1_u8(f + r * 8u);
        if (!coded) return p;
        return vqmovun_s16(vqaddq_s16(residRow(res + r * 16u), vreinterpretq_s16_u16(vmovl_u8(p))));
    });
}

inline void intra(u8* m, u32 ctx) {  // 0x801509E4 + 0x801504D8
    setTargets(m, ctx, mbOffsets(m, ctx, s16(rd16_m(m, ctx + kOut + 0xCu)), s16(rd16_m(m, ctx + kOut + 0xEu))));
    const u8* res = hostp(ctx + kIntra);
    writeBlocks(m, ctx, 0xFFFFFFFFu, [=](u32 r, bool) __attribute__((always_inline)) {
        return vqmovun_s16(residRow(res + r * 16u));
    });
}

}  // namespace rt::mpegmb
