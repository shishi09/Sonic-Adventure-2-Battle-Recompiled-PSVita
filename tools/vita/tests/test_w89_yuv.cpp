// Wave 89 Mac test: the 8-pixel YUV -> RGB565 kernel against the Wave 86 loop it replaces (copied below).
#include "vita/vita_mpeg_kernels.h"
#include <cstdio>
#include <random>
#include <vector>
using u8 = uint8_t; using u16 = uint16_t; using u32 = uint32_t; using u64 = uint64_t; using s16 = int16_t; using s32 = int32_t;

static const u8* hostp(const u8* p) { return p; }
static void wave86(u16* snap, const u8* yp, const u8* cbRow, const u8* crRow, u32 yRow1, u32 yNext, u32 cRow1, u32 cNext,
                   s32 nCols, s32 nRows, s16 cY, s16 cR, s16 cB2, s16 cGr, s16 cGb) {
    const u32 snapW = u32(nCols) * 4u, yRow2 = yRow1 * 2u, yRow3 = yRow1 * 3u;
    const int16x8_t vYBias = vdupq_n_s16(16);
    const int16x4_t vCBias = vdup_n_s16(128);
    struct { void poll() {} } c;
            for (s32 row = 0; row < nRows; row++) {
                const u8* yP = hostp(yp);
                const u8* cbP = hostp(cbRow);
                const u8* crP = hostp(crRow);
                u16* sp = snap + size_t(row) * 4u * snapW;
                for (s32 t = 0; t < nCols; t++, yP += 4, cbP += 2, crP += 2, sp += 4) {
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

                    // Top 2 rows -> linear RGB565
                    {
                        const int16x8_t y7 = vshlq_n_s16(
                            vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(u64(y0w) | (u64(y1w) << 32)))), vYBias), 7);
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
                    // Bottom 2 rows -> linear RGB565
                    {
                        const int16x8_t y7 = vshlq_n_s16(
                            vsubq_s16(vreinterpretq_s16_u16(vmovl_u8(vcreate_u8(u64(y2w) | (u64(y3w) << 32)))), vYBias), 7);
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
                yp += u32(nCols) * 4u + yNext;
                cbRow += cNext;
                crRow += cNext;
                if ((u32(row) & 7u) == 0u) c.poll();
            }
}
int main() {
    std::mt19937 rng(89);
    const s32 sizes[][2] = {{160, 120}, {80, 60}, {88, 72}, {81, 5}, {2, 2}, {1, 1}, {3, 1}, {160, 1}, {5, 3}};
    u32 runs = 0;
    for (u32 k = 0; k < 400; k++) {
        const s32 nc = sizes[k % 9][0], nr = sizes[k % 9][1];
        const u32 ys = (u32(nc) * 4u + 31u) & ~31u, cs = (u32(nc) * 2u + 31u) & ~31u;
        // exact sizes: the address checker sees any read past the planes
        std::vector<u8> y(ys * u32(nr) * 4u), cb(cs * u32(nr) * 2u), cr(cs * u32(nr) * 2u);
        for (auto* v : {&y, &cb, &cr}) for (u8& b : *v) b = k % 3 ? u8(rng()) : u8((rng() & 1) * 255);
        std::vector<u16> a(size_t(nc) * size_t(nr) * 16u), b(a.size());
        const s16 co[5] = {19077, 26149, 16525, -13320, -6419};  // BT.601, as fitted from the game's tables
        wave86(a.data(), y.data(), cb.data(), cr.data(), ys, ys * 4u - u32(nc) * 4u, cs, cs * 2u, nc, nr, co[0], co[1], co[2], co[3], co[4]);
        sa2b_mpeg::yuv420ToRgb565Neon8(b.data(), y.data(), ys, ys * 4u - u32(nc) * 4u, cb.data(), cr.data(), cs, cs * 2u, nc, nr,
                                       co[0], co[1], co[2], co[3], co[4], [] {});
        if (a != b) { std::printf("FAIL yuv %dx%d\n", nc * 4, nr * 4); return 1; }
        // Wave 90: in two halves, as vita_hle_fast.cpp shares it with Core 2
        std::vector<u16> h(a.size());
        const s32 top = nr / 2;
        const size_t t = size_t(top);
        for (s32 low = 0; low < 2; low++) {
            const size_t o = low ? t : 0u;
            sa2b_mpeg::yuv420ToRgb565Neon8(h.data() + o * 4u * u32(nc) * 4u, y.data() + o * ys * 4u, ys, ys * 4u - u32(nc) * 4u,
                                           cb.data() + o * cs * 2u, cr.data() + o * cs * 2u, cs, cs * 2u, nc, low ? nr - top : top,
                                           co[0], co[1], co[2], co[3], co[4], [] {});
        }
        if (a != h) { std::printf("FAIL yuv halves %dx%d\n", nc * 4, nr * 4); return 1; }
        runs++;
    }
    std::printf("yuv: %u pictures identical, whole and in two halves\n", runs);
}
