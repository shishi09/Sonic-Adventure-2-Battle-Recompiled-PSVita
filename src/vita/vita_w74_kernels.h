// Wave 74 — native Ginja model draw (main.dol 0x80121BDC and everything below it).
//
// Ginja is the game's second model format (GameCube display lists + a short list of state parameters
// per mesh): rings, boxes, most stage objects. Same method as Wave 73 (vita_w73_kernels.h): one
// function instead of ≈25 small calls per mesh, same FIFO bytes and guest memory writes as the game's
// code, in the same order, dead stack slots aside.
//   80121BDC model draw, 80121A48 sphere clip, 801228C4 parameter cache reset, 80122640 vertex arrays,
//   80122790 mesh loop, 801225AC / 80121CE8 parameter list, 8012232C 80121D24 80121E78 80121DB0
//   801222E8 8012213C 80122268 801222A8 801223A8 801223E8 801224E0 parameter setters.
// Rare cases run the game's own function for the whole model (Ops::original): the lighting / TEV
// callbacks (flag 0x80000) and a matrix without inverse.
//
// Matrix products: same operations in the same order as our PSMTXInverse / PSMTXConcat hooks, so the
// result is bit-identical to the path this replaces (the game's own inverse uses an estimate).
//
// Included inside namespace rt, after vita_w73_kernels.h and <arm_neon.h>. Ops adds to the Wave 73 ones:
//   clip(model + 0xC), original(c), displayList(c, addr, size), setArray(c), vtxAttrFmt(c),
//   texGen(c), setTexture(c).
#pragma once

namespace w74 {

using w73::Burst;

constexpr s32 kBlendParam = -0x711C;  // 8EE4: last blend parameter
constexpr s32 kHasAlpha = -0x7118;    // 8EE8 (s8): the model's vertex colours hold alpha
constexpr s32 kPassMask = -0x7114;    // 8EEC: bit 0 opaque meshes, bit 1 translucent meshes

constexpr u32 kState = 0x80358148u;     // Ginja state: +8 last parameter values, +0x34 dirty words, +0x60 colours
constexpr u32 kAttrIds = 0x801D5374u;   // GXAttr per Ginja attribute
constexpr u32 kCoordIds = 0x801D53ACu;  // GXTexCoordID
constexpr u32 kMapIds = 0x801D53D0u;    // GXTexMapID
constexpr u32 kCompCnt = 0x801D53F4u;   // GXCompCnt
constexpr u32 kCompType = 0x801D5418u;  // GXCompType
constexpr u32 kTexMtxIds = 0x801D5444u; // GXTexMtx
constexpr u32 kTexObj = 0x80357F90u;    // the one GXTexObj of sa2bSetTexture
constexpr u32 kParams = 11u;            // parameter types 0..10

inline float32x4_t loadRow(const u8* p) { return vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(p))); }
inline void storeRow(u8* p, float32x4_t v) { vst1q_u8(p, vrev32q_u8(vreinterpretq_u8_f32(v))); }
inline float32x4_t yzx(float32x4_t a) {  // (y, z, x, y)
    return vcombine_f32(vext_f32(vget_low_f32(a), vget_high_f32(a), 1), vget_low_f32(a));
}
inline float32x4_t cross(float32x4_t a, float32x4_t b) {
    return yzx(vsubq_f32(vmulq_f32(a, yzx(b)), vmulq_f32(yzx(a), b)));
}

// Position matrix 0, normal matrix 0 (inverse transpose) and texture matrix 0x2A (normal -> sphere map:
// x' = 0.5 - 0.5 nx, y' = 0.5 - 0.5 ny). False, with nothing sent, when the matrix has no usable inverse.
inline bool loadMatrices(const u8* mtx) {
    const float32x4_t r0 = loadRow(mtx), r1 = loadRow(mtx + 16), r2 = loadRow(mtx + 32);
    const float32x4_t c0 = cross(r1, r2), c1 = cross(r2, r0), c2 = cross(r0, r1);
    const float det = vgetq_lane_f32(r0, 0) * vgetq_lane_f32(c0, 0) + vgetq_lane_f32(r1, 0) * vgetq_lane_f32(c1, 0) +
                      vgetq_lane_f32(r2, 0) * vgetq_lane_f32(c2, 0);
    if (!(__builtin_fabsf(det) > 1e-30f)) [[unlikely]] return false;
    const float inv = 1.f / det;
    const float32x4_t n0 = vmulq_n_f32(c0, inv), n1 = vmulq_n_f32(c1, inv), n2 = vmulq_n_f32(c2, inv);
    const float32x4_t zero = vdupq_n_f32(0.f);
    Burst f(53 + 41 + 53);
    u8* p = f.p;
    p[0] = 0x10u;
    storeBe32(p + 1, 0x000B0000u);
    std::memcpy(p + 5, mtx, 48);
    p += 53;
    p[0] = 0x10u;
    storeBe32(p + 1, 0x00080400u);
    storeRow(p + 5, n0);
    storeRow(p + 17, n1);   // rows of 3: each store's 4th word is overwritten by the next one
    storeRow(p + 29, n2);
    p += 41;
    p[0] = 0x10u;
    storeBe32(p + 1, 0x000B00A8u);
    storeRow(p + 5, vsetq_lane_f32(0.5f, vaddq_f32(vmulq_n_f32(n0, -0.5f), zero), 3));
    storeRow(p + 21, vsetq_lane_f32(0.5f, vaddq_f32(vmulq_n_f32(n1, -0.5f), zero), 3));
    storeRow(p + 37, vsetq_lane_f32(1.f, zero, 3));
    f.p = p + 53;
    f.done();
    return true;
}

// 80122640: vertex arrays; finds out once per model whether the vertex colours hold alpha.
template <class Ops>
inline void vertexArrays(Ctx& c, u8* sd, u32 list) {
    sd[kHasAlpha] = 0u;
    for (u8* a = hostp(list); a[0] != 0xFFu; a += 16) {
        c.poll();
        const u32 ptr = loadBe32(a + 8);
        const u32 attr = loadBe32(hostp(kAttrIds) + a[0] * 4u);
        if (attr - 9u <= 11u) [[likely]] {  // position .. tex 7
            Burst f(12);
            f.p[0] = 0x08u;
            f.p[1] = u8(0xA0u | (attr - 9u));
            storeBe32(f.p + 2, ptr & 0x3FFFFFFFu);
            f.p[6] = 0x08u;
            f.p[7] = u8(0xB0u | (attr - 9u));
            storeBe32(f.p + 8, a[1]);
            f.p += 12;
            f.done();
        } else {
            c.r[3] = attr;
            c.r[4] = ptr;
            c.r[5] = a[1];
            Ops::setArray(c);
        }
        if (a[0] != 3u) continue;
        u32 flags = loadBe32(a + 4);
        if (flags & 0x100u) {
            if (flags & 0x200u) sd[kHasAlpha] = 1u;
            continue;
        }
        const u8* col = hostp(ptr);
        for (u32 n = (loadBe16(a + 2) >> 2) & 0xFFu; n != 0u; n--, col += 4) {
            if (col[3] != 0xFFu) {
                flags |= 0x200u;
                sd[kHasAlpha] = 1u;
                break;
            }
        }
        storeBe32(a + 4, flags | 0x100u);
    }
}

// The parameter cache of the game, kept in registers / host memory while a model is drawn.
struct ParamCache {
    u32 val[kParams];
    u32 dirty;  // bit per type
};

// 8012232C -> GXSetVtxAttrFmt(GX_VTXFMT0, ...)
template <class Ops>
inline void attrFormat(Ctx& c, u8* gx, u32 v) {
    const u32 attr = loadBe32(hostp(kAttrIds) + ((v >> 16) & 0xFFu) * 4u);
    const u32 cnt2 = loadBe32(hostp(kCompCnt) + ((v >> 12) & 0xFu) * 4u), cnt = cnt2 & 1u;
    const u32 type = loadBe32(hostp(kCompType) + ((v >> 8) & 0xFu) * 4u) & 7u;
    const u32 frac = v & 0x1Fu;
    const u32 old = loadBe32(gx + 0x1Cu);
    u32 va;
    if (attr == 9u) va = (old & ~0x1FFu) | cnt | (type << 1) | (frac << 4);
    else if (attr == 11u) va = (old & ~0x1E000u) | (cnt << 13) | (type << 14);
    else if (attr == 13u) va = (old & ~0x3FE00000u) | (cnt << 21) | (type << 22) | (frac << 25);
    else if (attr == 10u && cnt2 != 2u) va = (old & ~0x80001E00u) | (type << 10) | (cnt << 9);
    else {
        c.r[3] = 0u;
        c.r[4] = attr;
        c.r[5] = cnt2;
        c.r[6] = type;
        c.r[7] = v & 0xFFu;
        Ops::vtxAttrFmt(c);
        return;
    }
    storeBe32(gx + 0x1Cu, va);
    storeBe32(gx + 0x4F0u, loadBe32(gx + 0x4F0u) | 0x10u);
    gx[0x4EEu] |= 1u;
}

// 80121D24 -> GXClearVtxDesc + GXSetVtxDesc(position, normal, colour 0, tex 0)
inline void vertexDesc(u8* gx, u32 v) {
    const u32 nrm = (v >> 4) & 3u;
    storeBe32(gx + 0x14u, (((v >> 2) & 3u) << 9) | (nrm << 11) | (((v >> 6) & 3u) << 13));
    storeBe32(gx + 0x18u, (v >> 10) & 3u);
    gx[0x41Cu] = nrm != 0u ? 1u : 0u;
    gx[0x41Du] = 0u;
    if (nrm != 0u) storeBe32(gx + 0x418u, nrm);
    storeBe32(gx + 0x4F0u, loadBe32(gx + 0x4F0u) | 8u);
}

// 80121E78 without callbacks: lighting channels, texture generator and TEV stage counts. `changed`
// tells which of them differ from the last value. (The hardware has 2 channels: v & 3 is 0..2.)
inline void lighting(u8* sd, u8* gx, ParamCache& pc, u32 v, u32 changed) {
    u32 gen = loadBe32(gx + 0x204u);
    u32 dirty = loadBe32(gx + 0x4F0u);
    Burst f(9 + 3 * 18 + 9);
    if (changed & 0x1903u) {
        const u32 n = v & 3u;
        gen = (gen & 0xFFFFFF8Fu) | (n << 4);
        dirty |= 4u;
        f.xf(0x1009u, n);
        if (n != 0u) {
            const u32 amb = (v >> 12) & 1u, mat = (v >> 11) & 1u, mask = loadBe32(sd + w73::kLightMask);
            const u32 diff = loadBe32(sd + w73::kDiffFn), attn = loadBe32(sd + w73::kAttnFn);
            const u32 lit = w73::chanReg((v & 0x100u) ? 0u : 1u, amb, mat, mask, diff, attn);
            const u32 unlit = w73::chanReg(0u, amb, mat, mask, diff, attn);
            for (u32 i = 0u; i < n; i++) {
                f.xf(0x100Eu + i, lit);
                f.xf(0x1010u + i, unlit);
            }
            storeBe16(gx + 2u, 1u);
        }
    }
    if (changed & 0xF0u) {
        const u32 n = (v >> 4) & 0xFu;
        gen = (gen & 0xFFFFFFF0u) | n;
        dirty |= 4u;
        f.xf(0x103Fu, n);
        pc.dirty |= 1u << 10;
    }
    if (changed & 0xF0000u) {
        gen = (gen & 0xFFFFC3FFu) | ((((v >> 16) & 0xFu) - 1u) << 10);
        dirty |= 4u;
        pc.dirty |= 1u << 9;
    }
    f.done();
    storeBe32(gx + 0x204u, gen);
    storeBe32(gx + 0x4F0u, dirty);
}

// 801222E8 -> GXSetBlendMode
inline void blend(u8* sd, u8* gx, u32 v) {
    storeBe32(sd + kBlendParam, v);
    const u32 type = (v >> 14) & 3u;
    const u32 reg = (loadBe32(gx + 0x1D0u) & 0x00FF001Cu) | 0x41000000u | ((v & 0xFu) << 12) |
                    (type == 3u ? 0x800u : 0u) | (((v >> 11) & 7u) << 8) | (((v >> 8) & 7u) << 5) |
                    (type == 2u ? 2u : 0u) | (type & 1u);
    storeBe32(gx + 0x1D0u, reg);
    Burst f(5);
    f.bp(reg);
    f.done();
    storeBe16(gx + 2u, 0u);
}

// 801223E8 without callback -> GXSetTevOp(MODULATE, or PASSCLR without texture) + GXSetTevOrder
inline void tevStage(u8* gx, u32 v) {
    const u32 stage = (v >> 12) & 0xFu;
    const u32 coord = loadBe32(hostp(kCoordIds) + ((v >> 8) & 0xFu) * 4u);
    const u32 map = loadBe32(hostp(kMapIds) + ((v >> 4) & 0xFu) * 4u);
    const u32 chan = v & 0xFu;
    const bool tex = map != 0xFFu;
    const u32 rasC = stage == 0u ? 10u : 0u, rasA = stage == 0u ? 5u : 0u;  // rasterised colour, or the previous stage
    u8* const cp = gx + 0x130u + stage * 4u;
    u8* const ap = gx + 0x170u + stage * 4u;
    const u32 col = (loadBe32(cp) & 0xFFFF0000u) | (tex ? 0xF80Fu | (rasC << 4) : 0xFFF0u | rasC);
    const u32 alp = (loadBe32(ap) & 0xFFFF000Fu) | (tex ? 0xF070u | (rasA << 7) : 0xFF80u | (rasA << 4));
    const u32 col2 = (col & 0xFF00FFFFu) | 0x80000u, alp2 = (alp & 0xFF00FFFFu) | 0x80000u;
    Burst f(25);
    f.bp(col);
    f.bp(alp);
    f.bp(col2);
    f.bp(alp2);
    storeBe32(cp, col2);
    storeBe32(ap, alp2);
    storeBe32(gx + 0x49Cu + stage * 4u, map);
    const u32 tmap = map < 8u ? map : 0u, tc = coord < 8u ? coord : 0u;
    const u32 half = tmap | (tc << 3) | ((tex ? 1u : 0u) << 6) | (loadBe32(hostp(w73::kTevColorIds) + chan * 4u) << 7);
    u8* const op = gx + 0x100u + (stage >> 1) * 4u;
    const u32 sh = (stage & 1u) * 12u;
    const u32 ord = (loadBe32(op) & ~(0x3FFu << sh)) | (half << sh);
    storeBe32(op, ord);
    f.bp(ord);
    f.done();
    storeBe16(gx + 2u, 0u);
    storeBe32(gx + 0x4F0u, loadBe32(gx + 0x4F0u) | 1u);
}

// 801224E0 without callback -> GXSetTexCoordGen2(coord, func, source, matrix, GX_FALSE, GX_PTIDENTITY)
template <class Ops>
inline void texCoordGen(Ctx& c, u8* gx, u32 v) {
    const u32 dst = loadBe32(hostp(kCoordIds) + ((v >> 16) & 0xFu) * 4u);
    const u32 func = (v >> 12) & 0xFu;
    const u32 src = (v >> 4) & 0xFFu;
    const u32 mtx = loadBe32(hostp(kTexMtxIds) + (v & 0xFu) * 4u);
    if (dst != 0u || func > 1u || src > 11u) [[unlikely]] {
        c.r[3] = dst;
        c.r[4] = func;
        c.r[5] = src;
        c.r[6] = mtx;
        c.r[7] = 0u;
        c.r[8] = 0x7Du;
        Ops::texGen(c);
        return;
    }
    static constexpr u8 kRow[4] = {0u, 1u, 3u, 4u};  // position, normal, binormal, tangent (3 inputs)
    const u32 reg = (src < 4u ? (4u | (u32(kRow[src]) << 7)) : ((src + 1u) << 7)) | (func == 0u ? 2u : 0u);
    const u32 idx = (loadBe32(gx + 0x80u) & 0xFFFFF03Fu) | (mtx << 6);
    storeBe32(gx + 0x80u, idx);
    Burst f(33);
    f.xf(0x1040u, reg);
    f.xf(0x1050u, 0x3Du);
    f.p[0] = 0x08u;
    f.p[1] = 0x30u;
    storeBe32(f.p + 2, idx);
    f.p += 6;
    f.xf(0x1018u, idx);
    f.done();
    storeBe16(gx + 2u, 1u);
}

// 801223A8 -> 8011C03C sa2bSetTexture
template <class Ops>
inline void texture(Ctx& c, u8* sd, u32 v) {
    u8* const m = g_mem;
    const u32 list = rd32_m(m, rd32_m(m, loadBe32(sd + w73::kTexCtx) + 0x20u));
    const u32 ent = rd32_m(m, list + (v & 0x1FFFu) * 0xCu + 8u);
    const u32 hdr = rd32_m(m, ent + 0xCu) + 4u;
    const u8* const hp = hostp(hdr);
    const u32 wrapS = (v >> 18) & 3u, wrapT = (v >> 16) & 3u, map = (v >> 13) & 3u;
    if (loadBe32(hp + 0x18u) & 0x8000u) [[unlikely]] {  // paletted
        c.r[3] = v & 0x1FFFu;
        c.r[4] = wrapS;
        c.r[5] = wrapT;
        c.r[6] = map;
        Ops::setTexture(c);
        return;
    }
    storeBe32(sd + w73::kTexHdr, hdr);
    w73::loadTexObj<Ops>(c, sd, hp, wrapS, wrapT, map, kTexObj);
}

// 801225AC: sends the parameters of a mesh that differ from the cached ones.
template <class Ops>
inline void applyParams(Ctx& c, u8* sd, u8* gx, ParamCache& pc, const u8* mesh) {
    const s32 count = s32(loadBe32(mesh + 4));
    if (count <= 0) return;
    const u8* p = hostp(loadBe32(mesh));
    const u8* const end = p + count * 8;
    c.poll();
    for (; p != end; p += 8) {
        const u32 type = p[0];
        if (type >= kParams) [[unlikely]] continue;
        const u32 v = loadBe32(p + 4);
        u32 changed = v ^ pc.val[type];
        if (pc.dirty & (1u << type)) changed = 0xFFFFFFFFu;
        if (changed == 0u) continue;
        pc.val[type] = v;
        pc.dirty &= ~(1u << type);
        switch (type) {
        case 0u: attrFormat<Ops>(c, gx, v); break;
        case 1u: vertexDesc(gx, v); break;
        case 2u: lighting(sd, gx, pc, v, changed); break;
        case 4u: blend(sd, gx, v); break;
        case 5u:
            storeBe32(hostp(kState + 0x60u), v);
            w73::emitMaterialColor(sd, v >> 24, (v >> 16) & 0xFFu, (v >> 8) & 0xFFu, v & 0xFFu);
            break;
        case 6u: storeBe32(hostp(kState + 0x64u), v); break;
        case 7u: storeBe32(hostp(kState + 0x68u), v); break;
        case 8u: texture<Ops>(c, sd, v); break;
        case 9u: tevStage(gx, v); break;
        case 10u: texCoordGen<Ops>(c, gx, v); break;
        default: break;
        }
    }
}

// 80121BDC
template <class Ops>
void drawObject(Ctx& c) {
    u8* const m = g_mem;
    const u32 model = c.r[3];
    u8* const sd = hostp(c.r[13]);
    u32 ctrl = loadBe32(sd + w73::kCtrl);
    if (ctrl & 0x80000u) [[unlikely]] {
        Ops::original(c);
        return;
    }
    const u8* const mp = hostp(model);
    if ((ctrl & 0x100u) != 0u && loadF32(mp + 0x20) > 0.f && Ops::clip(model + 0xCu)) {
        c.r[3] = 1u;
        return;
    }
    if (!loadMatrices(hostp(loadBe32(sd + w73::kMtxPtr)))) [[unlikely]] {
        Ops::original(c);
        return;
    }
    // Guest frame: callbacks and the profiler's stack walk need it.
    const u32 sp0 = c.r[1];
    const u32 lr0 = c.lr;
    wr32_m(m, sp0 + 4u, lr0);
    c.r[1] = sp0 - 0xD8u;
    wr32_m(m, c.r[1], sp0);
    c.lr = 0x80121CC0u;
    Ops::prof(0x80122790u);

    ctrl &= 0xFFEFFFFFu;
    storeBe32(sd + w73::kCtrl, ctrl);
    u8* const st = hostp(kState);
    storeBe32(st + 0x6C, ctrl);
    ParamCache pc;
    for (u32 i = 0u; i < kParams; i++) pc.val[i] = 0u;
    pc.dirty = (1u << kParams) - 1u;

    const u32 arrays = loadBe32(mp);
    if (arrays != 0u) vertexArrays<Ops>(c, sd, arrays);

    u8* const gx = hostp(loadBe32(sd + w73::kGx));
    for (u32 pass = 0u; pass < 2u; pass++) {
        if ((loadBe32(sd + kPassMask) & (1u << pass)) == 0u) continue;
        const u8* mesh = hostp(loadBe32(mp + 8u + pass * 4u));
        for (u32 n = loadBe16(mp + 0x10u + pass * 2u); n != 0u; n--, mesh += 16) {
            __builtin_prefetch(mesh + 32);
            applyParams<Ops>(c, sd, gx, pc, mesh);
            u32 z = 0u;
            if (pass != 0u) {
                const u32 bl = loadBe32(sd + kBlendParam);
                z = 2u;
                if ((bl & 0x3800u) != 0x800u && (bl & 0x700u) != 0x100u) {
                    const u32 hdr = loadBe32(sd + w73::kTexHdr);
                    if (hdr != 0u && loadBe32(hostp(hdr)) == 0xEu && sd[kHasAlpha] == 0u) z = 1u;
                }
            }
            Burst f(15);
            if (w73::zState(sd, gx, f, z)) storeBe16(gx + 2u, 0u);
            f.done();
            Ops::displayList(c, loadBe32(mesh + 8), loadBe32(mesh + 12));
        }
    }
    for (u32 i = 0u; i < kParams; i++) {
        storeBe32(st + 8u + i * 4u, pc.val[i]);
        storeBe32(st + 0x34u + i * 4u, (pc.dirty & (1u << i)) ? 0xFFFFFFFFu : 0u);
    }
    c.r[3] = 0u;
    c.r[1] = sp0;
    c.lr = lr0;
}

}  // namespace w74
