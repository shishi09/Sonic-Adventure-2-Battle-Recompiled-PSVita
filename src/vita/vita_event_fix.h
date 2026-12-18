#pragma once
#define SA2B_WAVE88B_GX 1  // same, tree shadow
#define SA2B_WAVE88_GX 1  // tells test_tex_order.cpp that vita_gx.cpp has this fix
// Wave 88: cutscene 0015 (Sonic runs next to the president's car), all-black pavement.
// The street shadow texture scity_kage32 is RGB5A3 with alpha 0..182 in events 0011 and 0014, but the
// disc has it as CMPR (no partial alpha) in 0015: plain opaque black over the pavement.
//  1. decode: that texture gets the alpha of its 0014 version (the only 32x32 CMPR one with this
//     content on the disc);
//     Wave 88b: the tree shadow miu64_ce001 has the same fault (leaves at alpha 0..182 in 0014; in 0015 a
//     CMPR mask: opaque for all of 182 and half of 145, see-through for 109 and less). Its soft edges are worked out from the mask.
//  2. order: in the two city models of the event some shadows are drawn before the ground, which does
//     not matter for opaque black but does for a blended one: they go to the end of the model's list.
// Pure code, no Vita call: tested on the Mac with the disc's files (tools/vita/tests/run_w88.sh).
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace rt {

inline bool isEvent15Shadow(const uint8_t* src, size_t len, uint32_t fmt, uint32_t w, uint32_t h) {
    if (fmt != 0xEu || w != 32u || h != 32u || len < 512u) return false;
    static constexpr uint8_t kBlock[8] = {0, 0, 0, 1, 0, 0, 0, 0};
    for (size_t i = 0; i < 512u; i += 8u)
        if (std::memcmp(src + i, kBlock, 8) != 0) return false;
    return true;
}

// Decoded pixels (alpha in the top byte): black, alpha of each row averaged from the 0014 texture.
inline void fillEvent15Shadow(uint32_t* dst) {
    static constexpr uint8_t kTail[7] = {181, 155, 135, 79, 0, 0, 0};
    for (uint32_t y = 0; y < 32u; y++)
        for (uint32_t x = 0; x < 32u; x++) dst[y * 32u + x] = uint32_t(y < 25u ? 182u : kTail[y - 25u]) << 24;
}

inline bool isEvent15TreeShadow(const uint8_t* src, size_t len, uint32_t fmt, uint32_t w, uint32_t h);

// src: the CMPR mask (colour 3 = see-through). dst: black, alpha 145..182 on the leaves, 0..145 around.
inline void fillEvent15TreeShadow(const uint8_t* src, uint32_t* dst) {
    auto leaf = [src](int x, int y) -> int {
        x = x < 0 ? 0 : x > 63 ? 63 : x;
        y = y < 0 ? 0 : y > 63 ? 63 : y;
        // 8x8 tiles of four 4x4 blocks; a block is 2 colours then 4 rows of 2-bit texels.
        const uint8_t* b = src + (((y >> 3) * 8 + (x >> 3)) * 4 + ((y >> 2) & 1) * 2 + ((x >> 2) & 1)) * 8;
        const bool mask = ((b[0] << 8) | b[1]) <= ((b[2] << 8) | b[3]);
        return !(mask && ((b[4 + (y & 3)] >> (6 - 2 * (x & 3))) & 3) == 3);
    };
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            const int c = leaf(x, y);
            const int sides = leaf(x - 1, y) + leaf(x + 1, y) + leaf(x, y - 1) + leaf(x, y + 1);
            const int corners = leaf(x - 1, y - 1) + leaf(x + 1, y - 1) + leaf(x - 1, y + 1) + leaf(x + 1, y + 1);
            int a = 182 * 3 * (8 * c + 2 * sides + corners) / 40;  // 1.5 x the average (weights: 20)
            if (c) a = a < 145 ? 145 : a > 182 ? 182 : a;
            else if (a > 145) a = 145;
            dst[y * 64 + x] = uint32_t(a) << 24;
        }
}

struct Event15List { uint32_t addr, size, fnv; };  // Chunk polygon lists (end mark not included)
inline constexpr Event15List kEvent15Lists[2] = {{0x812BD0A0u, 9976u, 0x75E74097u}, {0x812C3804u, 19268u, 0x683F2550u}};
inline constexpr uint32_t kEvent15ShadowTex = 140u;  // scity_kage32
inline constexpr uint32_t kEvent15TreeTex = 37u;      // miu64_ce001
inline constexpr uint32_t kEvent15MaxList = 19268u;

inline uint32_t fnv1a32(const uint8_t* p, size_t n) {
    uint32_t h = 0x811C9DC5u;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * 0x01000193u;
    return h;
}

inline bool isEvent15TreeShadow(const uint8_t* src, size_t len, uint32_t fmt, uint32_t w, uint32_t h) {
    return fmt == 0xEu && w == 64u && h == 64u && len >= 2048u && fnv1a32(src, 2048u) == 0xF6266117u;
}

// Moves the (texture, strip) pairs of the shadows to the end of the list; tmp holds size bytes.
// Every other chunk keeps its order. Returns the number of pairs, or -1 (list left as it was) when the
// list is not made as expected.
inline int moveEvent15ShadowsLast(uint8_t* list, uint32_t size, uint8_t* tmp) {
    uint32_t keep = 0, moved = 0;
    int pairs = 0;
    for (int pass = 0; pass < 2; pass++) {  // 0: sizes and checks, 1: copy
        uint32_t o = 0, k = 0, m = keep;
        while (o < size) {
            if (o + 4u > size) return -1;
            auto chunkSize = [&](uint32_t at) -> uint32_t {
                const uint32_t type = list[at + 1u];
                if (type < 8u) return 2u;
                if (type < 16u) return 4u;
                return 4u + 2u * ((uint32_t(list[at + 2u]) << 8) | list[at + 3u]);
            };
            const uint32_t type = list[o + 1u];
            uint32_t n = chunkSize(o);
            bool shadow = false;
            if (type >= 8u && type < 16u && o + n + 4u <= size) {
                const uint32_t tex = ((uint32_t(list[o + 2u]) << 8) | list[o + 3u]) & 0x1FFFu;
                if ((tex == kEvent15ShadowTex || tex == kEvent15TreeTex) && list[o + n + 1u] >= 64u) {
                    n += chunkSize(o + n);
                    if (o + n > size) return -1;
                    // The chunk after the pair must set its own texture (or end the list).
                    if (o + n < size && (list[o + n + 1u] < 8u || list[o + n + 1u] >= 16u)) return -1;
                    shadow = true;
                }
            }
            if (o + n > size) return -1;
            if (pass == 0) {
                if (shadow) { moved += n; pairs++; } else keep += n;
            } else if (shadow) {
                std::memcpy(tmp + m, list + o, n);
                m += n;
            } else {
                std::memcpy(tmp + k, list + o, n);
                k += n;
            }
            o += n;
        }
        if (keep + moved != size && pass == 0) return -1;
    }
    std::memcpy(list, tmp, size);
    return pairs;
}

struct VitaConfig;
void vitaEventFixInit(const VitaConfig& cfg);
void vitaEventFixStep();  // Core 1, once per logic step
extern bool g_vitaEventShadowFix;

}  // namespace rt
