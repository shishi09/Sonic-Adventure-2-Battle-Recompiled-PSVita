// PS Vita native 32 kHz stereo SceAudio backend for Sonic Adventure 2: Battle Recompiled.
// Receives GameCube AI DMA blocks (32 kHz, 16-bit big-endian right/left stereo pairs) from
// src/runtime/hle_hw.cpp without blocking, buffers them in a 128 ms ring buffer, and drains them
// on a dedicated high-priority Vita thread to sceAudioOutOutput().
#include "runtime/runtime.h"
#include "runtime/gx.h"
#include "vita/vita_menu_sfx.h"

#include <psp2/audioout.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

namespace rt {

void audioShutdown();

namespace {

constexpr u32 kSampleRate = 32000;
constexpr u32 kOutFrames = 512;      // 16.0 ms @ 32 kHz (multiple of SCE_AUDIO_MIN_LEN = 64)
constexpr u32 kOutFrames48 = 768;    // 16.0 ms @ 48 kHz (exact 3:2 fallback if BGM port is busy)
constexpr u32 kRingFrames = 8192;    // 256 ms @ 32 kHz (power of 2)
constexpr u32 kRingMask = kRingFrames - 1;
constexpr u32 kTargetFrames = 2048;  // 64 ms steady-state target (centers buffer against clock drift)
constexpr u32 kDriftBand = 768;      // +/-24 ms deadband before imperceptible +/-0.195% rate nudge
constexpr u32 kPreRollFrames = 2048; // 64 ms cushion after underrun to prevent stutter loops
constexpr u32 kDropTarget = 2048;    // 64 ms target kept when trimming oldest frames on overflow
constexpr u32 kRampFrames = 64;      // 2 ms micro-ramp on underrun/resume/repeat (eliminates pops)

std::mutex s_ringMu;
s16 s_ring[kRingFrames * 2];         // interleaved stereo [L, R] at 32 kHz
u32 s_readIdx = 0;                   // monotonic frame counter (masked with kRingMask)
u32 s_writeIdx = 0;                  // monotonic frame counter (avail = s_writeIdx - s_readIdx)
bool s_priming = true;               // waiting for pre-roll cushion before playback resumes
bool s_needFadeIn = false;           // apply 2 ms fade-in on next active chunk
s16 s_prevOutSample[2] = {0, 0};     // last consumed input frame for C0-continuous micro-resampling
s16 s_lastPushSample[2] = {0, 0};    // last pushed sample for smooth silence fade-out on late DMA
bool s_lastPushWasSilence = true;

// 64-byte aligned double buffers for SceAudio DMA safety (largest size fits 768 stereo frames).
alignas(64) s16 s_outBuf[2][kOutFrames48 * 2];
alignas(64) s16 s_chunk32[kOutFrames * 2];
alignas(64) s16 s_inScratch[(kOutFrames + 2) * 2];  // holds up to 513 input frames for +0.195% nudge

int s_port = -1;
bool s_use48kFallback = false;
pthread_t s_thread{};
bool s_threadStarted = false;
std::atomic<bool> s_running{false};
std::atomic<bool> s_active{false};
std::atomic<bool> s_suspended{false};
MenuSfxPlayer s_menuSfx;             // Wave 98
std::atomic<int> s_beep{-1};         // co-op chat chime sample index (-1: none)

u32 s_underruns = 0;
u32 s_overflows = 0;
u32 s_pushes = 0;

// Wave 62 (config.ini audio_dump = N seconds): the last N seconds of what the speaker got (32 kHz
// stereo, after the ring, the drift nudge and the underrun fades), plus markers for the audio
// events, written as ux0:data/sa2b/audio_dump.wav / .txt at the clean exit for offline click hunting.
s16* s_dumpBuf = nullptr;            // interleaved stereo ring, s_dumpFrames frames
u32 s_dumpFrames = 0;
std::atomic<u64> s_dumpPos{0};       // frames recorded so far (monotonic)
std::atomic<bool> s_dumpOn{false};
struct DumpMark {
    u64 pos;
    char code;
};
constexpr u32 kDumpMarks = 4096;
DumpMark s_dumpMarks[kDumpMarks];
std::atomic<u32> s_dumpMarkIdx{0};

void dumpMarkAt(u64 pos, char code) {
    const u32 i = s_dumpMarkIdx.fetch_add(1, std::memory_order_relaxed);
    s_dumpMarks[i % kDumpMarks] = {pos, code};
}

void dumpRecord(const s16* frames32, u32 count) {
    if (!s_dumpOn.load(std::memory_order_acquire)) return;
    const u64 pos = s_dumpPos.load(std::memory_order_relaxed);
    const u32 at = u32(pos % s_dumpFrames);
    const u32 first = std::min(count, s_dumpFrames - at);
    std::memcpy(s_dumpBuf + size_t(at) * 2u, frames32, size_t(first) * 4u);
    if (count > first) std::memcpy(s_dumpBuf, frames32 + size_t(first) * 2u, size_t(count - first) * 4u);
    s_dumpPos.store(pos + count, std::memory_order_release);
}

// Short two-note chime (matches src/runtime/audio.cpp).
void mixBeep(s16* buf, u32 frames) {
    int at = s_beep.load(std::memory_order_relaxed);
    if (at < 0) return;
    constexpr int kNote = 32000 * 7 / 100;  // 70 ms per note
    for (u32 i = 0; i < frames && at < 2 * kNote; i++, at++) {
        const int inNote = at % kNote;
        const float env = std::min(1.f, inNote / 160.f) * (1.f - float(inNote) / kNote);
        const float hz = at < kNote ? 1046.5f : 1568.f;  // C6, then G6
        const int v = int(std::sin(6.2831853f * hz * float(at) / 32000.f) * 7000.f * env);
        for (int ch = 0; ch < 2; ch++) {
            buf[i * 2 + ch] = s16(std::clamp(int(buf[i * 2 + ch]) + v, -32768, 32767));
        }
    }
    s_beep.store(at < 2 * kNote ? at : -1, std::memory_order_relaxed);
}

void applyPortVolume(int port, float volume) {
    if (port < 0) return;
    const float clamped = std::clamp(volume, 0.0f, 1.0f);
    const int vol = std::clamp(int(std::lround(clamped * float(SCE_AUDIO_OUT_MAX_VOL))),
                               0, int(SCE_AUDIO_OUT_MAX_VOL));
    int vols[2] = {vol, vol};
    const auto flags = static_cast<SceAudioOutChannelFlag>(
        SCE_AUDIO_VOLUME_FLAG_L_CH | SCE_AUDIO_VOLUME_FLAG_R_CH);
    sceAudioOutSetVolume(port, flags, vols);
}

void ringReadFrames(s16* dst, u32 count) {
    const u32 pos = s_readIdx & kRingMask;
    const u32 first = std::min(count, kRingFrames - pos);
    std::memcpy(dst, &s_ring[pos * 2], first * 4);
    if (count > first) {
        std::memcpy(dst + first * 2, &s_ring[0], (count - first) * 4);
    }
    s_readIdx += count;
}

void ringWriteFrames(const s16* src, u32 count) {
    const u32 pos = s_writeIdx & kRingMask;
    const u32 first = std::min(count, kRingFrames - pos);
    std::memcpy(&s_ring[pos * 2], src, first * 4);
    if (count > first) {
        std::memcpy(&s_ring[0], src + first * 2, (count - first) * 4);
    }
    s_writeIdx += count;
}

// C0-continuous linear resampler mapping `inCount` stereo frames (511, 512, or 513) into `kOutFrames` (512).
// Uses `prevSample` as sample index -1 so chunk boundaries stay 100% click-free even when nudging +/-0.195%.
void resampleChunk(const s16* in, u32 inCount, s16* out, s16 prevSample[2]) {
    if (inCount == kOutFrames) {
        std::memcpy(out, in, kOutFrames * 4);
    } else {
        // Fixed-point 16.16 phase step: t goes from step (i=0) to inCount (i=511),
        // where t=0 corresponds to prevSample and t=k (1..inCount) corresponds to in[k-1].
        const u32 step = (inCount << 16) / kOutFrames;
        u32 pos = 0;
        for (u32 i = 0; i < kOutFrames; i++) {
            pos += step;
            const u32 idx = pos >> 16;
            const int frac = int(pos & 0xFFFFu);
            const s16* a = (idx == 0) ? prevSample : &in[(idx - 1) * 2];
            const s16* b = (idx < inCount) ? &in[idx * 2] : &in[(inCount - 1) * 2];
            out[i * 2 + 0] = s16(int(a[0]) + (((int(b[0]) - int(a[0])) * frac) >> 16));
            out[i * 2 + 1] = s16(int(a[1]) + (((int(b[1]) - int(a[1])) * frac) >> 16));
        }
    }
    prevSample[0] = in[(inCount - 1) * 2 + 0];
    prevSample[1] = in[(inCount - 1) * 2 + 1];
}

// Exact 32 kHz -> 48 kHz (2:3) linear upsampler used only if the Vita BGM port is unavailable.
void upsample32to48(const s16* in512, s16* out768, s16 prev[2]) {
    int pL = prev[0];
    int pR = prev[1];
    for (u32 i = 0; i < kOutFrames / 2; i++) {
        const int aL = in512[(2 * i) * 2 + 0];
        const int aR = in512[(2 * i) * 2 + 1];
        const int bL = in512[(2 * i + 1) * 2 + 0];
        const int bR = in512[(2 * i + 1) * 2 + 1];

        const u32 o = i * 3;
        out768[(o + 0) * 2 + 0] = s16((pL + 2 * aL) / 3);
        out768[(o + 0) * 2 + 1] = s16((pR + 2 * aR) / 3);
        out768[(o + 1) * 2 + 0] = s16((2 * aL + bL) / 3);
        out768[(o + 1) * 2 + 1] = s16((2 * aR + bR) / 3);
        out768[(o + 2) * 2 + 0] = s16(bL);
        out768[(o + 2) * 2 + 1] = s16(bR);

        pL = bL;
        pR = bR;
    }
    prev[0] = s16(pL);
    prev[1] = s16(pR);
}

void* audioThreadFunc(void*) {
    // Highest-priority Vita user thread on Core 0 so GX prep on Core 2 never starves audio.
    sceKernelChangeThreadCpuAffinityMask(0, 0x10000);
    sceKernelChangeThreadPriority(0, 64);

    u32 bufIdx = 0;
    s16 prev48[2] = {0, 0};

    while (s_running.load(std::memory_order_acquire)) {
        s16* dst32 = s_use48kFallback ? s_chunk32 : s_outBuf[bufIdx];

        if (s_suspended.load(std::memory_order_acquire)) {
            std::memset(dst32, 0, kOutFrames * 4);
            s16* outPtr = dst32;
            if (s_use48kFallback) {
                outPtr = s_outBuf[bufIdx];
                std::memset(outPtr, 0, kOutFrames48 * 4);
                prev48[0] = prev48[1] = 0;
            }
            const int rc = sceAudioOutOutput(s_port, outPtr);
            if (rc < 0 && s_running.load(std::memory_order_relaxed)) {
                sceKernelDelayThread(4000);
            }
            bufIdx ^= 1u;
            continue;
        }

        {
            std::lock_guard<std::mutex> lk(s_ringMu);
            const u32 avail = s_writeIdx - s_readIdx;

            if (s_priming) {
                if (avail >= kPreRollFrames) {
                    s_priming = false;
                    s_needFadeIn = true;
                } else {
                    std::memset(dst32, 0, kOutFrames * 4);
                }
            }

            if (!s_priming) {
                // Imperceptible +/-0.195% adaptive rate nudge keeps the ring buffer centered near 64 ms,
                // preventing gradual clock-drift underruns or overflow jumps over long sessions.
                u32 wantIn = kOutFrames;
                if (avail > kTargetFrames + kDriftBand && avail >= kOutFrames + 1) {
                    wantIn = kOutFrames + 1;
                } else if (avail < kTargetFrames - kDriftBand && avail >= kOutFrames - 1) {
                    wantIn = kOutFrames - 1;
                }

                if (avail >= wantIn) {
                    ringReadFrames(s_inScratch, wantIn);
                    resampleChunk(s_inScratch, wantIn, dst32, s_prevOutSample);
                    if (s_needFadeIn) {
                        for (u32 i = 0; i < kRampFrames; i++) {
                            const int num = int(i);
                            dst32[i * 2 + 0] = s16((int(dst32[i * 2 + 0]) * num) / int(kRampFrames));
                            dst32[i * 2 + 1] = s16((int(dst32[i * 2 + 1]) * num) / int(kRampFrames));
                        }
                        s_needFadeIn = false;
                    }
                } else {
                    // Underrun: play remaining frames with a brief fade-out, pad cleanly with silence,
                    // and re-prime the cushion so recovery produces a single clean gap rather than crackle.
                    if (avail > 0) {
                        ringReadFrames(dst32, avail);
                        const u32 ramp = std::min(avail, kRampFrames);
                        const u32 start = avail - ramp;
                        for (u32 i = 0; i < ramp; i++) {
                            const int num = int(ramp - 1 - i);
                            const u32 idx = start + i;
                            dst32[idx * 2 + 0] = s16((int(dst32[idx * 2 + 0]) * num) / int(ramp));
                            dst32[idx * 2 + 1] = s16((int(dst32[idx * 2 + 1]) * num) / int(ramp));
                        }
                    }
                    std::memset(dst32 + avail * 2, 0, (kOutFrames - avail) * 4);
                    s_prevOutSample[0] = 0;
                    s_prevOutSample[1] = 0;
                    s_priming = true;
                    s_underruns++;
                    if (s_dumpOn.load(std::memory_order_relaxed)) dumpMarkAt(s_dumpPos.load(std::memory_order_relaxed) + avail, 'U');
                }
            }
        }

        s_menuSfx.mix(dst32, kOutFrames);  // Wave 98: after the ring, heard even when the game sends nothing
        dumpRecord(dst32, kOutFrames);
        s16* outPtr = dst32;
        if (s_use48kFallback) {
            outPtr = s_outBuf[bufIdx];
            upsample32to48(dst32, outPtr, prev48);
        }

        const int rc = sceAudioOutOutput(s_port, outPtr);
        if (rc < 0 && s_running.load(std::memory_order_relaxed)) {
            sceKernelDelayThread(4000);
        }
        bufIdx ^= 1u;
    }

    return nullptr;
}

}  // namespace

// Wave 62 (audio_dump): marker from the AI thread, placed where the block it is about to push will
// be heard (output position + what the ring already holds).
void audioDumpMark(char code) {
    if (!s_dumpOn.load(std::memory_order_relaxed)) return;
    u32 avail = 0;
    {
        std::lock_guard<std::mutex> lk(s_ringMu);
        avail = s_writeIdx - s_readIdx;
    }
    dumpMarkAt(s_dumpPos.load(std::memory_order_relaxed) + avail, code);
}

void audioDumpConfigure(int seconds) {
    if (seconds <= 0 || s_dumpBuf) return;
    const u32 frames = u32(seconds) * kSampleRate;
    s_dumpBuf = static_cast<s16*>(std::calloc(size_t(frames) * 2u, sizeof(s16)));
    if (!s_dumpBuf) {
        log("[audio] audio_dump: could not reserve %d s (%u KB), off\n", seconds, unsigned(frames * 4u / 1024u));
        return;
    }
    s_dumpFrames = frames;
    s_dumpOn.store(true, std::memory_order_release);
    log("[audio] audio_dump: keeping the last %d s of sound (%u KB), saved at the clean exit\n", seconds,
        unsigned(frames * 4u / 1024u));
}

void audioDumpWriteAtExit() {
    if (!s_dumpBuf || !s_dumpOn.exchange(false, std::memory_order_acq_rel)) return;
    sceKernelDelayThread(20000);  // let a chunk being recorded finish
    const u64 total = s_dumpPos.load(std::memory_order_acquire);
    const u32 n = u32(std::min<u64>(total, s_dumpFrames));
    const u64 start = total - n;
    const double endBoot = gxNow();
    FILE* f = std::fopen("ux0:data/sa2b/audio_dump.wav", "wb");
    if (!f) {
        log("[audio] audio_dump: cannot write ux0:data/sa2b/audio_dump.wav\n");
        return;
    }
    auto le32 = [&](u32 v) { u8 b[4] = {u8(v), u8(v >> 8), u8(v >> 16), u8(v >> 24)}; std::fwrite(b, 1, 4, f); };
    auto le16 = [&](u32 v) { u8 b[2] = {u8(v), u8(v >> 8)}; std::fwrite(b, 1, 2, f); };
    const u32 dataBytes = n * 4u;
    std::fwrite("RIFF", 1, 4, f); le32(36u + dataBytes); std::fwrite("WAVEfmt ", 1, 8, f);
    le32(16); le16(1); le16(2); le32(kSampleRate); le32(kSampleRate * 4u); le16(4); le16(16);
    std::fwrite("data", 1, 4, f); le32(dataBytes);
    const u32 at = u32(start % s_dumpFrames);
    const u32 first = std::min(n, s_dumpFrames - at);
    std::fwrite(s_dumpBuf + size_t(at) * 2u, 4, first, f);
    if (n > first) std::fwrite(s_dumpBuf, 4, n - first, f);
    std::fclose(f);

    FILE* t = std::fopen("ux0:data/sa2b/audio_dump.txt", "w");
    if (t) {
        std::fprintf(t, "# audio_dump.wav: %.3f s at 32000 Hz, ends at boot time ~%.3f s (boot.log clock)\n",
                     double(n) / kSampleRate, endBoot);
        std::fprintf(t, "# codes: U ring underrun, R repeated game buffer (silenced), L late swap waited for,\n"
                        "#        T mix wait timeout, X block sent while its mix ran (audio_dsp_sync = 0)\n");
        const u32 nm = std::min<u32>(s_dumpMarkIdx.load(std::memory_order_relaxed), kDumpMarks);
        std::vector<DumpMark> marks(s_dumpMarks, s_dumpMarks + nm);
        std::sort(marks.begin(), marks.end(), [](const DumpMark& x, const DumpMark& y) { return x.pos < y.pos; });
        for (const DumpMark& m : marks) {
            if (m.pos < start || m.pos >= total) continue;
            std::fprintf(t, "%.4f %c\n", double(m.pos - start) / kSampleRate, m.code);
        }
        std::fclose(t);
    }
    log("[audio] audio_dump: wrote %.1f s to ux0:data/sa2b/audio_dump.wav (+ .txt markers)\n", double(n) / kSampleRate);
}

// Wave 98: before audioInit (the audio thread reads the sounds without a lock).
void vitaMenuSfxLoad(const char* isoPath) {
    std::vector<u8> mlt;
    int ready = 0;
    if (menusfx::readDiscFile(isoPath, "menu.mlt", mlt, 4u << 20)) ready = s_menuSfx.load(mlt.data(), mlt.size());
    log("[audio] menu sounds from the disc: %d of %d\n", ready, kMenuSfxCount);
}

void vitaMenuSfxPlay(MenuSfx id, int volumePct) { s_menuSfx.play(id, volumePct); }

void audioBeep() {
    s_beep.store(0, std::memory_order_relaxed);
}

void audioSetVolume(float volume) {
    applyPortVolume(s_port, volume);
}

void audioInit(bool enabled, float volume) {
    if (s_threadStarted || s_port >= 0) {
        audioShutdown();
    }

    if (!enabled) {
        log("[audio] muted\n");
        return;
    }

    s_use48kFallback = false;
    s_port = sceAudioOutOpenPort(
        SCE_AUDIO_OUT_PORT_TYPE_BGM, int(kOutFrames), int(kSampleRate), SCE_AUDIO_OUT_MODE_STEREO);
    if (s_port < 0) {
        log("[audio] BGM 32 kHz port open failed (0x%08X), trying MAIN 48 kHz fallback\n",
            unsigned(s_port));
        s_port = sceAudioOutOpenPort(
            SCE_AUDIO_OUT_PORT_TYPE_MAIN, int(kOutFrames48), 48000, SCE_AUDIO_OUT_MODE_STEREO);
        if (s_port < 0) {
            log("[audio] sceAudioOutOpenPort failed (0x%08X), audio disabled\n", unsigned(s_port));
            s_port = -1;
            return;
        }
        s_use48kFallback = true;
    }

    applyPortVolume(s_port, volume);

    {
        std::lock_guard<std::mutex> lk(s_ringMu);
        std::memset(s_ring, 0, sizeof(s_ring));
        s_readIdx = 0;
        s_writeIdx = 0;
        s_priming = true;
        s_needFadeIn = false;
        s_prevOutSample[0] = 0;
        s_prevOutSample[1] = 0;
        s_lastPushSample[0] = 0;
        s_lastPushSample[1] = 0;
        s_lastPushWasSilence = true;
        s_underruns = 0;
        s_overflows = 0;
        s_pushes = 0;
    }
    std::memset(s_outBuf, 0, sizeof(s_outBuf));
    std::memset(s_chunk32, 0, sizeof(s_chunk32));

    s_running.store(true, std::memory_order_release);

    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    const int rc = pthread_create(&s_thread, &attr, &audioThreadFunc, nullptr);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        log("[audio] failed to start Vita audio thread (rc=%d)\n", rc);
        s_running.store(false, std::memory_order_release);
        sceAudioOutReleasePort(s_port);
        s_port = -1;
        return;
    }

    s_threadStarted = true;
    s_active.store(true, std::memory_order_release);
    log("[audio] Vita SceAudio %s stereo output, volume %.0f%%\n",
        s_use48kFallback ? "48 kHz (MAIN fallback)" : "32 kHz (BGM)",
        double(std::clamp(volume, 0.0f, 1.0f) * 100.0f));
}

void audioPushAi(u32 addr, u32 bytes) {
    if (!s_active.load(std::memory_order_acquire)) return;
    if (s_suspended.load(std::memory_order_acquire)) return;
    const u32 frames = bytes / 4;
    if (frames == 0) return;

    // Decode GameCube AI DMA big-endian right/left stereo pairs into little-endian left/right pairs
    // outside the ring lock so the consumer thread is never stalled.
    static std::vector<s16> scratch;
    scratch.resize(size_t(frames) * 2);
    if (addr) {
        for (u32 i = 0; i < frames; i++) {
            scratch[i * 2 + 0] = s16(rd16(addr + i * 4 + 2));  // left
            scratch[i * 2 + 1] = s16(rd16(addr + i * 4 + 0));  // right
        }
        // Smooth 1 ms fade-in when resuming from a silenced late-DMA block (prevents pop)
        if (s_lastPushWasSilence) {
            const u32 ramp = std::min<u32>(frames, 32u);
            for (u32 i = 0; i < ramp; i++) {
                scratch[i * 2 + 0] = s16((int(scratch[i * 2 + 0]) * int(i)) / int(ramp));
                scratch[i * 2 + 1] = s16((int(scratch[i * 2 + 1]) * int(i)) / int(ramp));
            }
            s_lastPushWasSilence = false;
        }
        s_lastPushSample[0] = scratch[(frames - 1) * 2 + 0];
        s_lastPushSample[1] = scratch[(frames - 1) * 2 + 1];
    } else {
        std::memset(scratch.data(), 0, size_t(frames) * 4);
        // Smooth 2 ms decay from last active sample to zero instead of a hard step click
        if (!s_lastPushWasSilence) {
            const u32 ramp = std::min<u32>(frames, kRampFrames);
            for (u32 i = 0; i < ramp; i++) {
                const int w = int(ramp - 1 - i);
                scratch[i * 2 + 0] = s16((int(s_lastPushSample[0]) * w) / int(ramp));
                scratch[i * 2 + 1] = s16((int(s_lastPushSample[1]) * w) / int(ramp));
            }
            s_lastPushSample[0] = 0;
            s_lastPushSample[1] = 0;
            s_lastPushWasSilence = true;
        }
    }
    mixBeep(scratch.data(), frames);

    const s16* src = scratch.data();
    u32 count = frames;
    if (count > kRingFrames) {
        src += (count - kRingFrames) * 2;
        count = kRingFrames;
    }

    u32 logUnderruns = 0, logOverflows = 0;
    bool shouldLog = false;
    {
        std::lock_guard<std::mutex> lk(s_ringMu);
        const u32 avail = s_writeIdx - s_readIdx;
        if (avail + count > kRingFrames) {
            // Overflow: drop oldest frames down to kDropTarget with a 2 ms crossfade to avoid a click.
            const u32 maxKeep = count < kDropTarget ? (kDropTarget - count) : (kRingFrames - count);
            if (avail > maxKeep) {
                const u32 oldRead = s_readIdx;
                const u32 newRead = s_readIdx + (avail - maxKeep);
                const u32 xfade = std::min<u32>(kRampFrames, maxKeep);
                for (u32 i = 0; i < xfade; i++) {
                    const u32 oPos = (oldRead + i) & kRingMask;
                    const u32 nPos = (newRead + i) & kRingMask;
                    const int wNew = int(i);
                    const int wOld = int(xfade - i);
                    s_ring[nPos * 2 + 0] = s16((int(s_ring[oPos * 2 + 0]) * wOld + int(s_ring[nPos * 2 + 0]) * wNew) / int(xfade));
                    s_ring[nPos * 2 + 1] = s16((int(s_ring[oPos * 2 + 1]) * wOld + int(s_ring[nPos * 2 + 1]) * wNew) / int(xfade));
                }
                s_readIdx = newRead;
            }
            s_overflows++;
        }
        ringWriteFrames(src, count);

        if (++s_pushes % 6000 == 0 && (s_underruns || s_overflows)) {
            logUnderruns = s_underruns;
            logOverflows = s_overflows;
            s_underruns = 0;
            s_overflows = 0;
            shouldLog = true;
        }
    }

    if (shouldLog) {
        log("[audio] Vita ring: %u underruns, %u overflows (last 6000 blocks)\n",
            logUnderruns, logOverflows);
    }
}

void audioSetSuspended(bool suspended) {
    if (suspended) {
        s_suspended.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lk(s_ringMu);
        s_readIdx = 0;
        s_writeIdx = 0;
        s_priming = true;
        s_needFadeIn = true;
        s_prevOutSample[0] = 0;
        s_prevOutSample[1] = 0;
        s_lastPushSample[0] = 0;
        s_lastPushSample[1] = 0;
        s_lastPushWasSilence = true;
    } else {
        {
            std::lock_guard<std::mutex> lk(s_ringMu);
            s_readIdx = 0;
            s_writeIdx = 0;
            s_priming = true;
            s_needFadeIn = true;
            s_prevOutSample[0] = 0;
            s_prevOutSample[1] = 0;
            s_lastPushSample[0] = 0;
            s_lastPushSample[1] = 0;
            s_lastPushWasSilence = true;
        }
        s_suspended.store(false, std::memory_order_release);
    }
}

void audioSetVolume(bool enabled, float volume) {
    const float vol = enabled ? std::clamp(volume, 0.0f, 1.0f) : 0.0f;
    if (enabled && s_port < 0) {
        audioInit(true, vol);
        return;
    }
    if (s_port >= 0) {
        applyPortVolume(s_port, vol);
    }
}

void audioShutdown() {
    s_active.store(false, std::memory_order_release);
    if (s_threadStarted) {
        s_running.store(false, std::memory_order_release);
        pthread_join(s_thread, nullptr);
        s_threadStarted = false;
    }
    if (s_port >= 0) {
        sceAudioOutOutput(s_port, nullptr);
        sceAudioOutReleasePort(s_port);
        s_port = -1;
    }
    s_use48kFallback = false;
    {
        std::lock_guard<std::mutex> lk(s_ringMu);
        s_readIdx = 0;
        s_writeIdx = 0;
        s_priming = true;
        s_needFadeIn = false;
    }
}

}  // namespace rt
