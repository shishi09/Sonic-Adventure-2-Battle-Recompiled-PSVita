// Wave A1 (audio side session): Core 1 audio savings and their config.ini switches.
//
// The 200 Hz AI interrupt costs Core 1 ~70-80 ms/s in Dry Lagoon (`irq/s: ai=` in the log). The AX
// mixing itself already runs on Core 0 (src/runtime/dsp.cpp) and the reverb DSP on Core 2
// (axfxReverbHiProc in vita_hle_fast.cpp); what is left is the game's sound driver, recompiled
// PowerPC code that walks guest structures the game thread also touches between polls. Moving it
// to another core would race with the game thread, so it stays on Core 1 and gets cheaper instead:
//
//   audio_native_voice  sa2bAudioUpdateTracks (0x8013E824) runs the per-voice envelope, volume and
//                       pitch natively (src/vita/vita_audio_kernels.h, bit-exact against the
//                       translated bodies on the Mac). 0 = game code (as before), 1 = native,
//                       2 = A/B: alternate per call and log both costs.
//   audio_lazy_wake     the reverb worker drains its queue and is only woken when it sleeps
//                       (one semaphore signal per AX frame instead of three).
//   audio_late_wait_ms  crackle fix in src/runtime/hle_hw.cpp: when the game's AI buffer swap is
//                       late, wait up to this long for it instead of playing 5 ms of silence.
#include "runtime/runtime.h"
#include "vita/vita_audio_kernels.h"
#include "vita/vita_config.h"

#include <psp2/kernel/processmgr.h>

namespace rt {

GuestFn dispatchLookup(u32 addr);

int g_vitaAudioNativeVoice = 1;  // config.ini audio_native_voice (0 / 1 / 2)
bool g_vitaAudioLazyWake = true;  // config.ini audio_lazy_wake (read by the reverb worker)
int g_vitaAudioLateWaitUs = 15000;  // config.ini audio_late_wait_ms (read by the AI thread)
int g_vitaAudioDspSync = 1;  // Wave 62: config.ini audio_dsp_sync (read by the AI thread, hle_hw.cpp)
int g_vitaAudioMixWaitUs = 8000;  // Wave 63: config.ini audio_mix_wait_ms (read by the AI thread)
void audioDumpConfigure(int seconds);  // Wave 62 (vita_audio.cpp)

void vitaAudioApplyConfig(const VitaConfig& cfg) {
    g_vitaAudioNativeVoice = std::clamp(cfg.audioNativeVoice, 0, 2);
    g_vitaAudioLazyWake = cfg.audioLazyWake;
    g_vitaAudioLateWaitUs = std::clamp(cfg.audioLateWaitMs, 0, 40) * 1000;
    g_vitaAudioDspSync = std::clamp(cfg.audioDspSync, 0, 1);
    g_vitaAudioMixWaitUs = std::clamp(cfg.audioMixWaitMs, 0, 15) * 1000;
    log("[vita] audio: native_voice=%d (%s), lazy_wake=%d, late_wait_ms=%d, dsp_sync=%d (wait <= %d ms), dump=%d s\n",
        g_vitaAudioNativeVoice,
        g_vitaAudioNativeVoice == 0 ? "game code" : g_vitaAudioNativeVoice == 1 ? "native" : "A/B",
        int(g_vitaAudioLazyWake), g_vitaAudioLateWaitUs / 1000, g_vitaAudioDspSync, g_vitaAudioMixWaitUs / 1000,
        cfg.audioDump);
    audioDumpConfigure(cfg.audioDump);
}

namespace {

audk::TableCache s_table;

// The translated path, exactly as the sa2bAudioUpdateTracks HLE runs it (used by the A/B mode).
u32 updateTracksGuest(Ctx& c, u32 seq) {
    static GuestFn s_env = nullptr, s_vol = nullptr, s_pitch = nullptr;
    if (!s_env) {
        s_env = dispatchLookup(0x8013C6A4u);
        s_vol = dispatchLookup(0x8013C9F8u);
        s_pitch = dispatchLookup(0x8013C988u);
    }
    auto call = [&](GuestFn fn) {
        const u32 prof = g_profCurFn;
        const u32 lr = c.lr;
        fn(c);
        c.lr = lr;
        g_profCurFn = prof;
    };
    u8* const m = g_mem;
    u32 voices = 0u;
    for (u32 tNode = rd32_m(m, seq + 0xA0u); tNode != 0u; tNode = rd32_m(m, tNode)) {
        const u32 track = rd32_m(m, tNode + 4u);
        const u32 ch = seq + rd8_m(m, track + 2u) * 0x44u;
        for (u32 vNode = rd32_m(m, track + 0x10u); vNode != 0u; vNode = rd32_m(m, vNode)) {
            const u32 voice = rd32_m(m, vNode + 4u);
            c.r[3] = voice;
            call(s_env);
            c.r[3] = voice;
            c.r[4] = seq;
            call(s_vol);
            c.r[3] = voice;
            c.r[4] = rd32_m(m, ch + 0xCCu);
            c.f[1] = double(rdf32f_m(m, seq + 0x24u));
            call(s_pitch);
            voices++;
        }
    }
    return voices;
}

u32 updateTracksNative(Ctx& c, u32 seq) {
    u8* const m = g_mem;
    const u32 r2 = c.r[2], r13 = c.r[13];
    u32 voices = 0u;
    for (u32 tNode = rd32_m(m, seq + 0xA0u); tNode != 0u; tNode = rd32_m(m, tNode)) {
        const u32 track = rd32_m(m, tNode + 4u);
        const u32 ch = seq + rd8_m(m, track + 2u) * 0x44u;
        for (u32 vNode = rd32_m(m, track + 0x10u); vNode != 0u; vNode = rd32_m(m, vNode)) {
            audk::voiceEnv(m, rd32_m(m, vNode + 4u), r2);
            audk::voiceVolume(m, rd32_m(m, vNode + 4u), seq, r2, r13, s_table);
            audk::voicePitch(c, m, rd32_m(m, vNode + 4u), rd32_m(m, ch + 0xCCu),
                             rdf32f_m(m, seq + 0x24u), r2);
            voices++;
        }
    }
    return voices;
}

struct Stats {
    u64 us[2] = {0, 0};       // timed time: [0] game code, [1] native
    u64 timedVoices[2] = {0, 0};
    u32 timedCalls[2] = {0, 0};
    u64 voices = 0;
    u32 calls = 0;
    SceUInt64 windowT0 = 0;
} s_st;

void maybeLog(int mode) {
    const SceUInt64 now = sceKernelGetProcessTimeWide();
    if (s_st.windowT0 == 0) {
        s_st.windowT0 = now;
        return;
    }
    const double sec = double(now - s_st.windowT0) / 1e6;
    if (sec < 10.0) return;
    const double callsPs = double(s_st.calls) / sec;
    const double voicesPs = double(s_st.voices) / sec;
    auto perVoice = [&](int k) {
        return s_st.timedVoices[k] ? double(s_st.us[k]) / double(s_st.timedVoices[k]) : 0.0;
    };
    auto perCall = [&](int k) { return s_st.timedCalls[k] ? double(s_st.us[k]) / double(s_st.timedCalls[k]) : 0.0; };
    if (mode == 2) {
        const double g = perVoice(0), n = perVoice(1);
        log("[audio] voices A/B: game code %.2f us/voice (%.1f us/call) | native %.2f us/voice (%.1f us/call) | "
            "%.0f calls/s, %.0f voices/s -> native saves %.1f ms/s on Core 1\n",
            g, perCall(0), n, perCall(1), callsPs, voicesPs, (g - n) * voicesPs / 1000.0);
    } else {
        const double n = perVoice(1);
        log("[audio] voices native: %.2f us/voice (%.1f us/call, 1 call in 16 timed) | %.0f calls/s, %.0f voices/s "
            "-> %.1f ms/s on Core 1\n",
            n, perCall(1), callsPs, voicesPs, n * voicesPs / 1000.0);
    }
    s_st = Stats{};
    s_st.windowT0 = now;
}

}  // namespace

// Called first thing by HLE(sa2bAudioUpdateTracks); false = run the HLE's own (game code) path.
bool vitaAudioUpdateTracks(Ctx& c) {
    const int mode = g_vitaAudioNativeVoice;
    if (mode == 0) return false;
    const u32 seq = c.r[3];
    if (s32(rd32_m(g_mem, seq)) == 0) return true;
    const u32 n = s_st.calls++;
    const int path = (mode == 2) ? int(n & 1u) : 1;
    const bool timed = (mode == 2) || ((n & 15u) == 0u);
    const SceUInt64 t0 = timed ? sceKernelGetProcessTimeWide() : 0;
    const u32 voices = path ? updateTracksNative(c, seq) : updateTracksGuest(c, seq);
    if (timed) {
        s_st.us[path] += sceKernelGetProcessTimeWide() - t0;
        s_st.timedVoices[path] += voices;
        s_st.timedCalls[path]++;
    }
    s_st.voices += voices;
    if ((n & 1023u) == 1023u) maybeLog(mode);
    return true;
}

}  // namespace rt
