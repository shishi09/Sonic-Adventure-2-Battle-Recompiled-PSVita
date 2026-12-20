#pragma once
// PS Vita GameCube GX FIFO -> vitaGL graphics backend for Sonic Adventure 2: Battle Recompiled.
#include "runtime/gx.h"

#include <atomic>
#include <string>

namespace rt {

// Atomic GX / renderer telemetry exposed for the PS Vita HUD and diagnostics.
extern std::atomic<u64> g_vitaGxWrites;
extern std::atomic<u64> g_vitaGxFrames;
extern std::atomic<u64> g_vitaDrawCalls;
extern std::atomic<u64> g_vitaTexCount;
extern std::atomic<u64> g_vitaVerts;
extern std::atomic<u64> g_vitaDlHits;
extern std::atomic<u64> g_vitaDlMisses;
extern std::atomic<u64> g_profPrepUs;
extern std::atomic<u64> g_profPrepStateUs;
extern std::atomic<u64> g_profPrepStateBytes;
extern std::atomic<u64> g_profPrepDrawBytes;
extern std::atomic<u64> g_profPrepRuns;
extern std::atomic<u64> g_profPrepFrames;

// PS Vita GX FIFO fast-path helpers
extern u8* g_gxFastCur;
extern u8* g_gxFastEnd;
// Wave 45: object-space Chunk meshes (CMD_CHUNK_OBJ, 0xFC). Core 2 marks a ChunkMeshCache slot that
// cannot be drawn through a composed matrix; Core 1 keeps that slot on the view-space path.
inline constexpr u32 kChunkObjSlots = 2048u;  // Wave 86: 1024 -> 2048 (1024 sets x 2-way LRU, eliminates eventD thrashing)
extern volatile u8 g_chunkObjUnsafe[kChunkObjSlots];
extern std::atomic<u32> g_oscCore2Ref, g_oscCore2Full, g_oscCore2Unsafe, g_oscCore2TexAdj;
// Wave 53b: Core 2 sets a slot's byte when a CMD_CHUNK_REF names a mesh its cache does not hold (the
// frame with the 0xFE upload was dropped from the queue); Core 1 then sends that mesh in full again.
extern volatile u8 g_chunkRefMiss[kChunkObjSlots];
extern std::atomic<u32> g_chunkRefMissCount, g_vitaQueueDrops;
void gxNotePiBase(u32 value);
void gxFlushScan();
void vitaGxFinishPendingFrame();  // Wave 92: Core 1, before the game reuses the memory of a level
// Wave 84: frame-synchronized PS HUD button prompt (Core 1 -> GX FIFO -> Core 2 PreparedFrame -> Core 0 overlay).
void vitaGxEmitHudPrompt(u64 atom);
u64 vitaGxRenderedHudPrompt();

// PS Vita main-thread vitaGL lifecycle & frame renderer.
// Call vitaGxInit() once before entering the render loop.
bool vitaGxInit(int fbWidth = 720, int fbHeight = 408, bool fastLighting = true, bool tex16Bit = true,
                bool useCgShaders = true, bool gpuFrameskip = false);

// Consumes the latest completed GameCube frame (if any), renders it via vitaGL,
// and returns true when a frame was rendered (caller should invoke vglSwapBuffers(GL_FALSE)).
bool vitaGxRenderFrame(bool widescreen);
// Wave 69: newlib heap and vitaGL pool free space, for the [mem] log line (render thread only).
std::string vitaGxMemSummary();
std::string vitaGxTakeFill();  // Wave 97: "" when no frame was looked at

// A/B switch for FastStripCache and same-generation batch merging (config.ini fast_state_reuse).
void vitaGxSetFastStateReuse(bool on);

// Wave 8 (config.ini logic_60hz): the game logic keeps 59.94 steps a second while the stage display
// pass runs on every other game frame only (30 FPS output). Core 1 marks the GX stream of a frame
// whose display pass it skipped; Core 2 replays such a stream for state and never presents it.
void vitaGxSetLogic60(bool on);
bool vitaGxLogic60();
void vitaGxMarkStreamStateOnly();
extern std::atomic<u64> g_vitaDisplaySkips;
// Wave 12 (config.ini max_skip, 1..3): when the game is behind (frame pacer late, or Core 2 still
// has an unpresented drawn frame queued), up to this many display passes are skipped in a row.
// 1 = Wave 8-11 behaviour (strict draw / skip alternation).
void vitaGxSetMaxSkip(u32 n);
u32 vitaGxMaxSkip();
u32 vitaGxPresentBacklog();  // drawn frames queued for Core 2 and not taken yet
extern std::atomic<u64> g_vitaDisplayExtraSkips;  // skips beyond the first in a row

// Core 2 phase profiler (sampled by the Core 0 profiler thread, printed as [core2top]).
void vitaGxSampleCore2();
std::string vitaGxTakeCore2Top();
// Wave 12: vertices per decode path, averaged per prep run (printed in the [core2] line).
std::string vitaGxTakeVtxPaths(double divRuns);

// Releases vitaGL texture cache resources and flushes GPU work before exit.
void vitaGxShutdown();

}  // namespace rt
