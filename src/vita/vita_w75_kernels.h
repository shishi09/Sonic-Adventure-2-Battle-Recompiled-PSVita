// Wave 75 — lighter per-object loops on Core 1 (config.ini light_loops).
//
// The heavy Dry Lagoon views run ≈400 objects, twice per drawn frame for the logic and once for the
// display. The loops that walk them do little work per object but wait for memory: each object, its
// position block and its collision block sit on cache lines of their own, read one after the other.
//   resetHits():    the 16 hit slots of a collision block, 16 bytes at a time.
//   prefetchNext(): object list walks ask for the next object's lines while the current one runs.
// Wave 78: the Wave 75 collision broadphase helpers (gather / checkRange in sa2bColRunAll) measured
// +0.042 ms slower per drawn frame in the on-Vita A/B, so sa2bColRunAll is back on the Wave 74 loop.
//
// Included inside namespace rt, after <arm_neon.h> and the loadBe32 / loadF32 helpers.
#pragma once

namespace w75 {

// 8000F748, the 16 hit slots at +0x10 (8 bytes each): bytes 0-1 = FF, byte 3 &= FC, bytes 4-7 = 0.
inline void resetHits(u8* slots) {
    alignas(16) static const u8 kKeep[16] = {0, 0, 0xFF, 0xFC, 0, 0, 0, 0, 0, 0, 0xFF, 0xFC, 0, 0, 0, 0};
    alignas(16) static const u8 kSet[16] = {0xFF, 0xFF, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF, 0, 0, 0, 0, 0, 0};
    const uint8x16_t keep = vld1q_u8(kKeep), set = vld1q_u8(kSet);
    for (u32 i = 0u; i < 8u; i++, slots += 16u) {
        vst1q_u8(slots, vorrq_u8(vandq_u8(vld1q_u8(slots), keep), set));
    }
}

// Called before the current object runs, with the next object of the list. Reads only `next`, which
// is a live object at that point; what its fields point to is prefetched, never read.
inline void prefetchNext(u32 next) {
    const u8* const p = hostp(next);
    const u32 next2 = loadBe32(p);
    const u32 data1 = loadBe32(p + 0x34u);
    __builtin_prefetch(hostp(data1 + 0x14u));
    __builtin_prefetch(hostp(data1 + 0x2Cu));
    __builtin_prefetch(hostp(next2));
    __builtin_prefetch(hostp(next2 + 0x20u));
}

}  // namespace w75
