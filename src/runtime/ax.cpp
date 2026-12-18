// The AX audio microcode's work, done natively (the DSP itself is never emulated). The AX library
// runs recompiled and sends a command list every 5 ms audio frame (src/runtime/dsp.cpp hands it
// here). Each list mixes one frame of 160 samples at 32 kHz:
//   0000 SETUP addr        initial values/ramps of the nine mix buses (main, aux A, aux B; L/R/S)
//   0007 SET_LR addr       main L/R from a 32-bit buffer
//   0002 PB_ADDR addr      first voice parameter block (linked through PB.next)
//   0003 PROCESS           mix every running voice, 1 ms at a time, and write its state back
//   0004/0005 MIX_AUXA/B w r  aux bus out to the CPU (effects), the CPU's result added to main
//   0006 UPLOAD_LRS addr   main L/R/S out
//   0009 MIX_AUXB_NOWRITE r  aux B result added to main
//   000D MORE addr size    continue with another list
//   000E OUTPUT s out      main surround out (32-bit) and the stereo frame for the AI (16-bit R,L)
//   000F END
// Voices read their samples from ARAM through the accelerator (4-bit ADPCM, 16-bit or 8-bit PCM),
// are resampled, shaped by the volume envelope and mixed with per-bus volume ramps. The voice's
// position, decoder state and running flag go back to the parameter block: the game's streaming
// (ADX) refills its ARAM ring buffer by watching them.
#include "runtime/runtime.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#if defined(__vita__)
#include <arm_neon.h>
#include <psp2/kernel/processmgr.h>
#endif

namespace rt {

#if defined(__vita__)
extern std::atomic<u64> g_profAxUs;
#endif

u8* aramPtr(u32 a);  // src/runtime/hle_hw.cpp
u64 gxFrames();     // src/runtime/gx.cpp

namespace {
constexpr u32 kSpms = 32;           // samples per millisecond
constexpr u32 kFrame = kSpms * 5;   // one 5 ms frame
constexpr u32 kAramMask = 0xFFFFFFu;

inline u16 loadBe16(const u8* p) {
    u16 v;
    std::memcpy(&v, p, 2);
    return __builtin_bswap16(v);
}
inline u32 loadBe32(const u8* p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
inline void storeBe16(u8* p, u16 v) {
    v = __builtin_bswap16(v);
    std::memcpy(p, &v, 2);
}
inline void storeBe32(u8* p, u32 v) {
    v = __builtin_bswap32(v);
    std::memcpy(p, &v, 4);
}
inline bool isMem1Block(u32 addr, u32 bytes) {
    return ((addr >> 25) == 0x40u) && ((addr & 0x01FFFFFFu) + bytes <= kHostMemSize);
}

enum Bus { MAIN_L, MAIN_R, MAIN_S, AUXA_L, AUXA_R, AUXA_S, AUXB_L, AUXB_R, AUXB_S, kBuses };
s32 s_bus[kBuses][kFrame];

// Parameter block (AXPB), in 16-bit words.
enum : u32 {
    PB_NEXT = 0,
    PB_SRC_TYPE = 4,
    PB_MIXER_CONTROL = 6,
    PB_RUNNING = 7,
    PB_IS_STREAM = 8,
    PB_MIXER = 9,     // volume/delta pairs: L, R, AL, AR, BL, BR, BS, S, AS
    PB_UPDATES = 34,  // 5 per-ms update counts, then the address of the (word, value) pairs
    PB_DPOP = 41,     // L, AL, BL, R, AR, BR, S, AS, BS
    PB_VOL = 50,      // envelope: volume, delta
    PB_LOOPING = 55,
    PB_FORMAT = 56,
    PB_LOOP_ADDR = 57,
    PB_END_ADDR = 59,
    PB_CUR_ADDR = 61,
    PB_COEFS = 63,  // 16 ADPCM coefficients, gain, pred/scale, yn1, yn2
    PB_PRED_SCALE = 80,
    PB_YN1 = 81,
    PB_YN2 = 82,
    PB_RATIO = 83,  // 16.16 resampling ratio
    PB_FRAC = 85,
    PB_LAST = 86,   // the resampler's last 4 input samples
    PB_LOOP_PRED_SCALE = 90,
    PB_LOOP_YN1 = 91,
    PB_LOOP_YN2 = 92,
    kPbWords = 96,
};

struct Voice {
    u16 w[kPbWords];
    u32 get32(u32 i) const { return u32(w[i]) << 16 | w[i + 1]; }
    void set32(u32 i, u32 v) { w[i] = u16(v >> 16), w[i + 1] = u16(v); }
};

// The accelerator: reads one sample at the voice's current address and handles the loop/end.
struct Accelerator {
    Voice& v;
    const u8* const aram;
    u32 cur, end, loop, format, adpcmStep;
    s32 yn1, yn2;
    u32 predScale;
    s32 adpcmScale = 1, adpcmC1 = 0, adpcmC2 = 0;
    bool stopped = false;

    void updateAdpcmPred() {
        adpcmScale = 1 << (predScale & 15u);
        const u32 ci = (predScale >> 4) & 7u;
        adpcmC1 = s16(v.w[PB_COEFS + ci * 2]);
        adpcmC2 = s16(v.w[PB_COEFS + ci * 2 + 1]);
    }

    explicit Accelerator(Voice& voice)
        : v(voice), aram(aramPtr(0)), cur(voice.get32(PB_CUR_ADDR)), end(voice.get32(PB_END_ADDR)),
          loop(voice.get32(PB_LOOP_ADDR)), format(voice.w[PB_FORMAT]),
          adpcmStep((end & 15u) == 0u ? 1u : (end & 15u) == 1u ? 0u : 2u),
          yn1(s16(voice.w[PB_YN1])), yn2(s16(voice.w[PB_YN2])),
          predScale(voice.w[PB_PRED_SCALE]) {
        if (format == 0x00u) updateAdpcmPred();
    }

    s16 next() {
        if (stopped) return 0;
        s32 val = 0;
        u32 step;
        switch (format) {
        case 0x00: {  // 4-bit ADPCM: 8-byte frames of a pred/scale byte and 14 nibbles
            if ((cur & 15u) == 0u) {
                predScale = aram[((cur & ~15u) >> 1) & kAramMask];
                updateAdpcmPred();
                cur += 2u;
            }
            step = adpcmStep;
            const u8 byte = aram[(cur >> 1) & kAramMask];
            s32 nib = (cur & 1u) ? (byte & 15u) : (byte >> 4);
            if (nib >= 8) nib -= 16;
            val = std::clamp(adpcmScale * nib + ((0x400 + adpcmC1 * yn1 + adpcmC2 * yn2) >> 11), -0x7FFF, 0x7FFF);
            break;
        }
        case 0x0A: {  // 16-bit PCM (word addresses)
            const u32 byteOff = (cur * 2u) & kAramMask;
            const u8* p = &aram[byteOff];
            val = s16(p[0] << 8 | p[1]);
            step = 2u;
            break;
        }
        case 0x19:  // 8-bit PCM
            val = s8(aram[cur & kAramMask]) << 8;
            step = 1u;
            break;
        default: stopped = true; return 0;
        }
        yn2 = yn1;
        yn1 = val;
        cur++;
        if (cur == end + step - 1u) {
            cur = loop;
            if (v.w[PB_LOOPING]) {
                predScale = v.w[PB_LOOP_PRED_SCALE];
                if (format == 0x00u) updateAdpcmPred();
                if (!v.w[PB_IS_STREAM]) {
                    yn1 = s16(v.w[PB_LOOP_YN1]);
                    yn2 = s16(v.w[PB_LOOP_YN2]);
                }
            } else {
                v.w[PB_RUNNING] = 0;  // a one-shot voice ends
                stopped = true;
            }
        }
        return s16(val);
    }

    void store() {
        v.set32(PB_CUR_ADDR, cur);
        v.w[PB_YN1] = u16(yn1);
        v.w[PB_YN2] = u16(yn2);
        v.w[PB_PRED_SCALE] = u16(predScale);
    }
};

// One millisecond of input, resampled to 32 kHz: 0 polyphase (its coefficient table lives in the
// DSP ROM; linear stands in), 1 linear, 2 none.
void readInput(Voice& v, s16* out, u32 count) {
    Accelerator acc(v);
    s16* last = reinterpret_cast<s16*>(&v.w[PB_LAST]);
    const u32 ratio = v.get32(PB_RATIO);
    if (v.w[PB_SRC_TYPE] == 2) {
        for (u32 i = 0; i < count; i++) out[i] = acc.next();
        for (u32 i = 0; i < 4; i++) last[i] = out[count - 4 + i];
    } else {
        u32 pos = v.w[PB_FRAC];
        for (u32 i = 0; i < count; i++) {
            for (u32 n = pos >> 16; n; n--) {
                last[0] = last[1], last[1] = last[2], last[2] = last[3];
                last[3] = acc.next();
            }
            pos &= 0xFFFF;
            out[i] = s16(last[2] + ((s32(last[3]) - last[2]) * s32(pos) >> 16));
            pos += ratio;
        }
        v.w[PB_FRAC] = u16(pos & 0xFFFF);
        // Whole samples still owed carry over in the position (ratios above 1).
        for (u32 n = pos >> 16; n; n--) {
            last[0] = last[1], last[1] = last[2], last[2] = last[3];
            last[3] = acc.next();
        }
    }
    acc.store();
}

void mixInto(s32* bus, const s16* in, u32 count, u16* vol, u16* dpop, bool ramp) {
    u16 volume = vol[0];
    s32 lastS = 0;
    if (!ramp) {
        if (volume == 0u) {
            if (count > 0) *dpop = 0u;
            return;
        }
        const s32 ivol = s32(volume);
#if defined(__vita__)
        if (count >= 8u && ivol <= 32767) {
            const int32x4_t vVol = vdupq_n_s32(ivol);
            const int32x4_t vMin = vdupq_n_s32(-32767);
            const int32x4_t vMax = vdupq_n_s32(32767);
            u32 i = 0;
            for (; i + 8u <= count; i += 8u) {
                const int16x8_t s16v = vld1q_s16(in + i);
                int32x4_t lo = vshrq_n_s32(vmulq_s32(vmovl_s16(vget_low_s16(s16v)), vVol), 15);
                int32x4_t hi = vshrq_n_s32(vmulq_s32(vmovl_s16(vget_high_s16(s16v)), vVol), 15);
                lo = vminq_s32(vmaxq_s32(lo, vMin), vMax);
                hi = vminq_s32(vmaxq_s32(hi, vMin), vMax);
                vst1q_s32(bus + i + 0u, vaddq_s32(vld1q_s32(bus + i + 0u), lo));
                vst1q_s32(bus + i + 4u, vaddq_s32(vld1q_s32(bus + i + 4u), hi));
                lastS = vgetq_lane_s32(hi, 3);
            }
            for (; i < count; i++) {
                lastS = std::clamp((s32(in[i]) * ivol) >> 15, -32767, 32767);
                bus[i] += lastS;
            }
            *dpop = u16(lastS);
            return;
        }
#endif
        for (u32 i = 0; i < count; i++) {
            lastS = std::clamp((s32(in[i]) * ivol) >> 15, -32767, 32767);
            bus[i] += lastS;
        }
        if (count > 0) *dpop = u16(lastS);
        return;
    }
    const s16 delta = s16(vol[1]);
    for (u32 i = 0; i < count; i++) {
        lastS = std::clamp((s32(in[i]) * s32(volume)) >> 15, -32767, 32767);
        bus[i] += lastS;
        volume = u16(volume + delta);
    }
    if (count > 0) *dpop = u16(lastS);
    vol[0] = volume;
}

void processVoice(Voice& v, u32 offset) {
    s16 in[kSpms];
    readInput(v, in, kSpms);
    // Volume envelope.
    u16 env = v.w[PB_VOL];
    const s16 envDelta = s16(v.w[PB_VOL + 1]);
    if (envDelta == 0) {
        if (env == 0u) {
            std::memset(in, 0, sizeof(in));
        } else if (env != 0x8000u) {
            const s32 ienv = s32(env);
            for (u32 i = 0; i < kSpms; i++) {
                in[i] = s16(std::clamp((s32(in[i]) * ienv) >> 15, -32767, 32767));
            }
        }
    } else {
        for (u32 i = 0; i < kSpms; i++) {
            in[i] = s16(std::clamp((s32(in[i]) * s32(env)) >> 15, -32767, 32767));
            env = u16(env + envDelta);
        }
        v.w[PB_VOL] = env;
    }
    // Mixer control (early AX microcode): main L/R always; 1 aux A, 2 aux B, 4 surround, 8 ramps.
    const u32 mc = v.w[PB_MIXER_CONTROL];
    const bool auxA = mc & 1, auxB = mc & 2, sur = mc & 4, ramp = mc & 8;
    u16* m = &v.w[PB_MIXER];
    u16* d = &v.w[PB_DPOP];
    mixInto(s_bus[MAIN_L] + offset, in, kSpms, m + 0, d + 0, ramp);
    mixInto(s_bus[MAIN_R] + offset, in, kSpms, m + 2, d + 3, ramp);
    if (sur) mixInto(s_bus[MAIN_S] + offset, in, kSpms, m + 14, d + 6, ramp);
    if (auxA) {
        mixInto(s_bus[AUXA_L] + offset, in, kSpms, m + 4, d + 1, ramp);
        mixInto(s_bus[AUXA_R] + offset, in, kSpms, m + 6, d + 4, ramp);
        if (sur) mixInto(s_bus[AUXA_S] + offset, in, kSpms, m + 16, d + 7, ramp);
    }
    if (auxB) {
        mixInto(s_bus[AUXB_L] + offset, in, kSpms, m + 8, d + 2, ramp);
        mixInto(s_bus[AUXB_R] + offset, in, kSpms, m + 10, d + 5, ramp);
        if (sur) mixInto(s_bus[AUXB_S] + offset, in, kSpms, m + 12, d + 8, ramp);
    }
}

void processVoices(u32 pb) {
    static u32 s_frame = 0;
    static const u32 s_logEvery = std::getenv("SA2_AX_VOICES") ? u32(std::atoi(std::getenv("SA2_AX_VOICES"))) : 0;
    static const bool s_starts = std::getenv("SA2_AX_STARTS") != nullptr;
    const bool logNow = s_logEvery && ++s_frame % s_logEvery == 0;
    for (u32 n = 0; pb && n < 256; n++) {
        const bool inMem1 = isMem1Block(pb, kPbWords * 2u);
        u8* p = inMem1 ? (g_mem + (pb & 0x01FFFFFFu)) : nullptr;
        if (p && !logNow && !s_starts) {
            const u16 running = loadBe16(p + PB_RUNNING * 2u);
            if (running == 0u) {
                const u16 uSum = loadBe16(p + (PB_UPDATES + 0u) * 2u) |
                                 loadBe16(p + (PB_UPDATES + 1u) * 2u) |
                                 loadBe16(p + (PB_UPDATES + 2u) * 2u) |
                                 loadBe16(p + (PB_UPDATES + 3u) * 2u) |
                                 loadBe16(p + (PB_UPDATES + 4u) * 2u);
                if (uSum == 0u) {
                    pb = loadBe32(p + PB_NEXT * 2u);
                    continue;
                }
            }
        }
        Voice v;
        if (p) {
#if defined(__vita__)
            u8* dst = reinterpret_cast<u8*>(v.w);
            for (u32 i = 0; i < kPbWords * 2u; i += 16u) {
                vst1q_u8(dst + i, vrev16q_u8(vld1q_u8(p + i)));
            }
#else
            for (u32 i = 0; i < kPbWords; i++) v.w[i] = loadBe16(p + i * 2u);
#endif
        } else {
            for (u32 i = 0; i < kPbWords; i++) v.w[i] = u16(rd16(pb + i * 2u));
        }
        if (logNow && v.w[PB_RUNNING]) {
            char mix[160] = "";
            for (u32 i = 0; i < 18; i++) std::snprintf(mix + i * 5, 6, "%04X ", v.w[PB_MIXER + i]);
            const u32 cur = v.get32(PB_CUR_ADDR);
            log("[ax] voice %08X fmt %02X stream %u mc %04X ratio %08X env %04X loop %08X end %08X cur %08X "
                "data %04X %04X %04X %04X upd %u/%u/%u/%u/%u mixer %s\n",
                pb, v.w[PB_FORMAT], v.w[PB_IS_STREAM], v.w[PB_MIXER_CONTROL], v.get32(PB_RATIO), v.w[PB_VOL],
                v.get32(PB_LOOP_ADDR), v.get32(PB_END_ADDR), cur, rd16(0) * 0 + (aramPtr(cur * 2)[0] << 8 | aramPtr(cur * 2)[1]),
                aramPtr(cur * 2 + 2)[0] << 8 | aramPtr(cur * 2 + 3)[0], aramPtr(cur * 2 + 64)[0] << 8 | aramPtr(cur * 2 + 65)[0],
                aramPtr(cur * 2 + 512)[0] << 8 | aramPtr(cur * 2 + 513)[0], v.w[PB_UPDATES], v.w[PB_UPDATES + 1],
                v.w[PB_UPDATES + 2], v.w[PB_UPDATES + 3], v.w[PB_UPDATES + 4], mix);
        }
        // SA2_AX_STARTS: each voice start, with the game frame it came on (stream timing checks).
        if (s_starts) {
            static std::unordered_map<u32, u16> s_wasRunning;
            u16& was = s_wasRunning[pb];
            if (v.w[PB_RUNNING] && !was)
                log("[ax] frame %llu: voice %08X starts (fmt %02X stream %u ratio %08X cur %08X loop %08X)\n",
                    (unsigned long long)gxFrames(), pb, v.w[PB_FORMAT], v.w[PB_IS_STREAM], v.get32(PB_RATIO),
                    v.get32(PB_CUR_ADDR), v.get32(PB_LOOP_ADDR));
            was = v.w[PB_RUNNING];
        }
        const u32 updates = v.get32(PB_UPDATES + 5);
        const u32 totalUpd = v.w[PB_UPDATES] + v.w[PB_UPDATES + 1] + v.w[PB_UPDATES + 2] + v.w[PB_UPDATES + 3] + v.w[PB_UPDATES + 4];
        const u8* updPtr = (totalUpd && isMem1Block(updates, totalUpd * 4u)) ? (g_mem + (updates & 0x01FFFFFFu)) : nullptr;
        u32 first = 0;
        for (u32 ms = 0; ms < 5; ms++) {
            // Parameter updates the CPU scheduled for this millisecond: (word index, value) pairs.
            const u32 count = v.w[PB_UPDATES + ms];
            for (u32 k = first; k < first + count; k++) {
                const u32 idx = updPtr ? loadBe16(updPtr + k * 4u) : rd16(updates + k * 4u);
                if (idx < kPbWords) v.w[idx] = updPtr ? loadBe16(updPtr + k * 4u + 2u) : u16(rd16(updates + k * 4u + 2u));
            }
            first += count;
            if (v.w[PB_RUNNING] == 1) processVoice(v, ms * kSpms);
        }
        if (p) {
#if defined(__vita__)
            const u8* src = reinterpret_cast<const u8*>(v.w);
            for (u32 i = 0; i < kPbWords * 2u; i += 16u) {
                vst1q_u8(p + i, vrev16q_u8(vld1q_u8(src + i)));
            }
#else
            for (u32 i = 0; i < kPbWords; i++) storeBe16(p + i * 2u, v.w[i]);
#endif
        } else {
            for (u32 i = 0; i < kPbWords; i++) wr16(pb + i * 2u, v.w[i]);
        }
        pb = v.get32(PB_NEXT);
    }
}

void readBuses(u32 addr, std::initializer_list<Bus> buses, bool add) {
    if (isMem1Block(addr, u32(buses.size()) * kFrame * 4u)) {
        const u8* p = g_mem + (addr & 0x01FFFFFFu);
        for (Bus b : buses) {
            if (add) {
                for (u32 i = 0; i < kFrame; i++, p += 4) s_bus[b][i] += s32(loadBe32(p));
            } else {
                for (u32 i = 0; i < kFrame; i++, p += 4) s_bus[b][i] = s32(loadBe32(p));
            }
        }
        return;
    }
    for (Bus b : buses)
        for (u32 i = 0; i < kFrame; i++, addr += 4) s_bus[b][i] = (add ? s_bus[b][i] : 0) + s32(rd32(addr));
}
void writeBuses(u32 addr, std::initializer_list<Bus> buses) {
    if (isMem1Block(addr, u32(buses.size()) * kFrame * 4u)) {
        u8* p = g_mem + (addr & 0x01FFFFFFu);
        for (Bus b : buses)
            for (u32 i = 0; i < kFrame; i++, p += 4) storeBe32(p, u32(s_bus[b][i]));
        return;
    }
    for (Bus b : buses)
        for (u32 i = 0; i < kFrame; i++, addr += 4) wr32(addr, u32(s_bus[b][i]));
}
void axCommandListImpl(u32 addr, u32 size) {
    u32 pb = 0;
    const u32 limit = addr + size * 2;
    auto arg32 = [&] {
        const u32 v = u32(rd16(addr)) << 16 | rd16(addr + 2);
        addr += 4;
        return v;
    };
    for (u32 guard = 0; guard < 4096; guard++) {
        if (addr >= limit) return;
        const u32 cmd = rd16(addr);
        addr += 2;
        switch (cmd) {
        case 0x00: {  // SETUP: per bus, a 32-bit start value and a 16-bit per-sample delta
            const u32 init = arg32();
            const u8* ip = isMem1Block(init, kBuses * 6u) ? (g_mem + (init & 0x01FFFFFFu)) : nullptr;
            for (u32 b = 0; b < kBuses; b++) {
                s32 val = ip ? s32(loadBe32(ip + b * 6u)) : s32(u32(rd16(init + b * 6)) << 16 | rd16(init + b * 6 + 2));
                const s16 delta = ip ? s16(loadBe16(ip + b * 6u + 4u)) : s16(rd16(init + b * 6 + 4));
                for (u32 i = 0; i < kFrame; i++, val += delta) s_bus[b][i] = val;
            }
            break;
        }
        case 0x02: pb = arg32(); break;
        case 0x03: processVoices(pb); break;
        case 0x04:
        case 0x05: {
            const u32 out = arg32(), in = arg32();
            const bool a = cmd == 0x04;
            if (out) writeBuses(out, a ? std::initializer_list<Bus>{AUXA_L, AUXA_R, AUXA_S} : std::initializer_list<Bus>{AUXB_L, AUXB_R, AUXB_S});
            readBuses(in, {MAIN_L, MAIN_R, MAIN_S}, true);
            break;
        }
        case 0x06: writeBuses(arg32(), {MAIN_L, MAIN_R, MAIN_S}); break;
        case 0x07: {  // SET_LR
            u32 src = arg32();
            if (isMem1Block(src, kFrame * 4u)) {
                const u8* p = g_mem + (src & 0x01FFFFFFu);
                for (u32 i = 0; i < kFrame; i++, p += 4) {
                    s_bus[MAIN_L][i] = s_bus[MAIN_R][i] = s32(loadBe32(p));
                    s_bus[MAIN_S][i] = 0;
                }
            } else {
                for (u32 i = 0; i < kFrame; i++, src += 4) {
                    s_bus[MAIN_L][i] = s_bus[MAIN_R][i] = s32(rd32(src));
                    s_bus[MAIN_S][i] = 0;
                }
            }
            break;
        }
        case 0x09: readBuses(arg32(), {MAIN_L, MAIN_R, MAIN_S}, true); break;
        case 0x0A: addr += 4; break;  // compressor table address
        case 0x0D: {                  // MORE
            const u32 next = arg32(), words = rd16(addr);
            axCommandListImpl(next, words);
            return;
        }
        case 0x0E: {  // OUTPUT: surround (32-bit), then the AI frame, 16-bit right/left pairs
            const u32 sur = arg32(), out = arg32();
            writeBuses(sur, {MAIN_S});
            if (isMem1Block(out, kFrame * 4u)) {
                u8* op = g_mem + (out & 0x01FFFFFFu);
                for (u32 i = 0; i < kFrame; i++, op += 4) {
                    storeBe16(op + 0, u16(std::clamp(s_bus[MAIN_R][i], -32767, 32767)));
                    storeBe16(op + 2, u16(std::clamp(s_bus[MAIN_L][i], -32767, 32767)));
                }
            } else {
                for (u32 i = 0; i < kFrame; i++) {
                    wr16(out + i * 4, u16(std::clamp(s_bus[MAIN_R][i], -32767, 32767)));
                    wr16(out + i * 4 + 2, u16(std::clamp(s_bus[MAIN_L][i], -32767, 32767)));
                }
            }
            break;
        }
        case 0x0F: return;
        default: {
            static int s_warned = 0;
            if (s_warned++ < 5) log("[ax] unknown command %04X; rest of the list skipped\n", cmd);
            return;
        }
        }
    }
}
}  // namespace

void axCommandList(u32 addr, u32 size) {
#if defined(__vita__)
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
    axCommandListImpl(addr, size);
    g_profAxUs.fetch_add(sceKernelGetProcessTimeWide() - t0, std::memory_order_relaxed);
#else
    axCommandListImpl(addr, size);
#endif
}

}  // namespace rt
