#pragma once
// Wave A1 (audio side session): native kernels for the game sound driver's per-voice update, which
// runs in the 200 Hz AI interrupt on Core 1 (sa2bAudioUpdateTracks, 0x8013E824, calls these three
// for every voice of every track of every active sequence):
//   0x8013C6A4  voice envelope step (attack/decay/sustain/release state machine)
//   0x8013C9F8  voice volume / pan / aux sends -> AXSetVoiceMix
//   0x8013C988  voice pitch -> 0x8013D890 (pitch to ratio) -> AXSetVoiceSrcRatio (0x800F9F3C)
// Each kernel is a line-by-line transcription of the translated body in build/gen_vita/dol_20.cpp
// and dol_15.cpp: same guest loads and stores in the same order (so aliasing behaves the same),
// same float/double rounding steps, same truncating fctiw. What goes away is the guest stack
// frame (register spills, LR/CR saves), the FPR shuffling around every call and the hook checks.
// The callees that already run as HLEs (sa2bAudioTableLookup 0x8013B7E0, AXSetVoiceMix 0x800F9A94,
// OSDisable/RestoreInterrupts) are reproduced from those HLEs. No host library calls: the header is
// also compiled by the Mac self-test (tools/vita/tests/test_audio_voice.cpp) against the
// translated bodies.
#include "runtime/ctx.h"

namespace rt::audk {

// 0x8013C6A4: envelope. v = voice (r3), r2 = SDA2 base.
RT_ALWAYS_INLINE void voiceEnv(u8* m, u32 v, u32 r2) {
    if ((rd32_m(m, v + 0x0u) & 0x1u) != 0u) return;
    const s32 state = s32(rd32_m(m, v + 0xD8u));
    float f0, f1, f2;
    // `-(k * x - k)` then a sign flip: the translated fnmsubs + fneg pair.
    auto level = [&](float x) -> float {
        float t = -(f2 * x - f2);
        return flt(bits32(t) ^ 0x80000000u);
    };
    switch (state) {
    case 0:
        f1 = rdf32f_m(m, v + 0xACu);
        f0 = rdf32f_m(m, v + 0xC8u);
        f0 = f1 + f0;
        wrf32f_m(m, v + 0xACu, f0);
        f2 = rdf32f_mem(m, r2 + 0xFFFFACE0u);
        f0 = rdf32f_m(m, v + 0xACu);
        wrf32f_m(m, v + 0xB0u, level(f0));
        f1 = rdf32f_m(m, v + 0xACu);
        f0 = rdf32f_mem(m, r2 + 0xFFFFACE4u);
        if (f1 >= f0) {
            wrf32f_m(m, v + 0xACu, f0);
            f0 = rdf32f_m(m, v + 0xACu);
            wrf32f_m(m, v + 0xB0u, level(f0));
            wr32_m(m, v + 0xD8u, rd32_m(m, v + 0xD8u) + 1u);
        }
        break;
    case 1:
    case 2:
    case 3: {
        if (state == 1) {
            f1 = rdf32f_m(m, v + 0xB0u);
            f0 = rdf32f_m(m, v + 0xC4u);
            if (f1 <= f0) {
                wr32_m(m, v + 0xD8u, u32(state) + 1u);
            } else {
                f1 = rdf32f_m(m, v + 0xACu);
                f0 = rdf32f_m(m, v + 0xCCu);
                f0 = f1 - f0;
                wrf32f_m(m, v + 0xACu, f0);
                f2 = rdf32f_mem(m, r2 + 0xFFFFACE0u);
                f0 = rdf32f_m(m, v + 0xACu);
                wrf32f_m(m, v + 0xB0u, level(f0));
                f1 = rdf32f_m(m, v + 0xACu);
                f0 = rdf32f_mem(m, r2 + 0xFFFFACE8u);
                if (f1 <= f0) {
                    wrf32f_m(m, v + 0xACu, f0);
                    f0 = rdf32f_m(m, v + 0xACu);
                    wrf32f_m(m, v + 0xB0u, level(f0));
                }
                f1 = rdf32f_m(m, v + 0xB0u);
                f0 = rdf32f_m(m, v + 0xC4u);
                if (!(f1 <= f0)) break;  // L_8013C880
                wr32_m(m, v + 0xD8u, rd32_m(m, v + 0xD8u) + 1u);
            }
        }
        if (state == 1 || state == 2) {  // L_8013C7D0
            wr32_m(m, v + 0xD8u, rd32_m(m, v + 0xD8u) + 1u);
        }
        // L_8013C7DC
        f1 = rdf32f_m(m, v + 0xACu);
        f0 = rdf32f_m(m, v + 0xD0u);
        f0 = f1 - f0;
        wrf32f_m(m, v + 0xACu, f0);
        f2 = rdf32f_mem(m, r2 + 0xFFFFACE0u);
        f0 = rdf32f_m(m, v + 0xACu);
        wrf32f_m(m, v + 0xB0u, level(f0));
        f1 = rdf32f_m(m, v + 0xACu);
        f0 = rdf32f_mem(m, r2 + 0xFFFFACE8u);
        if (f1 <= f0) {
            wrf32f_m(m, v + 0xACu, f0);
            f0 = rdf32f_m(m, v + 0xACu);
            wrf32f_m(m, v + 0xB0u, level(f0));
        }
        break;
    }
    case 4:
    case 5:
        if (state == 4) wr32_m(m, v + 0xD8u, u32(state) + 1u);  // L_8013C82C
        // L_8013C834
        f1 = rdf32f_m(m, v + 0xACu);
        f0 = rdf32f_m(m, v + 0xD4u);
        f0 = f1 - f0;
        wrf32f_m(m, v + 0xACu, f0);
        f2 = rdf32f_mem(m, r2 + 0xFFFFACE0u);
        f0 = rdf32f_m(m, v + 0xACu);
        wrf32f_m(m, v + 0xB0u, level(f0));
        f1 = rdf32f_m(m, v + 0xACu);
        f0 = rdf32f_mem(m, r2 + 0xFFFFACE8u);
        if (f1 <= f0) {
            wrf32f_m(m, v + 0xACu, f0);
            f0 = rdf32f_m(m, v + 0xACu);
            wrf32f_m(m, v + 0xB0u, level(f0));
        }
        break;
    default:
        break;
    }
    // L_8013C880
    f1 = rdf32f_m(m, v + 0xA8u);
    f0 = rdf32f_mem(m, r2 + 0xFFFFACECu);
    wrf32f_m(m, v + 0xA8u, f1 + f0);
}

// sa2bAudioTableLookup (0x8013B7E0) as its HLE does it: the first entry of the 1025 (value, key)
// pairs at 0x801DB0F0 whose key is above x, or the SDA2 default. The cache is per caller.
struct TableCache {
    static constexpr u32 kTablePhys = 0x001DB0F0u;
    static constexpr int kCount = 1025;
    bool built = false, sorted = false;
    u32 tag0 = 0, tagLast = 0;
    float vals[kCount];
    float keys[kCount];

    float lookup(const u8* m, u32 r2, double x) {
        const u8* tbl = m + kTablePhys;
        u32 t0, tLast;
        __builtin_memcpy(&t0, tbl, 4);
        __builtin_memcpy(&tLast, tbl + (kCount - 1) * 8 + 4, 4);
        if (!built || t0 != tag0 || tLast != tagLast) {
            tag0 = t0;
            tagLast = tLast;
            sorted = true;
            for (int i = 0; i < kCount; i++) {
                vals[i] = rdf32f_mem(m, 0x80000000u | (kTablePhys + u32(i) * 8u));
                keys[i] = rdf32f_mem(m, 0x80000000u | (kTablePhys + u32(i) * 8u + 4u));
                if (i > 0 && !(keys[i] >= keys[i - 1])) sorted = false;
            }
            built = true;
        }
        if (x == x) {
            if (sorted) {
                // upper_bound: first key with x < key.
                int lo = 0, n = kCount;
                while (n > 0) {
                    const int half = n >> 1;
                    if (!(x < double(keys[lo + half]))) {
                        lo += half + 1;
                        n -= half + 1;
                    } else {
                        n = half;
                    }
                }
                if (lo != kCount) return vals[lo];
            } else {
                for (int i = 0; i < kCount; i++) {
                    if (double(keys[i]) > x) return vals[i];
                }
            }
        }
        return rdf32f_mem(m, r2 + 0xFFFFACC8u);
    }
};

// AXSetVoiceMix (0x800F9A94) as its HLE does it. vpb = r3, mix = r4.
RT_ALWAYS_INLINE void setVoiceMix(u8* m, u32 r13, u32 vpbAddr, u32 mixAddr) {
    u8* const vpb = hostp(vpbAddr);
    const u8* const mix = hostp(mixAddr);
    __builtin_memcpy(vpb + 0x14Au, mix, 0x24u);
    auto nz = [&](u32 off) -> bool { return (mix[off] | mix[off + 1u]) != 0u; };
    u16 ctrl = 0u;
    if (rd32_mem(m, r13 + 0xFFFF8C44u) == 4u) {
        if (nz(0x08u) || nz(0x0Cu)) ctrl |= 0x1u;
        if (nz(0x10u) || nz(0x14u)) ctrl |= 0x10u;
        if (nz(0x02u) || nz(0x06u) || nz(0x0Au) || nz(0x0Eu) || nz(0x22u) || nz(0x12u) || nz(0x16u)) ctrl |= 0x8u;
    } else {
        if (nz(0x08u) || nz(0x0Cu)) ctrl |= 0x1u;
        if (nz(0x10u) || nz(0x14u)) ctrl |= 0x2u;
        if (nz(0x1Cu) || nz(0x20u) || nz(0x18u)) ctrl |= 0x4u;
        if (nz(0x02u) || nz(0x06u) || nz(0x1Eu) || nz(0x0Au) || nz(0x0Eu) || nz(0x22u) || nz(0x12u) || nz(0x16u) || nz(0x1Au)) ctrl |= 0x8u;
    }
    const u16 cb = __builtin_bswap16(ctrl);
    __builtin_memcpy(vpb + 0x144u, &cb, 2);
    u32 w;
    __builtin_memcpy(&w, vpb + 0x1Cu, 4);
    w = __builtin_bswap32(__builtin_bswap32(w) | 0x12u);
    __builtin_memcpy(vpb + 0x1Cu, &w, 4);
}

// 0x8013C9F8: volume. v = voice (r3), s = sequence (r4).
RT_ALWAYS_INLINE void voiceVolume(u8* m, u32 v, u32 s, u32 r2, u32 r13, TableCache& tc) {
    if (s32(rd32_m(m, s + 0x0u)) == 0) return;
    constexpr u32 T = 0x801DD1B8u;  // 0x801E0000 - 0x2E48
    double f0, f1, f2, f3, f4, f5, f30, f31;
    float f28, f29;
    const u32 track = rd32_m(m, v + 0x108u);
    const u32 chOff = rd8_m(m, track + 0x2u) * 0x44u;
    const u32 ch = s + chOff;

    const u32 a = rd32_m(m, ch + 0xB4u) + 1u;
    const u32 b = rd32_m(m, ch + 0xB8u) + 1u;
    s32 r4 = s32(a * b - 1u) / 128;
    if (r4 < 0) r4 = 0;
    if (r4 > 0x7F) r4 = 0x7F;
    u32 r3 = (u32(r4) + 1u) * rd32_m(m, v + 0x100u);
    u32 r0 = rd32_m(m, v + 0x28u);
    f1 = rdf32_mem(m, r2 + 0xFFFFACF4u);
    f0 = rdf32_m(m, s + 0x8u);
    f0 = double(float(f1 * f0));
    r0 = 0x100u - r0;
    r3 = r3 * r0;
    s32 i0 = s32(Ctx::fctiw(f0, true) + (u32(s32(r3 - 1u) >> 14) & 0xFFu));
    if (i0 < 0) i0 = 0;
    if (i0 > 0xFF) i0 = 0xFF;
    s32 bits = s32(rd8_m(m, T + u32(i0))) - 3;
    if (bits > 0xFF) bits = 0xFF;

    // Sends level: 0x1A0 table offset or (n - 15) * 3 dB, through an exact int -> double.
    auto sendLevel = [&](u32 field) -> double {
        s32 idx = s32(rd32_m(m, v + field) << 2);
        if (idx < 0) idx = 0;
        if (idx > 0x3F) idx = 0x3F;
        double acc = rdf32_mem(m, r2 + 0xFFFFACE8u);
        const u32 n = rd8_m(m, T + u32(idx) + 0x1A0u);
        if (n == 0u) {
            f0 = rdf32_mem(m, r2 + 0xFFFFACF8u);
            return double(float(acc + f0));
        }
        const u32 k = (n - 0xFu) * 3u;
        f2 = rdf64_mem(m, r2 + 0xFFFFAD30u);
        f0 = dbl(0x4330000000000000ull | u64(k ^ 0x80000000u));
        f0 = double(float(f0 - f2));
        return double(float(acc + f0));
    };
    f1 = sendLevel(0x20u);
    f0 = rdf32_m(m, rd32_mem(m, r13 + 0xFFFF90E4u) + 0x2Cu);
    f1 = double(float(f1 + f0));
    static constexpr u32 kBitConst[8] = {0xFFFFACFCu, 0xFFFFAD00u, 0xFFFFAD04u, 0xFFFFAD08u,
                                         0xFFFFAD0Cu, 0xFFFFAD10u, 0xFFFFAD14u, 0xFFFFAD18u};
    for (u32 k = 0; k < 8u; k++) {
        if (u32(bits) & (1u << k)) {
            f0 = rdf32_mem(m, r2 + kBitConst[k]);
            f1 = double(float(f1 + f0));
        }
    }
    f0 = rdf32_m(m, v + 0xB0u);
    f1 = double(float(f1 + f0));
    f1 = double(tc.lookup(m, r2, f1));

    s32 pan = s32(rd32_m(m, v + 0x24u) + (rd32_m(m, ch + 0xBCu) - 0x40u));
    if (pan < 0) pan = 0;
    if (pan > 0x7F) pan = 0x7F;
    const u32 r5 = rd8_m(m, T + u32(pan) + 0x120u);
    const u32 drv = rd32_mem(m, r13 + 0xFFFF90E4u) + 0x10000u;
    const u32 mono = rd8_m(m, drv + 0xFFFFFBFAu);
    f30 = rdf32_m(m, T + (r5 << 2) + 0x1E0u);
    f31 = rdf32_m(m, T + ((r5 ^ 0x10u) << 2) + 0x1E0u);
    if (mono != 0u) {
        f2 = double(float(f30 + f31));
        f3 = rdf32_mem(m, r2 + 0xFFFFAD1Cu);
        f0 = rdf32_mem(m, r2 + 0xFFFFACE4u);
        f2 = double(float(f3 * f2));
        if (f2 > f0) f2 = f0;
        f31 = f2;
        f30 = f31;
    }
    wrf32_m(m, v + 0x2Cu, f30);
    f30 = double(float(f30 * f1));
    wrf32_m(m, v + 0x30u, f31);
    f31 = double(float(f31 * f1));
    wrf32_m(m, ch + 0xD4u, f30);
    wrf32_m(m, ch + 0xD0u, f31);
    f1 = rdf32_m(m, v + 0x10u);
    f0 = rdf32_m(m, ch + 0xD4u);
    f2 = rdf32_mem(m, r2 + 0xFFFFAD20u);
    f0 = double(float(f1 * f0));
    f0 = double(float(f2 * f0));
    wr16_m(m, v + 0x84u, Ctx::fctiw(f0, true));
    f1 = rdf32_m(m, v + 0x10u);
    f0 = rdf32_m(m, ch + 0xD0u);
    f0 = double(float(f1 * f0));
    f0 = double(float(f2 * f0));
    wr16_m(m, v + 0x88u, Ctx::fctiw(f0, true));

    f29 = rdf32f_mem(m, r2 + 0xFFFFAD24u);
    const s32 auxMode = s32(rd32_m(m, v + 0xDCu));
    f28 = f29;
    if (auxMode == 0) f28 = rdf32f_mem(m, r2 + 0xFFFFACE4u);
    if (auxMode == 1) f29 = rdf32f_mem(m, r2 + 0xFFFFACE4u);
    f1 = sendLevel(0xE0u);
    f1 = double(tc.lookup(m, r2, f1));

    f2 = rdf32_m(m, s + 0x3Cu);
    f0 = rdf32_mem(m, r2 + 0xFFFFACE8u);
    f5 = double(float((f28 * f1 + f2)));
    if (f5 < f0) f5 = f0;
    f0 = rdf32_mem(m, r2 + 0xFFFFACE4u);
    if (f5 > f0) f5 = f0;
    f3 = double(float(f30 + f31));
    f0 = rdf32_mem(m, r2 + 0xFFFFAD28u);
    f4 = double(float(f5 * f3));
    if (f4 > f0) f4 = f0;
    f1 = double(float(f30 * f5));
    f2 = rdf32_mem(m, r2 + 0xFFFFAD20u);
    f0 = double(float(f31 * f5));
    f1 = double(float(f2 * f1));
    f0 = double(float(f2 * f0));
    wr16_m(m, v + 0x8Cu, Ctx::fctiw(f1, true));
    wr16_m(m, v + 0x90u, Ctx::fctiw(f0, true));

    f1 = rdf32_m(m, s + 0x3Cu);
    f0 = rdf32_mem(m, r2 + 0xFFFFACE8u);
    f5 = double(float((f29 * f5 + f1)));
    if (f5 < f0) f5 = f0;
    f0 = rdf32_mem(m, r2 + 0xFFFFACE4u);
    if (f5 > f0) f5 = f0;
    f3 = double(float(f5 * f3));
    f0 = rdf32_mem(m, r2 + 0xFFFFAD28u);
    if (f3 > f0) f3 = f0;
    f1 = double(float(f30 * f5));
    f2 = rdf32_mem(m, r2 + 0xFFFFAD20u);
    f0 = double(float(f31 * f5));
    f1 = double(float(f2 * f1));
    f0 = double(float(f2 * f0));
    wr16_m(m, v + 0x94u, Ctx::fctiw(f1, true));
    wr16_m(m, v + 0x98u, Ctx::fctiw(f0, true));
    static constexpr u32 kZero[12] = {0x86u, 0x8Au, 0x8Eu, 0x92u, 0x96u, 0x9Au,
                                      0x9Cu, 0x9Eu, 0xA0u, 0xA2u, 0xA4u, 0xA6u};
    for (u32 k = 0; k < 12u; k++) wr16_m(m, v + kZero[k], 0u);
    u32 d = rd32_mem(m, r13 + 0xFFFF90E4u) + 0x10000u;
    if (rd8_m(m, d + 0x383Cu) == 1u) {
        f0 = rdf32_m(m, d + 0x3840u);
        f0 = double(float(f2 * f0));
        f0 = double(float(f0 * f4));
        wr16_m(m, v + 0xA4u, Ctx::fctiw(f0, true));
        d = rd32_mem(m, r13 + 0xFFFF90E4u) + 0x10000u;
        f0 = rdf32_m(m, d + 0x3840u);
        f0 = double(float(f2 * f0));
        f0 = double(float(f0 * f3));
        wr16_m(m, v + 0x9Cu, Ctx::fctiw(f0, true));
    }
    setVoiceMix(m, r13, rd32_m(m, v + 0x34u), v + 0x84u);
}

// 0x8013D890: pitch (1/8192 semitone units, r3) to a frequency ratio by repeated multiplication:
// octaves, semitones, 1/8 and 1/128 semitone steps, each rounded to single after every product.
RT_ALWAYS_INLINE double pitchRatio(const u8* m, u32 x, u32 r2) {
    double f1 = rdf32_mem(m, r2 + 0xFFFFACE4u);
    bool neg = false;
    if (s32(x) < 0) {
        neg = true;
        x = 0u - x;
    }
    s32 semis = s32(x) / 8192;  // srawi 13 + addze
    const u32 oct = u32(semis) / 12u;  // divwu
    const s32 q = s32(x) / 8192;
    s32 fine = s32((x - (u32(q) << 13)) << 7) / 8192;
    auto mulN = [&](double k, u32 n) {
        for (u32 i = 0; i < n; i++) f1 = double(float(f1 * k));
    };
    if (semis >= 12) {
        mulN(rdf64_mem(m, r2 + 0xFFFFAD48u), oct);
        semis += s32(oct * 0xFFFFFFF4u);
    }
    if (semis > 0) mulN(rdf64_mem(m, r2 + 0xFFFFAD68u), u32(semis));
    if (fine > 0x10) {
        const u32 n16 = (u32(fine) - 1u) >> 4;
        mulN(rdf64_mem(m, r2 + 0xFFFFAD70u), n16);
        fine -= s32(n16 << 4);
    }
    if (fine > 0) mulN(rdf64_mem(m, r2 + 0xFFFFAD78u), u32(fine));
    if (neg) f1 = double(float(rdf32_mem(m, r2 + 0xFFFFACE4u) / f1));
    return f1;
}

// __cvt_fp2unsigned (0x8010AF3C): double -> u32 with the runtime's constants at 0x80176318.
RT_ALWAYS_INLINE u32 cvtFp2Unsigned(const u8* m, double f1) {
    const double c0 = rdf64_mem(m, 0x80176318u);
    const double c3 = rdf64_mem(m, 0x80176320u);
    const double c4 = rdf64_mem(m, 0x80176328u);
    if (f1 < c0) return 0u;
    if (!(f1 < c3)) return 0xFFFFFFFFu;
    const bool lo = f1 < c4;
    const double f2 = lo ? f1 : f1 - c4;
    u32 r = Ctx::fctiw(f2, true);
    if (!lo) r += 0x80000000u;
    return r;
}

// 0x8013C988 + 0x800F9F3C: pitch -> AXSetVoiceSrcRatio. pitch = r4, mul = f1 (seq + 0x24).
// OSDisable/RestoreInterrupts exactly as their HLEs (src/runtime/hle_os.cpp) do.
RT_ALWAYS_INLINE void voicePitch(Ctx& c, u8* m, u32 v, u32 pitch, float mul, u32 r2) {
    const float f31 = mul;
    const u32 x = (s32(pitch) < 0) ? pitch * rd32_m(m, v + 0x1Cu) : pitch * rd32_m(m, v + 0x18u);
    float f1 = float(pitchRatio(m, x, r2));
    const float f2 = rdf32f_m(m, v + 0x14u);
    const float f0 = rdf32f_mem(m, r2 + 0xFFFFACF0u);
    const u32 vpb = rd32_m(m, v + 0x34u);
    f1 = f1 * f2;
    f1 = f1 / f0;
    f1 = f1 * f31;
    // AXSetVoiceSrcRatio(vpb, f1)
    constexpr u32 kEE = 0x8000u;
    const u32 oldEE = (c.msr & kEE) ? 1u : 0u;
    c.msr &= ~kEE;
    const float k = rdf32f_mem(m, r2 + 0xFFFFA2E8u);
    const float ratio = k * f1;
    u32 r31 = cvtFp2Unsigned(m, double(ratio));
    if (r31 > 0x40000u) r31 = 0x40000u;
    wr16_m(m, vpb + 0x1DEu, r31 >> 16);
    wr16_m(m, vpb + 0x1E0u, r31);
    wr32_m(m, vpb + 0x1Cu, rd32_m(m, vpb + 0x1Cu) | 0x80000u);
    if (oldEE) c.msr |= kEE;
    else c.msr &= ~kEE;
    if (c.msr & kEE) c.poll();
}

}  // namespace rt::audk
