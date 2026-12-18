#pragma once
// Sleek in-game PS Vita Settings Overlay Menu & Performance HUD for Sonic Adventure 2: Battle.
// Toggle menu with SELECT + L (or SELECT + R). Zero GPU overhead when closed and HUD is off.
#include "vita/vita_config.h"

#include <psp2/ctrl.h>
#include <psp2/types.h>

#include <atomic>
#include <cstdint>

namespace rt {

// While true (menu open or brief post-close grace window), vita_stubs.cpp suppresses game pad input.
extern std::atomic<bool> g_vitaInputBlocked;
// Set when the overlay menu opens so vita_stubs.cpp can inject a clean START pause pulse if in an active stage.
extern std::atomic<bool> g_vitaOverlayPauseReq;

struct VitaOverlayStats {
    float fps = 0.0f;
    float gxFps = 0.0f;
    float speedPct = 100.0f;
    float core1BusyPct = 0.0f;
    float prepMs = 0.0f;
    float renMs = 0.0f;   // Core 0: vitaGL calls of a drawn frame
    float gpuMs = 0.0f;   // Wave 72: real GPU time (gpu_timing), 0 when not measured
    uint32_t draws = 0;
    uint32_t verts = 0;
    int activeResW = 960;
    int activeResH = 544;
    int cpuMhz = 500;     // Wave 82: live ARM clock from scePowerGetArmClockFrequency()
};

// Initialize overlay resources (lazy GL font atlas upload on first render).
void vitaOverlayInit(VitaConfig* cfg, int activeFbW, int activeFbH);

// Wave 85: Interactive first-launch welcome screen (Modern PS Vita vs Classic GameCube).
// Runs on Core 0 right after vitaOverlayInit() before the game boots; saves first_run_done = 1.
void vitaOverlayRunFirstLaunch(VitaConfig& cfg);

// Wave 93: errors found before the game starts, explained on the red screen.
enum class VitaStartupError { None, IsoMissing, IsoBad, Memory, ModulesMissing };
// Draws the text over the current back buffer; main() only, before the game threads start.
// missing / total: Wave 95, for ModulesMissing.
void vitaOverlayDrawStartupError(VitaStartupError error, int missing = 0, int total = 0);

// Feed live performance metrics for the HUD and menu header badge.
void vitaOverlaySetStats(const VitaOverlayStats& stats);

// Poll controller state for menu toggle / navigation / live settings apply.
// Returns true if the user selected "Exit to LiveArea" from the menu.
bool vitaOverlayUpdate(const SceCtrlData& ctrl, SceUInt64 nowUs);

// Wave 87: cutscene test mode, name of the cutscene that starts (Core 0).
void vitaOverlayEventToast(int eventId);

// Draw HUD (if enabled) and/or Menu overlay (if open or fading out).
// Must be called on the vitaGL Core 0 thread right before vglSwapBuffers(GL_FALSE).
void vitaOverlayRender();

// Free GL font texture before vitaGxShutdown().
void vitaOverlayShutdown();

}  // namespace rt
