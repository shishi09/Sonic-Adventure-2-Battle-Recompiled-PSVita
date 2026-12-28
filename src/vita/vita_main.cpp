// PS Vita entry point for Sonic Adventure 2: Battle Recompiled (vitaGL + SceAudio + 94 .suprx).
#include "runtime/gx.h"
#include "runtime/interp.h"
#include "runtime/runtime.h"
#include "runtime/sched.h"
#include "vita/vita_config.h"
#include "vita/vita_controls.h"
#include "vita/vita_event_fix.h"
#include "vita/vita_event_test.h"
#include "vita/vita_mpeg_fast.h"
#include "vita/vita_gx.h"
#include "vita/vita_overlay.h"
#include "vita/vita_perf.h"

#include <vitaGL.h>

#include <psp2/apputil.h>
#include <psp2/ctrl.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/sysmem.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/threadmgr/callback.h>
#include <psp2/power.h>
#include <psp2/system_param.h>
#include <pthread.h>

// VitaSDK's libpthread registers pthread_setup() at default .init_array priority, which runs AFTER
// C++ static constructors in earlier object files that call pthread_mutex_init(). Priority 101 runs
// first in .init_array; pthread_init() is idempotent (checks pte_processInitialized).
extern "C" int pthread_init(void);
__attribute__((constructor(101))) static void earlyVitaPthreadInit() {
    pthread_init();
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

// Reserve 96 MiB Newlib heap (32 MiB MEM1 + 16 MiB ARAM + GX buffers + runtime),
// leaving ~160 MiB LPDDR headroom for vitaGL and large stage .suprx modules.
unsigned int _newlib_heap_size_user = 96 * 1024 * 1024;
unsigned int sceUserMainThreadStackSize = 2 * 1024 * 1024;
unsigned int _pthread_stack_default_user = 256 * 1024;

namespace rt {
extern std::atomic<u64> g_profGxCapUs, g_profAxUs, g_profIrqUs, g_profRenUs, g_profViWaitUs;
extern std::atomic<u64> g_profIrqSrcUs[8], g_profIrqSrcN[8];
extern std::atomic<u64> g_vitaStaleMerges, g_profPreUs, g_profDispUs;
extern volatile u32 g_profInIrq;
std::string vitaProfTakeTop10();
std::string vitaProfTakeIncl();
std::string vitaProfLastIrqTop();
extern bool g_vitaAudioReverb;
extern float g_vitaDrawDistScale;
extern bool g_vitaObjectCull;  // Wave 52 (vita_hle_fast.cpp)
extern bool g_vitaChunkHashRelax;  // Wave 55 (vita_hle_fast.cpp)
extern bool g_vitaNativeSweep;     // Wave 55 (vita_hle_fast.cpp)
extern float g_vitaObjDrawDist;    // Wave 57 (vita_hle_fast.cpp)
extern bool g_vitaColLinkFlat;     // Wave 58 (vita_hle_fast.cpp)
extern bool g_vitaTexFlushInvalidate;  // Wave 66 (vita_gx.cpp)
extern int g_vitaMipmaps;      // Wave 70 (vita_gx.cpp)
extern bool g_vitaWide2dFix;  // Wave 70 (vita_gx.cpp)
extern bool g_vitaTexBurstSpread;      // Wave 78 (vita_gx.cpp)
extern bool g_vitaMergeOpaque;         // Wave 78 (vita_gx.cpp)
extern bool g_vitaMergeLit;            // Wave 96 (vita_gx.cpp)
extern bool g_vitaFastPixels;          // Wave 97 (vita_gx.cpp)
extern bool g_vitaDrawHelper;          // Wave 91 (vita_gx.cpp)
extern bool g_vitaDisplayThreadCore0;  // Wave 78 (vita_gx.cpp)
extern bool g_vitaMainSubProf;     // Wave 58 (vita_hle_fast.cpp)
void vitaAudioApplyConfig(const VitaConfig& cfg);  // Wave A1 (vita_audio_fast.cpp)
void vitaMixSetLevels(int musicPct, int voicePct, int sfxPct, int duckDb);  // Wave 67 (vita_hle_fast.cpp)
bool vitaSetCpuClock(int cfgMhz);    // Wave 68 (vita_oc.cpp)
void vitaCpuClockTick(int cfgMhz);
void vitaCpuClockShutdown();
extern bool g_vitaMovieSnapshot;  // Wave 62 (vita_gx.cpp)
extern bool g_vitaWideCull;        // Wave 63 (vita_hle_fast.cpp)
extern bool g_vitaStg18dIdleFast;  // Wave 63 (vita_hle_fast.cpp)
// Wave 16: intro diagnostics (retrace waits by caller, disc statistics, fast_disc A/B).
std::string vitaTakeViSites(double sec);
extern std::atomic<u64> g_dvdReads, g_dvdBytes, g_dvdBusyUs;
void setFastDiscConfig(bool on);
void vitaProfStartSampler();
void vitaProfTakeAiWindow(u64& samples, u64& audio, std::string& tags);  // Wave 61/62 (vita_rel_loader.cpp)
void vitaReplayInit(VitaConfig* cfg);  // Wave 61 (vita_stubs.cpp)
void vitaReplayFlushAtExit();
void audioDumpWriteAtExit();  // Wave 62 (vita_audio.cpp)
void dvdOpenDisc(const std::string& path);
void logToFile(const char* path);
bool loadGameModule(bool quiet);
void gameModuleMemory();
void hostTimingInit();
void audioInit(bool enabled, float volume);
void vitaMenuSfxLoad(const char* isoPath);  // Wave 98 (vita_audio.cpp)
void audioShutdown();
u64 viRetraces();
std::string vitaLoadedModulesSummary();

namespace {
bool readDiscDol(const std::string& iso, std::vector<u8>& out) {
    std::ifstream f(iso, std::ios::binary);
    if (!f) return false;
    auto be = [](const u8* p) { return u32(p[0]) << 24 | p[1] << 16 | p[2] << 8 | p[3]; };
    u8 h[4], dh[0x100];
    f.seekg(0x420);
    if (!f.read(reinterpret_cast<char*>(h), 4)) return false;
    const u32 at = be(h);
    f.seekg(at);
    if (!f.read(reinterpret_cast<char*>(dh), sizeof dh)) return false;
    u32 size = 0x100;
    for (int i = 0; i < 18; i++) size = std::max(size, be(dh + i * 4) + be(dh + 0x90 + i * 4));
    out.resize(size);
    f.seekg(at);
    return bool(f.read(reinterpret_cast<char*>(out.data()), size));
}

void setupLowMem(const std::vector<u8>& discHeader) {
    std::memcpy(hostp(0x80000000), discHeader.data(), 0x20);
    wr32(0x8000001C, 0xC2339F3D);
    wr32(0x80000020, 0x0D15EA5E);
    wr32(0x80000024, 1);
    wr32(0x80000028, kMem1Size);
    wr32(0x8000002C, 0x00000003);
    wr32(0x80000030, 0);
    wr32(0x80000034, 0x80000000 + kMem1Size);
    wr32(0x80000038, 0);
    wr32(0x8000003C, 0);
    wr32(0x800000CC, 0);
    wr32(0x800000F0, kMem1Size);
    wr32(0x800000F8, 162000000);
    wr32(0x800000FC, 486000000);
    wr16(0x800030E6, 0x8003);
}

// ---- Wave 59: boot micro-benchmarks ([bench] lines in boot.log, boot_bench = 1) ----
// Run on Core 0 before vitaGL, audio and the game start, so nothing else competes and the
// physically contiguous (PHYCONT) memory is still free.
volatile u64 s_benchSink;

u64 benchNow() { return sceKernelGetProcessTimeWide(); }

template <class F>
double benchCallNs(F&& f) {
    constexpr int kN = 20000;
    const u64 t0 = benchNow();
    for (int i = 0; i < kN; i++) f();
    return double(benchNow() - t0) * 1000.0 / kN;
}

// Average ns per dependent load around a random cycle of 4096 nodes. `stride` 4096: one node per
// 4 KB page over 16 MiB, so every step lands in another page (a TLB miss with 4 KB pages, as the
// main TLB holds 128 entries). `stride` 64: the same 4096 nodes packed in 256 KB (64 pages, TLB
// hits). Both touch 4096 cache lines, so the difference is the cost of the page-table walks.
double benchChase(u8* base, u32 stride) {
    constexpr u32 kNodes = 4096;
    static u32 order[kNodes];
    for (u32 i = 0; i < kNodes; i++) order[i] = i;
    u32 seed = 0x9E3779B9u;
    for (u32 i = kNodes - 1; i > 0; i--) {
        seed ^= seed << 13; seed ^= seed >> 17; seed ^= seed << 5;
        std::swap(order[i], order[seed % (i + 1)]);
    }
    auto node = [&](u32 k) {
        const u32 p = order[k % kNodes];
        const u32 off = stride >= 4096 ? ((p * 2654435761u) >> 20 & 63u) * 64u : 0u;
        return reinterpret_cast<void**>(base + size_t(p) * stride + off);
    };
    for (u32 k = 0; k < kNodes; k++) *node(k) = node(k + 1);
    void** p = node(0);
    for (u32 i = 0; i < kNodes * 4; i++) p = static_cast<void**>(*p);
    constexpr u32 kSteps = 1u << 19;
    const u64 t0 = benchNow();
    for (u32 i = 0; i < kSteps; i += 8) {
        p = static_cast<void**>(*p); p = static_cast<void**>(*p); p = static_cast<void**>(*p); p = static_cast<void**>(*p);
        p = static_cast<void**>(*p); p = static_cast<void**>(*p); p = static_cast<void**>(*p); p = static_cast<void**>(*p);
    }
    const u64 t1 = benchNow();
    s_benchSink = reinterpret_cast<uintptr_t>(p);
    return double(t1 - t0) * 1000.0 / kSteps;
}

void benchMemory(const char* name, u8* base) {
    const double sparse = benchChase(base, 4096);
    const double dense = benchChase(base, 64);
    log("[bench] %s: %.1f ns per load across 16 MiB (other page each time), %.1f ns within 256 KB -> page walk ~%.1f ns\n",
        name, sparse, dense, sparse - dense);
}

void bootBench() {
    log("[bench] timer calls: ProcessTimeLow %.0f ns, ProcessTimeWide %.0f ns, steady_clock %.0f ns\n",
        benchCallNs([] { s_benchSink = s_benchSink + sceKernelGetProcessTimeLow(); }),
        benchCallNs([] { s_benchSink = s_benchSink + sceKernelGetProcessTimeWide(); }),
        benchCallNs([] { s_benchSink = s_benchSink + u64(std::chrono::steady_clock::now().time_since_epoch().count()); }));
    constexpr size_t kSize = 16u << 20;
    {
        // The newlib heap: guest RAM (g_mem) is a calloc in it.
        u8* raw = static_cast<u8*>(std::malloc(kSize + 4096));
        if (raw) {
            benchMemory("heap (guest RAM today)", reinterpret_cast<u8*>((uintptr_t(raw) + 4095) & ~uintptr_t(4095)));
            std::free(raw);
        } else {
            log("[bench] heap: malloc of 16 MiB failed\n");
        }
    }
    const SceUID uid = sceKernelAllocMemBlock("sa2b_bench_phycont", SceKernelMemBlockType(0x0C80D060), kSize, nullptr);
    void* pc = nullptr;
    if (uid >= 0 && sceKernelGetMemBlockBase(uid, &pc) >= 0 && pc) {
        benchMemory("PHYCONT memblock", static_cast<u8*>(pc));
    } else {
        log("[bench] PHYCONT memblock: 16 MiB not available (0x%08X)\n", unsigned(uid));
    }
    if (uid >= 0) sceKernelFreeMemBlock(uid);
}

void logClocks(const char* when, int cfgMhz) {
    log("[vita] clocks %s: arm=%d bus=%d gpu=%d xbar=%d MHz (cpu_clock_mhz=%d%s)\n", when,
        scePowerGetArmClockFrequency(), scePowerGetBusClockFrequency(), scePowerGetGpuClockFrequency(),
        scePowerGetGpuXbarClockFrequency(), cfgMhz, cfgMhz > 0 ? "" : ": not set by the game");
}
}  // namespace

// Screen logging hooks referenced by cpu.cpp (logged to ux0:data/sa2b/boot.log;
// vitaGL owns the swapchain so we don't draw to a raw SceDisplay buffer).
void vitaScreenLog(const char*) {}

void audioSetSuspended(bool suspended);
extern std::atomic<bool> g_vitaResumePending;

namespace {
VitaConfig* s_powerCfg = nullptr;
int vitaPowerCallback(int /*notifyId*/, int /*notifyCount*/, int powerInfo, void* /*common*/) {
    if (powerInfo & (SCE_POWER_CB_SYSTEM_SUSPEND | SCE_POWER_CB_APP_SUSPEND)) {
        audioSetSuspended(true);
        exiNotifySuspend();
        dvdNotifySuspend();
        log("[vita] power: suspending (audio muted, ux0 handles queued for reopen)\n");
        logNotifySuspend();
    }
    if (powerInfo & (SCE_POWER_CB_SYSTEM_RESUMING | SCE_POWER_CB_SYSTEM_RESUME |
                     SCE_POWER_CB_APP_RESUME | SCE_POWER_CB_APP_RESUMING |
                     SCE_POWER_CB_AFTER_SYSTEM_RESUME)) {
        logNotifyResume();
        dvdNotifyResume();
        exiNotifyResume();
        const int cfgMhz = s_powerCfg ? s_powerCfg->cpuClockMhz : 444;
        vitaSetCpuClock(cfgMhz);  // Wave 68: 500 = built-in overclock; 0: plugin's clock
        scePowerSetBusClockFrequency(222);
        scePowerSetGpuClockFrequency(222);
        scePowerSetGpuXbarClockFrequency(166);
        g_vitaResumePending.store(true, std::memory_order_release);
        audioSetSuspended(false);
        log("[vita] power: resumed (audio, pad & ux0 handles resynced)\n");
        logClocks("after resume", cfgMhz);
    }
    return 0;
}
}  // namespace

// `screen`: text drawn on the red screen (Wave 93). Only for errors found in main(), before the game
// threads start: vitaFatalHold(msg) can run on any thread and must not touch the overlay's buffers.
int vitaMissingModules(int* total);  // vita_rel_loader.cpp

static int g_missingModules = 0, g_totalModules = 0;  // Wave 95: for the red screen
[[noreturn]] static void fatalHold(const char* msg, VitaStartupError screen) {
    log("[vita] FATAL HOLD: %s (press START+SELECT to exit)\n", msg ? msg : "unknown");
    logFlush();
    for (;;) {
        glClearColor(0.35f, 0.02f, 0.02f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        if (screen != VitaStartupError::None) vitaOverlayDrawStartupError(screen, g_missingModules, g_totalModules);
        vglSwapBuffers(GL_FALSE);
        SceCtrlData ctrl{};
        if (sceCtrlPeekBufferPositive(0, &ctrl, 1) >= 0) {
            if ((ctrl.buttons & (SCE_CTRL_START | SCE_CTRL_SELECT)) == (SCE_CTRL_START | SCE_CTRL_SELECT)) {
                audioShutdown();
                vitaGxShutdown();
                sceKernelExitProcess(1);
            }
        }
        sceKernelDelayThread(50 * 1000);
    }
}

[[noreturn]] void vitaFatalHold(const char* msg) { fatalHold(msg, VitaStartupError::None); }

}  // namespace rt

int main() {
    using namespace rt;
    sceIoMkdir("ux0:data/sa2b", 0777);
    sceIoMkdir("ux0:data/sa2b/modules", 0777);
    sceIoMkdir("ux0:data/sa2b/saves", 0777);

#if defined(SA2B_PLAY_BUILD)
    // Wave 64: play build (SA2BVITA2): its own REL modules and log; config, ISO, saves and replay shared.
    sceIoMkdir("ux0:data/sa2b/modules_play", 0777);
    logToFile("ux0:data/sa2b/boot_play.log");
    log("[build] play build: no profiler tags, no call-site LR ([top10]/[incl] off), modules_play/\n");
#else
    logToFile("ux0:data/sa2b/boot.log");
#endif
    hostTimingInit();

    VitaConfig cfg = loadVitaConfig();
    const VitaConfig run = vitaRunConfig(cfg);  // Wave 93: test tools off in the play build
    s_powerCfg = &cfg;
    const SceUID powerCbId = sceKernelCreateCallback("SA2BPowerCb", 0, vitaPowerCallback, nullptr);
    if (powerCbId >= 0) {
        scePowerRegisterCallback(powerCbId);
    }
    const bool clockOk = vitaSetCpuClock(cfg.cpuClockMhz);  // Wave 68: 500 = built-in overclock; 0 = left to a plugin
    scePowerSetBusClockFrequency(222);
    scePowerSetGpuClockFrequency(222);
    scePowerSetGpuXbarClockFrequency(166);
    sceCtrlSetSamplingMode(SCE_CTRL_MODE_ANALOG);
    // Pin main vitaGL render thread to CPU Core 0; guest runs on Core 1, I/O & audio on Core 2.
    sceKernelChangeThreadCpuAffinityMask(0, 0x10000);
    sceKernelChangeThreadPriority(0, 68);

    log("[vita] SA2B Recompiled PS Vita starting (cpu=%d MHz, res=%dx%d, wide=%d, 30fps=%d, fastLit=%d, tex16=%d, cg=%d, skip=%d, audio=%d)\n",
        cfg.cpuClockMhz, cfg.renderWidth, cfg.renderHeight, int(cfg.widescreen),
        int(cfg.target30Fps), int(cfg.fastLighting), int(cfg.tex16Bit),
        int(cfg.useCgShaders), int(cfg.gpuFrameskip), int(cfg.audioEnabled));
    logClocks("at boot", cfg.cpuClockMhz);
    if (!clockOk) log("[vita] cpu_clock_mhz=500 needs a PSVshell profile at 500 MHz: running at %d MHz\n", scePowerGetArmClockFrequency());
    // Wave 59: boot benchmarks, then the background log writer (the log probes time one line
    // written at once against one queued).
    if (run.bootBench) {
        bootBench();
        const u64 a = sceKernelGetProcessTimeWide();
        for (int i = 0; i < 4; i++) log("[bench] log probe %d/4 (written at once)\n", i + 1);
        const u64 b = sceKernelGetProcessTimeWide();
        logSetAsync(cfg.asyncLog);
        const u64 c = sceKernelGetProcessTimeWide();
        for (int i = 0; i < 4; i++) log("[bench] log probe %d/4 (async_log=%d)\n", i + 1, int(cfg.asyncLog));
        const u64 d = sceKernelGetProcessTimeWide();
        log("[bench] log() per line: %.0f us written at once, %.0f us with async_log=%d\n",
            double(b - a) / 4.0, double(d - c) / 4.0, int(cfg.asyncLog));
    } else {
        logSetAsync(cfg.asyncLog);
    }
    if (cfg.repairedWave96) log("[vita] config.ini: settings shifted by the Wave 96 menu put back in place\n");
    log("[vita] async_log=%d, boot_bench=%d\n", int(cfg.asyncLog), int(run.bootBench));
    // Wave 61: AI interrupt on Core 0 during the display pass (sched.h).
    rt::sched::aiConcInit(cfg.aiCore0, cfg.aiDeferMs);
    log("[vita] ai_core0=%d, ai_defer_ms=%d, input_replay=%d\n", cfg.aiCore0, cfg.aiDeferMs, run.inputReplay);
    vitaEventFixInit(cfg);   // Wave 88
    vitaEventTestInit(run);  // Wave 87
    vitaReplayInit(run.inputReplay ? &cfg : nullptr);  // Wave 61 (src/vita/vita_stubs.cpp)

    g_vitaTexBurstSpread = cfg.texBurstSpread != 0;          // Wave 78
    g_vitaDrawHelper = cfg.drawHelper != 0;                  // Wave 91
    g_vitaMergeOpaque = cfg.mergeOpaque != 0;                // Wave 78
    g_vitaMergeLit = cfg.mergeLit != 0;                      // Wave 96
    g_vitaFastPixels = cfg.fastPixels != 0;                  // Wave 97
    g_vitaDisplayThreadCore0 = cfg.displayThreadCore0 != 0;  // Wave 78
    log("[vita] tex_burst_spread=%d merge_opaque=%d merge_lit=%d display_thread_core0=%d\n",
        int(g_vitaTexBurstSpread), int(g_vitaMergeOpaque), int(g_vitaMergeLit), int(g_vitaDisplayThreadCore0));

    if (!vitaGxInit(cfg.renderWidth, cfg.renderHeight, cfg.fastLighting, cfg.tex16Bit,
                    cfg.useCgShaders, cfg.gpuFrameskip)) {
        log("[vita] vitaGxInit failed!\n");
        sceKernelExitProcess(1);
    }
    vitaPerfInit(cfg.fpuFtz, cfg.chunkNative, cfg.ginjaNative, cfg.lightLoops, cfg.perfCounters != 0, cfg.gpuTiming != 0);  // Wave 72 (after vitaGL: needs sceGxm)
    vitaOverlayInit(&cfg, cfg.renderWidth, cfg.renderHeight);

    const std::string isoPath = "ux0:data/sa2b/sa2b_usa.iso";
    vitaMenuSfxLoad(isoPath.c_str());  // Wave 98: before the welcome screen, which plays them too
    audioInit(cfg.audioEnabled, cfg.volume);

    // Wave 85: First-launch welcome screen (Modern PS Vita vs Classic GameCube + auto Vita language).
    if (!cfg.firstRunDone && run.inputReplay == 0) {
        if (!cfg.menuLangSpecified) {
            SceAppUtilInitParam appInit{};
            SceAppUtilBootParam appBoot{};
            sceAppUtilInit(&appInit, &appBoot);
            int sysLang = -1;
            if (sceAppUtilSystemParamGetInt(SCE_SYSTEM_PARAM_ID_LANG, &sysLang) >= 0 &&
                sysLang == SCE_SYSTEM_PARAM_LANG_FRENCH) {
                cfg.menuLang = 1;
            }
        }
        eglSwapInterval(eglGetDisplay(EGL_DEFAULT_DISPLAY), 1);
        vitaOverlayRunFirstLaunch(cfg);
        log("[vita] first-launch setup completed: preset=%d (%s), lang=%s\n",
            cfg.controlPreset, cfg.controlPreset ? "Modern PS Vita" : "Classic GC",
            cfg.menuLang ? "FR" : "EN");
    }

    vitaGxSetFastStateReuse(cfg.fastStateReuse);
    log("[vita] fast_state_reuse=%d\n", int(cfg.fastStateReuse));
    vitaGxSetLogic60(cfg.logic60 && cfg.target30Fps);
    vitaGxSetMaxSkip(u32(cfg.maxSkip));
    g_vitaAudioReverb = cfg.audioReverb;
    vitaAudioApplyConfig(run);  // Wave A1 (vita_audio_fast.cpp)
    vitaMixSetLevels(cfg.musicVolume, cfg.voiceVolume, cfg.sfxVolume, cfg.voiceDucking);  // Wave 67
    log("[vita] sound mix: music %d%%, voices %d%%, effects %d%%, ducking %d dB\n",
        cfg.musicVolume, cfg.voiceVolume, cfg.sfxVolume, cfg.voiceDucking);
    g_vitaMovieSnapshot = cfg.movieSnapshot != 0;  // Wave 62
    log("[vita] movie_snapshot=%d\n", int(g_vitaMovieSnapshot));
    g_vitaWideCull = cfg.wideCull != 0;            // Wave 63
    g_vitaStg18dIdleFast = cfg.stg18dIdleFast != 0;
    g_vitaTexFlushInvalidate = cfg.texFlushInvalidate != 0;  // Wave 66
    log("[vita] tex_flush_invalidate=%d\n", int(g_vitaTexFlushInvalidate));
    g_vitaMipmaps = cfg.mipmaps;               // Wave 70
    g_vitaWide2dFix = cfg.wide2dFix != 0;      // Wave 70
    log("[vita] mipmaps=%d wide_2d_fix=%d\n", g_vitaMipmaps, int(g_vitaWide2dFix));
    log("[vita] wide_cull=%d (widescreen=%d), stg18d_idle_fast=%d\n", int(g_vitaWideCull), int(cfg.widescreen),
        int(g_vitaStg18dIdleFast));
    g_vitaDrawDistScale = cfg.drawDistanceScale;
    g_vitaObjectCull = cfg.objectCull;
    g_vitaChunkHashRelax = cfg.chunkHashRelax;
    g_vitaNativeSweep = cfg.nativeSweep;
    g_vitaObjDrawDist = float(cfg.objectDrawDistance);
    g_vitaColLinkFlat = cfg.colLinkFlat;
    g_vitaMainSubProf = run.mainSubProfile;
    g_vitaControlsLive.apply(cfg);
    setFastDiscConfig(cfg.fastDisc);
    log("[vita] controls: preset=%d (%s), rstick_cam=%d, l_role=%d, deadzone=%d%%, diag_boost=%d, hints=%d, fast_spindash=%d, skip_logos=%d, mute_omochao=%d, unlock_stages=%d, unlock_upgrades=%d\n",
        cfg.controlPreset, cfg.controlPreset ? "Modern Full Split" : "Classic GC",
        cfg.rightStickCam, cfg.lButtonRole, cfg.stickDeadzonePct, int(cfg.diagonalBoost),
        int(cfg.controlHints), cfg.fastSpinDash, int(cfg.skipBootLogos), int(cfg.muteOmochao),
        int(cfg.unlockAllStages), int(cfg.unlockAllUpgrades));
    log("[vita] fast_disc=%d (%s)\n", int(cfg.fastDisc), cfg.fastDisc ? "reads nearly instant" : "GameCube drive timing");
    log("[vita] audio_reverb=%d, draw_distance_scale=%.2f, object_cull=%d, chunk_hash_relax=%d, native_sweep=%d, object_draw_distance=%d, col_link_flat=%d, mainsub_profile=%d\n",
        int(cfg.audioReverb), double(cfg.drawDistanceScale), int(cfg.objectCull), int(cfg.chunkHashRelax),
        int(cfg.nativeSweep), cfg.objectDrawDistance, int(cfg.colLinkFlat), int(run.mainSubProfile));
    log("[vita] logic_60hz=%d (stage drawn every other game frame: %s), max_skip=%u\n", int(cfg.logic60),
        (cfg.logic60 && cfg.target30Fps) ? "yes" : "no", vitaGxMaxSkip());
    vitaProfStartSampler();
    // Lock presentation to the panel: 2 vblanks per frame at 30 FPS, 1 at 60 FPS.
    eglSwapInterval(eglGetDisplay(EGL_DEFAULT_DISPLAY), cfg.target30Fps ? 2 : 1);
    log("[vita] swap interval %d (vblank-locked %s FPS)\n", cfg.target30Fps ? 2 : 1, cfg.target30Fps ? "30" : "60");
    // Show a dark blue boot screen until the first GX frame arrives.
    glClearColor(0.02f, 0.04f, 0.12f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    vglSwapBuffers(GL_FALSE);
    log("[vita] vitaGxInit OK, loading main.dol from ISO...\n");

    loadGameModule(true);
    if (!memInit()) fatalHold("memInit failed (out of RAM)", VitaStartupError::Memory);
    gameModuleMemory();

    u32 entry = 0;
    {
        std::vector<u8> dol;
        if (!readDiscDol(isoPath, dol)) {
            const bool present = std::ifstream(isoPath, std::ios::binary).good();
            log("[vita] %s ISO at %s\n", present ? "Unreadable" : "Missing", isoPath.c_str());
            if (present) fatalHold("Cannot read ux0:data/sa2b/sa2b_usa.iso", VitaStartupError::IsoBad);
            fatalHold("Missing ux0:data/sa2b/sa2b_usa.iso", VitaStartupError::IsoMissing);
        }
        if (!loadDol(dol, entry)) fatalHold("Bad main.dol inside ISO", VitaStartupError::IsoBad);
    }  // Free ~3.5 MiB DOL buffer immediately before launching the game.

    g_missingModules = vitaMissingModules(&g_totalModules);
    if (g_missingModules > 0) {
        log("[vita] %d of %d game modules missing\n", g_missingModules, g_totalModules);
        fatalHold("Game modules missing", VitaStartupError::ModulesMissing);
    }

    std::vector<u8> header(0x20, 0);
    {
        std::ifstream f(isoPath, std::ios::binary);
        f.read(reinterpret_cast<char*>(header.data()), 0x20);
    }
    setupLowMem(header);
    dvdOpenDisc(isoPath);
    registerDol();
    vitaMpegInstall(cfg.videoCores);  // Waves 89-90
    resolveHooks();
    log("[vita] main.dol loaded, entry=0x%08X, launching guest CPU...\n", entry);

    static u32 s_entry = entry;
    pthread_t guestTid;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 1024 * 1024);
    pthread_create(&guestTid, &attr, [](void*) -> void* {
        sceKernelChangeThreadCpuAffinityMask(0, 0x20000);  // Core 1
        sceKernelChangeThreadPriority(0, 68);
        vitaPerfGuestThreadStart();  // Wave 72
        static Ctx boot;
        boot.msr = 0;
        boot.call(s_entry);
        log("[vita] __start returned\n");
        return nullptr;
    }, nullptr);
    pthread_attr_destroy(&attr);

    u64 renderedFrames = 0;
    u32 stallTicks = 0;
    SceUInt64 lastSwapUs = 0;
    SceUInt64 windowStartUs = sceKernelGetProcessTimeWide();
    u64 windowGxStart = 0;
    u64 windowSkipStart = 0;
    u64 windowFrames = 0;  // Wave 16: rendered frames in the current profiling window
    SceUInt64 hudTickUs = windowStartUs;
    u64 hudTickFrames = 0;
    u64 hudTickGx = 0;
    VitaOverlayStats liveStats{};
    liveStats.activeResW = cfg.renderWidth;
    liveStats.activeResH = cfg.renderHeight;
    liveStats.cpuMhz = scePowerGetArmClockFrequency();
    SceUInt64 s_powerTickUs = 0;  // Wave 67 prevent_sleep
    log("[vita] prevent_sleep=%d\n", int(cfg.preventSleep));
    for (;;) {
        sceKernelCheckCallback();
        SceCtrlData ctrl{};
        const bool haveCtrl = (sceCtrlPeekBufferPositive(0, &ctrl, 1) >= 0);
        const SceUInt64 nowLoopUs = sceKernelGetProcessTimeWide();
        // Wave 67: long cutscenes have no button presses, so the Vita dimmed the screen and went to
        // sleep. Tell it once a second that the game is running (resets the dim and suspend timers).
        if (nowLoopUs - s_powerTickUs >= 1000000u) {
            if (cfg.preventSleep) sceKernelPowerTick(SCE_KERNEL_POWER_TICK_DEFAULT);
            vitaCpuClockTick(cfg.cpuClockMhz);  // Wave 68: 500 MHz set again if something changed it
            s_powerTickUs = nowLoopUs;
        }
        if (haveCtrl) {
            if ((ctrl.buttons & (SCE_CTRL_START | SCE_CTRL_SELECT)) == (SCE_CTRL_START | SCE_CTRL_SELECT))
                break;
            if (vitaOverlayUpdate(ctrl, nowLoopUs))
                break;
        }

        const SceUInt64 r0 = sceKernelGetProcessTimeWide();
        if (vitaGxRenderFrame(cfg.widescreen)) {
            stallTicks = 0;
            g_profRenUs.fetch_add(sceKernelGetProcessTimeWide() - r0, std::memory_order_relaxed);
            vitaOverlayRender();
            // 30 FPS pacing comes from the display itself (swap interval 2, set at init): every
            // frame stays on screen exactly two vblanks. The old timer pacing (33.3 ms minus a
            // margin) ran at ~30.8 Hz against a 59.94 Hz panel, so a frame now and then lasted one
            // vblank only - a regular hitch.
            vglSwapBuffers(GL_FALSE);
            vitaPerfFrameSwapped();  // Wave 72
            lastSwapUs = sceKernelGetProcessTimeWide();
            vitaEventTestFrame(lastSwapUs);  // Wave 87
            renderedFrames++;
            hudTickFrames++;
            if (lastSwapUs - hudTickUs >= 500000u) {
                const double hSec = double(lastSwapUs - hudTickUs) * 1e-6;
                const u64 curGxHud = g_vitaGxFrames.load(std::memory_order_relaxed);
                liveStats.fps = float(double(hudTickFrames) / hSec);
                liveStats.gxFps = float(double(curGxHud - hudTickGx) / hSec);
                liveStats.speedPct = float(100.0 * double(liveStats.gxFps) / 59.94);
                liveStats.draws = u32(g_vitaDrawCalls.load(std::memory_order_relaxed));
                liveStats.verts = u32(g_vitaVerts.load(std::memory_order_relaxed));
                liveStats.cpuMhz = scePowerGetArmClockFrequency();
                vitaOverlaySetStats(liveStats);
                hudTickUs = lastSwapUs;
                hudTickFrames = 0;
                hudTickGx = curGxHud;
            }
            if (renderedFrames == 1) {
                windowFrames = 0;
                windowStartUs = lastSwapUs;
                windowGxStart = g_vitaGxFrames.load();
                windowSkipStart = g_vitaDisplaySkips.load();
                g_profGxCapUs.store(0, std::memory_order_relaxed);
                g_profAxUs.store(0, std::memory_order_relaxed);
                g_profIrqUs.store(0, std::memory_order_relaxed);
                g_profPrepUs.store(0, std::memory_order_relaxed);
                g_profPrepStateUs.store(0, std::memory_order_relaxed);
                g_profPrepStateBytes.store(0, std::memory_order_relaxed);
                g_profPrepDrawBytes.store(0, std::memory_order_relaxed);
                g_profPrepRuns.store(0, std::memory_order_relaxed);
                g_profPrepFrames.store(0, std::memory_order_relaxed);
                g_profRenUs.store(0, std::memory_order_relaxed);
                g_profViWaitUs.store(0, std::memory_order_relaxed);
                for (int k = 0; k < 8; k++) {
                    g_profIrqSrcUs[k].store(0, std::memory_order_relaxed);
                    g_profIrqSrcN[k].store(0, std::memory_order_relaxed);
                }
                (void)vitaProfTakeTop10();
                (void)vitaProfTakeIncl();
                log("[vita] rendered=1 gx=%llu vi=%llu draws=%llu tex=%llu mods=[%s]\n",
                    (unsigned long long)windowGxStart,
                    (unsigned long long)viRetraces(),
                    (unsigned long long)g_vitaDrawCalls.load(),
                    (unsigned long long)g_vitaTexCount.load(),
                    vitaLoadedModulesSummary().c_str());
            } else if (++windowFrames >= 120u || (lastSwapUs - windowStartUs >= 3000000u && windowFrames >= 8u)) {
                // Wave 16: a window is 120 rendered frames or 3 s, whichever comes first, so slow
                // parts (the intro at ~6 fps) are not averaged over 20 s with loads around them.
                const double wf = double(windowFrames);
                windowFrames = 0;
                const SceUInt64 nowUs = lastSwapUs;
                const double sec = double(nowUs - windowStartUs) * 1e-6;
                const u64 curGx = g_vitaGxFrames.load();
                const u64 dGx = curGx - windowGxStart;
                const double wallMs = (sec > 0.0) ? (sec * 1000.0 / wf) : 0.0;
                const double renFps = (sec > 0.001) ? (wf / sec) : 0.0;
                const double gxFps = (sec > 0.001) ? (double(dGx) / sec) : 0.0;
                const double divGx = dGx ? double(dGx) : 1.0;
                const double gxCapMs = double(g_profGxCapUs.exchange(0, std::memory_order_relaxed)) / (1000.0 * divGx);
                const double axMs = double(g_profAxUs.exchange(0, std::memory_order_relaxed)) / (1000.0 * divGx);
                const double irqMs = double(g_profIrqUs.exchange(0, std::memory_order_relaxed)) / (1000.0 * divGx);
                const double prepMs = double(g_profPrepUs.exchange(0, std::memory_order_relaxed)) / (1000.0 * wf);
                const double renMs = double(g_profRenUs.exchange(0, std::memory_order_relaxed)) / (1000.0 * wf);
                double drawKbPerRun = 0.0;  // Wave 87
                {
                    // Core 2 split: how much of prep is state-only replay of skipped frames, and the
                    // stream sizes it chews through, per prep run.
                    const u64 runs = g_profPrepRuns.exchange(0, std::memory_order_relaxed);
                    const double divRuns = runs ? double(runs) : 1.0;
                    const double stUs = double(g_profPrepStateUs.exchange(0, std::memory_order_relaxed));
                    const double stKB = double(g_profPrepStateBytes.exchange(0, std::memory_order_relaxed)) / 1024.0;
                    const double drKB = double(g_profPrepDrawBytes.exchange(0, std::memory_order_relaxed)) / 1024.0;
                    drawKbPerRun = drKB / divRuns;
                    const double fr = double(g_profPrepFrames.exchange(0, std::memory_order_relaxed));
                    log("[core2] runs=%llu (%.1f/s) | per run: state %.2f ms on %.0f KB, drawn frame %.0f KB, %.2f game frames | vtx/run: %s\n",
                        (unsigned long long)runs, sec > 0.001 ? double(runs) / sec : 0.0,
                        stUs / (1000.0 * divRuns), stKB / divRuns, drKB / divRuns, fr / divRuns,
                        vitaGxTakeVtxPaths(divRuns).c_str());
                }
                windowStartUs = nowUs;
                windowGxStart = curGx;
                log("[prof] %.0ff: wall=%.1fms/f (ren=%.1f fps, gx=%.1f fps) | gxCap=%.2fms | ax=%.2fms | irq=%.2fms | prep=%.2fms | ren=%.2fms | draws=%llu verts=%llu dl=%llu/%llu tex=%llu mods=[%s]\n",
                    wf, wallMs, renFps, gxFps, gxCapMs, axMs, irqMs, prepMs, renMs,
                    (unsigned long long)g_vitaDrawCalls.load(),
                    (unsigned long long)g_vitaVerts.load(),
                    (unsigned long long)g_vitaDlHits.load(),
                    (unsigned long long)(g_vitaDlHits.load() + g_vitaDlMisses.load()),
                    (unsigned long long)g_vitaTexCount.load(),
                    vitaLoadedModulesSummary().c_str());
                log("[mem] %s\n", vitaGxMemSummary().c_str());
                // Wave 72: [prof] ren= is Core 0 time (vitaGL calls). This line is the GPU itself.
                double gpuMs = 0.0;
                if (const std::string gpuLine = vitaPerfTakeGpu(gpuMs); !gpuLine.empty()) {
                    log("[gpu] %s\n", gpuLine.c_str());
                }
                if (const std::string fill = vitaGxTakeFill(); !fill.empty()) log("[fill] %s\n", fill.c_str());  // Wave 97
                liveStats.gpuMs = float(gpuMs);
                // Game speed: SA2B advances its logic once per game frame and assumes 59.94 of them a
                // second, so gx/59.94 is how fast the game really runs (100% = no slow motion).
                // core1 = share of the window the guest CPU was NOT idle-polling for the next retrace.
                const double viWaitMs = double(g_profViWaitUs.exchange(0, std::memory_order_relaxed)) / 1000.0;
                const double winMs = sec * 1000.0;
                const double busyPct = winMs > 0.0 ? 100.0 * (1.0 - viWaitMs / winMs) : 0.0;
                liveStats.fps = float(renFps);
                liveStats.gxFps = float(gxFps);
                liveStats.speedPct = float(100.0 * gxFps / 59.94);
                liveStats.core1BusyPct = float(busyPct);
                liveStats.prepMs = float(prepMs);
                liveStats.renMs = float(renMs);
                vitaEventTestWindow(float(prepMs), float(busyPct), float(renMs), float(gpuMs), float(drawKbPerRun));  // Wave 87
                liveStats.cpuMhz = scePowerGetArmClockFrequency();
                vitaOverlaySetStats(liveStats);
                static const char* const kSrc[8] = {"vi", "ai", "dsp", "aram", "pe", "alarm", "dvd", "other"};
                char irqBuf[256];
                int ip = 0;
                for (int k = 0; k < 8; k++) {
                    const u64 us = g_profIrqSrcUs[k].exchange(0, std::memory_order_relaxed);
                    const u64 n = g_profIrqSrcN[k].exchange(0, std::memory_order_relaxed);
                    if (!n || ip >= int(sizeof(irqBuf)) - 40) continue;
                    ip += std::snprintf(irqBuf + ip, sizeof(irqBuf) - size_t(ip), " %s=%.0fms/%llu",
                                        kSrc[k], double(us) / 1000.0 / sec, (unsigned long long)(double(n) / sec));
                }
                irqBuf[ip] = 0;
                // Per game frame on Core 1: disp = the stage display pass (timed in the sa2bDisplayFrame
                // hooks, averaged over all game frames, skipped ones count 0), vi = vsync wait, irq =
                // interrupt handlers; logic ~= whatever is left (game logic + non-stage drawing).
                (void)g_profPreUs.exchange(0, std::memory_order_relaxed);
                const double dispTotMs = double(g_profDispUs.exchange(0, std::memory_order_relaxed)) / 1000.0;
                const u64 dispDrawn = dGx - std::min<u64>(dGx, g_vitaDisplaySkips.load(std::memory_order_relaxed) - windowSkipStart);
                windowSkipStart = g_vitaDisplaySkips.load(std::memory_order_relaxed);
                const double dispMs = dispTotMs / divGx;
                const double dispPerDrawn = dispDrawn ? dispTotMs / double(dispDrawn) : 0.0;
                const double viPerGx = viWaitMs / divGx;
                const double logicMs = std::max(0.0, (winMs - viWaitMs - dispTotMs) / divGx - irqMs);
                log("[speed] logic=%.0f%% (gx %.1f/59.94) core1=%.0f%% busy | per gx: logic~%.1f disp=%.1f (%.1f per drawn) irq=%.1f vi=%.1f ms | skipped=%llu/%llu (extra %llu) | stale=%llu cb=%08X | arm=%dMHz | irq/s:%s\n",
                    100.0 * gxFps / 59.94, gxFps, busyPct, logicMs, dispMs, dispPerDrawn, irqMs, viPerGx,
                    (unsigned long long)(dGx - dispDrawn), (unsigned long long)dGx,
                    (unsigned long long)g_vitaDisplayExtraSkips.exchange(0, std::memory_order_relaxed),
                    (unsigned long long)g_vitaStaleMerges.exchange(0, std::memory_order_relaxed),
                    rd32(0x803AD548u) /* main-loop frame callback (r13-0x7D78) */,
                    scePowerGetArmClockFrequency() /* Wave 59: PSVshell can change it */, irqBuf);
                {
                    const double kb = double(g_dvdBytes.exchange(0, std::memory_order_relaxed)) / 1024.0;
                    const u64 nReads = g_dvdReads.exchange(0, std::memory_order_relaxed);
                    const double busyMs = double(g_dvdBusyUs.exchange(0, std::memory_order_relaxed)) / 1000.0;
                    log("[waits] vi ms/s by caller: %s | dvd: %.1f reads/s, %.0f KB/s, drive busy %.0f ms/s\n",
                        vitaTakeViSites(sec).c_str(), sec > 0.001 ? double(nReads) / sec : 0.0,
                        sec > 0.001 ? kb / sec : 0.0, sec > 0.001 ? busyMs / sec : 0.0);
                    log("[sleep] %s\n", rt::sched::takeSleepSites(sec).c_str());
                }
#if !defined(SA2B_PLAY_BUILD)  // Wave 64: the play build has no profiler tags
                log("[top10] %s\n", vitaProfTakeTop10().c_str());
                log("[incl] %s\n", vitaProfTakeIncl().c_str());
#else
                (void)vitaProfTakeTop10();  // (keeps the sample table fresh for [vita-stall])
                (void)vitaProfTakeIncl();
#endif
                log("[irqtop] %s\n", vitaProfLastIrqTop().c_str());
                if (rt::sched::g_aiConcOn) {
                    u64 winSamples = 0, winAudio = 0;
                    std::string winTags;
                    vitaProfTakeAiWindow(winSamples, winAudio, winTags);
                    log("[aicore0] %s | Core 1 samples with the lock free: %llu, in audio code: %llu%s\n",
                        rt::sched::aiConcTakeStats(sec).c_str(), (unsigned long long)winSamples,
                        (unsigned long long)winAudio, winTags.c_str());
                }
                log("[core2top] %s\n", vitaGxTakeCore2Top().c_str());
            }
        } else {
            sceKernelDelayThread(500);
            if (++stallTicks == 8000u) {  // ~4 s without a rendered frame
                stallTicks = 0;
                const u32 fn = g_profCurFn;
                const char* nm = (fn & 0x80000000u) ? guestName(fn) : nullptr;
                log("[vita-stall] ren=%llu gx=%llu vi=%llu fn=%08X(%s) irq=%u pend=%08X top10=[%s]\n",
                    (unsigned long long)renderedFrames,
                    (unsigned long long)g_vitaGxFrames.load(),
                    (unsigned long long)viRetraces(),
                    fn, nm ? nm : "",
                    u32(g_profInIrq),
                    u32(g_irqPending),
                    vitaProfTakeTop10().c_str());
            }
        }
    }

    log("[vita] clean exit requested\n");
    vitaPerfShutdown();      // Wave 72
    vitaCpuClockShutdown();  // Wave 68: back to 444, plugin unloaded
    vitaEventTestFlushAtExit();  // Wave 87
    vitaReplayFlushAtExit();
    audioDumpWriteAtExit();  // Wave 62 (vita_audio.cpp, audio_dump)
    logFlush();
    if (powerCbId >= 0) {
        scePowerUnregisterCallback(powerCbId);
        sceKernelDeleteCallback(powerCbId);
    }
    exiFlushCardNow();
    audioShutdown();
    vitaOverlayShutdown();
    vitaGxShutdown();
    sceKernelExitProcess(0);
    return 0;
}
