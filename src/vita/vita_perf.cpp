// Wave 72 — measurement wave: where Core 1 loses its time, whether flush-to-zero helps, and what the
// GPU really costs. See vita_perf.h and HANDOFF_VITA.md §3bt.
#include "vita/vita_perf.h"
#include "vita/pmu/sa2b_pmu_api.h"

#include <psp2/appmgr.h>
#include <psp2/gxm.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>
#include <taihen.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>

namespace rt {

bool g_pmuOn = false;
extern bool g_vitaChunkNative;  // Wave 73 (vita_hle_fast.cpp)
extern bool g_vitaGinjaNative;  // Wave 74 (same)
extern bool g_vitaLightLoops;   // Wave 75 (same)
bool g_perfLoopAb = false;

namespace {

// ---------------------------------------------------------------- FPSCR / flush-to-zero
constexpr u32 kFpscrFz = 1u << 24;
int s_ftzMode = 0;
std::atomic<bool> s_fpscrLogged{false};

inline u32 fpscrGet() {
    u32 v = 0;
#if defined(__arm__)
    asm volatile("vmrs %0, fpscr" : "=r"(v));
#endif
    return v;
}
inline void fpscrSet(u32 v) {
#if defined(__arm__)
    asm volatile("vmsr fpscr, %0" ::"r"(v));
#else
    (void)v;
#endif
}

// A/B of the display pass: flush-to-zero, or the native Chunk (Wave 73) or Ginja (Wave 74) draw.
// Groups of 4 drawn frames, off-on-on-off, so a view that slowly gets heavier or
// lighter cancels out. One difference (on - off) per group.
enum AbWhat { AB_NONE, AB_FTZ, AB_CHUNK, AB_GINJA, AB_LOOPS };
int s_ab = AB_NONE;
bool* s_abFlag = nullptr;  // code path switched by the A/B (null: flush-to-zero)
u32 s_drawn = 0;         // drawn frames since the start
u32 s_fpscrSaved = 0;
SceUInt64 s_dispT0 = 0;
float s_abT[4] = {};
struct AbAcc {
    u32 n = 0;
    double off = 0, on = 0, d = 0, d2 = 0;
    void add(double offMs, double onMs) {
        n++;
        off += offMs;
        on += onMs;
        d += onMs - offMs;
        d2 += (onMs - offMs) * (onMs - offMs);
    }
    double mean() const { return n ? d / n : 0.0; }
    double err() const {  // standard error of the mean difference
        if (n < 2) return 0.0;
        const double var = std::max(0.0, (d2 - d * d / n) / (n - 1));
        return std::sqrt(var / n);
    }
};
AbAcc s_abWin, s_abAll;
SceUInt64 s_abLastLog = 0;

inline bool abSlotOn(u32 k) { return k == 1u || k == 2u; }

// Wave 75 (light_loops): the state also covers the logic steps that follow the display pass, so the
// group closes at the start of the next one. Groups whose four frames did not run the same number of
// logic steps are dropped.
u32 s_loopSlot = 0;
u32 s_loopUs[4][PERF_LOOPS] = {};
u32 s_loopSteps[4] = {};
AbAcc s_loopWin[PERF_LOOPS], s_loopAll[PERF_LOOPS];
u32 s_loopDropped = 0;

void loopGroupClose() {
    const u32 steps = s_loopSteps[0];
    if (steps == 0u || s_loopSteps[1] != steps || s_loopSteps[2] != steps || s_loopSteps[3] != steps) {
        s_loopDropped++;
        return;
    }
    for (u32 w = 0; w < PERF_LOOPS; w++) {
        const u32 a = s_loopUs[0][w], b = s_loopUs[1][w], d = s_loopUs[2][w], e = s_loopUs[3][w];
        const u32 hi = std::max(std::max(a, b), std::max(d, e)), lo = std::min(std::min(a, b), std::min(d, e));
        if (hi > lo + lo / 2u + 20u) continue;  // load, spawn burst
        s_loopWin[w].add(0.5e-3 * double(a + e), 0.5e-3 * double(b + d));
        s_loopAll[w].add(0.5e-3 * double(a + e), 0.5e-3 * double(b + d));
    }
}

void loopAbFrame(u32 n) {
    const u32 k = n & 3u;
    if (k == 0u) {
        if (n != 0u) loopGroupClose();
        std::memset(s_loopUs, 0, sizeof(s_loopUs));
        std::memset(s_loopSteps, 0, sizeof(s_loopSteps));
    }
    s_loopSlot = k;
}

void loopAbLog() {
    static const char* const kName[PERF_LOOPS] = {"collision lists", "logic lists"};
    for (u32 w = 0; w < PERF_LOOPS; w++) {
        AbAcc& a = s_loopWin[w];
        const AbAcc& t = s_loopAll[w];
        if (a.n) {
            log("[ab] light_loops %s: off %.3f ms, on %.3f ms, on-off %+.3f ms (+/- %.3f, %u groups) | since start: on-off %+.3f ms (+/- %.3f, %u groups, %u dropped)\n",
                kName[w], a.off / a.n, a.on / a.n, a.mean(), a.err(), a.n, t.mean(), t.err(), t.n, s_loopDropped);
        }
        a = AbAcc{};
    }
}

// Wave 75: what each core does when it does not run us. The cycle counter stops while a core sleeps,
// so ≈6 % of the display pass was missing from Wave 72 on. Sleeping shows up here as idle time (the
// game thread was blocked), another thread as switches without idle time, a lower clock as neither.
SceKernelSystemInfo s_sysWin{}, s_sysPass{};
bool s_sysWinOk = false, s_sysPassOk = false;
SceUInt64 s_sysWinT0 = 0, s_sysPassT0 = 0;
double s_passUs = 0, s_passIdle = 0;
u32 s_passes = 0, s_passSwitch = 0, s_passWake = 0, s_passIdleN = 0;

inline bool sysInfo(SceKernelSystemInfo& si) {
    si.size = sizeof(si);
    return sceKernelGetSystemInfo(&si) >= 0;
}

void coresPassBegin() { s_sysPassOk = sysInfo(s_sysPass); s_sysPassT0 = sceKernelGetProcessTimeWide(); }

void coresPassEnd() {
    const SceUInt64 now = sceKernelGetProcessTimeWide();
    SceKernelSystemInfo si{};
    const bool ok = sysInfo(si);
    static bool s_saidNo = false;
    if (!ok && !s_saidNo) {
        s_saidNo = true;
        log("[cores] sceKernelGetSystemInfo refused: no per-core idle time\n");
    }
    if (!ok) return;
    if (s_sysPassOk) {
        const SceUInt64 idle = si.cpuInfo[1].idleClock - s_sysPass.cpuInfo[1].idleClock;
        s_passes++;
        s_passUs += double(now - s_sysPassT0);
        s_passIdle += double(idle);
        s_passIdleN += idle != 0;
        s_passSwitch += si.cpuInfo[1].threadSwitchCount - s_sysPass.cpuInfo[1].threadSwitchCount;
        s_passWake += si.cpuInfo[1].comesOutOfIdleCount - s_sysPass.cpuInfo[1].comesOutOfIdleCount;
    }
    if (!s_sysWinOk) {
        s_sysWin = si;
        s_sysWinT0 = now;
        s_sysWinOk = true;
        return;
    }
    if (now - s_sysWinT0 < 4000000u || !s_passes) return;
    const double w = double(now - s_sysWinT0);
    char buf[256];
    int p = 0;
    for (u32 k = 0; k < 4u; k++) {
        p += std::snprintf(buf + p, sizeof(buf) - size_t(p), " C%u %.1f%% (%.0f sw/s)", k,
                           100.0 * double(si.cpuInfo[k].idleClock - s_sysWin.cpuInfo[k].idleClock) / w,
                           1e6 * double(si.cpuInfo[k].threadSwitchCount - s_sysWin.cpuInfo[k].threadSwitchCount) / w);
    }
    log("[cores] idle:%s | display pass on C1: %.2f ms, idle %.0f us in %u of %u passes, %.1f switches, %.1f wake-ups per pass\n",
        buf, s_passUs / s_passes / 1000.0, s_passIdle / s_passes, s_passIdleN, s_passes,
        double(s_passSwitch) / s_passes, double(s_passWake) / s_passes);
    s_sysWin = si;
    s_sysWinT0 = now;
    s_passes = s_passSwitch = s_passWake = s_passIdleN = 0;
    s_passUs = s_passIdle = 0;
}

void abMaybeLog(SceUInt64 now) {
    if (s_abLastLog == 0) s_abLastLog = now;
    if (now - s_abLastLog < 4000000u || s_abWin.n < 4u) return;
    log("%s display pass: off %.2f ms, on %.2f ms, on-off %+.3f ms (+/- %.3f, %u groups) | since start: on-off %+.3f ms (+/- %.3f, %u groups)\n",
        s_ab == AB_LOOPS ? "[ab] light_loops" : s_ab == AB_GINJA ? "[ab] ginja_native" : s_ab == AB_CHUNK ? "[ab] chunk_native" : "[ftz]", s_abWin.off / s_abWin.n, s_abWin.on / s_abWin.n, s_abWin.mean(),
        s_abWin.err(), s_abWin.n, s_abAll.mean(), s_abAll.err(), s_abAll.n);
    if (s_ab == AB_LOOPS) loopAbLog();
    s_abWin = AbAcc{};
    s_abLastLog = now;
}

// ---------------------------------------------------------------- Cortex-A9 counters
Sa2bPmuApi s_pmu{};
SceUID s_pmuKmod = -1, s_pmuUmod = -1;
bool s_pmuWanted = false;  // plugin answers; counting starts with the first guest thread
std::atomic<bool> s_pmuStop{false};

struct EvSet {
    u8 ev[6];
    const char* name[6];
};
// Counter 0 counts instructions in every set (0x68: instructions leaving the rename stage, close to
// instructions executed), so every other number can be given per 1000 instructions.
constexpr u32 kSets = 4;
constexpr EvSet kSet[kSets] = {
    {{0x68, 0x60, 0x61, 0x62, 0x66, 0x67}, {"inst", "icstall", "dcstall", "tlbstall", "nodispatch", "empty"}},
    {{0x68, 0x01, 0x03, 0x04, 0x10, 0x12}, {"inst", "icmiss", "dcmiss", "dcaccess", "mispred", "branch"}},
    {{0x68, 0x81, 0x80, 0x82, 0x83, 0x65}, {"inst", "wrstall", "pldstall", "itlbstall", "dtlbstall", "evict"}},
    {{0x68, 0x73, 0x74, 0x84, 0x85, 0x86}, {"inst", "fpu", "neon", "iutlbstall", "dutlbstall", "dmbstall"}},
};
// true: cycles (printed in % of the region's cycles), false: events (per 1000 instructions)
constexpr bool kIsCycles[kSets][6] = {
    {false, true, true, true, true, true},
    {false, false, false, false, false, false},
    {false, true, true, true, true, false},
    {false, false, false, true, true, true},
};
constexpr const char* kRegionName[PMU_REGIONS] = {"logic", "display", "wait", "disp 8002437C", "disp 80098280", "main 8009F8A0"};

struct PmuAcc {
    u64 ev[6];
    u64 cycles;
};
PmuAcc s_acc[PMU_REGIONS][kSets];
u32 s_setFrames[kSets];
Sa2bPmuSample s_prev{};
bool s_prevOk = false;
u32 s_region = PMU_LOGIC;
u32 s_set = 0;
u32 s_marks = 0, s_lost = 0;
SceUInt64 s_pmuLastLog = 0;

inline bool sampleOk(const Sa2bPmuSample& s) {
    return s.core == 1u && (s.pmcr & 1u) != 0u && s.cnten == SA2B_PMU_CNTEN;
}

// ---------------------------------------------------------------- Core 1 clock
// Wave 72 counted ≈470 million cycles per second of display pass while the Vita reports 500 MHz.
// Either the clock is lower, or ≈6 % of the time Core 1 runs something the counter does not see.
// Told apart here: the best single stretch gives the clock (nothing came in between), the average
// gives what is lost, and the thread's own run time says whether another thread took it.
struct ClockAcc {
    double cycles = 0, us = 0, runUs = 0, best = 0, worst = 1e9;
    u32 n = 0;
    void add(double cyc, double t, double run) {
        if (t < 2000.0) return;
        const double mhz = cyc / t;
        n++;
        cycles += cyc;
        us += t;
        runUs += run;
        best = std::max(best, mhz);
        worst = std::min(worst, mhz);
    }
};
ClockAcc s_clk;
u32 s_clkC0 = 0;
SceUInt64 s_clkT0 = 0, s_clkRun0 = 0;

SceUInt64 threadRunUs() {
    SceKernelThreadInfo ti{};
    ti.size = sizeof(ti);
    return sceKernelGetThreadInfo(sceKernelGetThreadId(), &ti) < 0 ? 0 : SceUInt64(ti.runClocks);
}

void pmuClockTest() {
    ClockAcc a;
    Sa2bPmuSample s{};
    const SceUInt64 run0 = threadRunUs(), w0 = sceKernelGetProcessTimeWide();
    for (int k = 0; k < 20; k++) {
        s_pmu.read(&s);
        const u32 c0 = s.cycles;
        const SceUInt64 t0 = sceKernelGetProcessTimeWide();
        SceUInt64 t = t0;
        while (t - t0 < 3000u) t = sceKernelGetProcessTimeWide();
        s_pmu.read(&s);
        a.add(double(s.cycles - c0), double(t - t0), 0.0);
    }
    const SceUInt64 w = sceKernelGetProcessTimeWide() - w0;
    log("[clock] busy loop, 20 x 3 ms: %.1f MHz on average, best %.1f, worst %.1f | thread run time %.1f%% of the elapsed time | reported: arm %d MHz\n",
        a.cycles / a.us, a.best, a.worst, 100.0 * double(threadRunUs() - run0) / double(w), scePowerGetArmClockFrequency());
}

void pmuProgramSet(u32 set) {
    const u8* e = kSet[set].ev;
    s_pmu.program(u32(e[0]) | (u32(e[1]) << 8) | (u32(e[2]) << 16) | (u32(e[3]) << 24), u32(e[4]) | (u32(e[5]) << 8));
    s_set = set;
    s_prevOk = s_pmu.read(&s_prev) >= 0 && sampleOk(s_prev);
}

void pmuLog() {
    u32 frames = 0;
    for (u32 k = 0; k < kSets; k++) frames += s_setFrames[k];
    log("[pmu] %u drawn frames, %u marks, %u intervals lost\n", frames, s_marks, s_lost);
    if (s_clk.n) {
        log("[clock] display passes: %.1f MHz on average, best %.1f, worst %.1f (%u passes) | thread run time %.1f%% of the elapsed time\n",
            s_clk.cycles / s_clk.us, s_clk.best, s_clk.worst, s_clk.n, 100.0 * s_clk.runUs / s_clk.us);
        s_clk = ClockAcc{};
    }
    for (u32 r = 0; r < PMU_REGIONS; r++) {
        if (r == PMU_WAIT) continue;  // idle loop, says nothing
        char buf[640];
        int p = 0;
        auto put = [&](const char* fmt, auto... a) {
            if (p < int(sizeof(buf)) - 48) p += std::snprintf(buf + p, sizeof(buf) - size_t(p), fmt, a...);
        };
        u64 cyc = 0, inst = 0;
        for (u32 k = 0; k < kSets; k++) cyc += s_acc[r][k].cycles, inst += s_acc[r][k].ev[0];
        if (!cyc || !inst || !frames) continue;
        put("%s: %.2f Mcycles/f, ipc %.2f", kRegionName[r], double(cyc) / 1e6 / frames, double(inst) / double(cyc));
        for (u32 k = 0; k < kSets; k++) {
            const PmuAcc& a = s_acc[r][k];
            if (!a.cycles || !a.ev[0]) continue;
            put(" |");
            for (u32 i = 1; i < 6; i++) {
                if (kIsCycles[k][i]) put(" %s %.1f%%", kSet[k].name[i], 100.0 * double(a.ev[i]) / double(a.cycles));
                else put(" %s %.2f/k", kSet[k].name[i], 1000.0 * double(a.ev[i]) / double(a.ev[0]));
            }
        }
        log("[pmu] %s\n", buf);
    }
    std::memset(s_acc, 0, sizeof(s_acc));
    std::memset(s_setFrames, 0, sizeof(s_setFrames));
    s_marks = s_lost = 0;
}

// Known loop, so the log shows whether the counters count at all and what one reading costs.
void pmuSelfTest() {
    pmuProgramSet(1);
    Sa2bPmuSample a{}, b{};
    const int rc = s_pmu.read(&a);
    u32 n = 100000;
#if defined(__arm__)
    asm volatile("1:\n\tsubs %0, %0, #1\n\tbne 1b" : "+r"(n)::"cc");
#endif
    s_pmu.read(&b);
    log("[pmu] self-test (100000 turns of a 2-instruction loop): rc=%d core=%u cycles=%u inst=%u branches=%u mispredicted=%u dcmiss=%u | pmcr=%08X cnten=%08X\n",
        rc, b.core, b.cycles - a.cycles, b.ev[0] - a.ev[0], b.ev[5] - a.ev[5], b.ev[4] - a.ev[4], b.ev[2] - a.ev[2],
        b.pmcr, b.cnten);
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
    for (int i = 0; i < 1000; i++) s_pmu.read(&a);
    log("[pmu] one reading costs %.2f us\n", double(sceKernelGetProcessTimeWide() - t0) / 1000.0);
}

void pmuLoad() {
    SceIoStat st{};
    if (sceIoGetstat("app0:sa2b_pmu_user.suprx", &st) < 0) {
        log("[pmu] no counter plugin in this VPK (only in sa2b_vita_pmu.vpk): counters off\n");
        return;
    }
    char title[32] = {};
    if (sceAppMgrAppParamGetString(0, 12, title, sizeof(title)) < 0 || title[0] == 0) std::snprintf(title, sizeof(title), "SA2BVITA1");
    char path[96];
    std::snprintf(path, sizeof(path), "ux0:app/%s/sa2b_pmu.skprx", title);
    s_pmuKmod = taiLoadStartKernelModule(path, 0, nullptr, 0);
    if (s_pmuKmod < 0) {
        log("[pmu] kernel plugin not loaded by this launch (0x%08X%s): trying the copy already loaded\n", u32(s_pmuKmod),
            u32(s_pmuKmod) == 0x90010009u ? ", not allowed: turn on Enable Unsafe Homebrew in HENkaku Settings" : "");
    }
    Sa2bPmuBootArgs boot{&s_pmu};
    int status = 0;
    s_pmuUmod = sceKernelLoadStartModule("app0:sa2b_pmu_user.suprx", sizeof(boot), &boot, 0, nullptr, &status);
    if (s_pmuUmod < 0 || !s_pmu.version || s_pmu.version() != SA2B_PMU_MAGIC) {
        log("[pmu] counters unavailable (bridge 0x%08X, status %d)\n", u32(s_pmuUmod), status);
        s_pmu = {};
        return;
    }
    s_pmuWanted = true;
    log("[pmu] counter plugin ready (%s)\n", s_pmuKmod >= 0 ? "loaded" : "already loaded");
}

// ---------------------------------------------------------------- GPU time
// vitaGL ends every scene with sceGxmEndScene(ctx, NULL, &query_fence): the GPU writes query_fence's
// value when the scene's pixels are done. The link wraps that call (--wrap=sceGxmEndScene): the
// wrapper notes the time the scene was sent and adds a vertex notification; a small Core 0 thread
// then notes when each value shows up (checked every 150 us).
struct Scene {
    SceUInt64 kick;
    volatile unsigned int* fragAddr;
    u32 fragVal;
    u32 vtxVal;   // 0: vitaGL used the vertex notification itself
    u32 frame;
};
#if defined(SA2B_PLAY_BUILD)
constexpr u32 kGpuPollUs = 1000;  // Wave 97: light for Core 0, times good to about 1 ms
#else
constexpr u32 kGpuPollUs = 150;
#endif
constexpr u32 kSceneRing = 64;
constexpr u32 kVtxSlot = 505;  // notification region word (512 of them; vitaGL takes the first ones)
Scene s_scenes[kSceneRing];
std::atomic<u32> s_sceneWr{0}, s_sceneRd{0};
std::atomic<u32> s_frameId{1};
std::atomic<bool> s_gpuOn{false};
volatile unsigned int* s_vtxAddr = nullptr;
u32 s_vtxSeq = 0;
SceUID s_gpuSema = -1;

constexpr u32 kGpuBuckets = 200;  // 0.25 ms each, 0..50 ms
struct GpuWin {
    u32 frames = 0, scenes = 0, dropped = 0, timeouts = 0;
    double busy = 0, vtx = 0, frag = 0, maxMs = 0, minMs = 1e9;
    u16 hist[kGpuBuckets] = {};
};
std::mutex s_gpuMu;
GpuWin s_gpuWin;
std::atomic<u32> s_sceneDropped{0};

int gpuThread(SceSize, void*) {
    SceUInt64 prevVtx = 0, prevFrag = 0;
    u32 curFrame = 0, curScenes = 0;
    double busy = 0, vtx = 0, frag = 0;
    for (;;) {
        if (sceKernelWaitSema(s_gpuSema, 1, nullptr) < 0) return 0;
        const u32 rd = s_sceneRd.load(std::memory_order_relaxed);
        if (rd == s_sceneWr.load(std::memory_order_acquire)) continue;
        const Scene sc = s_scenes[rd % kSceneRing];
        s_sceneRd.store(rd + 1u, std::memory_order_release);
        SceUInt64 v = sc.vtxVal ? 0 : sc.kick, f = 0;
        bool timeout = false;
        for (;;) {
            const SceUInt64 t = sceKernelGetProcessTimeWide();
            if (!v && s32(*s_vtxAddr - sc.vtxVal) >= 0) v = t;
            if (s32(*sc.fragAddr - sc.fragVal) >= 0) { f = t; break; }
            if (t - sc.kick > 500000u) { timeout = true; break; }
            sceKernelDelayThread(kGpuPollUs);
        }
        if (sc.frame != curFrame) {
            if (curScenes) {
                std::lock_guard<std::mutex> lk(s_gpuMu);
                GpuWin& w = s_gpuWin;
                w.frames++;
                w.scenes += curScenes;
                w.busy += busy;
                w.vtx += vtx;
                w.frag += frag;
                w.maxMs = std::max(w.maxMs, busy);
                w.minMs = std::min(w.minMs, busy);
                w.hist[std::min(kGpuBuckets - 1u, u32(busy * 4.0))]++;
            }
            curFrame = sc.frame;
            curScenes = 0;
            busy = vtx = frag = 0;
        }
        if (timeout) {
            std::lock_guard<std::mutex> lk(s_gpuMu);
            s_gpuWin.timeouts++;
            prevVtx = prevFrag = sceKernelGetProcessTimeWide();
            continue;
        }
        if (!v || v > f) v = f;
        // The GPU works on one vertex job and one pixel job at a time, in order.
        vtx += double(v - std::min(v, std::max(sc.kick, prevVtx))) / 1000.0;
        frag += double(f - std::min(f, std::max(v, prevFrag))) / 1000.0;
        busy += double(f - std::min(f, std::max(sc.kick, prevFrag))) / 1000.0;
        prevVtx = v;
        prevFrag = f;
        curScenes++;
    }
}

void gpuTimingInit() {
    volatile unsigned int* region = sceGxmGetNotificationRegion();
    if (!region) {
        log("[gpu] no notification region: GPU timing off\n");
        return;
    }
    s_vtxAddr = region + kVtxSlot;
    *s_vtxAddr = 0;
    s_gpuSema = sceKernelCreateSema("sa2b_gpu_sema", 0, 0, int(kSceneRing) * 2, nullptr);
    const SceUID th = sceKernelCreateThread("sa2b_gputime", gpuThread, 64, 0x4000, 0, 0x10000 /* Core 0 */, nullptr);
    if (s_gpuSema < 0 || th < 0) {
        log("[gpu] GPU timing off (sema 0x%08X, thread 0x%08X)\n", u32(s_gpuSema), u32(th));
        return;
    }
    sceKernelStartThread(th, 0, nullptr);
    s_gpuOn.store(true, std::memory_order_release);
    log("[gpu] GPU timing on (scene notifications)\n");
}

}  // namespace

u32 perfNowUs() { return sceKernelGetProcessTimeLow(); }

void perfLoopAdd(u32 which, u32 us) {
    s_loopUs[s_loopSlot][which] += us;
    if (which == PERF_LOOP_COLLISIONS) s_loopSteps[s_loopSlot]++;  // once per logic step
}

void vitaPerfInit(int fpuFtz, int chunkNative, int ginjaNative, int lightLoops, bool perfCounters, bool gpuTiming) {
#if defined(SA2B_PLAY_BUILD)
    // config.ini is shared with the measure build: no A/B and no counters while playing.
    if (fpuFtz == 2) fpuFtz = 0;
    if (chunkNative == 2) chunkNative = 1;
    if (ginjaNative == 2) ginjaNative = 1;
    if (lightLoops == 2) lightLoops = 1;
    perfCounters = false;  // Wave 97: GPU timing stays (gpu_timing), checked less often: see kGpuPollUs
#endif
    s_ftzMode = fpuFtz;
    log("[ftz] fpu_ftz=%d (%s)\n", fpuFtz,
        fpuFtz == 1 ? "on for the whole game on Core 1" : fpuFtz == 2 ? "A/B between drawn frames, display pass only" : "left as the Vita sets it");
    // One A/B at a time: they use the same frame groups. The others then count as "on".
    s_ab = lightLoops == 2 ? AB_LOOPS : ginjaNative == 2 ? AB_GINJA : chunkNative == 2 ? AB_CHUNK : fpuFtz == 2 ? AB_FTZ : AB_NONE;
    s_abFlag = s_ab == AB_LOOPS ? &g_vitaLightLoops : s_ab == AB_GINJA ? &g_vitaGinjaNative : s_ab == AB_CHUNK ? &g_vitaChunkNative : nullptr;
    g_vitaChunkNative = chunkNative != 0;
    g_vitaGinjaNative = ginjaNative != 0;
    g_vitaLightLoops = lightLoops != 0;
    g_perfLoopAb = s_ab == AB_LOOPS;
    const auto path = [](int v, bool ab) {
        return ab ? "A/B between drawn frames, display pass only" : v ? "native model draw" : "game code";
    };
    log("[ab] chunk_native=%d (%s), ginja_native=%d (%s)\n", chunkNative, path(chunkNative, s_ab == AB_CHUNK),
        ginjaNative, path(ginjaNative, s_ab == AB_GINJA));
    log("[ab] light_loops=%d (%s)\n", lightLoops,
        s_ab == AB_LOOPS ? "A/B between drawn frames, display and logic" : lightLoops ? "on" : "off");
    if (perfCounters) pmuLoad();
    if (gpuTiming) gpuTimingInit();
}

void vitaPerfGuestThreadStart() {
    const u32 before = fpscrGet();
    if (s_ftzMode == 1) fpscrSet(before | kFpscrFz);
    if (!s_fpscrLogged.exchange(true)) {
        log("[ftz] Core 1 FPSCR at start: %08X (flush-to-zero %d, default NaN %d, rounding %u), now %08X\n", before,
            int((before >> 24) & 1u), int((before >> 25) & 1u), (before >> 22) & 3u, fpscrGet());
        if (s_pmuWanted) {
            pmuSelfTest();
            pmuClockTest();
            pmuProgramSet(0);
            g_pmuOn = true;
        }
    }
}

u32 pmuCurrentRegion() { return s_region; }

void pmuMark(u32 region) {
    if (s_pmuStop.load(std::memory_order_relaxed)) [[unlikely]] {
        g_pmuOn = false;
        return;
    }
    Sa2bPmuSample s{};
    const bool ok = s_pmu.read(&s) >= 0 && sampleOk(s);
    s_marks++;
    if (ok && s_prevOk) {
        PmuAcc& a = s_acc[s_region][s_set];
        for (u32 i = 0; i < 6; i++) a.ev[i] += u32(s.ev[i] - s_prev.ev[i]);
        a.cycles += u32(s.cycles - s_prev.cycles);
    } else {
        s_lost++;
    }
    s_prev = s;
    s_prevOk = ok;
    s_region = region;
}

void vitaPerfDisplayBegin() {
    const u32 n = s_drawn++;
#if !defined(SA2B_PLAY_BUILD)
    coresPassBegin();  // Wave 75
#endif
    if (g_perfLoopAb) loopAbFrame(n);
    if (g_pmuOn) {
        pmuMark(PMU_DISPLAY);
        s_setFrames[s_set]++;
        const SceUInt64 now = sceKernelGetProcessTimeWide();
        if (s_pmuLastLog == 0) s_pmuLastLog = now;
        // Same event set for a whole A/B group, then the next one: each set sees both FZ states.
        if ((n & 3u) == 0u) {
            if (now - s_pmuLastLog >= 4000000u) {
                pmuLog();
                s_pmuLastLog = now;
            }
            pmuProgramSet((n >> 2) % kSets);
        }
        s_clkRun0 = threadRunUs();
        s_clkC0 = s_prev.cycles;
        s_clkT0 = now;
    }
    if (s_ab != AB_NONE) {
        const bool on = abSlotOn(n & 3u);
        if (s_abFlag) {
            *s_abFlag = on;
        } else {
            s_fpscrSaved = fpscrGet();
            fpscrSet(on ? (s_fpscrSaved | kFpscrFz) : (s_fpscrSaved & ~kFpscrFz));
        }
        s_dispT0 = sceKernelGetProcessTimeWide();
    }
}

void vitaPerfDisplayEnd() {
    if (s_ab != AB_NONE) {
        const SceUInt64 now = sceKernelGetProcessTimeWide();
        if (s_ab == AB_LOOPS) (void)0;        // Wave 75: the state holds until the next drawn frame
        else if (s_abFlag) *s_abFlag = true;  // drawing outside the display pass: always native
        else fpscrSet((fpscrGet() & ~kFpscrFz) | (s_fpscrSaved & kFpscrFz));
        const u32 k = (s_drawn - 1u) & 3u;
        s_abT[k] = float(double(now - s_dispT0) / 1000.0);
        if (k == 3u) {
            const float worst = std::max(std::max(s_abT[0], s_abT[1]), std::max(s_abT[2], s_abT[3]));
            const float best = std::min(std::min(s_abT[0], s_abT[1]), std::min(s_abT[2], s_abT[3]));
            if (best > 2.0f && worst < best * 1.5f) {  // no scene change or load inside the group
                const double off = 0.5 * double(s_abT[0] + s_abT[3]), on = 0.5 * double(s_abT[1] + s_abT[2]);
                s_abWin.add(off, on);
                s_abAll.add(off, on);
            }
            abMaybeLog(now);
        }
    }
    if (g_pmuOn) {
        const SceUInt64 now = sceKernelGetProcessTimeWide();
        pmuMark(PMU_LOGIC);
        s_clk.add(double(u32(s_prev.cycles - s_clkC0)), double(now - s_clkT0), double(threadRunUs() - s_clkRun0));
    }
#if !defined(SA2B_PLAY_BUILD)
    coresPassEnd();
#endif
}

void vitaPerfFrameSwapped() { s_frameId.fetch_add(1, std::memory_order_relaxed); }

std::string vitaPerfTakeGpu(double& avgMs) {
    avgMs = 0.0;
    if (!s_gpuOn.load(std::memory_order_acquire)) return {};
    GpuWin w;
    {
        std::lock_guard<std::mutex> lk(s_gpuMu);
        w = s_gpuWin;
        s_gpuWin = GpuWin{};
    }
    const u32 dropped = s_sceneDropped.exchange(0, std::memory_order_relaxed);
    char buf[256];
    if (!w.frames) {
        std::snprintf(buf, sizeof(buf), "no frame timed (%u scenes not tracked, %u timeouts)", dropped, w.timeouts);
        return buf;
    }
    auto pct = [&](double q) {
        const u32 want = u32(q * w.frames);
        u32 c = 0;
        for (u32 i = 0; i < kGpuBuckets; i++) {
            c += w.hist[i];
            if (c > want) return 0.25 * i + 0.125;
        }
        return 0.25 * kGpuBuckets;
    };
    avgMs = w.busy / w.frames;
    std::snprintf(buf, sizeof(buf),
                  "busy %.2f ms per drawn frame (min %.2f, median %.2f, 95%% under %.2f, max %.2f) | vertices %.2f ms, pixels %.2f ms | %.1f scenes/frame, %u frames | not tracked %u, timeouts %u",
                  avgMs, w.minMs, pct(0.5), pct(0.95), w.maxMs, w.vtx / w.frames, w.frag / w.frames,
                  double(w.scenes) / w.frames, w.frames, dropped, w.timeouts);
    return buf;
}

void vitaPerfShutdown() {
    s_gpuOn.store(false, std::memory_order_release);
    if (!s_pmuWanted) return;
    s_pmuStop.store(true, std::memory_order_release);
    sceKernelDelayThread(100 * 1000);  // Core 1 leaves the counter code (several marks per frame)
    if (s_pmuUmod >= 0) sceKernelStopUnloadModule(s_pmuUmod, 0, nullptr, 0, nullptr, nullptr);
    if (s_pmuKmod >= 0) taiStopUnloadKernelModule(s_pmuKmod, 0, nullptr, 0, nullptr, nullptr);
    s_pmuWanted = false;
}

}  // namespace rt

extern "C" {
int __real_sceGxmEndScene(SceGxmContext* ctx, const SceGxmNotification* vtx, const SceGxmNotification* frag);

int __wrap_sceGxmEndScene(SceGxmContext* ctx, const SceGxmNotification* vtx, const SceGxmNotification* frag) {
    using namespace rt;
    if (!s_gpuOn.load(std::memory_order_acquire) || !frag) return __real_sceGxmEndScene(ctx, vtx, frag);
    SceGxmNotification mine{};
    Scene sc{};
    sc.fragAddr = frag->address;
    sc.fragVal = frag->value;
    sc.frame = s_frameId.load(std::memory_order_relaxed);
    if (!vtx) {
        if (++s_vtxSeq == 0u) s_vtxSeq = 1u;
        mine.address = s_vtxAddr;
        mine.value = s_vtxSeq;
        sc.vtxVal = s_vtxSeq;
        vtx = &mine;
    }
    sc.kick = sceKernelGetProcessTimeWide();
    const int rc = __real_sceGxmEndScene(ctx, vtx, frag);
    const u32 wr = s_sceneWr.load(std::memory_order_relaxed);
    if (rc >= 0 && wr - s_sceneRd.load(std::memory_order_acquire) < kSceneRing) {
        s_scenes[wr % kSceneRing] = sc;
        s_sceneWr.store(wr + 1u, std::memory_order_release);
        sceKernelSignalSema(s_gpuSema, 1);
    } else {
        s_sceneDropped.fetch_add(1, std::memory_order_relaxed);
    }
    return rc;
}
}
