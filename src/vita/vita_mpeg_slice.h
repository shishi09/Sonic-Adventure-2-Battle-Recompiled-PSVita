#pragma once
// Wave 90: the whole slice decoder of the game's MPEG-1 decoder (Sofdec), native and in two steps.
//   0x80149054 (I), 0x80148C58 (P), 0x80148638 (B), and everything they call per macroblock:
//   parse():       bitstream -> macroblock records + dequantized coefficients (one thread, in order)
//   reconstruct(): records -> pixels (inverse DCT, motion compensation), any thread, any order
// The disc's cutscenes hold one slice per picture, so a picture cannot be cut into independent
// bitstreams; the pixels of its macroblocks are independent of each other, though.
// The pictures and the decoder fields the game keeps are the same bytes as with the game's code.
// Scratch fields (coefficients, residuals, predictions, block parameters) are no longer written.
// Nothing here depends on the Vita: see tools/vita/tests/test_w90.cpp.
#include "vita/vita_mpeg_mb.h"

namespace rt::mpegslice {

inline constexpr u32 kMaxMbs = 32u, kMaxCoefs = 4096u, kMbCoefs = 6u * 72u;
enum : u8 { kFwd = 1, kBwd = 2, kIntraMb = 4 };

struct Mb {
    u32 cOff, yOff;
    s16 fx, fy, bx, by;  // half-pel vectors
    u8 mode;             // kFwd / kBwd / kIntraMb
    u8 n[6];             // coefficients of each block (Y0-Y3, Cb, Cr); 0 = none
};
struct Planes { u8 *cb, *cr, *y; };
struct Picture {
    Planes a, b, out;  // past, next, written
    s32 cStride, yStride;
    u32 fast;
};
struct Job {
    Picture pic;
    u32 mbs, coefs;
    Mb mb[kMaxMbs];
    u32 coef[kMaxCoefs];  // value << 8 | place in the block (see place())
};

// ---------------------------------------------------------------------------------------------
// Tables, built once from the game's own ones.
struct Sym { u8 bits, flags, d0, d1, m0, m1; s8 s0, s1; };  // bit 0 of flags = end, count << 1; m = |level|
struct Tables {
    bool ready = false, ok = false;
    Sym sym[1024];
    alignas(16) float aan[64];
    float k[6];
};
inline Tables g_tab;

// Place of coefficient i (the game's order: pairs of columns) so that four columns load at once.
inline u32 place(u32 i) {
    const u32 j = i >> 4, k = (i >> 1) & 7u;
    return (j >> 1) * 32u + k * 4u + (j & 1u) * 2u + (i & 1u);
}

struct Code { s32 run, level; bool neg; u32 bits; };  // run -1 = end of block
// One code at the top of `pk` (28 good bits), tables at bs+0x10.. as 0x80150B6C / 0x80154CC4.
inline Code oneCode(const u8* m, u32 bs, u32 pk, bool first) {
    if (s32(pk) < 0) {
        if (first) return {0, 1, ((pk >> 30) & 1u) != 0u, 2u};
        if (!((pk >> 30) & 1u)) return {-1, 0, false, 2u};
        return {0, 1, ((pk >> 29) & 1u) != 0u, 3u};
    }
    Code c{0, 0, false, 0};
    const u32 p1 = pk << 1, t8 = p1 >> 24, p9 = p1 << 8, p10 = p9 << 1;
    if (t8 >= 8u) {
        const u32 ent = rd32_m(m, rd32_m(m, bs + 0x10u) + ((p1 >> 23) & 0x1FCu));
        c.run = s32(ent & 0xFFu);
        if (c.run != 0x40) {
            c.bits = (ent >> 16) & 0xFFFFu;
            c.level = s32(s8(u8(ent >> 8)));
            c.neg = ((p1 >> (33u - c.bits)) & 1u) != 0u;
            return c;
        }
        const s32 t = s32((p1 >> 11) & 0xFFFFu) >> 2;  // escape
        c.run = s32(s8(u8(t >> 8)));
        s32 lv = s32(s8(u8(t)));
        c.bits = 20u;
        if ((lv & 0x7F) == 0) c.bits = 28u, lv = (lv << 1) | s32((p1 >> 5) & 0xFFu);
        c.neg = lv < 0;
        c.level = lv < 0 ? -lv : lv;
        return c;
    }
    u32 tab, idx;
    if (t8 >= 4u) c.bits = 11u, tab = 0x14u, idx = (p1 >> 22) & 0x3FFu;
    else if (t8 >= 2u) c.bits = 13u, tab = 0x18u, idx = (p1 >> 20) & 0xFFFu;
    else if (t8 == 1u) c.bits = 14u, tab = 0x1Cu, idx = (p1 >> 19) & 0x1FFFu;
    else if (s32(p9) < 0) c.bits = 15u, tab = 0x20u, idx = (p9 >> 26) & 0x1Fu;
    else if (s32(p10) < 0) c.bits = 16u, tab = 0x24u, idx = (p10 >> 26) & 0x1Fu;
    else c.bits = 17u, tab = 0x28u, idx = (p10 >> 25) & 0x1Fu;
    const s32 ent = s32(s16(rd16_m(m, rd32_m(m, bs + tab) + (idx & ~1u))));
    c.run = ent & 0xFF;
    c.level = s32(s8(u8(ent >> 8)));
    c.neg = (idx & 1u) != 0u;
    return c;
}

inline u32 be32(const u8* p) { u32 v; std::memcpy(&v, p, 4); return __builtin_bswap32(v); }
inline float beF32(const u8* p) { const u32 v = be32(p); float f; std::memcpy(&f, &v, 4); return f; }

inline void buildTables(const u8* m, u32 ctx, u32 r2) {
    Tables& t = g_tab;
    t.ready = true;
    for (u32 i = 0; i < 1024u; i++) {
        Sym s{};
        u32 used = 0, n = 0;
        while (used < 10u) {  // a code whose bits are all among the 10 known ones is the right one
            const Code c = oneCode(m, ctx, (i << 22) << used, false);
            if (used + c.bits > 10u || (n == 2u && c.run >= 0)) break;
            used += c.bits;
            if (c.run < 0) { s.flags |= 1u; break; }
            (n ? s.d1 : s.d0) = u8(c.run + 1);
            (n ? s.m1 : s.m0) = u8(c.level);
            (n ? s.s1 : s.s0) = c.neg ? -1 : 0;
            n++;
        }
        s.bits = u8(used);
        s.flags |= u8(n << 1);
        t.sym[i] = s;
    }
    const u8* aan = hostp(rd32_m(m, ctx + 0x34u));
    bool ok = true;
    for (u32 i = 0; i < 64u; i++) {
        const float f = beF32(aan + i * 4u);
        ok = ok && f > 0.f;
        t.aan[place(i)] = f;
    }
    const u8* k = hostp(0x801DD718u);
    for (u32 i = 0; i < 6u; i++) {
        t.k[i] = beF32(k + i * 8u);
        ok = ok && t.k[i] == beF32(k + i * 8u + 4u);
    }
    t.ok = ok && t.aan[0] == 0.125f && t.k[4] == 0.5f && t.k[5] == -0.5f && rd32_m(m, r2 + 0xFFFFAE68u) == 0u &&
           rd32_m(m, r2 + 0xFFFFAE6Cu) == 0u && beF32(hostp(r2 + 0xFFFFAE70u)) == 0.5f;
}

// ---------------------------------------------------------------------------------------------
// Pixels.
using q4 = float32x4_t;

// The game's 8-point pass (mpegidct::pass8 of vita_hle_fast.cpp); Top4: inputs 4-7 are zero.
template <bool Top4>
inline __attribute__((always_inline)) void pass8(const q4* x, q4* y, const float* kc) {
    const float32x2_t kA = vld1_f32(kc), kB = vld1_f32(kc + 2);  // {1.414, 2.613}, {1.082, 0.765}
    q4 a, s26, b, s04, i, j, k, l;
    if constexpr (Top4) {
        a = s26 = x[2];
        b = s04 = x[0];
        i = vnegq_f32(x[3]), j = x[3];
        k = l = x[1];
    } else {
        a = vsubq_f32(x[2], x[6]), s26 = vaddq_f32(x[2], x[6]);
        b = vsubq_f32(x[0], x[4]), s04 = vaddq_f32(x[0], x[4]);
        i = vsubq_f32(x[5], x[3]), j = vaddq_f32(x[5], x[3]);
        k = vsubq_f32(x[1], x[7]), l = vaddq_f32(x[1], x[7]);
    }
    a = vsubq_f32(vmulq_lane_f32(a, kA, 0), s26);
    const q4 d = vsubq_f32(s04, s26), e = vaddq_f32(s04, s26);
    const q4 g = vsubq_f32(b, a), h = vaddq_f32(b, a);
    q4 mm = vsubq_f32(l, j);
    const q4 n = vaddq_f32(l, j);
    const q4 o = vmulq_lane_f32(vsubq_f32(i, k), kB, 1);
    k = vsubq_f32(vsubq_f32(vmulq_lane_f32(k, kB, 0), o), n);
    i = vsubq_f32(vmulq_lane_f32(i, kA, 1), o);
    mm = vsubq_f32(vmulq_lane_f32(mm, kA, 0), k);
    i = vsubq_f32(i, mm);
    y[0] = vaddq_f32(e, n), y[7] = vsubq_f32(e, n);
    y[1] = vaddq_f32(h, k), y[6] = vsubq_f32(h, k);
    y[2] = vaddq_f32(g, mm), y[5] = vsubq_f32(g, mm);
    y[3] = vaddq_f32(d, i), y[4] = vsubq_f32(d, i);
}

template <bool Top4>
inline __attribute__((always_inline)) void columns(const s32* blk, const float* aan, float* t, const float* kc) {
    q4 x[8], y[8];
    for (u32 k = 0; k < (Top4 ? 4u : 8u); k++)
        x[k] = vmulq_f32(vcvtq_f32_s32(vld1q_s32(blk + k * 4u)), vld1q_f32(aan + k * 4u));
    pass8<Top4>(x, y, kc);
    for (u32 h = 0; h < 2u; h++) {
        const float32x4x2_t ab = vtrnq_f32(y[h * 4u], y[h * 4u + 1u]), cd = vtrnq_f32(y[h * 4u + 2u], y[h * 4u + 3u]);
        float* o = t + h * 4u;
        vst1q_f32(o, vcombine_f32(vget_low_f32(ab.val[0]), vget_low_f32(cd.val[0])));
        vst1q_f32(o + 8, vcombine_f32(vget_low_f32(ab.val[1]), vget_low_f32(cd.val[1])));
        vst1q_f32(o + 16, vcombine_f32(vget_high_f32(ab.val[0]), vget_high_f32(cd.val[0])));
        vst1q_f32(o + 24, vcombine_f32(vget_high_f32(ab.val[1]), vget_high_f32(cd.val[1])));
    }
}

template <bool Top4>
inline __attribute__((always_inline)) void rows(const float* t, s16* out, const float* kc) {
    const uint32x4_t sign = vdupq_n_u32(0x80000000u), half = vreinterpretq_u32_f32(vdupq_n_f32(0.5f));
    for (u32 h = 0; h < 2u; h++) {
        q4 x[8], y[8];
        for (u32 r = 0; r < (Top4 ? 4u : 8u); r++) x[r] = vld1q_f32(t + r * 8u + h * 4u);
        pass8<Top4>(x, y, kc);
        for (u32 r = 0; r < 8u; r++) {  // + 0.5 away from zero, then towards zero, saturated to s16
            const uint32x4_t bias = vorrq_u32(vandq_u32(vreinterpretq_u32_f32(y[r]), sign), half);
            vst1_s16(out + r * 8u + h * 4u, vqmovn_s32(vcvtq_s32_f32(vaddq_f32(y[r], vreinterpretq_f32_u32(bias)))));
        }
    }
}

// Adds (or writes, intra) one block to the picture. `blk` is all zero before and after.
template <bool Intra>
inline void block(u8* d, s32 stride, const u32* c, u32 n, s32* blk) {
    if (n == 1u && (c[0] & 0xFFu) == 0u) {  // only the mean
        const s32 v = s32(c[0]) >> 8;
        const s32 w = v < 0 ? -((4 - v) >> 3) : (v + 4) >> 3;
        const int16x8_t q = vdupq_n_s16(s16(w));
        if constexpr (Intra) {
            const uint8x8_t p = vqmovun_s16(q);
            for (u32 r = 0; r < 8u; r++, d += stride) vst1_u8(d, p);
        } else {
            for (u32 r = 0; r < 8u; r++, d += stride)
                vst1_u8(d, vqmovun_s16(vqaddq_s16(q, vreinterpretq_s16_u16(vmovl_u8(vld1_u8(d))))));
        }
        return;
    }
    u32 seen = 0;
    for (u32 i = 0; i < n; i++) {
        const u32 v = c[i];
        seen |= v;
        blk[v & 63u] = s32(v) >> 8;
    }
    alignas(16) float t[64];
    alignas(16) s16 res[64];
    const float *aan = g_tab.aan, *kc = g_tab.k;
    const int32x4_t z = vdupq_n_s32(0);
    if (seen & 16u) columns<false>(blk, aan, t, kc);
    else columns<true>(blk, aan, t, kc);
    for (u32 i = 0; i < ((seen & 16u) ? 32u : 16u); i += 4u) vst1q_s32(blk + i, z);
    if (seen & 32u) {
        if (seen & 16u) columns<false>(blk + 32, aan + 32, t + 32, kc);
        else columns<true>(blk + 32, aan + 32, t + 32, kc);
        for (u32 i = 32; i < ((seen & 16u) ? 64u : 48u); i += 4u) vst1q_s32(blk + i, z);
        rows<false>(t, res, kc);
    } else {
        rows<true>(t, res, kc);
    }
    for (u32 r = 0; r < 8u; r++, d += stride) {
        const int16x8_t v = vld1q_s16(res + r * 8u);
        if constexpr (Intra) vst1_u8(d, vqmovun_s16(v));
        else vst1_u8(d, vqmovun_s16(vqaddq_s16(v, vreinterpretq_s16_u16(vmovl_u8(vld1_u8(d))))));
    }
}

struct Ahead { const u8 *src, *dst; };  // the next macroblock, asked to the memory early
inline void ask(const Ahead& n, s32 off) {
    __builtin_prefetch(n.src + off, 0, 3);
    __builtin_prefetch(n.dst + off, 1, 3);
}

// Motion compensation straight into the picture; Avg: mixed with what is there (second reference).
template <bool Avg>
inline void luma(u8* d, const u8* s, s32 st, u32 hx, u32 hy, u32 fast, Ahead next) {
    auto put = [](u8* p, uint8x16_t v) __attribute__((always_inline)) {
        vst1q_u8(p, Avg ? vrhaddq_u8(v, vld1q_u8(p)) : v);
    };
    s32 off = 0;
    if (hx & hy & (fast ^ 1u)) {
        uint8x16_t a = vld1q_u8(s), b = vld1q_u8(s + 1);
        uint16x8_t l = vaddl_u8(vget_low_u8(a), vget_low_u8(b)), h = vaddl_u8(vget_high_u8(a), vget_high_u8(b));
        for (u32 r = 0; r < 16u; r++, off += st) {
            ask(next, off);
            a = vld1q_u8(s + off + st), b = vld1q_u8(s + off + st + 1);
            const uint16x8_t l2 = vaddl_u8(vget_low_u8(a), vget_low_u8(b)), h2 = vaddl_u8(vget_high_u8(a), vget_high_u8(b));
            put(d + off, vcombine_u8(vrshrn_n_u16(vaddq_u16(l, l2), 2), vrshrn_n_u16(vaddq_u16(h, h2), 2)));
            l = l2, h = h2;
        }
    } else if (hx | hy) {
        const u8* s2 = s + (hy ? st : 0) + (hx ? 1 : 0);
        for (u32 r = 0; r < 16u; r++, off += st) {
            ask(next, off);
            put(d + off, vrhaddq_u8(vld1q_u8(s + off), vld1q_u8(s2 + off)));
        }
    } else {
        for (u32 r = 0; r < 16u; r++, off += st) {
            ask(next, off);
            put(d + off, vld1q_u8(s + off));
        }
    }
}
template <bool Avg>
inline void chroma(u8* d, const u8* s, s32 st, u32 hx, u32 hy, u32 fast) {
    auto put = [](u8* p, uint8x8_t v) __attribute__((always_inline)) { vst1_u8(p, Avg ? vrhadd_u8(v, vld1_u8(p)) : v); };
    if (hx & hy & (fast ^ 1u)) {
        uint16x8_t l = vaddl_u8(vld1_u8(s), vld1_u8(s + 1));
        for (u32 r = 0; r < 8u; r++, d += st) {
            s += st;
            __builtin_prefetch(s + 32, 0, 3);
            const uint16x8_t l2 = vaddl_u8(vld1_u8(s), vld1_u8(s + 1));
            put(d, vrshrn_n_u16(vaddq_u16(l, l2), 2));
            l = l2;
        }
    } else if (hx | hy) {
        const u8* s2 = s + (hy ? st : 0) + (hx ? 1 : 0);
        for (u32 r = 0; r < 8u; r++, s += st, s2 += st, d += st) {
            __builtin_prefetch(s + 32, 0, 3);
            put(d, vrhadd_u8(vld1_u8(s), vld1_u8(s2)));
        }
    } else {
        for (u32 r = 0; r < 8u; r++, s += st, d += st) {
            __builtin_prefetch(s + 32, 0, 3);
            put(d, vld1_u8(s));
        }
    }
}

inline const u8* lumaSource(const Picture& p, const Mb& b, bool bwd) {
    const s32 x = bwd ? b.bx : b.fx, y = bwd ? b.by : b.fy;
    return (bwd ? p.b.y : p.a.y) + b.yOff + (x >> 1) + (y >> 1) * p.yStride;
}
template <bool Avg>
inline void predict(const Picture& p, const Mb& b, bool bwd, Ahead next) {
    const Planes& ref = bwd ? p.b : p.a;
    const s32 x = bwd ? b.bx : b.fx, y = bwd ? b.by : b.fy, cx = x / 2, cy = y / 2;  // towards zero
    const s32 cs = s32(b.cOff) + (cx >> 1) + (cy >> 1) * p.cStride;
    luma<Avg>(p.out.y + b.yOff, lumaSource(p, b, bwd), p.yStride, u32(x) & 1u, u32(y) & 1u, p.fast, next);
    chroma<Avg>(p.out.cb + b.cOff, ref.cb + cs, p.cStride, u32(cx) & 1u, u32(cy) & 1u, p.fast);
    chroma<Avg>(p.out.cr + b.cOff, ref.cr + cs, p.cStride, u32(cx) & 1u, u32(cy) & 1u, p.fast);
}

inline void reconstruct(const Job& j) {
    alignas(16) s32 blk[64] = {};
    const Picture& p = j.pic;
    const u32* c = j.coef;
    const s32 yb = p.yStride * 8;
    for (u32 i = 0; i < j.mbs; i++) {
        const Mb& b = j.mb[i];
        const Mb& nx = j.mb[i + 1u < j.mbs ? i + 1u : i];
        u8* y = p.out.y + b.yOff;
        u8* const to[6] = {y, y + 8, y + yb, y + yb + 8, p.out.cb + b.cOff, p.out.cr + b.cOff};
        const u8* const nextDst = p.out.y + nx.yOff;
        if (b.mode & kIntraMb) {
            for (u32 k = 0; k < 6u; k++) {
                block<true>(to[k], k < 4u ? p.yStride : p.cStride, c, b.n[k], blk);
                c += b.n[k];
            }
            continue;
        }
        if (b.mode & kFwd) predict<false>(p, b, false, {lumaSource(p, nx, false) + 16, nextDst});
        if (b.mode & kBwd) {
            const Ahead next{lumaSource(p, nx, true) + 16, nextDst};
            if (b.mode & kFwd) predict<true>(p, b, true, next);
            else predict<false>(p, b, true, next);
        }
        for (u32 k = 0; k < 6u; k++) {
            if (!b.n[k]) continue;
            block<false>(to[k], k < 4u ? p.yStride : p.cStride, c, b.n[k], blk);
            c += b.n[k];
        }
    }
}

// ---------------------------------------------------------------------------------------------
// Bitstream.
struct Bits {
    const u8* base;
    u32 pos;
    u32 peek25() const { return be32(base + (pos >> 3)) << (pos & 7u); }  // 25 good bits at the top
    u32 peek32() const {
        const u32 s = pos & 7u;
        const u8* p = base + (pos >> 3);
        return s ? (be32(p) << s) | (u32(p[4]) >> (8u - s)) : be32(p);
    }
    u32 take(u32 n) { const u32 v = peek25() >> (32u - n); pos += n; return v; }
};

// Coefficient tables of one quantizer: step << 8 | place, by position in the zigzag order.
struct Steps {
    u32 q = ~0u;
    u32 v[64 + 192];  // past the end: an error, seen after the write
    void set(const u8* m, u32 ctx, u32 mat, u32 scale) {
        if (scale == q) return;
        q = scale;
        const u8 *zz = hostp(rd32_m(m, ctx + 0x2Cu)), *w = hostp(mat);
        for (u32 i = 0; i < 64u; i++) v[i] = (u32(w[zz[i] & 63u]) * scale) << 8 | place(zz[i] & 63u);
        for (u32 i = 64; i < 256u; i++) v[i] = 63u;
    }
};

// The codes after the first coefficient. Returns the end of the output, null on a bad stream.
template <u32 Inter>
inline u32* codes(const u8* m, u32 ctx, Bits& bs, const Steps& st, u32 zz, u32* out) {
    auto put = [&](u32 level, s32 sign) __attribute__((always_inline)) {
        const u32 e = st.v[zz];
        s32 v = s32((2u * level + Inter) * (e >> 8)) >> 4;
        v = (v - 1) | 1;
        v = (v ^ sign) - sign;
        *out++ = u32(v) << 8 | (e & 0xFFu);
    };
    const u8* const base = bs.base;
    u32 pos = bs.pos;
    for (;;) {
        u32 w = be32(base + (pos >> 3)) << (pos & 7u);
        for (u32 two = 0; two < 2u; two++) {
            const Sym& s = g_tab.sym[w >> 22];
            if (!s.bits) [[unlikely]] goto slow;
            pos += s.bits;
            w <<= s.bits;
            if (s.flags >= 2u) {
                zz += s.d0;
                put(s.m0, s.s0);
                if (s.flags >= 4u) zz += s.d1, put(s.m1, s.s1);
                if (zz >= 64u) [[unlikely]] return nullptr;
            }
            if (s.flags & 1u) {
                bs.pos = pos;
                return out;
            }
        }
        continue;
    slow:
        bs.pos = pos;
        const Code c = oneCode(m, ctx, bs.peek32(), false);
        if (c.run < 0) return nullptr;
        pos += c.bits;
        zz += u32(c.run) + 1u;
        if (zz >= 64u) return nullptr;
        put(u32(c.level), c.neg ? -1 : 0);
    }
}

// Where the game keeps its tables (addresses in its small data area, from r13).
struct GameTabs {
    u32 incLong, incShort, type, cbp, mvLong, mvShort, dcY, dcC;
};
template <u32 Type>
inline GameTabs gameTabs(const u8* m, u32 r13) {
    auto at = [&](u32 o) { return rd32_m(m, r13 + 0xFFFF0000u + o); };
    GameTabs t{};
    t.incLong = at(Type == 1 ? 0x91CCu : Type == 2 ? 0x91C4u : 0x91BCu);
    t.incShort = at(Type == 1 ? 0x91C8u : Type == 2 ? 0x91C0u : 0x91B8u);
    t.type = at(Type == 2 ? 0x91B4u : 0x91B0u);
    t.cbp = at(0x91A4u), t.mvLong = at(0x91ACu), t.mvShort = at(0x91A8u);
    t.dcY = at(0x91A0u), t.dcC = at(0x919Cu);
    return t;
}
inline s32 ent16(const u8* m, u32 tab, u32 i) { return s32(s16(rd16_m(m, tab + i * 2u))); }

struct Motion {  // ctx+0x254 / +0x278
    u32 at, full, size, shift;
    s32 f, pred[2], mv[2];
    void load(const u8* m, u32 a) {
        at = a;
        full = rd32_m(m, a), size = rd32_m(m, a + 4u), shift = rd32_m(m, a + 8u), f = s32(rd32_m(m, a + 0xCu));
        for (u32 i = 0; i < 2u; i++) pred[i] = s32(rd32_m(m, a + 0x10u + i * 4u)), mv[i] = s32(rd32_m(m, a + 0x18u + i * 4u));
    }
    void save(u8* m) const {
        for (u32 i = 0; i < 2u; i++) wr32_m(m, at + 0x10u + i * 4u, u32(pred[i])), wr32_m(m, at + 0x18u + i * 4u, u32(mv[i]));
    }
    void zero() { pred[0] = pred[1] = mv[0] = mv[1] = 0; }
    // 0x80148AA0, for x then y (the game reads both even after an error)
    bool read(const u8* m, const GameTabs& t, Bits& bs) {
        bool ok = true;
        for (u32 i = 0; i < 2u; i++) {
            const u32 k = bs.peek25() >> 21;
            const s32 e = (k >> 7) ? ent16(m, t.mvShort, k >> 6) : ent16(m, t.mvLong, k);
            s32 d = s8(u8(e));
            if (d == 0x7F) { ok = false; continue; }
            bs.pos += (u32(e) >> 8) & 0xFFu;
            if (d == 0) {
                mv[i] = pred[i];
            } else {
                if (size) {
                    const s32 k2 = f - 1 - s32(bs.take(size));
                    d = s32(u32(d) << size);
                    d = d > 0 ? d - k2 : d + k2;
                }
                mv[i] = pred[i] = s32(u32(d + pred[i]) << shift) >> shift;
            }
            if (full) mv[i] = s32(u32(mv[i]) << 1);
        }
        return ok;
    }
};

// What the native version handles: the game's usual function set, planes and quantizers.
inline bool supported(const u8* m, u32 ctx, const u32* gqr, u32 r2, u32 type) {
    using namespace mpegmb;
    if (!quantizersOk(gqr) || ((gqr[0] >> 16) & 7u) || (gqr[7] & 0x3F07u) != 7u) return false;
    auto fn = [&](u32 o) { return rd32_m(m, ctx + o); };
    if (fn(0x234u) != 0x80146E4Cu || fn(0x23Cu) != 0x801509E4u || fn(kFast) > 1u) return false;
    if (type != 1u) {
        if (fn(0x238u) != 0x80146DA0u || fn(0x248u) != 0x80150424u) return false;
        const u32 strides = fn(kOut + 0xCu);
        if (fn(kRefA + 0xCu) != strides || (type == 3u && fn(kRefB + 0xCu) != strides)) return false;
        if (type == 2u) {  // skipped macroblocks are copied to the "next" picture: must be the output
            if (fn(0x230u) != 0x8014F744u) return false;
            for (u32 i = 0; i < 16u; i += 4u) if (fn(kRefB + i) != fn(kOut + i)) return false;
        }
        if (type == 3u) {
            if (fn(0x230u) != 0x8014F138u || fn(0x244u) != 0x80150370u || fn(0x24Cu) != 0x80150298u) return false;
            const u32 cur = fn(0x240u);
            if (cur != 0x80150370u && cur != 0x80150424u && cur != 0x80150298u && cur != 0u) return false;
        }
    }
    // The game's 32-byte clears leave nothing behind only when whole lines are covered.
    const s32 cs = s16(rd16_m(m, ctx + kOut + 0xCu)), ys = s16(rd16_m(m, ctx + kOut + 0xEu));
    if (cs <= 0 || ys <= 0 || ((cs | ys) & 31)) return false;
    if (!g_tab.ready) buildTables(m, ctx, r2);
    return g_tab.ok;
}

// 0x8014938C with every start code accepted + 0x80149578: start of the next one, 0 if none.
inline u32 nextStartCode(const u8* m, u32 at, u32 len) {
    u32 state = 0;
    const u8* p = hostp(at);
    (void)m;
    for (u32 i = 0; i < len; i++) {
        const u8 b = p[i];
        if (state < 2u) state = b ? 0u : state + 1u;
        else if (state == 2u) state = b == 1u ? 3u : b ? 0u : 2u;
        else {
            if (b <= 0xAFu || b == 0xB2u || b == 0xB3u || b == 0xB5u || b == 0xB7u || b == 0xB8u) return at + i - 3u;
            state = 0;
        }
    }
    return 0;
}

// One slice. Sink: Job* begin() -> an empty job; Job* next(Job* full) -> hands it over, gives another.
// r4-r6: guest addresses of {stream pointer, bytes left, bytes used}, moved to the next start code.
template <u32 Type, class Sink>
void parse(u8* m, u32 ctx, u32 r13, u32 r4, u32 r5, u32 r6, Sink& sink) {
    using namespace mpegmb;
    const GameTabs t = gameTabs<Type>(m, r13);
    Bits bs{hostp(rd32_m(m, ctx + 0xCu) - 8u), rd32_m(m, ctx + 8u)};
    const u32 baseAddr = rd32_m(m, ctx + 0xCu) - 8u;
    Picture pic;
    auto planes = [&](u32 o) { return Planes{hostp(rd32_m(m, ctx + o)), hostp(rd32_m(m, ctx + o + 4u)), hostp(rd32_m(m, ctx + o + 8u))}; };
    pic.a = planes(kRefA), pic.b = planes(kRefB), pic.out = planes(kOut);
    pic.cStride = s16(rd16_m(m, ctx + kOut + 0xCu)), pic.yStride = s16(rd16_m(m, ctx + kOut + 0xEu));
    pic.fast = rd32_m(m, ctx + kFast);
    Motion fwd, bwd;
    fwd.load(m, ctx + 0x254u), bwd.load(m, ctx + 0x278u);
    u32 addr = rd32_m(m, ctx + kMbAddr), type = rd32_m(m, ctx + 0x2A4u), cbp = rd32_m(m, ctx + kCbp);
    u32 scale = rd32_m(m, ctx + 0x250u);
    const s32 last = s32(rd32_m(m, ctx + 0x2A0u));
    s32 dc[3];
    for (u32 i = 0; i < 3u; i++) dc[i] = s32(rd32_m(m, ctx + 0x2ACu + i * 4u));
    auto dcReset = [&] { dc[0] = dc[1] = dc[2] = 0x400; };
    u32 curFn = rd32_m(m, ctx + 0x240u);
    u32 savedPos = bs.pos;  // what the game leaves in its bit reader: after the last macroblock header or block
    Steps stepsI, stepsP;

    Job* job = sink.begin();
    job->pic = pic, job->mbs = job->coefs = 0;
    u32* out = job->coef;
    auto room = [&] {
        if (job->mbs < kMaxMbs && u32(out - job->coef) + kMbCoefs <= kMaxCoefs) return;
        job->coefs = u32(out - job->coef);
        job = sink.next(job);
        job->pic = pic, job->mbs = job->coefs = 0;
        out = job->coef;
    };
    auto record = [&](u32 a, u8 mode) -> Mb& {
        Mb& b = job->mb[job->mbs];
        const MbOffsets o = [&] {
            const u32 pos = ctx + kMbPos + a * 2u;
            const s32 row = s8(rd8_m(m, pos)), col = s8(rd8_m(m, pos + 1u));
            return MbOffsets{u32(col * 8 + row * 8 * pic.cStride), u32(col * 16 + row * 16 * pic.yStride)};
        }();
        b.cOff = o.chroma, b.yOff = o.luma, b.mode = mode;
        b.fx = s16(fwd.mv[0]), b.fy = s16(fwd.mv[1]), b.bx = s16(bwd.mv[0]), b.by = s16(bwd.mv[1]);
        std::memset(b.n, 0, 6);
        return b;
    };
    auto modeOf = [](u32 f) { return u8(f == 0x80150298u ? kFwd | kBwd : f == 0x80150370u ? kBwd : f == 0x80150424u ? kFwd : 0); };

    for (bool first = true;; first = false) {
        if ((bs.peek25() >> 9) == 0u) break;
        const u32 prev = addr;
        bool end = false;
        for (;;) {  // address step (with the escapes), first part of the type
            s32 e;
            if constexpr (Type == 1) {
                const u32 k = bs.peek25() >> 20;
                e = (k >> 8) ? ent16(m, t.incShort, k >> 6) : ent16(m, t.incLong, k);
            } else {
                const u32 k = bs.peek25() >> 21;
                e = (k >> 7) ? ent16(m, t.incShort, k >> 6) : ent16(m, t.incLong, k);
            }
            bs.pos += u32(e) & 0xFu;
            const u32 inc = (u32(e) >> 4) & 0x3Fu;
            if (inc == 0x22u) continue;
            if (inc == 0x23u) { addr += 33u; continue; }
            if (inc == 0x24u) { end = true; break; }
            addr += inc;
            type = u32(e) >> 10;
            end = s32(addr) > last;
            break;
        }
        const u32 step = addr - prev;
        if (end || step == 0xFFFFFFFEu) break;
        if constexpr (Type != 1) {
            if (!first && step > 1u) {
                if constexpr (Type == 2) fwd.zero();  // copied from the same place; read again below
                const u8 mode = Type == 2 ? u8(kFwd) : modeOf(curFn);
                for (u32 a = prev + 1u; a != addr; a++) {
                    room();
                    record(a, mode);
                    job->mbs++;
                }
                dcReset();
            }
            if (!(type & 0x20u)) {
                const s32 e = ent16(m, t.type, bs.peek25() >> (Type == 2 ? 27 : 26));
                bs.pos += u32(e) & 0xFFu;
                type = u32(e) >> 8;
            }
        }
        if (type & 0x10u) scale = bs.take(5);
        if constexpr (Type != 1) {
            if (type & 8u) {
                const bool ok = fwd.read(m, t, bs);
                savedPos = bs.pos;
                if (!ok) break;
            } else if constexpr (Type == 2) {
                fwd.zero();
            }
            if constexpr (Type == 3) {
                if (type & 4u) {
                    const bool ok = bwd.read(m, t, bs);
                    savedPos = bs.pos;
                    if (!ok) break;
                }
            }
            cbp = 0;
            if (type & 2u) {
                const s32 e = ent16(m, t.cbp, bs.peek25() >> 23);
                bs.pos += u32(e) & 0xFFu;
                cbp = (u32(e) << 16) & 0xFFF00000u;
            }
        }
        savedPos = bs.pos;
        room();
        bool bad = false;
        if (Type == 1 || (type & 1u)) {
            Mb& b = record(addr, kIntraMb);
            stepsI.set(m, ctx, ctx + 0xBE0u, scale);
            for (u32 k = 0; k < 6u && !bad; k++) {
                const u32 pk = bs.peek25() >> 16;
                const u8 code = rd8_m(m, (k < 4u ? t.dcY : t.dcC) + (pk >> 9));
                const u32 size = code >> 4, len = code & 0xFu;
                s32& d = dc[k < 4u ? 0u : k - 3u];
                if (size) {
                    s32 v = s32((pk >> ((16u - len - size) & 31u)) & ((1u << size) - 1u));
                    if (!(v >> (size - 1u))) v -= (1 << size) - 1;
                    d += v * 8;
                }
                bs.pos += len + size;
                u32* const start = out;
                *out++ = u32(d) << 8;
                u32* const stop = codes<0>(m, ctx, bs, stepsI, 0u, out);
                if (!stop) { bad = true, out = start; break; }
                out = stop;
                b.n[k] = u8(out - start);
            }
            if constexpr (Type == 3) fwd.zero(), bwd.zero();
        } else {
            if constexpr (Type == 3) {
                const u32 f = type & 0xCu;
                if (f) curFn = f == 4u ? 0x80150370u : f == 8u ? 0x80150424u : 0x80150298u;
            }
            Mb& b = record(addr, Type == 2 ? u8(kFwd) : modeOf(curFn));
            if (cbp) {
                stepsP.set(m, ctx, ctx + 0xC20u, scale);
                u32 mask = cbp << 2;
                for (u32 k = 0; k < 6u; k++, mask <<= 1) {
                    if (s32(mask) >= 0) continue;
                    const Code c = oneCode(m, ctx, bs.peek32(), true);
                    bs.pos += c.bits;
                    u32* const start = out;
                    if (c.run < 0 || c.run > 63) { bad = true; break; }
                    const u32 e = stepsP.v[c.run];
                    s32 v = ((s32((2u * u32(c.level) + 1u) * (e >> 8)) >> 4) - 1) | 1;
                    *out++ = u32(c.neg ? -v : v) << 8 | (e & 0xFFu);
                    u32* const stop = codes<1>(m, ctx, bs, stepsP, u32(c.run), out);
                    if (!stop) { bad = true, out = start; break; }
                    out = stop;
                    b.n[k] = u8(out - start);
                }
            }
            dcReset();
        }
        job->mbs++;
        savedPos = bs.pos;
        if (bad) break;
    }
    job->coefs = u32(out - job->coef);
    sink.last(job);

    // Back to the decoder object.
    const u32 at = baseAddr + (savedPos >> 5) * 4u;
    wr32_m(m, ctx + 0x0u, rd32_m(m, at) << (savedPos & 31u));
    wr32_m(m, ctx + 0x4u, rd32_m(m, at + 4u));
    wr32_m(m, ctx + 0x8u, savedPos & 31u);
    wr32_m(m, ctx + 0xCu, at + 8u);
    wr32_m(m, ctx + 0x250u, scale);
    fwd.save(m), bwd.save(m);
    wr32_m(m, ctx + kMbAddr, addr);
    wr32_m(m, ctx + 0x2A4u, type);
    wr32_m(m, ctx + kCbp, cbp);
    if constexpr (Type == 3) wr32_m(m, ctx + 0x240u, curFn);
    for (u32 i = 0; i < 3u; i++) wr32_m(m, ctx + 0x2ACu + i * 4u, u32(dc[i]));

    u32 ptr = baseAddr + ((bs.pos + 7u) >> 3);
    const u32 from = rd32_m(m, r4);
    u32 used = rd32_m(m, r6) + (ptr - from), left = rd32_m(m, r5) - (ptr - from);
    const u32 code = nextStartCode(m, ptr, s32(left) > 0 ? left : 0u);
    const u32 skip = code ? code - ptr : left;
    wr32_m(m, r4, ptr + skip);
    wr32_m(m, r5, left - skip);
    wr32_m(m, r6, used + skip);
}

}  // namespace rt::mpegslice
