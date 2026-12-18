// Wave 73 — native Chunk model draw (main.dol 0x8011D4EC and everything below it).
//
// Every Chunk model (characters, most objects) went through translated code that called about twenty
// small graphics-state functions per strip set: 11.3 % of Core 1 under the polygon list walker
// 8011CCF8 in the heavy Dry Lagoon views, of which only ≈3 % is the strip emitters. This is the same
// work in one function, with the state bytes written in a few bursts:
//   8011D2F4 environment setup, 8011D414 model draw, 8011D1D4 vertex list, 8011CCF8 polygon list,
//   8011C754/C76C/C85C/C628/C960/C9AC/CAAC/CC08/D1AC state helpers, 801229EC/80122A44/80122AB4 Z modes,
//   and the GX calls under them (TexObj, ChanCtrl, NumChans, TevOp, TevOrder, TexCoordGen2, blend, Z).
// The FIFO bytes and the guest memory writes are the same as the original's, in the same order (dead
// stack slots aside). Rare cases still call the game's function: two-texture strips (8011C9F8,
// 80120158), the lighting callback (r13-0x7140), weighted and colour+normal vertex lists.
//
// Included inside namespace rt, after the FIFO and big-endian helpers (hostp, g_gxFastCur/End,
// gxReserveFast, gxWriteRawBytes, loadBe16/32, storeBe16/32, loadF32). Ops supplies the host side:
//   strips<Mode>(c, strip, vtx, packed, uv1024), stripsMulti(c), guest(c, addr),
//   skin(type, dst, count, src, g), skinWeighted(c), skinVnD8(c), prof(tag), prefetchStrip(...).
#pragma once

namespace w73 {

// r13-relative words used by the Chunk code.
constexpr s32 kGx = -0x7C80;         // GXData pointer
constexpr s32 kAttnFn = -0x7BA8;     // 8458
constexpr s32 kDiffFn = -0x7BA4;     // 845C
constexpr s32 kTexCtx = -0x7228;     // 8DD8: current texture list
constexpr s32 kMtxBase = -0x7200;    // 8E00
constexpr s32 kMtxPtr = -0x71FC;     // 8E04
constexpr s32 kBlend = -0x71E4;      // 8E1C
constexpr s32 kFlagOr = -0x71E0;     // 8E20
constexpr s32 kFlagAnd = -0x71DC;    // 8E24
constexpr s32 kCtrl = -0x71D8;       // 8E28
constexpr s32 kLightMask = -0x71D0;  // 8E30
constexpr s32 kCacheDepth = -0x71CC; // 8E34
constexpr s32 kLastFlags = -0x7180;  // 8E80
constexpr s32 kForced = -0x717C;     // 8E84
constexpr s32 kVtxKind = -0x7178;    // 8E88: bit 0 no lighting, bit 1 vertex colours
constexpr s32 kTexHdr = -0x7174;     // 8E8C
constexpr s32 kAlphaOvr = -0x7170;   // 8E90 (s8)
constexpr s32 kZState = -0x716C;     // 8E94
constexpr s32 kVtxBuf = -0x7164;     // 8E9C
constexpr s32 kLightCb = -0x7140;    // 8EC0
constexpr s32 kZLock = -0x7117;      // 8EE9 (s8)

constexpr u32 kPlistCache = 0x80357A58u;  // polygon lists kept by type 4, drawn by type 5
constexpr u32 kTexObjs = 0x80357FB0u;     // GXTexObj per texture map, 0x20 bytes each
constexpr u32 kMatColor = 0x803578B0u;    // constant material colour (floats a, r, g, b)
constexpr u32 kEnvMtx = 0x80357880u;      // position / normal matrix of the Chunk draws
constexpr u32 kTexRegionCb = 0x800FF010u; // default GX texture region callback
constexpr u32 kTevColorIds = 0x801D2AC0u; // GXSetTevOrder colour channel table

// One burst of FIFO bytes. Writes in place when the fast buffer is there, else through a copy
// (display list being recorded).
struct Burst {
    u8* p;
    u8* base;
    u8 tmp[256];
    explicit Burst(size_t room) {
        p = g_gxFastCur;
        base = nullptr;
        if (!p || p + room > g_gxFastEnd) [[unlikely]] {
            p = gxReserveFast(room);
            if (!p) p = base = tmp;
        }
    }
    void bp(u32 v) {
        p[0] = 0x61u;
        storeBe32(p + 1, v);
        p += 5;
    }
    void xf(u32 addr, u32 v) {
        p[0] = 0x10u;
        storeBe32(p + 1, addr);
        storeBe32(p + 5, v);
        p += 9;
    }
    void bytes(const u8* s, size_t n) {
        std::memcpy(p, s, n);
        p += n;
    }
    void done() {
        if (base) [[unlikely]] gxWriteRawBytes(base, size_t(p - base));
        else g_gxFastCur = p;
    }
};

// XF 0x100E..0x1011 value of GXSetChanCtrl (0x80102F44).
inline u32 chanReg(u32 enable, u32 ambSrc, u32 matSrc, u32 mask, u32 diffFn, u32 attnFn) {
    const u32 diff = attnFn == 0u ? 0u : diffFn;
    u32 reg = ((enable << 1) & 0x1FEu) | matSrc;
    reg = (reg & 0xFFFFFFBFu) | ((ambSrc << 6) & 0xFFFFFFC0u);
    reg = (reg & 0xFFFF87C3u) | ((mask & 0xFu) << 2) | ((mask & 0xF0u) << 7);
    reg = (reg & 0xFFFFFE7Fu) | ((diff << 7) & 0xFFFFFF80u);
    reg = (reg & 0xFFFFFDFFu) | (attnFn != 2u ? (1u << 9) : 0u);
    return (reg & 0xFFFFFBFFu) | (attnFn != 0u ? (1u << 10) : 0u);
}

// Texture header -> GXInitTexObj (0x8010334C) + GXLoadTexObj (0x8010394C). Also used by Wave 74.
template <class Ops>
inline void loadTexObj(Ctx& c, u8* sd, const u8* hp, u32 wrapS, u32 wrapT, u32 map, u32 objAddr) {
    const u32 format = loadBe32(hp + 0x0u);
    const u32 w16 = loadBe32(hp + 0xCu) & 0xFFFFu;
    const u32 h16 = loadBe32(hp + 0x10u) & 0xFFFFu;
    const bool mip = (loadBe32(hp + 0x18u) & 0x80000000u) != 0u;
    const u32 image = loadBe32(hp + 0x1Cu);

    u32 w0 = wrapS | (wrapT << 2) | 0x10u;
    u32 w1 = 0u;
    if (mip) {
        w0 |= (format - 8u) > 2u ? 0xC0u : 0xA0u;
        const u32 maxDim = w16 > h16 ? w16 : h16;
        const u32 maxLod = maxDim != 0u ? ((31u - u32(__builtin_clz(maxDim))) << 4) : 0xFFu;
        w1 = (maxLod & 0xFFu) << 8;
    } else {
        w0 |= 0x80u;
    }
    u32 w2 = w16 - 1u;
    w2 = (w2 & 0xFFF003FFu) | (((h16 - 1u) << 10) & 0xFFFFFC00u);
    w2 = (w2 & 0xFF0FFFFFu) | ((format << 20) & 0xF00000u);
    const u32 w3 = (image >> 5) & 0x01FFFFFFu;
    static constexpr struct { u8 loadFmt, shW, shH; } kFmt[16] = {
        {1, 3, 3}, {2, 3, 2}, {2, 3, 2}, {2, 2, 2}, {2, 2, 2}, {2, 2, 2}, {3, 2, 2}, {2, 2, 2},
        {1, 3, 3}, {2, 3, 2}, {2, 2, 2}, {2, 2, 2}, {2, 2, 2}, {2, 2, 2}, {0, 3, 3}, {2, 2, 2},
    };
    const auto fi = kFmt[format & 0xFu];
    const s32 tilesW = s32(w16 + ((1u << fi.shW) - 1u)) >> fi.shW;
    const s32 tilesH = s32(h16 + ((1u << fi.shH) - 1u)) >> fi.shH;

    u8* const op = hostp(objAddr);
    storeBe32(op + 0x0u, w0);
    storeBe32(op + 0x4u, w1);
    storeBe32(op + 0x8u, w2);
    storeBe32(op + 0xCu, w3);
    storeBe32(op + 0x10u, 0u);
    storeBe32(op + 0x14u, format);
    storeBe32(op + 0x18u, 0u);
    storeBe16(op + 0x1Cu, u16((tilesW * tilesH) & 0x7FFFu));
    op[0x1Eu] = fi.loadFmt;
    op[0x1Fu] = mip ? 3u : 2u;

    // Texture region: the default callback hands out 8 (or 4 for paletted formats) in turn.
    u8* const gx = hostp(loadBe32(sd + kGx));
    u8* rp;
    if (loadBe32(gx + 0x410u) == kTexRegionCb) [[likely]] {
        if (format - 8u > 2u) {
            const u32 n = loadBe32(gx + 0x2C8u);
            storeBe32(gx + 0x2C8u, n + 1u);
            rp = gx + 0x208u + ((n & 7u) << 4);
        } else {
            const u32 n = loadBe32(gx + 0x2CCu);
            storeBe32(gx + 0x2CCu, n + 1u);
            rp = gx + 0x288u + ((n & 3u) << 4);
        }
    } else {
        c.r[3] = objAddr;
        c.r[4] = map;
        Ops::guest(c, loadBe32(gx + 0x410u));
        rp = hostp(c.r[3]);
    }
    const u8* const ids = sd - 0x7C68;  // 8398: BP register numbers per texture map
    op[0] = ids[map];
    op[4] = ids[8u + map];
    op[8] = ids[16u + map];
    rp[0] = ids[24u + map];
    rp[4] = ids[32u + map];
    op[12] = ids[40u + map];
    Burst f(30);
    f.bp(loadBe32(op + 0));
    f.bp(loadBe32(op + 4));
    f.bp(loadBe32(op + 8));
    f.bp(loadBe32(rp + 0));
    f.bp(loadBe32(rp + 4));
    f.bp(loadBe32(op + 12));
    f.done();
    std::memcpy(gx + 0x45Cu + map * 4u, op + 8, 4);
    std::memcpy(gx + 0x47Cu + map * 4u, op + 0, 4);
    gx[0x4F3u] |= 1u;
    storeBe16(gx + 2u, 0u);
}

// 8011C76C / 8011C85C: texture `texId` of the current list, wrap modes from the chunk head.
template <class Ops>
inline void loadTexture(Ctx& c, u8* sd, u32 head, u32 texId, u32 map) {
    u8* const m = g_mem;
    const u32 list = rd32_m(m, rd32_m(m, loadBe32(sd + kTexCtx) + 0x20u));
    const u32 ent = rd32_m(m, list + (texId & 0x1FFFu) * 0xCu + 8u);
    const u32 hdr = rd32_m(m, ent + 0xCu) + 4u;
    storeBe32(sd + kTexHdr, hdr);
    const u32 wrapS = (head & 0x2000u) ? 0u : (head & 0x8000u) ? 2u : 1u;
    const u32 wrapT = (head & 0x1000u) ? 0u : (head & 0x4000u) ? 2u : 1u;
    loadTexObj<Ops>(c, sd, hostp(hdr), wrapS, wrapT, map, kTexObjs + (map << 5));
}

// 8011C628: material colour -> GXSetChanMatColor(GX_COLOR0A0), constant (0x10) or offset (0x20) colour applied.
inline void emitMaterialColor(u8* sd, u32 r, u32 g, u32 b, u32 a) {
    const u32 ctrl = loadBe32(sd + kCtrl);
    if (ctrl & 0x30u) [[unlikely]] {
        auto toU8 = [](float x) -> u32 {
            const int iv = int(x * 256.f);
            return u32(iv < 0 ? 0 : (iv > 255 ? 255 : iv));
        };
        const u8* const mp = hostp(kMatColor);
        if (ctrl & 0x10u) {
            a = toU8(loadF32(mp + 0));
            r = toU8(loadF32(mp + 4));
            g = toU8(loadF32(mp + 8));
            b = toU8(loadF32(mp + 12));
        } else {
            constexpr float kInv256 = 1.f / 256.f;
            a = toU8(float(a) * kInv256 + loadF32(mp + 0));
            r = toU8(float(r) * kInv256 + loadF32(mp + 4));
            g = toU8(float(g) * kInv256 + loadF32(mp + 8));
            b = toU8(float(b) * kInv256 + loadF32(mp + 12));
        }
    }
    const u32 rgba = (r << 24) | (g << 16) | (b << 8) | a;
    u8* const gx = hostp(loadBe32(sd + kGx));
    Burst f(9);
    f.xf(0x100Cu, rgba);
    f.done();
    storeBe16(gx + 2u, 1u);
    storeBe32(gx + 0xB0u, rgba);
}
inline void materialColor(u8* sd, u32 head, const u8* dp) {
    if ((((head & 0xFFu) - 0x10u) & 1u) == 0u) return;
    emitMaterialColor(sd, dp[3], dp[0], dp[1], dp[2]);
}

// 8011CAAC: lighting channels of a strip set (flags bit 0 ignore light, bit 1 ignore specular).
template <class Ops>
inline void lightChannels(Ctx& c, u8* sd, u32 flags) {
    if (loadBe32(sd + kCtrl) & 0x80000u) [[unlikely]] {
        const u32 cb = loadBe32(sd + kLightCb);
        if (cb != 0u) {
            c.r[3] = 0u;
            Ops::guest(c, cb);
            return;
        }
    }
    u8* const gx = hostp(loadBe32(sd + kGx));
    const u32 kind = loadBe32(sd + kVtxKind);
    const u32 lit = (kind & 1u) ? 0u : ((flags & 1u) ? 0u : 1u);
    const u32 matSrc = (kind >> 1) & 1u;
    const u32 mask = loadBe32(sd + kLightMask);
    const u32 diff = loadBe32(sd + kDiffFn), attn = loadBe32(sd + kAttnFn);
    Burst f(45);
    f.xf(0x100Eu, chanReg(lit, 0u, matSrc, mask, diff, attn));
    f.xf(0x1010u, chanReg(0u, 0u, matSrc, mask, diff, attn));
    if ((flags & 2u) == 0u) {
        storeBe32(gx + 0x204u, (loadBe32(gx + 0x204u) & 0xFFFFFF8Fu) | 0x20u);
        f.xf(0x1009u, 2u);
        storeBe32(gx + 0x4F0u, loadBe32(gx + 0x4F0u) | 4u);
        f.xf(0x100Fu, chanReg(1u, 0u, matSrc, mask, 0u, 0u));
        f.xf(0x1011u, chanReg(0u, 0u, matSrc, mask, 0u, 0u));
    } else {
        f.xf(0x100Fu, chanReg(0u, 0u, 0u, mask, 0u, 2u));
    }
    f.done();
    storeBe16(gx + 2u, 1u);
}

// Z / alpha test state: 0 opaque (801229EC), 1 cut-out (80122A44), 2 translucent (80122AB4). Sent only
// when it changes; true when something was sent. Room needed: 15 bytes.
inline bool zState(u8* sd, u8* gx, Burst& f, u32 z) {
    if (s8(sd[kZLock]) == 1 || loadBe32(sd + kZState) == z) return false;
    u32 zm = loadBe32(gx + 0x1D8u) & 0xFFFFFFE0u;
    u32 zc = loadBe32(gx + 0x1DCu) & 0xFFFFFFBFu;
    if (z == 0u) {
        zm |= 0x13u;  // test on, less, write on
        zc |= 0x40u;
    } else if (z == 1u) {
        f.bp(0xF33CFF40u);  // alpha > 0x40
        zm |= 0x13u;
    } else {
        f.bp(0xF33CFF00u);  // alpha > 0
        zm |= 0x07u;  // test on, less or equal, write off
    }
    storeBe32(gx + 0x1D8u, zm);
    storeBe32(gx + 0x1DCu, zc);
    f.bp(zm);
    f.bp(zc);
    storeBe32(sd + kZState, z);
    return true;
}

// 8011CC08: blend mode, then the Z / alpha test state it implies (801229EC opaque, 80122A44 cut-out,
// 80122AB4 translucent), only sent when it changes.
inline void blendAndZ(u8* sd, u32 flags) {
    u8* const gx = hostp(loadBe32(sd + kGx));
    const u32 mode = s8(sd[kAlphaOvr]) != 0 ? 3u : ((flags & 0x88u) ? 1u : 0u);
    const u32 bf = loadBe32(sd + kBlend);
    const u32 src = (bf >> 11) & 7u, dst = (bf >> 8) & 7u;
    u32 reg = loadBe32(gx + 0x1D0u);
    reg = (reg & 0x00FF001Cu) | 0x41000000u | ((mode == 3u) ? 0x800u : 0u) | (src << 8) | (dst << 5) |
          (mode != 0u ? 1u : 0u);
    storeBe32(gx + 0x1D0u, reg);
    Burst f(20);
    f.bp(reg);
    u32 z = 0u;
    if (mode != 0u) {
        z = 2u;
        if (mode == 1u && (flags & 0x80u) == 0u && src != 1u && dst != 1u) {
            const u32 hdr = loadBe32(sd + kTexHdr);
            if (hdr != 0u && loadBe32(hostp(hdr)) == 0xEu) z = 1u;
        }
    }
    zState(sd, gx, f, z);
    f.done();
    storeBe16(gx + 2u, 0u);
}

// 8011C960 (untextured) / 8011C9AC (one texture) + 8011D1AC -> GXSetTexCoordGen2 on coordinate 0:
// env = normal through matrix 0x2A, else the strip's own UVs.
enum TevKind { TEV_PLAIN, TEV_UV, TEV_ENV };
inline void tevState(u8* sd, TevKind kind) {
    u8* const gx = hostp(loadBe32(sd + kGx));
    const u32 tex = kind == TEV_PLAIN ? 0u : 1u;
    storeBe32(gx + 0x204u, (loadBe32(gx + 0x204u) & 0xFFFFC3F0u) | tex);  // 1 TEV stage, 0/1 tex gen
    Burst f(67);
    f.xf(0x103Fu, tex);
    // GXSetTevOp(stage 0): MODULATE or PASSCLR inputs, then the default add/clamp operation.
    const u32 col = (loadBe32(gx + 0x130u) & 0xFFFF0000u) | (tex ? 0xF8AFu : 0xFFFAu);
    const u32 alp = (loadBe32(gx + 0x170u) & 0xFFFF000Fu) | (tex ? 0xF2F0u : 0xFFD0u);
    const u32 col2 = (col & 0xFF00FFFFu) | 0x80000u, alp2 = (alp & 0xFF00FFFFu) | 0x80000u;
    f.bp(col);
    f.bp(alp);
    f.bp(col2);
    f.bp(alp2);
    storeBe32(gx + 0x130u, col2);
    storeBe32(gx + 0x170u, alp2);
    // GXSetTevOrder(stage 0, coord 0 / map 0 or none, COLOR0A0)
    storeBe32(gx + 0x49Cu, tex ? 0u : 0xFFu);
    const u32 ord = (loadBe32(gx + 0x100u) & 0xFFFFFC00u) | (loadBe32(hostp(kTevColorIds + 16u)) << 7) | (tex << 6);
    storeBe32(gx + 0x100u, ord);
    f.bp(ord);
    storeBe32(gx + 0x4F0u, loadBe32(gx + 0x4F0u) | 5u);
    if (tex) {
        const bool env = kind == TEV_ENV;
        const u32 idx = (loadBe32(gx + 0x80u) & 0xFFFFF03Fu) | ((env ? 0x2Au : 0x3Cu) << 6);
        storeBe32(gx + 0x80u, idx);
        f.xf(0x1040u, env ? 0x86u : 0x280u);
        f.xf(0x1050u, 0x3Du);
        f.p[0] = 0x08u;
        f.p[1] = 0x30u;
        storeBe32(f.p + 2, idx);
        f.p += 6;
        f.xf(0x1018u, idx);
    }
    f.done();
    storeBe16(gx + 2u, tex ? 1u : 0u);
}

// 8011CCF8: walks a polygon list and draws its strips.
template <class Ops>
void polygonList(Ctx& c, u32 listAddr, u32 vtx) {
    u8* const m = g_mem;
    // Guest frame: the two-texture arrays live there (80120158 reads them) and the profiler walks it.
    const u32 sp0 = c.r[1];
    const u32 lr0 = c.lr;
    wr32_m(m, sp0 + 4u, lr0);
    const u32 sp = sp0 - 0x80u;
    wr32_m(m, sp, sp0);
    c.r[1] = sp;
    c.lr = 0x8011CD40u;
    u8* const sd = hostp(c.r[13]);
    const u8* const p0 = hostp(listAddr);
    const u8* p = p0;
    auto guestAddr = [&](const u8* q) { return listAddr + u32(q - p0); };
    u32 nExtra = 0u, iExtra = 0u, heldFlags = 0u;  // r24, r23, r22
    storeBe32(sd + kTexHdr, 0u);
    for (;;) {
        const u32 head = u32(s32(s16(loadBe16(p))));
        p += 2;
        if (head == 0xFFu) break;
        c.poll();
        const u32 type = head & 0xFFu;
        if (type < 0x40u) {
            if (type >= 0x10u) {  // material: blend + colours
                const u32 words = u32(s32(s16(loadBe16(p))));
                p += 2;
                if ((loadBe32(sd + kCtrl) & 0x8000u) == 0u) {
                    storeBe32(sd + kBlend, head & 0x3F00u);
                    storeBe32(sd + kForced, loadBe32(sd + kForced) | 8u);
                }
                materialColor(sd, head, p);
                p += s32(words) * 2;
            } else if (type >= 8u) {  // texture
                loadTexture<Ops>(c, sd, head, u32(s32(s16(loadBe16(p)))), nExtra == 0u ? 0u : iExtra);
                p += 2;
            } else if (type == 1u) {  // blend
                if ((loadBe32(sd + kCtrl) & 0x8000u) == 0u) {
                    storeBe32(sd + kBlend, head & 0x3F00u);
                    storeBe32(sd + kForced, loadBe32(sd + kForced) | 8u);
                }
            } else if (type == 4u) {  // keep the rest of this list, drawn later by type 5
                wr32_m(m, kPlistCache + (((head >> 8) & 0xFFu) << 2), guestAddr(p));
                storeBe32(sd + kCacheDepth, loadBe32(sd + kCacheDepth) + 1u);
                break;
            } else if (type == 5u) {  // draw a kept list
                const u32 sub = rd32_m(m, kPlistCache + (((head >> 8) & 0xFFu) << 2));
                c.lr = 0x8011CDD8u;
                polygonList<Ops>(c, sub, vtx);
                storeBe32(sd + kCacheDepth, loadBe32(sd + kCacheDepth) - 1u);
            }
            continue;
        }
        // Strip set: size in halfwords, strip count + user flags, then the strips.
        const u32 size = loadBe16(p);
        const u32 packed = u32(s32(s16(loadBe16(p + 2))));
        p += 4;
        const u8* const strips = p;
        const u8* const next = p + s32(size - 1u) * 2;
        const u32 uv1024 = type == 0x42u ? 1u : 0u;
        u32 flags;
        if (s32(nExtra) > 0) [[unlikely]] {
            wr32_m(m, sp + 0x30u + iExtra * 4u, guestAddr(strips));
            wr32_m(m, sp + 0x10u + iExtra * 4u, uv1024);
            const u32 i = iExtra++;
            if (s32(i) < s32(nExtra)) {
                p = next;
                continue;
            }
            flags = heldFlags;
        } else {
            const u32 ctrl = loadBe32(sd + kCtrl);
            u32 v = head;
            if (ctrl & 0x800u) v = (v & loadBe32(sd + kFlagAnd)) | loadBe32(sd + kFlagOr);
            flags = u32(s32(s16(u16(v))) >> 8);
            Ops::prefetchStrip(type, flags, guestAddr(strips), packed, uv1024, loadBe32(sd + kVtxKind));
            const u32 changed = (flags ^ loadBe32(sd + kLastFlags)) | loadBe32(sd + kForced);
            storeBe32(sd + kLastFlags, flags);
            storeBe32(sd + kForced, 0u);
            if (changed & 1u) lightChannels<Ops>(c, sd, flags);
            blendAndZ(sd, flags | loadBe32(sd + kForced));
            const u32 extra = packed >> 14;
            if (extra != 0u && (packed & 0x80000000u) == 0u) [[unlikely]] {
                nExtra = extra;
                wr32_m(m, sp + 0x30u, guestAddr(strips));
                wr32_m(m, sp + 0x10u, uv1024);
                iExtra = 1u;
                heldFlags = flags;
                p = next;
                continue;
            }
        }
        const u32 strip = guestAddr(strips);
        const bool env = (flags & 0x40u) != 0u;
        const bool vtxColor = (loadBe32(sd + kVtxKind) & 2u) != 0u;
        if (type == 0x40u) {
            if (env) {
                tevState(sd, TEV_ENV);
                Ops::template strips<0>(c, strip, vtx, packed, uv1024);
            } else {
                tevState(sd, TEV_PLAIN);
                if (vtxColor) Ops::template strips<3>(c, strip, vtx, packed, uv1024);
                else Ops::template strips<0>(c, strip, vtx, packed, uv1024);
            }
        } else if (type <= 0x42u) {
            if (env) {
                tevState(sd, TEV_ENV);
                Ops::template strips<1>(c, strip, vtx, packed, uv1024);
            } else if (nExtra == 0u) {
                tevState(sd, TEV_UV);
                if (vtxColor) Ops::template strips<4>(c, strip, vtx, packed, uv1024);
                else Ops::template strips<2>(c, strip, vtx, packed, uv1024);
            } else {
                c.r[3] = nExtra;
                Ops::guest(c, 0x8011C9F8u);
                for (u32 i = 0u; s32(i) <= s32(nExtra); i++) {
                    c.r[3] = i;
                    c.r[4] = 1u;
                    c.r[5] = i + 4u;
                    c.r[6] = 0x3Cu;
                    Ops::guest(c, 0x8011D1ACu);
                }
                if (vtxColor) {
                    c.r[3] = sp + 0x30u;
                    c.r[4] = vtx;
                    c.r[5] = packed;
                    c.r[6] = sp + 0x10u;
                    c.r[7] = nExtra;
                    Ops::stripsMulti(c);
                } else {
                    Ops::template strips<2>(c, strip, vtx, packed, uv1024);
                }
            }
        }
        Ops::prof(0x8011CCF8u);
        p = next;
        nExtra = iExtra = 0u;
        storeBe32(sd + kTexHdr, 0u);
    }
    c.r[1] = sp0;
    c.lr = lr0;
}

// 8011D1D4: vertex list. Plain position+normal and position+colour lists become skin records.
template <class Ops>
void vertexList(Ctx& c, u32 listAddr, u32 vtx, const float* g) {
    u8* const m = g_mem;
    u8* const sd = hostp(c.r[13]);
    const u32 sp0 = c.r[1];
    const u32 lr0 = c.lr;
    const u32 sp = sp0 - 0x38u;
    wr32_m(m, sp0 + 4u, lr0);
    wr32_m(m, sp, sp0);
    c.r[1] = sp;
    c.lr = 0x8011D200u;
    u32 p = listAddr;
    for (;;) {
        const u8* const q = hostp(p);
        const u32 head = loadBe32(q);
        p += 4u;
        if ((head & 0xFFu) == 0xFFu) break;
        c.poll();
        const u32 w = loadBe32(q + 4);
        p += 4u;
        const u32 type = head & 0xFFu;
        const u32 dst = vtx + ((w & 0xFFFFu) << 5);
        const u32 count = w >> 16;
        if (type == 0x29u || type == 0x23u) {
            if (type == 0x23u) storeBe32(sd + kVtxKind, loadBe32(sd + kVtxKind) | 3u);
            if (count != 0u) Ops::skin(type, dst, count, p, g);
        } else if (type == 0x2Cu || type == 0x2Au) {
            wr32_m(m, sp + 0x10u, dst);
            wr32_m(m, sp + 0x14u, p);
            wr32_m(m, sp + 0x18u, count);
            c.r[3] = sp + 0x10u;
            c.r[4] = loadBe32(sd + kMtxPtr);
            if (type == 0x2Cu) {
                c.r[5] = (head & 0x7F00u) >> 8;
                Ops::skinWeighted(c);
            } else {
                storeBe32(sd + kVtxKind, loadBe32(sd + kVtxKind) | 2u);
                Ops::skinVnD8(c);
            }
        }
        p += ((head >> 16) - 1u) << 2;
    }
    c.r[1] = sp0;
    c.lr = lr0;
}

// 8011D2F4 without its matrix part (flag 0x100000 already set: the environment matrix is loaded).
inline void envSetup(u8* sd) {
    u8* const gx = hostp(loadBe32(sd + kGx));
    u32 va = loadBe32(gx + 0x1Cu);
    va = (va & ~0x8001FFFFu) | 0x9u | (4u << 10) | (1u << 13) | (5u << 14);  // pos xyz f32, nrm f32, clr0 rgba8
    storeBe32(gx + 0x1Cu, va);
    gx[0x4EEu] |= 1u;
    storeBe32(gx + 0x204u, (loadBe32(gx + 0x204u) & 0xFFFFFF8Fu) | 0x10u);
    storeBe32(gx + 0x4F0u, loadBe32(gx + 0x4F0u) | 0x14u);
    storeBe32(sd + kLastFlags, 0u);
    storeBe32(sd + kForced, 0xFFFFFFFFu);
    storeBe32(sd + kVtxKind, 0u);
    const u8* const mp = hostp(kEnvMtx);
    Burst f(103);
    f.xf(0x1009u, 1u);
    f.p[0] = 0x10u;
    storeBe32(f.p + 1, 0x000B0000u);
    f.p += 5;
    f.bytes(mp, 48);
    f.p[0] = 0x10u;
    storeBe32(f.p + 1, 0x00080400u);
    f.p += 5;
    f.bytes(mp + 0, 12);
    f.bytes(mp + 16, 12);
    f.bytes(mp + 32, 12);
    f.done();
}

// 8011D414: one model (vertex list through the current matrix, then the polygon list).
template <class Ops>
void drawModel(Ctx& c, u32 model) {
    u8* const m = g_mem;
    u8* const sd = hostp(c.r[13]);
    const u32 sp0 = c.r[1];
    const u32 lr0 = c.lr;
    wr32_m(m, sp0 + 4u, lr0);
    c.r[1] = sp0 - 0x18u;
    wr32_m(m, c.r[1], sp0);

    // 8011C18C: push the transposed matrix (column-major), the layout the vertex code reads.
    const u32 cur = loadBe32(sd + kMtxPtr);
    u32 s[12];
    std::memcpy(s, hostp(cur), 48);
    const u32 t[12] = {s[0], s[4], s[8], s[1], s[5], s[9], s[2], s[6], s[10], s[3], s[7], s[11]};
    std::memcpy(hostp(cur + 0x30u), t, 48);
    const u32 vtx = loadBe32(sd + kVtxBuf);
    const u32 vlist = rd32_m(m, model + 0u);
    __builtin_prefetch(hostp(rd32_m(m, model + 4u)));  // Wave 75: the polygon list, read after the vertices
    if (vlist != 0u) {
        storeBe32(sd + kMtxPtr, cur + 0x30u);
        float g[12];
        for (int i = 0; i < 12; i++) g[i] = __builtin_bit_cast(float, __builtin_bswap32(s[i]));
        Ops::prof(0x8011D1D4u);
        c.lr = 0x8011D44Cu;
        vertexList<Ops>(c, vlist, vtx, g);
    }
    // 801160E4: pop, refused below the stack base.
    storeBe32(sd + kMtxPtr, cur >= loadBe32(sd + kMtxBase) ? cur : cur + 0x30u);
    const u32 plist = rd32_m(m, model + 4u);
    if (plist != 0u) {
        Ops::prof(0x8011CCF8u);
        c.lr = 0x8011D464u;
        polygonList<Ops>(c, plist, vtx);
    }
    c.r[3] = 0u;
    c.r[1] = sp0;
    c.lr = lr0;
}

// 8011D4EC: sphere clip (flag 0x100), environment setup, model. Returns r3 != 0 when clipped.
template <class Ops>
void drawModelClipEnv(Ctx& c) {
    const u32 model = c.r[3];
    u8* const sd = hostp(c.r[13]);
    const u32 ctrl = loadBe32(sd + kCtrl);
    if ((ctrl & 0x100u) != 0u && loadF32(hostp(model + 0x14u)) > loadF32(hostp(c.r[2] - 0x5564u)) &&
        Ops::clip(model)) {
        c.r[3] = 1u;
        return;
    }
    Ops::prof(0x8011D2F4u);
    if (ctrl & 0x100000u) [[likely]] envSetup(sd);
    else Ops::envFull(c);
    drawModel<Ops>(c, model);
}

}  // namespace w73
