#pragma once
// PS Vita runtime configuration (ux0:data/sa2b/config.ini) for Sonic Adventure 2: Battle Recompiled.
// Header-only loader/saver so players can adjust FPS target, aspect ratio, audio, CPU clock, and HUD
// without recompiling.

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace rt {

inline constexpr const char* kVitaConfigPath = "ux0:data/sa2b/config.ini";

struct VitaConfig {
    bool target30Fps = true;   // true: 30 FPS pacing (recommended on Vita), false: 60 FPS
    bool widescreen = true;    // true: 16:9, false: 4:3 pillarboxed
    bool audioEnabled = true;  // true: 32 kHz stereo SceAudio, false: muted
    float volume = 1.0f;       // master volume: 0.0f .. 1.0f
    int cpuClockMhz = 500;     // PS Vita ARM clock in MHz (500 = built-in overclock plugin, Wave 68; 444, 333; 0 = not set by the game)
    int hudMode = 0;           // 0 = hidden, 1 = compact (FPS + Speed), 2 = detailed (+ Core1/Core2/GPU)
    int renderWidth = 960;     // internal render width (960, 720, 640, 480)
    int renderHeight = 544;    // internal render height (544, 408, 368, 272)
    bool fastLighting = true;  // true: fast per-draw + 2-light dot lighting (no per-vertex sqrt)
    bool tex16Bit = true;      // true: 16-bit VRAM textures (RGB565/RGBA5551/RGBA4444)
    bool useCgShaders = true;  // true: custom SGX543 CG vertex/fragment shaders + ring VBO/IBO
    bool gpuFrameskip = true;  // true: aggressively drop queued GPU frames when Core 2 falls behind
    bool fastStateReuse = true;  // false: A/B test - no FastStripCache / same-generation batch merge
    bool logic60 = true;         // true (with target30Fps): game logic 60 Hz, stage drawing every other frame
    bool audioReverb = true;     // false: skip the game's AXFX reverb (saves ~4-7% of Core 1, no echo tails)
    int maxSkip = 2;             // logic 60 Hz: most display passes skipped in a row when behind (1..3)
    bool fastDisc = false;       // Wave 16: true = disc reads nearly instant instead of GameCube drive timing
    float drawDistanceScale = 1.0f;  // Wave 25: stage geometry clip distance scale (0.25..2.0, 1.0 = stock)
    bool objectCull = true;      // Wave 52: skip whitelisted objects whose models are all off screen
    bool chunkHashRelax = true;  // Wave 55: fewer full Chunk mesh hashes on meshes that never change
    bool nativeSweep = true;     // Wave 54: native swept-sphere collision solver (0 = game code)
    bool colLinkFlat = true;     // Wave 58: flat collision mesh copies taken when the game builds them
    bool mainSubProfile = true;  // Wave 58: [mainsub] logic timing per object type in boot.log
    bool asyncLog = true;        // Wave 59: boot.log written by a Core 0 thread, log() never waits for the card
    bool bootBench = false;      // Wave 59: timer / memory-mapping micro-benchmarks at boot ([bench] lines; measured, off)
    int aiCore0 = 1;             // Wave 61: AI (audio) interrupt run on Core 0 while Core 1 draws (0 = off)
    int aiDeferMs = 0;           // Wave 65: AI interrupt raised between two display passes waits up to N ms for the next one (0 = off;
                                 // 16 broke the sound on Vita: the AI thread stalls, 303 ring underruns in 17 min, menus at 1/2 speed)
    int inputReplay = 0;         // Wave 61: 0 off, 1 record pad per logic step, 2 replay it (replay.bin)
    int audioDspSync = 1;        // Wave 62: an audio block goes out only once the AX mix that fills it is done
    int movieSnapshot = 1;       // Wave 62: each Sofdec video frame is copied when the game converts it (no torn/stale frames)
    int audioDump = 0;           // Wave 62: keep the last N seconds (10..120) of the Vita sound output, written as WAV at exit
    int wideCull = 1;            // Wave 63: game visibility tests widened to the 16:9 view (widescreen = 1)
    int stg18dIdleFast = 1;      // Wave 63: Dry Lagoon MainSubs 008DE4/00AB00, idle case run natively
    int audioMixWaitMs = 8;      // Wave 63: longest wait for an audio block's mix (0..15 ms, Wave 62 used 4)
    int preventSleep = 1;        // Wave 67: the Vita never dims or sleeps while the game runs (long cutscenes)
    int musicVolume = 70;        // Wave 67: music level, % of the game's own level (0..100)
    int voiceVolume = 100;       // Wave 67: character voices (cutscenes and in-game talk), %
    int sfxVolume = 100;         // Wave 67: sound effects and everything else, %
    int voiceDucking = 6;        // Wave 67: music goes down this many dB while a character talks (0 = off, max 20)
    int texFlushInvalidate = 1;  // Wave 66: DCFlushRange/DCStoreRange drop the cached textures they cover (subtitles)
    int mipmaps = 2;             // Wave 70: 0 off, 1 textures the game samples with mipmaps, 2 also tiling (repeat) textures
    // Wave 72 (measurement, vita_perf.cpp). The play build ignores the A/B mode and both timers.
    int fpuFtz = 0;              // flush-to-zero on Core 1: 0 = as the Vita sets it (already on, Wave 72 log), 1 forced on, 2 A/B
    int ginjaNative = 1;         // Wave 74: native Ginja model draw (same values as chunk_native)
    int lightLoops = 1;          // Wave 75: lighter object / collision loops (same values)
    int chunkNative = 1;         // Wave 73: native Chunk model draw (0 = game code, 2 = A/B between drawn frames, measure build)
    int perfCounters = 1;        // [pmu] lines: Cortex-A9 counters, only with the plugin of sa2b_vita_pmu.vpk
    int gpuTiming = 1;           // [gpu] lines: real GPU time per drawn frame
    int wide2dFix = 1;           // Wave 70: widescreen, screen-space windows drawn through the 3D camera stretched like the 2D HUD
    int texBurstSpread = 1;      // Wave 78: spread mid-game texture upload bursts across frames (0 = all in 1 frame, 1 = 256 KB/frame + 16x16 proxy)
    int mergeOpaque = 1;         // Wave 78: coalesce 3D opaque draws sharing the same pipeline & sampler state across an opaque pass (Weapons Bed)
    int mergeLit = 1;            // Wave 96: light of cached meshes computed with their copy, so that lit draws merge too (Iron Gate)
    int fastPixels = 1;          // Wave 97: short pixel shaders for the usual draws (steam, mist, particles)
    int displayThreadCore0 = 0;  // Wave 78: 0 = log sceGxm display queue thread's core only, 1 = move it to Core 0
    int objectDrawDistance = 0;    // Wave 57: small objects beyond this camera distance are not drawn (0 = off, default since the Wave 57 test)
    // Wave A1 audio (src/vita/vita_audio_fast.cpp)
    int audioNativeVoice = 1;    // per-voice sound driver update: 0 = game code, 1 = native, 2 = A/B log
    bool audioLazyWake = true;   // reverb worker woken only when it sleeps (fewer Core 1 syscalls)
    int audioLateWaitMs = 15;    // wait up to N ms for a late AI buffer swap instead of 5 ms of silence
    // Modern Controls & QoL Pack (active stage gameplay only; menus & Chao World stay classic GC)
    int controlPreset = 1;       // 0 = Classic GC, 1 = Modern Full Split (all characters)
    int rightStickCam = 1;       // 0 = OFF, 1 = Normal, 2 = Invert X
    int lButtonRole = 1;         // 0 = Recenter Cam (L+R), 1 = Bounce / Dive, 2 = Cam Left
    int stickDeadzonePct = 10;   // Left stick radial deadzone in percent (5..25)
    bool diagonalBoost = true;   // 1.14x radial diagonal boost for PS Vita's shorter analog stick
    bool controlHints = true;    // In-game PlayStation HUD B-icon replacement
    int hintsSeenMask = 0;       // Legacy bitmask (preserved for config compatibility)
    int fastSpinDash = 1;        // 0 = Stock (0.40s / 24f), 1 = Fast (0.12s / 7f), 2 = Turbo (0.06s / 4f)
    bool skipBootLogos = true;   // START skips the SEGA / Sonic Team / Dolby / CRI boot logos on launch
    bool muteOmochao = false;    // Silence Omochao stage hint interruptions (keeps voices & music)
    bool unlockAllStages = false; // Non-destructive Stage Select 33-stage unlock in RAM (never alters save)
    bool unlockAllUpgrades = false; // Non-destructive all-28 character upgrades in RAM (never alters save)
    int eventTest = 0;           // Wave 87: cutscene test: 0 off, 1 one cutscene instead of the intro, 2 all 3D ones in a row
    int eventTestId = 15;        // Wave 87: cutscene number (first one for 2), see kEventIds in vita_event_test.h
    int drawHelper = 1;          // Wave 91: Core 0 copies cached vertices for the Core 2 draw thread, 0 = Core 2 alone
    int videoCores = 2;          // Wave 90: full-screen videos decoded on 2 cores, 1 = native on one, 0 = Wave 89 code
    int eventShadowFix = 1;      // Wave 88: cutscene 0015: street shadow see-through as in 0014 (disc: opaque black)
    int menuLang = 0;            // Wave 82: in-game Vita settings menu language (0 = English, 1 = Francais)
    bool firstRunDone = false;   // Wave 85: true after user completes first-launch control style screen
    bool repairedWave96 = false;     // Transient (not saved): see repairWave96Config
    bool menuLangSpecified = false;  // Transient (not saved): true when menu_lang was read from config.ini
};

// Wave 93: the settings the game runs with. The play build ignores the test tools even when config.ini
// (shared with the measure build) turns them on. Returns a copy: saving must keep the file's values.
// The A/B modes and timers of vita_perf.cpp are dropped in vitaPerfInit.
inline VitaConfig vitaRunConfig(const VitaConfig& cfg) {
    VitaConfig run = cfg;
#if defined(SA2B_PLAY_BUILD)
    run.eventTest = 0;
    run.inputReplay = 0;
    run.audioDump = 0;
    run.bootBench = false;
    run.mainSubProfile = false;
    if (run.audioNativeVoice == 2) run.audioNativeVoice = 1;
#endif
    return run;
}

namespace detail {
inline void sanitizeRenderResolution(int& w, int& h) {
    // PS Vita SceDisplay hardware only supports these exact 4 framebuffer resolutions.
    if ((w == 960 && h == 544) || (w == 720 && h == 408) ||
        (w == 640 && h == 368) || (w == 480 && h == 272)) {
        return;
    }
    w = 960;
    h = 544;
}
}  // namespace detail

inline bool saveVitaConfig(const VitaConfig& cfg, const char* path = kVitaConfigPath) {
    if (!path || !*path) return false;
    std::FILE* f = std::fopen(path, "w");
    if (!f) return false;

    const float vol = std::clamp(cfg.volume, 0.0f, 1.0f);
    const float distScale = std::clamp(cfg.drawDistanceScale, 0.25f, 2.0f);
    const int clk = cfg.cpuClockMhz <= 0 ? 0 : cfg.cpuClockMhz >= 470 ? 500 : std::clamp(cfg.cpuClockMhz, 111, 444);
    int rw = cfg.renderWidth, rh = cfg.renderHeight;
    detail::sanitizeRenderResolution(rw, rh);

    std::fprintf(
        f,
        "# Sonic Adventure 2: Battle Recompiled - PS Vita Configuration\n"
        "# Edit values and relaunch to apply changes.\n"
        "\n"
        "# Frame pacing: 1 = 30 FPS (smoother on Vita), 0 = 60 FPS\n"
        "target_30fps = %d\n"
        "\n"
        "# Aspect ratio: 1 = 16:9 widescreen, 0 = 4:3 classic\n"
        "widescreen = %d\n"
        "\n"
        "# Internal render resolution: 960x544 (default), 720x408, 640x368, 480x272\n"
        "render_width = %d\n"
        "render_height = %d\n"
        "\n"
        "# Simplified fast 3D lighting (1 = fast, 0 = accurate)\n"
        "fast_lighting = %d\n"
        "\n"
        "# 16-bit VRAM textures (1 = enabled, 0 = 32-bit RGBA8)\n"
        "tex_16bit = %d\n"
        "\n"
        "# Custom SGX543 CG shaders + ring VBOs (1 = fast GPU lighting/transform, 0 = legacy FF)\n"
        "use_cg_shaders = %d\n"
        "\n"
        "# Aggressive GPU frameskip under heavy load (0 = off, 1 = drop queued GPU frames)\n"
        "gpu_frameskip = %d\n"
        "\n"
        "# Fast GX state reuse (1 = FastStripCache + same-state batch merge, 0 = recompute every draw; A/B test)\n"
        "fast_state_reuse = %d\n"
        "\n"
        "# Logic 60 Hz / display 30 Hz (1 = full game speed: the stage is drawn every other game frame,\n"
        "# only with target_30fps = 1; 0 = draw every game frame, the game slows down under load)\n"
        "logic_60hz = %d\n"
        "\n"
        "# Most stage frames skipped in a row when the game falls behind (1 = strict 30 FPS alternation,\n"
        "# 2 = down to 20 FPS in heavy scenes to keep full game speed, 3 = down to 15 FPS)\n"
        "max_skip = %d\n"
        "\n"
        "# Game audio reverb (1 = as the game has it, 0 = off: no echo tails, ~4-7%% of Core 1 saved)\n"
        "audio_reverb = %d\n"
        "\n"
        "# Disc reads (0 = timed like the GameCube drive, 1 = nearly instant; test for slow cutscenes)\n"
        "fast_disc = %d\n"
        "\n"
        "# Stage geometry draw distance scale (1.00 = stock GameCube, 0.70-0.85 = faster in heavy stages;\n"
        "# does not affect skyboxes, physics, collisions, or object spawns)\n"
        "draw_distance_scale = %.2f\n"
        "\n"
        "# Skip drawing decorative objects that are completely off screen (1 = on, 0 = off;\n"
        "# same picture, set 0 only if an object ever vanishes while it should be visible)\n"
        "object_cull = %d\n"
        "\n"
        "# Hash unchanged 3D models less often before reusing them (1 = on, 0 = off;\n"
        "# set 0 only if a model ever shows a stale shape or texture)\n"
        "chunk_hash_relax = %d\n"
        "\n"
        "# Native collision solver for walls/slopes (1 = on, 0 = the game's own code, slower)\n"
        "native_sweep = %d\n"
        "\n"
        "# Small objects (plants, rocks, decorations) farther than this from the camera are not drawn\n"
        "# (0 = off, stock picture; 400-800 = faster in heavy views, distant small objects pop in later)\n"
        "object_draw_distance = %d\n"
        "\n"
        "# Copy moving collision meshes when the game builds them, for faster floor checks (1 = on, 0 = off)\n"
        "col_link_flat = %d\n"
        "\n"
        "# Log the game logic time per object type in boot.log (1 = on, 0 = off)\n"
        "mainsub_profile = %d\n"
        "\n"
        "# Audio output (32 kHz stereo SceAudio): 1 = enabled, 0 = muted\n"
        "audio_enabled = %d\n"
        "\n"
        "# Master volume: 0.00 to 1.00\n"
        "volume = %.2f\n"
        "\n"
        "# PS Vita ARM CPU clock in MHz: 500 (kept when a PSVshell profile sets 500 MHz, else 444),\n"
        "# 444 or 333; 0 = the game leaves the clock alone (PSVshell profile). boot.log shows the clock used.\n"
        "cpu_clock_mhz = %d\n"
        "\n"
        "# Performance / debug HUD overlay: 0 = hidden, 1 = compact, 2 = detailed\n"
        "show_hud = %d\n"
        "\n"
        "# Modern Controls Pack (active stages only; menus & Chao World always stay classic GC)\n"
        "# control_preset: 0 = Classic GC, 1 = Modern Full Split (1 button = 1 action for all characters)\n"
        "control_preset = %d\n"
        "# right_stick_cam: 0 = OFF, 1 = Normal, 2 = Invert X\n"
        "right_stick_cam = %d\n"
        "# l_button_role: 0 = Recenter Cam, 1 = Bounce / Dive, 2 = Cam Left\n"
        "l_button_role = %d\n"
        "# Left stick radial deadzone in percent (5..25)\n"
        "stick_deadzone = %d\n"
        "# Diagonal boost (1 = 1.14x Vita stick diagonal compensation, 0 = raw)\n"
        "diagonal_boost = %d\n"
        "# In-game PlayStation HUD B-icon replacement (1 = on, 0 = off)\n"
        "control_hints = %d\n"
        "hints_seen_mask = %d\n"
        "# Fast Spin Dash for Sonic/Shadow (0 = stock 0.40s, 1 = Fast 0.12s, 2 = Turbo 0.06s)\n"
        "fast_spin_dash = %d\n"
        "# Skip SEGA / Sonic Team / CRI boot logos on launch (1 = skip, 0 = normal)\n"
        "skip_boot_logos = %d\n"
        "# Silence Omochao stage hint interruptions (1 = muted, 0 = normal; keeps all other voices)\n"
        "mute_omochao = %d\n"
        "# Unlock all 33 Stage Select stages in RAM without modifying your save file (1 = unlock, 0 = normal)\n"
        "unlock_all_stages = %d\n"
        "# Enable all 28 character upgrades in stages without modifying your save file (1 = enable, 0 = normal)\n"
        "unlock_all_upgrades = %d\n",
        cfg.target30Fps ? 1 : 0,
        cfg.widescreen ? 1 : 0,
        rw,
        rh,
        cfg.fastLighting ? 1 : 0,
        cfg.tex16Bit ? 1 : 0,
        cfg.useCgShaders ? 1 : 0,
        cfg.gpuFrameskip ? 1 : 0,
        cfg.fastStateReuse ? 1 : 0,
        cfg.logic60 ? 1 : 0,
        std::clamp(cfg.maxSkip, 1, 3),
        cfg.audioReverb ? 1 : 0,
        cfg.fastDisc ? 1 : 0,
        double(distScale),
        cfg.objectCull ? 1 : 0,
        cfg.chunkHashRelax ? 1 : 0,
        cfg.nativeSweep ? 1 : 0,
        std::clamp(cfg.objectDrawDistance, 0, 5000),
        cfg.colLinkFlat ? 1 : 0,
        cfg.mainSubProfile ? 1 : 0,
        cfg.audioEnabled ? 1 : 0,
        double(vol),
        clk,
        std::clamp(cfg.hudMode, 0, 2),
        std::clamp(cfg.controlPreset, 0, 1),
        std::clamp(cfg.rightStickCam, 0, 2),
        std::clamp(cfg.lButtonRole, 0, 2),
        std::clamp(cfg.stickDeadzonePct, 5, 25),
        cfg.diagonalBoost ? 1 : 0,
        cfg.controlHints ? 1 : 0,
        std::clamp(cfg.hintsSeenMask, 0, 15),
        std::clamp(cfg.fastSpinDash, 0, 2),
        cfg.skipBootLogos ? 1 : 0,
        cfg.muteOmochao ? 1 : 0,
        cfg.unlockAllStages ? 1 : 0,
        cfg.unlockAllUpgrades ? 1 : 0);

    // Wave A1 audio switches (kept in their own block).
    std::fprintf(f,
        "\n"
        "# Sound driver per-voice update on Core 1 (0 = game code, 1 = native: same result, cheaper,\n"
        "# 2 = alternate both and log their cost in boot.log)\n"
        "audio_native_voice = %d\n"
        "# Reverb worker wake-ups (1 = only when it sleeps, 0 = every block)\n"
        "audio_lazy_wake = %d\n"
        "# Late game audio buffer: wait up to N ms instead of playing 5 ms of silence (0 = old behaviour)\n"
        "audio_late_wait_ms = %d\n",
        std::clamp(cfg.audioNativeVoice, 0, 2), cfg.audioLazyWake ? 1 : 0, std::clamp(cfg.audioLateWaitMs, 0, 40));

    // Wave 59 switches.
    std::fprintf(f,
        "\n"
        "# boot.log written in the background by a Core 0 thread (1 = on: the game never waits for the\n"
        "# memory card; 0 = every line written at once, keeps the very last lines before a crash)\n"
        "async_log = %d\n"
        "# Timer and memory speed tests at boot, ~1 s, results in boot.log [bench] lines (1 = on, 0 = off)\n"
        "boot_bench = %d\n",
        cfg.asyncLog ? 1 : 0, cfg.bootBench ? 1 : 0);

    // Wave 61 switches.
    std::fprintf(f,
        "\n"
        "# Audio interrupt run on Core 0 while Core 1 draws the stage (1 = on, 0 = off: all on Core 1).\n"
        "# Restart needed. Set 0 if sound or the game ever misbehaves.\n"
        "ai_core0 = %d\n"
        "# Controller record/replay for speed comparisons (ux0:data/sa2b/replay.bin): 0 = off,\n"
        "# 1 = record from the next stage start, 2 = replay it (same stage, character, settings).\n"
        "input_replay = %d\n",
        std::clamp(cfg.aiCore0, 0, 1), std::clamp(cfg.inputReplay, 0, 2));

    // Wave 87 switches.
    std::fprintf(f,
        "\n"
        "# Cutscene test: 0 = off, 1 = the boot intro is replaced by cutscene event_test_id, 2 = all the 3D\n"
        "# cutscenes from event_test_id on, in a row. Speed of each one in ux0:data/sa2b/event_test.txt.\n"
        "event_test = %d\n"
        "event_test_id = %d\n"
        "# Cutscene 0015 (Sonic runs next to the car): street shadow see-through like in cutscene 0014\n"
        "# (1 = on; 0 = as on the disc, where the pavement is all black).\n"
        "event_shadow_fix = %d\n",
        std::clamp(cfg.eventTest, 0, 2), std::clamp(cfg.eventTestId, 0, 609),
        std::clamp(cfg.eventShadowFix, 0, 1));

    // Wave 65 switches.
    std::fprintf(f,
        "\n"
        "# Audio interrupt that arrives while Core 1 runs the game logic between two drawn frames: wait\n"
        "# up to N ms for the next drawn frame and run it on Core 0 then (0 = off: run it on Core 1).\n"
        "# Needs ai_core0 = 1. Restart needed. Keep 0: 16 made the sound cut out (menus, cutscenes, stages).\n"
        "ai_defer_ms = %d\n",
        std::clamp(cfg.aiDeferMs, 0, 30));

    // Wave 62 switches.
    std::fprintf(f,
        "\n"
        "# Sound: send each 5 ms block only once its mix is finished (1 = on, 0 = old order).\n"
        "audio_dsp_sync = %d\n"
        "# Videos (intro...): copy each video frame when the game makes it (1 = on, 0 = old path).\n"
        "movie_snapshot = %d\n"
        "# Videos: cores used to decode them (2 = fastest, 1 = one core, 0 = old decoder).\n"
        "video_cores = %d\n"
        "# 3D: Core 0 helps Core 2 prepare the models (1 = on, 0 = off).\n"
        "draw_helper = %d\n"
        "# Diagnostic: keep the last N seconds (10-120) of sound, saved as ux0:data/sa2b/audio_dump.wav\n"
        "# when you quit the game properly (0 = off).\n"
        "audio_dump = %d\n",
        std::clamp(cfg.audioDspSync, 0, 1), std::clamp(cfg.movieSnapshot, 0, 1),
        std::clamp(cfg.videoCores, 0, 2), std::clamp(cfg.drawHelper, 0, 1),
        cfg.audioDump > 0 ? std::clamp(cfg.audioDump, 10, 120) : 0);

    // Wave 63 switches.
    std::fprintf(f,
        "\n"
        "# Widescreen: the game's own visibility tests use the 16:9 view, so objects at the screen\n"
        "# sides no longer vanish (1 = on, 0 = 4:3 tests as on the GameCube).\n"
        "wide_cull = %d\n"
        "# Dry Lagoon: run the idle case of two decoration objects natively (1 = on, 0 = game code).\n"
        "stg18d_idle_fast = %d\n"
        "# Sound: longest wait in ms for a block's mix before sending it anyway (0-15).\n"
        "audio_mix_wait_ms = %d\n",
        std::clamp(cfg.wideCull, 0, 1), std::clamp(cfg.stg18dIdleFast, 0, 1), std::clamp(cfg.audioMixWaitMs, 0, 15));

    // Wave 66 switches.
    std::fprintf(f,
        "\n"
        "# Cutscene subtitles and message windows: a texture the game redraws in memory is read again\n"
        "# (1 = on; 0 = old cache, where the previous subtitle text could stay on screen).\n"
        "tex_flush_invalidate = %d\n",
        std::clamp(cfg.texFlushInvalidate, 0, 1));

    // Wave 67 switches.
    std::fprintf(f,
        "\n"
        "# Keep the Vita awake while the game runs: no dimming, no sleep during long cutscenes\n"
        "# (1 = on, 0 = the Vita's own power settings).\n"
        "prevent_sleep = %d\n"
        "\n"
        "# Sound mix, in %% of the game's own level (0..100): music, character voices, sound effects.\n"
        "music_volume = %d\n"
        "voice_volume = %d\n"
        "sfx_volume = %d\n"
        "# Music goes down by this many dB while a character talks, so voices stay clear (0 = off, max 20).\n"
        "voice_ducking = %d\n",
        std::clamp(cfg.preventSleep, 0, 1),
        std::clamp(cfg.musicVolume, 0, 100), std::clamp(cfg.voiceVolume, 0, 100),
        std::clamp(cfg.sfxVolume, 0, 100), std::clamp(cfg.voiceDucking, 0, 20));

    // Wave 70 / 78 switches.
    std::fprintf(f,
        "\n"
        "# Smaller texture copies (mipmaps) for far or slanted surfaces: no shimmering stripes on grass\n"
        "# and walls (0 = off, 1 = textures the game marks, 2 = also tiling floor and wall textures).\n"
        "mipmaps = %d\n"
        "# Widescreen: message windows the game draws through the 3D camera are stretched like the rest\n"
        "# of the 2D screen, so text stays inside its window (1 = on, 0 = off).\n"
        "wide_2d_fix = %d\n"
        "# Wave 78: spread large mid-stage texture bursts across several frames with a 16x16 proxy first (1 = on, 0 = off).\n"
        "tex_burst_spread = %d\n"
        "# Wave 78: merge 3D opaque draws that share the same texture and pipeline state within an opaque pass (1 = on, 0 = off).\n"
        "merge_opaque = %d\n"
        "# Wave 96: let lit 3D meshes join those merges, their light is computed by the CPU (1 = on, 0 = off).\n"
        "merge_lit = %d\n"
        "# Wave 97: shorter GPU work per pixel for the usual draws: steam, mist, particles (1 = on, 0 = off).\n"
        "fast_pixels = %d\n"
        "# Wave 78: sceGxm display queue thread (0 = log which core it runs on, 1 = move it to Core 0).\n"
        "display_thread_core0 = %d\n",
        std::clamp(cfg.mipmaps, 0, 2), std::clamp(cfg.wide2dFix, 0, 1),
        std::clamp(cfg.texBurstSpread, 0, 1), std::clamp(cfg.mergeOpaque, 0, 1), std::clamp(cfg.mergeLit, 0, 1),
        std::clamp(cfg.fastPixels, 0, 1), std::clamp(cfg.displayThreadCore0, 0, 1));

    // Waves 73-75 switches.
    std::fprintf(f,
        "\n"
        "# 3D models (characters, objects) drawn by native code instead of the translated game code:\n"
        "# 1 = on, 0 = game code, 2 = alternate both between drawn frames and log the difference\n"
        "# ([ab] lines, measure build only; counts as 1 in the play build).\n"
        "chunk_native = %d\n"
        "# Same for the other model format of the game (stage objects: rings, boxes, springs...).\n"
        "# Only one comparison (= 2) at a time: this one first.\n"
        "ginja_native = %d\n"
        "# Lighter loops over objects and collisions (Wave 75). Same values; = 2 goes before the two above.\n"
        "light_loops = %d\n",
        std::clamp(cfg.chunkNative, 0, 2), std::clamp(cfg.ginjaNative, 0, 2), std::clamp(cfg.lightLoops, 0, 2));

    // Wave 72 switches.
    std::fprintf(f,
        "\n"
        "# Measurements (boot.log, measure build only).\n"
        "# fpu_ftz: tiny float values treated as 0 on Core 1: 0 = as the Vita sets it (already on),\n"
        "# 1 = forced on, 2 = alternate off/on between drawn frames and log the difference ([ftz] lines).\n"
        "fpu_ftz = %d\n"
        "# Processor counters ([pmu] lines): need the plugin of sa2b_vita_pmu.vpk, else nothing happens.\n"
        "perf_counters = %d\n"
        "# Real GPU time per drawn frame ([gpu] lines).\n"
        "gpu_timing = %d\n",
        std::clamp(cfg.fpuFtz, 0, 2), std::clamp(cfg.perfCounters, 0, 1), std::clamp(cfg.gpuTiming, 0, 1));

    // Wave 82 menu language + Wave 85 first-launch welcome flag.
    std::fprintf(f,
        "\n"
        "# In-game Vita settings menu language: 0 = English, 1 = Francais\n"
        "menu_lang = %d\n"
        "# First-launch control style welcome screen completed (0 = show on next launch, 1 = done)\n"
        "first_run_done = %d\n",
        std::clamp(cfg.menuLang, 0, 1), cfg.firstRunDone ? 1 : 0);

    std::fclose(f);
    return true;
}

namespace detail {

inline void trimInPlace(char*& s) {
    while (*s && std::isspace(static_cast<unsigned char>(*s))) ++s;
    size_t len = std::strlen(s);
    while (len > 0 && std::isspace(static_cast<unsigned char>(s[len - 1]))) {
        s[--len] = '\0';
    }
}

inline void toLowerInPlace(char* s) {
    for (; *s; ++s) {
        *s = static_cast<char>(std::tolower(static_cast<unsigned char>(*s)));
    }
}

inline bool parseBoolValue(const char* v, bool fallback) {
    if (!v || !*v) return fallback;
    char buf[16];
    std::strncpy(buf, v, sizeof(buf) - 1);
    buf[sizeof(buf) - 1] = '\0';
    toLowerInPlace(buf);
    if (std::strcmp(buf, "1") == 0 || std::strcmp(buf, "true") == 0 ||
        std::strcmp(buf, "yes") == 0 || std::strcmp(buf, "on") == 0) {
        return true;
    }
    if (std::strcmp(buf, "0") == 0 || std::strcmp(buf, "false") == 0 ||
        std::strcmp(buf, "no") == 0 || std::strcmp(buf, "off") == 0) {
        return false;
    }
    return fallback;
}

// Wave A1 audio keys; true when `key` was one of them.
inline bool parseAudioTuningKey(VitaConfig& cfg, const char* key, const char* val) {
    char* end = nullptr;
    const long v = std::strtol(val, &end, 10);
    const bool isInt = end != val && *end == '\0';
    if (std::strcmp(key, "audio_native_voice") == 0) {
        cfg.audioNativeVoice = isInt ? std::clamp(int(v), 0, 2) : (parseBoolValue(val, cfg.audioNativeVoice != 0) ? 1 : 0);
    } else if (std::strcmp(key, "audio_lazy_wake") == 0) {
        cfg.audioLazyWake = parseBoolValue(val, cfg.audioLazyWake);
    } else if (std::strcmp(key, "audio_late_wait_ms") == 0) {
        if (isInt) cfg.audioLateWaitMs = std::clamp(int(v), 0, 40);
    } else {
        return false;
    }
    return true;
}

}  // namespace detail

namespace detail {
// Wave 98: the Wave 96 build had a menu compiled against the older VitaConfig (one field less), so it read
// every field after merge_opaque four bytes off and saved that: PS icons off, L = camera, dead zone 5...
// Such a file is the only one with hints_seen_mask = 15. What the shift kept is moved back, the rest goes
// to its default. `diagRaw`: diagonal_boost as written (the dead zone, when it is not 0 or 1). A later
// build may have saved the file again after the player corrected some lines: those are kept.
inline bool repairWave96Config(VitaConfig& cfg, long diagRaw) {
    if (cfg.hintsSeenMask != 15) return false;
    const VitaConfig def{};
    const bool untouched = diagRaw > 1;
    if (untouched) {
        cfg.controlPreset = std::clamp(cfg.rightStickCam, 0, 1);
        cfg.menuLang = cfg.firstRunDone ? 1 : 0;
        cfg.fastSpinDash = cfg.skipBootLogos ? 1 : 0;
        cfg.skipBootLogos = def.skipBootLogos;
    }
    if (untouched || (cfg.rightStickCam == 1 && cfg.lButtonRole == 2)) {
        cfg.rightStickCam = cfg.lButtonRole;
        cfg.lButtonRole = def.lButtonRole;
    }
    if (untouched) cfg.stickDeadzonePct = std::clamp(int(diagRaw), 5, 25);
    else if (cfg.stickDeadzonePct == 5) cfg.stickDeadzonePct = def.stickDeadzonePct;
    if (untouched) cfg.diagonalBoost = def.diagonalBoost;
    cfg.controlHints = cfg.controlPreset == 1;
    cfg.hintsSeenMask = 0;
    cfg.displayThreadCore0 = def.displayThreadCore0;
    cfg.objectDrawDistance = def.objectDrawDistance;
    cfg.audioNativeVoice = def.audioNativeVoice;
    cfg.audioLazyWake = def.audioLazyWake;
    cfg.audioLateWaitMs = def.audioLateWaitMs;
    cfg.eventTest = def.eventTest;
    cfg.eventTestId = def.eventTestId;
    cfg.drawHelper = def.drawHelper;
    cfg.videoCores = def.videoCores;
    cfg.eventShadowFix = def.eventShadowFix;
    cfg.firstRunDone = true;
    cfg.repairedWave96 = true;
    return true;
}
}  // namespace detail

inline VitaConfig loadVitaConfig(const char* path = kVitaConfigPath, bool createIfMissing = true) {
    VitaConfig cfg{};
    if (!path || !*path) return cfg;

    std::FILE* f = std::fopen(path, "r");
    if (!f) {
        if (createIfMissing) saveVitaConfig(cfg, path);
        return cfg;
    }

    long diagRaw = 0;
    char line[256];
    while (std::fgets(line, sizeof(line), f)) {
        // Strip inline comments starting with '#' or ';'
        if (char* hash = std::strchr(line, '#')) *hash = '\0';
        if (char* semi = std::strchr(line, ';')) *semi = '\0';

        char* p = line;
        detail::trimInPlace(p);
        if (*p == '\0' || *p == '[') continue;

        char* eq = std::strchr(p, '=');
        if (!eq) continue;
        *eq = '\0';

        char* key = p;
        char* val = eq + 1;
        detail::trimInPlace(key);
        detail::trimInPlace(val);
        detail::toLowerInPlace(key);
        if (*key == '\0' || *val == '\0') continue;
        if (detail::parseAudioTuningKey(cfg, key, val)) continue;

        if (std::strcmp(key, "target_30fps") == 0 || std::strcmp(key, "target30fps") == 0) {
            cfg.target30Fps = detail::parseBoolValue(val, cfg.target30Fps);
        } else if (std::strcmp(key, "widescreen") == 0) {
            cfg.widescreen = detail::parseBoolValue(val, cfg.widescreen);
        } else if (std::strcmp(key, "audio_enabled") == 0 || std::strcmp(key, "audioenabled") == 0 ||
                   std::strcmp(key, "audio") == 0) {
            cfg.audioEnabled = detail::parseBoolValue(val, cfg.audioEnabled);
        } else if (std::strcmp(key, "volume") == 0) {
            char* end = nullptr;
            const float v = std::strtof(val, &end);
            if (end != val) cfg.volume = std::clamp(v, 0.0f, 1.0f);
        } else if (std::strcmp(key, "cpu_clock_mhz") == 0 || std::strcmp(key, "cpuclockmhz") == 0 ||
                   std::strcmp(key, "cpu_clock") == 0) {
            char* end = nullptr;
            const long mhz = std::strtol(val, &end, 10);
            if (end != val && mhz >= 0) {
                cfg.cpuClockMhz = mhz == 0 ? 0 : mhz >= 470 ? 500 : std::clamp(static_cast<int>(mhz), 111, 444);
            }
        } else if (std::strcmp(key, "show_hud") == 0 || std::strcmp(key, "showhud") == 0 ||
                   std::strcmp(key, "hud") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && *end == '\0') {
                cfg.hudMode = std::clamp(int(v), 0, 2);
            } else {
                cfg.hudMode = detail::parseBoolValue(val, cfg.hudMode != 0) ? 1 : 0;
            }
        } else if (std::strcmp(key, "render_width") == 0 || std::strcmp(key, "renderwidth") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && v > 0) cfg.renderWidth = int(v);
        } else if (std::strcmp(key, "render_height") == 0 || std::strcmp(key, "renderheight") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && v > 0) cfg.renderHeight = int(v);
        } else if (std::strcmp(key, "fast_lighting") == 0 || std::strcmp(key, "fastlighting") == 0) {
            cfg.fastLighting = detail::parseBoolValue(val, cfg.fastLighting);
        } else if (std::strcmp(key, "tex_16bit") == 0 || std::strcmp(key, "tex16bit") == 0) {
            cfg.tex16Bit = detail::parseBoolValue(val, cfg.tex16Bit);
        } else if (std::strcmp(key, "use_cg_shaders") == 0 || std::strcmp(key, "usecgshaders") == 0 ||
                   std::strcmp(key, "cg_shaders") == 0) {
            cfg.useCgShaders = detail::parseBoolValue(val, cfg.useCgShaders);
        } else if (std::strcmp(key, "gpu_frameskip") == 0 || std::strcmp(key, "gpuframeskip") == 0 ||
                   std::strcmp(key, "frameskip") == 0) {
            cfg.gpuFrameskip = detail::parseBoolValue(val, cfg.gpuFrameskip);
        } else if (std::strcmp(key, "fast_state_reuse") == 0 || std::strcmp(key, "faststatereuse") == 0) {
            cfg.fastStateReuse = detail::parseBoolValue(val, cfg.fastStateReuse);
        } else if (std::strcmp(key, "logic_60hz") == 0 || std::strcmp(key, "logic60hz") == 0 ||
                   std::strcmp(key, "logic60") == 0) {
            cfg.logic60 = detail::parseBoolValue(val, cfg.logic60);
        } else if (std::strcmp(key, "max_skip") == 0 || std::strcmp(key, "maxskip") == 0) {
            cfg.maxSkip = std::clamp(std::atoi(val), 1, 3);
        } else if (std::strcmp(key, "audio_reverb") == 0 || std::strcmp(key, "reverb") == 0) {
            cfg.audioReverb = detail::parseBoolValue(val, cfg.audioReverb);
        } else if (std::strcmp(key, "fast_disc") == 0 || std::strcmp(key, "fastdisc") == 0) {
            cfg.fastDisc = detail::parseBoolValue(val, cfg.fastDisc);
        } else if (std::strcmp(key, "draw_distance_scale") == 0 || std::strcmp(key, "drawdistancescale") == 0 ||
                   std::strcmp(key, "draw_distance") == 0) {
            char* end = nullptr;
            const float v = std::strtof(val, &end);
            if (end != val) cfg.drawDistanceScale = std::clamp(v, 0.25f, 2.0f);
        } else if (std::strcmp(key, "object_cull") == 0 || std::strcmp(key, "objectcull") == 0) {
            cfg.objectCull = detail::parseBoolValue(val, cfg.objectCull);
        } else if (std::strcmp(key, "chunk_hash_relax") == 0) {
            cfg.chunkHashRelax = detail::parseBoolValue(val, cfg.chunkHashRelax);
        } else if (std::strcmp(key, "native_sweep") == 0) {
            cfg.nativeSweep = detail::parseBoolValue(val, cfg.nativeSweep);
        } else if (std::strcmp(key, "object_draw_distance") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.objectDrawDistance = std::clamp(int(v), 0, 5000);
        } else if (std::strcmp(key, "col_link_flat") == 0) {
            cfg.colLinkFlat = detail::parseBoolValue(val, cfg.colLinkFlat);
        } else if (std::strcmp(key, "mainsub_profile") == 0) {
            cfg.mainSubProfile = detail::parseBoolValue(val, cfg.mainSubProfile);
        } else if (std::strcmp(key, "async_log") == 0) {
            cfg.asyncLog = detail::parseBoolValue(val, cfg.asyncLog);
        } else if (std::strcmp(key, "boot_bench") == 0) {
            cfg.bootBench = detail::parseBoolValue(val, cfg.bootBench);
        } else if (std::strcmp(key, "ai_core0") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.aiCore0 = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "ai_defer_ms") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.aiDeferMs = std::clamp(int(v), 0, 30);
        } else if (std::strcmp(key, "input_replay") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.inputReplay = std::clamp(int(v), 0, 2);
        } else if (std::strcmp(key, "event_shadow_fix") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.eventShadowFix = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "event_test") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.eventTest = std::clamp(int(v), 0, 2);
        } else if (std::strcmp(key, "event_test_id") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);  // (base 10: "0025" is 25)
            if (end != val) cfg.eventTestId = std::clamp(int(v), 0, 609);
        } else if (std::strcmp(key, "audio_dsp_sync") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.audioDspSync = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "movie_snapshot") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.movieSnapshot = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "video_cores") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.videoCores = std::clamp(int(v), 0, 2);
        } else if (std::strcmp(key, "draw_helper") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.drawHelper = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "audio_dump") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.audioDump = v > 0 ? std::clamp(int(v), 10, 120) : 0;
        } else if (std::strcmp(key, "music_volume") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.musicVolume = int(std::clamp(v, 0L, 100L));
        } else if (std::strcmp(key, "voice_volume") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.voiceVolume = int(std::clamp(v, 0L, 100L));
        } else if (std::strcmp(key, "sfx_volume") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.sfxVolume = int(std::clamp(v, 0L, 100L));
        } else if (std::strcmp(key, "voice_ducking") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.voiceDucking = int(std::clamp(v, 0L, 20L));
        } else if (std::strcmp(key, "prevent_sleep") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.preventSleep = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "tex_flush_invalidate") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.texFlushInvalidate = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "mipmaps") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.mipmaps = std::clamp(int(v), 0, 2);
        } else if (std::strcmp(key, "wide_2d_fix") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.wide2dFix = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "tex_burst_spread") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.texBurstSpread = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "merge_opaque") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.mergeOpaque = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "merge_lit") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.mergeLit = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "fast_pixels") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.fastPixels = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "display_thread_core0") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.displayThreadCore0 = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "chunk_native") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.chunkNative = std::clamp(int(v), 0, 2);
        } else if (std::strcmp(key, "ginja_native") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.ginjaNative = std::clamp(int(v), 0, 2);
        } else if (std::strcmp(key, "light_loops") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.lightLoops = std::clamp(int(v), 0, 2);
        } else if (std::strcmp(key, "fpu_ftz") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.fpuFtz = std::clamp(int(v), 0, 2);
        } else if (std::strcmp(key, "perf_counters") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.perfCounters = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "gpu_timing") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.gpuTiming = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "wide_cull") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.wideCull = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "stg18d_idle_fast") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.stg18dIdleFast = std::clamp(int(v), 0, 1);
        } else if (std::strcmp(key, "audio_mix_wait_ms") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val) cfg.audioMixWaitMs = std::clamp(int(v), 0, 15);
        } else if (std::strcmp(key, "control_preset") == 0 || std::strcmp(key, "controlpreset") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && *end == '\0') {
                cfg.controlPreset = std::clamp(int(v), 0, 1);
            } else {
                cfg.controlPreset = detail::parseBoolValue(val, cfg.controlPreset != 0) ? 1 : 0;
            }
        } else if (std::strcmp(key, "right_stick_cam") == 0 || std::strcmp(key, "rightstickcam") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && *end == '\0') {
                cfg.rightStickCam = std::clamp(int(v), 0, 2);
            } else {
                cfg.rightStickCam = detail::parseBoolValue(val, cfg.rightStickCam != 0) ? 1 : 0;
            }
        } else if (std::strcmp(key, "l_button_role") == 0 || std::strcmp(key, "lbuttonrole") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && *end == '\0') {
                cfg.lButtonRole = std::clamp(int(v), 0, 2);
            }
        } else if (std::strcmp(key, "stick_deadzone") == 0 || std::strcmp(key, "stickdeadzone") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && *end == '\0') {
                cfg.stickDeadzonePct = std::clamp(int(v), 5, 25);
            }
        } else if (std::strcmp(key, "diagonal_boost") == 0 || std::strcmp(key, "diagonalboost") == 0) {
            cfg.diagonalBoost = detail::parseBoolValue(val, cfg.diagonalBoost);
            diagRaw = std::strtol(val, nullptr, 10);
        } else if (std::strcmp(key, "control_hints") == 0 || std::strcmp(key, "controlhints") == 0) {
            cfg.controlHints = detail::parseBoolValue(val, cfg.controlHints);
        } else if (std::strcmp(key, "hints_seen_mask") == 0 || std::strcmp(key, "hintsseenmask") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && *end == '\0') {
                cfg.hintsSeenMask = std::clamp(int(v), 0, 15);
            }
        } else if (std::strcmp(key, "fast_spin_dash") == 0 || std::strcmp(key, "fastspindash") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && *end == '\0') {
                cfg.fastSpinDash = std::clamp(int(v), 0, 2);
            } else {
                cfg.fastSpinDash = detail::parseBoolValue(val, cfg.fastSpinDash != 0) ? 1 : 0;
            }
        } else if (std::strcmp(key, "skip_boot_logos") == 0 || std::strcmp(key, "skipbootlogos") == 0 ||
                   std::strcmp(key, "skip_logos") == 0) {
            cfg.skipBootLogos = detail::parseBoolValue(val, cfg.skipBootLogos);
        } else if (std::strcmp(key, "mute_omochao") == 0 || std::strcmp(key, "muteomochao") == 0) {
            cfg.muteOmochao = detail::parseBoolValue(val, cfg.muteOmochao);
        } else if (std::strcmp(key, "unlock_all_stages") == 0 || std::strcmp(key, "unlockallstages") == 0 ||
                   std::strcmp(key, "unlock_stages") == 0) {
            cfg.unlockAllStages = detail::parseBoolValue(val, cfg.unlockAllStages);
        } else if (std::strcmp(key, "unlock_all_upgrades") == 0 || std::strcmp(key, "unlockallupgrades") == 0 ||
                   std::strcmp(key, "unlock_upgrades") == 0) {
            cfg.unlockAllUpgrades = detail::parseBoolValue(val, cfg.unlockAllUpgrades);
        } else if (std::strcmp(key, "menu_lang") == 0 || std::strcmp(key, "menulang") == 0) {
            char* end = nullptr;
            const long v = std::strtol(val, &end, 10);
            if (end != val && *end == '\0') {
                cfg.menuLang = std::clamp(int(v), 0, 1);
                cfg.menuLangSpecified = true;
            } else if (std::strcmp(val, "fr") == 0 || std::strcmp(val, "FR") == 0) {
                cfg.menuLang = 1;
                cfg.menuLangSpecified = true;
            } else if (std::strcmp(val, "en") == 0 || std::strcmp(val, "EN") == 0) {
                cfg.menuLang = 0;
                cfg.menuLangSpecified = true;
            }
        } else if (std::strcmp(key, "first_run_done") == 0 || std::strcmp(key, "firstrundone") == 0) {
            cfg.firstRunDone = detail::parseBoolValue(val, cfg.firstRunDone);
        }
    }

    detail::sanitizeRenderResolution(cfg.renderWidth, cfg.renderHeight);
    std::fclose(f);
    if (detail::repairWave96Config(cfg, diagRaw)) saveVitaConfig(cfg, path);
    return cfg;
}

}  // namespace rt
