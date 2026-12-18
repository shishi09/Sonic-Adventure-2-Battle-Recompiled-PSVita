// Video retrace, ARAM, audio DMA pacing and controllers. The SDK's own interrupt handlers stay
// native: a device "interrupt" sets the status bit the handler checks and calls the handler the
// game registered in the OS interrupt table (__OSSetInterruptHandler, table at 0x80003040).
#include "runtime/gx.h"
#include "runtime/runtime.h"
#include "runtime/sched.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <memory>
#include <thread>
#if defined(__vita__)
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#endif

namespace rt {

u32 mmioGet16(u32 off);
void mmioSet16(u32 off, u32 v);
void hostThreadTimeCritical();  // src/runtime/hosttime.cpp
#if defined(__vita__)
void vitaProfSample();
#endif

namespace {
enum : u32 { IRQ_DSP_AI = 5, IRQ_DSP_ARAM = 6, IRQ_PI_VI = 24 };


// ---- VI: retrace at the NTSC field rate ----
std::atomic<bool> s_viRunning{false};
std::atomic<u32> s_xfb{0};
std::atomic<u64> s_frames{0};
std::atomic<double> s_lastRetrace{0};  // gxNow() time of the latest retrace

void viThread() {
#if defined(__vita__)
    sceKernelChangeThreadCpuAffinityMask(0, 0x10000);  // Core 0
    sceKernelChangeThreadPriority(0, 66);
#endif
    profileRegisterThread();
    hostThreadTimeCritical();
    using clock = std::chrono::steady_clock;
    const auto period = std::chrono::nanoseconds(1000000000ll * 1001 / 60000);  // 59.94 Hz
    auto next = clock::now() + period;
    double lateSum = 0, lateMax = 0;  // how late the retraces came, for the log
    for (;;) {
        sleepUntil(next, true);
        const double late = std::chrono::duration<double, std::milli>(clock::now() - next).count();
        lateSum += late, lateMax = std::max(lateMax, late);
        // Late by a whole retrace (the host stalled): carry on from now, not two retraces at once.
        next = late > 16.0 ? clock::now() + period : next + period;
        s_lastRetrace = gxNow();
        raiseInterrupt(IRQ_PI_VI, [] { mmioSet16(0x2030, mmioGet16(0x2030) | 0x8000); });
        if (++s_frames % 600 == 0) {
            log("[vi] %llu retraces, xfb %08X; late %.2f ms on average, %.2f at most\n", (unsigned long long)s_frames.load(),
                s_xfb.load(), lateSum / 600, lateMax);
            lateSum = lateMax = 0;
        }
    }
}

// ---- ARAM: 16 MiB of host memory; DMA completes at once, the interrupt follows ----
std::unique_ptr<u8[]> s_aram;
constexpr u32 kAramSize = 0x1000000;
}  // namespace

u8* aramPtr(u32 a) { return &s_aram[a & (kAramSize - 1)]; }
u64 viRetraces() { return s_frames.load(); }
double viLastRetrace() { return s_lastRetrace.load(); }

HLE(VIInit) {
    callOriginal(c, "VIInit");
    bool expected = false;
    if (s_viRunning.compare_exchange_strong(expected, true)) {
#if defined(__vita__)
        pthread_t pt;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 256 * 1024);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_create(&pt, &attr, [](void*) -> void* { viThread(); return nullptr; }, nullptr);
        pthread_attr_destroy(&attr);
#else
        std::thread(viThread).detach();
#endif
    }
}
HLE(VISetNextFrameBuffer) {
    s_xfb = c.r[3];
    callOriginal(c, "VISetNextFrameBuffer");
    gxEndFrame();  // the frame's GX commands go to the renderer
}

HLE(__ARChecksize) {
    if (!s_aram) s_aram.reset(new u8[kAramSize]());
    wr32(c.r[13] - 0x743C, kAramSize);  // __AR_Size
}
HLE(ARStartDMA) {  // (type, main memory, aram, length): type 0 main->ARAM, 1 ARAM->main
    if (!s_aram) s_aram.reset(new u8[kAramSize]());
    const u32 type = c.r[3], mem = c.r[4], aram = c.r[5], len = c.r[6];
    u32 rem = len, m = mem, a = aram;
    while (rem > 0) {
        const u32 aOff = a & (kAramSize - 1);
        const u32 chunk = std::min(rem, kAramSize - aOff);
        if (type == 0) std::memcpy(&s_aram[aOff], hostp(m), chunk);
        else std::memcpy(hostp(m), &s_aram[aOff], chunk);
        m += chunk;
        a += chunk;
        rem -= chunk;
    }
    raiseInterrupt(IRQ_DSP_ARAM);
}

// ---- AI: the DMA "plays" in real time; each finished block raises the AI DMA interrupt, whose
// handler calls the game's AIRegisterDMACallback (the audio frame tick) and sets up the next ----
void audioPushAi(u32 addr, u32 bytes);  // src/runtime/audio.cpp
#if defined(__vita__)
extern int g_vitaAudioLateWaitUs;  // Wave A1, src/vita/vita_audio_fast.cpp
extern int g_vitaAudioDspSync;     // Wave 62, src/vita/vita_audio_fast.cpp
extern int g_vitaAudioMixWaitUs;   // Wave 63, src/vita/vita_audio_fast.cpp
int dspWaitMixed(u32 maxUs);       // Wave 62, src/runtime/dsp.cpp
bool dspMixInFlight();
void dspTakeMixStats(u64& count, u64& usSum, u32& usMax);
void audioDumpMark(char code);     // Wave 62, src/vita/vita_audio.cpp (audio_dump)
#endif
namespace {
std::atomic<bool> s_aiRunning{false};
void aiThread() {
#if defined(__vita__)
    sceKernelChangeThreadCpuAffinityMask(0, 0x10000);  // Core 0 (never starved by Core 2 GX prep)
    sceKernelChangeThreadPriority(0, 65);
#endif
    profileRegisterThread();
    log("[audio] AI DMA starts at %.3f s (frame %llu)\n", gxNow(), (unsigned long long)gxFrames());
    using clock = std::chrono::steady_clock;
    auto next = clock::now();
    while (s_aiRunning) {
        const u32 blocks = mmioGet16(0x5036) & 0x7FFF;
        const u32 bytes = (blocks ? blocks : 1) * 32;
        if (blocks && (mmioGet16(0x5036) & 0x8000)) {  // the block now playing goes to the host
            u32 src = ((mmioGet16(0x5030) & 0x3FF) << 16 | mmioGet16(0x5032)) & ~31u;
            // The game swaps buffers in its AI interrupt; the same one again means it had not yet.
            static u32 s_last = 0, s_repeats = 0, s_blocks = 0, s_run = 0;
#if defined(__vita__)
            // Wave A1 (config.ini audio_late_wait_ms): a late swap used to cost 5 ms of silence plus
            // one lost game frame (a click, ~40-60 a minute in heavy stages). Wait for it instead:
            // the host ring keeps a 64 ms cushion, and since `next` stays on its grid the following
            // ticks come early and catch the delay up.
            static u32 s_rescued = 0;
            if (src == s_last && g_vitaAudioLateWaitUs > 0) {
                const auto until = clock::now() + std::chrono::microseconds(g_vitaAudioLateWaitUs);
                while (src == s_last && clock::now() < until) {
                    sleepUntil(clock::now() + std::chrono::microseconds(100), false);
                    src = ((mmioGet16(0x5030) & 0x3FF) << 16 | mmioGet16(0x5032)) & ~31u;
                }
                if (src != s_last) {
                    s_rescued++;
                    audioDumpMark('L');
                }
            }
            // Wave 62 (audio_dsp_sync): a new block was just pointed at by the game's AX frame, in the
            // same interrupt that sent the DSP its mix; wait for the Core 0 worker to finish it.
            static u32 s_mixWaited = 0, s_mixRaced = 0, s_mixTimeouts = 0, s_mixWaitMax = 0;
            if (src != s_last) {
                if (g_vitaAudioDspSync) {
                    const int w = dspWaitMixed(u32(g_vitaAudioMixWaitUs));
                    if (w < 0) {
                        s_mixTimeouts++;
                        audioDumpMark('T');
                    } else if (w > 0) {
                        s_mixWaited++;
                        if (u32(w) > s_mixWaitMax) s_mixWaitMax = u32(w);
                    }
                } else if (dspMixInFlight()) {
                    s_mixRaced++;
                    audioDumpMark('X');
                }
            }
            if (s_blocks % 12000 == 11998) {
                u64 mixN = 0, mixUs = 0;
                u32 mixMax = 0;
                dspTakeMixStats(mixN, mixUs, mixMax);
                if (g_vitaAudioDspSync) {
                    log("[audio] dsp sync: %u of the last 12000 blocks waited for their mix (longest %u us), %u timeouts | "
                        "mix %.0f us avg, %u us max (%llu mixes)\n",
                        s_mixWaited, s_mixWaitMax, s_mixTimeouts, mixN ? double(mixUs) / double(mixN) : 0.0, mixMax,
                        (unsigned long long)mixN);
                } else {
                    log("[audio] dsp sync off: %u of the last 12000 blocks were sent while their mix was still running "
                        "(each switch old/new mix = a click) | mix %.0f us avg, %u us max\n",
                        s_mixRaced, mixN ? double(mixUs) / double(mixN) : 0.0, mixMax);
                }
                s_mixWaited = s_mixRaced = s_mixTimeouts = s_mixWaitMax = 0;
            }
            if (s_blocks % 12000 == 11999 && s_rescued) {
                log("[audio] %u late buffer swaps waited for instead of silenced (last 12000 blocks, up to %d ms)\n",
                    s_rescued, g_vitaAudioLateWaitUs / 1000);
                s_rescued = 0;
            }
#endif
            s_repeats += src == s_last;
            s_run = src == s_last ? s_run + 1 : 0, s_last = src;
            // A game that stopped (hung, or stalled loading) leaves one buffer playing over and over: a
            // loud tone. On Vita, silence immediately on any repeated block (vita_audio.cpp ramps down
            // cleanly over 2 ms to avoid clicks/200 Hz metallic buzz during heavy Core 1 bursts).
#if defined(__vita__)
            if (s_run == 1) audioDumpMark('R');
            audioPushAi(s_run >= 1 ? 0 : 0x80000000u | src, bytes);
#else
            audioPushAi(s_run >= 4 ? 0 : 0x80000000u | src, bytes);
#endif
            if (++s_blocks % 12000 == 0 && s_repeats) {
                log("[audio] %u of the last 12000 blocks replayed the one before (the game's buffer swap came late)\n", s_repeats);
                s_repeats = 0;
            }
        }
        next += std::chrono::nanoseconds(u64(bytes / 4) * 1000000000ull / 32000);
        const auto now = clock::now();
        if (now > next + std::chrono::milliseconds(50)) next = now;
        sleepUntil(next, false);
        // (The Core 1 profiler sample used to be taken here: phase-locked to the AI interrupt, it
        // never saw the handler. vitaProfStartSampler runs its own drifting ~1 kHz thread now.)
        if (mmioGet16(0x5036) & 0x8000) {
            const u32 playing = mmioGet16(0x5030) << 16 | mmioGet16(0x5032);
            void (*const aiStatus)() = [] { mmioSet16(0x500A, mmioGet16(0x500A) | 0x0008); };
            // Wave 61 (ai_core0): run the handler right here while Core 1 draws; else post it to Core 1.
            if (!sched::aiConcTryRun(IRQ_DSP_AI, aiStatus)) raiseInterrupt(IRQ_DSP_AI, aiStatus);
            // The handler runs when the game next takes interrupts: give it a moment to hand over
            // the next buffer (host audio keeps a cushion, so this costs nothing audible).
#if defined(__vita__)
            // Vita Core 1 can take 2.2-4.0 ms during City Escape bursts; wait up to 4.5 ms in 100 us steps
            // so we catch the real buffer swap instead of missing it at 2 ms and causing a crackle.
            const auto until = clock::now() + std::chrono::microseconds(4500);
            while ((mmioGet16(0x5030) << 16 | mmioGet16(0x5032)) == playing && clock::now() < until)
                sleepUntil(clock::now() + std::chrono::microseconds(100), false);
#else
            const auto until = clock::now() + std::chrono::milliseconds(2);
            while ((mmioGet16(0x5030) << 16 | mmioGet16(0x5032)) == playing && clock::now() < until)
                sleepUntil(clock::now() + std::chrono::microseconds(250), false);
#endif
        }
    }
}
}  // namespace

HLE(AIInit) {
    // Hook the DMA and streaming interrupts up the way AIInit does; skip its sample-counter
    // calibration (it busy-waits on hardware).
    guestCall(c, guestSymbol("__OSSetInterruptHandler"), {IRQ_DSP_AI, guestSymbol("__AIDHandler")});
    guestCall(c, guestSymbol("__OSSetInterruptHandler"), {8, guestSymbol("__AISHandler")});
}
HLE(AIStartDMA) {
    callOriginal(c, "AIStartDMA");
    bool expected = false;
    if (s_aiRunning.compare_exchange_strong(expected, true)) {
#if defined(__vita__)
        pthread_t pt;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 256 * 1024);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_create(&pt, &attr, [](void*) -> void* { aiThread(); return nullptr; }, nullptr);
        pthread_attr_destroy(&attr);
#else
        std::thread(aiThread).detach();
#endif
    }
}

// ---- PAD: port 1 is a standard controller (input comes from the host later), 2-4 are empty ----
// SA2_TAS=<file.dtm> (bug hunting): port 1 replays a Dolphin input movie instead - its recorded
// polls taken one per retrace since PADInit (SA2_TAS_MODE=read: one per PADRead), shifted by
// SA2_TAS_OFFSET polls. A movie entry is 8 bytes: buttons (bit 0 Start, A, B, X, Y, Z, Up, Down,
// Left, Right, L, R), triggers L/R, main stick X/Y, C-stick X/Y (128 = centre).
namespace {
std::atomic<u64> s_padInitVi{0}, s_padReads{0};
bool tasEntry(u8 out[12]) {
    static const std::vector<u8> s_movie = [] {
        std::vector<u8> v;
        if (const char* p = std::getenv("SA2_TAS"))
            if (std::FILE* f = std::fopen(p, "rb")) {
                std::fseek(f, 0, SEEK_END);
                v.resize(size_t(std::ftell(f)));
                std::fseek(f, 0, SEEK_SET);
                if (std::fread(v.data(), 1, v.size(), f) != v.size()) v.clear();
                std::fclose(f);
                log("[tas] %s: %u polls\n", p, unsigned(v.size() > 256 ? (v.size() - 256) / 8 : 0));
            }
        return v;
    }();
    if (s_movie.size() <= 256) return false;
    static const bool s_byRead = std::getenv("SA2_TAS_MODE") && !std::strcmp(std::getenv("SA2_TAS_MODE"), "read");
    static const s64 s_offset = std::getenv("SA2_TAS_OFFSET") ? std::atoll(std::getenv("SA2_TAS_OFFSET")) : 0;
    const s64 i = (s_byRead ? s64(s_padReads.load()) : s64(viRetraces() - s_padInitVi.load())) + s_offset;
    const size_t at = 256 + size_t(std::max<s64>(i, 0)) * 8;
    if (at + 8 > s_movie.size()) return false;  // past the end: the player's own controller again
    const u8* e = &s_movie[at];
    const u32 b = e[0] | e[1] << 8;
    static const u16 kMap[12] = {0x1000, 0x0100, 0x0200, 0x0400, 0x0800, 0x0010, 0x0008, 0x0004, 0x0001, 0x0002, 0x0040, 0x0020};
    u16 btn = 0;
    for (int k = 0; k < 12; k++)
        if (b & (1u << k)) btn |= kMap[k];
    out[0] = u8(btn >> 8), out[1] = u8(btn);
    out[2] = u8(e[4] - 128), out[3] = u8(e[5] - 128);  // stick
    out[4] = u8(e[6] - 128), out[5] = u8(e[7] - 128);  // C-stick
    out[6] = e[2], out[7] = e[3];                       // triggers
    out[8] = out[9] = 0, out[10] = 0, out[11] = 0;       // analog A/B, no error
    static u64 s_logged = ~0ull;
    if (i / 3600 != s64(s_logged)) s_logged = u64(i / 3600), log("[tas] poll %lld\n", (long long)i);
    return true;
}
}  // namespace
HLE(PADInit) {
    s_padInitVi = viRetraces();
    c.r[3] = 1;
}
HLE(PADReset) { c.r[3] = 1; }
HLE(PADRecalibrate) { c.r[3] = 1; }
HLE(PADControlMotor) {}
void padSnapshot(u8 out[4][12]);  // src/runtime/frontend.cpp (host controllers via Aurora)
#if defined(__vita__)
extern u16 g_vitaPadPendingPressMask;
extern u16 g_vitaPadPendingReleaseMask;
#endif
namespace coop {
void padFilter(u8 pads[4][12]);  // src/runtime/coopgame.cpp: in co-op, player 1 drives menus and cutscenes
bool typing();                    // src/runtime/coopmenu.cpp: the chat line is open
}
HLE(PADRead) {
    u8 pads[4][12];
    padSnapshot(pads);
    tasEntry(pads[0]);
    if (coop::typing()) std::memset(pads[0], 0, 10);  // (typing a chat line: no buttons for the game)
    coop::padFilter(pads);
    s_padReads++;
    u32 mask = 0;
    for (u32 i = 0; i < 4; i++) {
        std::memcpy(hostp(c.r[3] + i * 12), pads[i], 12);
        if (s8(pads[i][10]) == 0) mask |= 0x80000000u >> i;
    }
#if defined(__vita__)
    // Preserve pending button press/release edges in SA2B's VI prev buffer (0x80357F30) across
    // back-to-back 60 Hz VI interrupts until the next game frame consumes them.
    if (c.r[3] == 0x80357F60u && (g_vitaPadPendingPressMask || g_vitaPadPendingReleaseMask)) {
        u8* prevP0 = hostp(0x80357F30u);
        u16 prevBtn = u16((u32(prevP0[0]) << 8) | u32(prevP0[1]));
        prevBtn &= u16(~g_vitaPadPendingPressMask);
        prevBtn |= g_vitaPadPendingReleaseMask;
        prevP0[0] = u8(prevBtn >> 8);
        prevP0[1] = u8(prevBtn & 0xFF);
    }
#endif
    c.r[3] = mask;
}

}  // namespace rt
