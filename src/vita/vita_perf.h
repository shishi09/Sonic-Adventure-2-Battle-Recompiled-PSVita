#pragma once
// Wave 72 — measurement helpers (vita_perf.cpp):
//   [pmu]  Cortex-A9 performance counters on Core 1, per region (needs the kernel plugin of sa2b_vita_pmu.vpk);
//   [ftz]  flush-to-zero on Core 1: off / on / A/B between drawn frames;
//   [ab]   the same A/B for a code path (Waves 73-74: chunk_native / ginja_native = 2);
//          light_loops = 2 (Wave 75) keeps each state for a whole drawn frame and its logic steps;
//   [clock] counted cycles against elapsed time on Core 1 (Wave 73);
//   [cores] idle time and thread switches per core, and inside the display pass (Wave 75);
//   [gpu]  real GPU time per drawn frame, from the sceGxm scene notifications.
#include "runtime/runtime.h"

#include <string>

namespace rt {

enum PmuRegion : u32 {
    PMU_LOGIC = 0,    // everything on Core 1 outside the two regions below (game logic, interrupts, 2D)
    PMU_DISPLAY,      // stage display pass (sa2bDisplayFrame / N), without the two regions below
    PMU_WAIT,         // frame pacer (waiting for the next retrace)
    PMU_DISP_8002437C,  // character display
    PMU_DISP_80098280,  // character display
    PMU_MAIN_8009F8A0,  // player task
    PMU_REGIONS
};

extern bool g_pmuOn;  // counters running (Core 1 only reads and writes it once the game runs)

// fpuFtz: 0 leave the thread default (FZ and DN are already on), 1 forced on, 2 A/B on the display pass (measure build only).
// chunkNative, ginjaNative: 0 game code, 1 native model draw, 2 A/B on the display pass (measure build only).
// lightLoops: 0 Wave 74 loops, 1 lighter loops, 2 A/B over whole drawn frames (measure build only).
void vitaPerfInit(int fpuFtz, int chunkNative, int ginjaNative, int lightLoops, bool perfCounters, bool gpuTiming);
void vitaPerfGuestThreadStart();  // first thing in every Core 1 guest thread
void vitaPerfDisplayBegin();      // around the stage display pass (Core 1)
void vitaPerfDisplayEnd();
void pmuMark(u32 region);         // closes the current region and opens `region`
u32 pmuCurrentRegion();
void vitaPerfFrameSwapped();      // render thread, after vglSwapBuffers
std::string vitaPerfTakeGpu(double& avgMs);  // "" when off
void vitaPerfShutdown();

// Wave 75: time of the two logic loops per drawn frame, for the light_loops A/B only.
enum PerfLoop : u32 { PERF_LOOP_COLLISIONS = 0, PERF_LOOP_LOGIC, PERF_LOOPS };
extern bool g_perfLoopAb;
u32 perfNowUs();
void perfLoopAdd(u32 which, u32 us);
struct PerfLoopTimer {
    u32 which, t0 = 0;
    bool on;
    explicit PerfLoopTimer(u32 w) : which(w), on(g_perfLoopAb) {
        if (on) [[unlikely]] t0 = perfNowUs();
    }
    ~PerfLoopTimer() {
        if (on) [[unlikely]] perfLoopAdd(which, perfNowUs() - t0);
    }
    PerfLoopTimer(const PerfLoopTimer&) = delete;
    PerfLoopTimer& operator=(const PerfLoopTimer&) = delete;
};

// Counts a block in its own region, then gives the previous region back.
struct PmuScope {
    u32 prev = 0;
    bool on;
    explicit PmuScope(u32 region) : on(g_pmuOn) {
        if (on) [[unlikely]] {
            prev = pmuCurrentRegion();
            pmuMark(region);
        }
    }
    ~PmuScope() {
        if (on) [[unlikely]] pmuMark(prev);
    }
    PmuScope(const PmuScope&) = delete;
    PmuScope& operator=(const PmuScope&) = delete;
};

}  // namespace rt
