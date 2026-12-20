// PS Vita GameCube GX FIFO -> vitaGL graphics backend for Sonic Adventure 2: Battle Recompiled.
//
// Guest thread:
//   - Intercepts write-gather pipe writes (gxWrite) and CP FIFO base writes (gxNoteCpRegister).
//   - Honors PI display-list redirection (GXBeginDisplayList) into guest RAM.
//   - Raises IRQ_PE_FINISH (BP 0x45) and IRQ_PE_TOKEN (BP 0x47/0x48) immediately so GXDrawDone never deadlocks.
//   - Recursively inlines CMD_CALL_DL (0x40) and expands CMD_INDX_A..D (0x20..0x38) into immediate XF loads.
//   - Snapshots referenced vertex arrays and TLUTs into a per-frame arena so dynamic guest buffers never race.
//   - Hands off each standalone frame (state preamble + commands + snapshots) to a thread-safe latest-frame slot.
//
// Main (render) thread:
//   - vitaGxInit() initializes vitaGL at 960x544.
//   - vitaGxRenderFrame(widescreen) replays the latest frame into vitaGL with full CP/XF/BP state,
//     per-vertex matrix skinning, XF projection & lighting, GX texture decoding (I4/I8/IA4/IA8/RGB565/
//     RGB5A3/RGBA8/C4/C8/C14X2/CMPR) into an LRU GLuint cache, and state-sorted triangle batching.
//   - vitaGxShutdown() frees cached GL textures and flushes GPU work.

#include "vita/vita_draw_jobs.h"
#include "vita/vita_event_fix.h"
#include "vita/vita_gx.h"
#include "vita/vita_pixel_fast.h"
#define SA2B_WAVE91_GX 1  // tools/vita/tests
#include "runtime/gx.h"
#include "runtime/runtime.h"

#include <arm_neon.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <vitaGL.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <bitset>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <malloc.h>
#include <list>
#include <memory>
#include <mutex>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace rt {

// Runtime MMIO helpers (src/runtime/mmio.cpp)
u32 mmioGet16(u32 off);
u32 mmioGet32(u32 off);
void mmioSet16(u32 off, u32 v);

// ---- Exported telemetry & hooks ----
extern std::atomic<bool> g_relLinked[256];  // src/runtime/dispatch.cpp
std::atomic<u64> g_vitaGxWrites{0};
std::atomic<u64> g_vitaGxFrames{0};
std::atomic<u64> g_vitaDrawCalls{0};
std::atomic<u64> g_vitaTexCount{0};
std::atomic<u64> g_vitaVerts{0};
std::atomic<u64> g_vitaDlHits{0};
std::atomic<u64> g_vitaDlMisses{0};
std::atomic<u64> g_profGxCapUs{0};
std::atomic<u64> g_profAxUs{0};
std::atomic<u64> g_profIrqUs{0};
std::atomic<u64> g_profIrqSrcUs[8]{};  // per interrupt source (see sched::postIrq)
std::atomic<u64> g_profIrqSrcN[8]{};
std::atomic<u64> g_profViWaitUs{0};     // Core 1 time polling VIGetRetraceCount for the next retrace (idle)
std::atomic<u64> g_vitaStaleMerges{0};  // merges where the reused batch state differed from the real one
// Core 1 time inside the stage display pass (sa2bDisplayFrame / sa2bDisplayFrameN hooks, Wave 8).
// g_profPreUs is no longer fed: the old "first GXBegin -> frame end" split also swallowed the vsync
// wait and the next frame's logic, because the frame ends inside the display pass.
u64 g_frameFirstBeginUs = 0;
u64 s_frameEndUs = 0;
std::atomic<u64> g_profPreUs{0};
std::atomic<u64> g_profDispUs{0};
std::atomic<u64> g_profPrepUs{0};
std::atomic<u64> g_profPrepStateUs{0};   // part of g_profPrepUs spent replaying state-only frames
std::atomic<u64> g_profPrepStateBytes{0};
std::atomic<u64> g_profPrepDrawBytes{0};
std::atomic<u64> g_profPrepRuns{0};
std::atomic<u64> g_profPrepFrames{0};

// Core 2 phase profiler: the prep thread stores what it is doing in g_core2Phase, the 1 kHz
// sampler on Core 0 counts it. Cheap relaxed byte stores at a handful of places.
// Wave 12: the non-cached vertex decode is split by path (v-*), "verts" keeps only its common part.
// Wave 16: the display-list cache is split too: dl-miss (decode into the cache), dl-sw (the new
// CPU-transform hit paths), dl-gen (the generic hit loop); "dl-cache" keeps lookup, copies and indices.
enum Core2Phase : u8 { C2_IDLE, C2_PARSE, C2_BP, C2_FAST, C2_SETUP, C2_TEX, C2_DLCACHE, C2_VERTS, C2_FLUSH,
                       C2_V_GPULIT, C2_V_CONSTHW, C2_V_CONSTEYE, C2_V_FASTLIT, C2_V_VTXCLR, C2_V_GENERIC,
                       C2_DL_MISS, C2_DL_SW, C2_DL_GEN, C2_COUNT };
// Wave 12: vertices produced per path (Core 2 writes, the Core 0 log reads and clears).
enum VtxPath : u8 { VP_FSC, VP_DL, VP_GPULIT, VP_CONSTHW, VP_CONSTEYE, VP_FASTLIT, VP_VTXCLR, VP_GENERIC, VP_COUNT };
std::atomic<u64> g_vitaVtxPath[VP_COUNT]{};
inline void vtxPathAdd(u8 path, size_t n) { g_vitaVtxPath[path].fetch_add(n, std::memory_order_relaxed); }
// Wave 13: why a draw fell to the generic decode (non-exclusive, counted in vertices).
enum GenWhy : u8 { GW_PMIDX, GW_TGSRC, GW_TEXMTX, GW_TMIDX, GW_DUAL, GW_PROJ, GW_VCLRLIT, GW_LITA, GW_NORAS, GW_LITNOFAST, GW_SWMV,
                   GW_NOTEX, GW_COUNT };
std::atomic<u64> g_vitaGenWhy[GW_COUNT]{};
// Wave 16/26: display-list cache vertices by hit path, plus the vertices decoded on a miss.
enum DlHitPath : u8 { DH_GPULIT, DH_GPULIT_NEW, DH_CONST_HW, DH_FAST_HW, DH_VCLR_HW, DH_CONST_SW, DH_FAST_SW, DH_VCLR, DH_GENERIC, DH_MISS, DH_COUNT };
std::atomic<u64> g_vitaDlPath[DH_COUNT]{};
inline void dlPathAdd(u8 path, size_t n) { g_vitaDlPath[path].fetch_add(n, std::memory_order_relaxed); }
std::atomic<u8> g_core2Phase{C2_IDLE};
std::atomic<u32> s_core2PhaseHits[C2_COUNT]{};
inline void c2set(u8 p) { g_core2Phase.store(p, std::memory_order_relaxed); }
struct C2Scope {
    u8 prev;
    explicit C2Scope(u8 p) : prev(g_core2Phase.load(std::memory_order_relaxed)) { c2set(p); }
    ~C2Scope() { c2set(prev); }
};
std::atomic<u64> g_profRenUs{0};
std::atomic<u64> g_vitaDisplaySkips{0};  // game frames whose display pass was skipped (logic 60 / display 30)
std::atomic<u64> g_vitaDisplayExtraSkips{0};  // Wave 12: 2nd/3rd skip in a row (game behind)
const u8* (*g_texSubstitute)(u32 addr, u32 format, u32 width, u32 height) = nullptr;
u8* g_gxFastCur = nullptr;
u8* g_gxFastEnd = nullptr;
// Wave 45: object-space Chunk meshes (CMD_CHUNK_OBJ). Core 2 sets a slot's byte when that mesh cannot
// be drawn with a composed matrix (texgen it cannot fold, 2D matrix); Core 1 then keeps it view-space.
volatile u8 g_chunkObjUnsafe[kChunkObjSlots]{};
std::atomic<u32> g_oscCore2Ref{0}, g_oscCore2Full{0}, g_oscCore2Unsafe{0}, g_oscCore2TexAdj{0};
volatile u8 g_chunkRefMiss[kChunkObjSlots]{};
std::atomic<u32> g_chunkRefMissCount{0}, g_vitaQueueDrops{0};
int g_vitaMipmaps = 2;        // Wave 70: config.ini mipmaps (0 off, 1 game-marked, 2 also tiling textures)
bool g_vitaWide2dFix = true;  // Wave 70: config.ini wide_2d_fix
bool g_vitaTexBurstSpread = true;      // Wave 78: config.ini tex_burst_spread
bool g_vitaMergeOpaque = true;         // Wave 78: config.ini merge_opaque
bool g_vitaMergeLit = true;            // Wave 96: config.ini merge_lit
#define SA2B_WAVE96_GX 1  // tools/vita/tests
bool g_vitaFastPixels = true;          // Wave 97: config.ini fast_pixels
bool g_vitaDrawHelper = true;          // Wave 91: config.ini draw_helper
bool g_vitaDisplayThreadCore0 = false; // Wave 78: config.ini display_thread_core0 (0 = log core only)

namespace {

inline u64 gxTimeUs() {
#if defined(__arm__)
    return sceKernelGetProcessTimeWide();
#else
    return u64(std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now().time_since_epoch())
                   .count());
#endif
}

// Wave 78: sceGxm display queue thread telemetry (vglSetDisplayCallback runs on it at each flip).
std::atomic<u32> s_dispQCore[4]{};
std::atomic<bool> s_dispQLogged{false};

void vitaGxDisplayCallback(void*) {
#if defined(__arm__)
    const int cpu = sceKernelGetCpuId();
    if (cpu >= 0 && cpu < 4) s_dispQCore[cpu].fetch_add(1u, std::memory_order_relaxed);
    if (!s_dispQLogged.exchange(true, std::memory_order_relaxed)) {
        const SceUID thid = sceKernelGetThreadId();
        SceKernelThreadInfo ti{};
        ti.size = sizeof(ti);
        const int infoRc = sceKernelGetThreadInfo(thid, &ti);
        const int aff = sceKernelGetThreadCpuAffinityMask(0);
        int moveRc = -1;
        if (g_vitaDisplayThreadCore0 && aff != 0x10000) {
            moveRc = sceKernelChangeThreadCpuAffinityMask(0, 0x10000);
        }
        log("[disp-q] sceGxm display thread '%s' id=0x%X prio=%d affinity=0x%X firstCore=%d%s\n",
            infoRc >= 0 ? ti.name : "?", unsigned(thid), infoRc >= 0 ? ti.currentPriority : -1,
            unsigned(aff), cpu,
            g_vitaDisplayThreadCore0 ? (moveRc >= 0 ? " -> moved to Core 0" : " -> move to Core 0 refused") : " (log only)");
    }
#endif
}

// Wave 78: cumulative texture upload & opaque-draw merge telemetry for [mem] / [tex-burst].
std::atomic<u32> s_texStatFull{0}, s_texStatSpread{0};
std::atomic<u64> s_texStatC2DecUs{0}, s_texStatC2PackUs{0}, s_texStatC0ImgUs{0}, s_texStatC0MipUs{0};
std::atomic<u64> s_opaqueRawDrawsTotal{0}, s_opaqueMergedDrawsTotal{0};
std::atomic<u32> s_lastRawDraws{0}, s_lastFinalDraws{0};
std::atomic<u64> s_splitTex{0}, s_splitSampler{0}, s_splitBlend{0}, s_splitLit{0}, s_splitState{0};

int s_fbW = 720;
int s_fbH = 408;
bool s_fastLighting = true;
bool s_tex16Bit = true;
bool s_useCgShaders = true;
bool s_gpuFrameskip = false;
// A/B switch (config.ini fast_state_reuse): 0 turns off FastStripCache and the "state generation
// unchanged" batch merge, so every primitive recomputes its full pipeline state.
bool s_fastStateReuse = true;
// Wave 8 (config.ini logic_60hz): skip the stage display pass on every other game frame.
std::atomic<bool> s_logic60{false};
// Wave 12 (config.ini max_skip): most display passes skipped in a row when the game is behind.
std::atomic<u32> s_maxSkip{2};
// Core 1: the GX stream being captured comes from a frame whose display pass was skipped, so Core 2
// replays it for GX state only and never presents it.
bool s_streamStateOnly = false;
std::atomic<bool> s_widescreen{true};
constexpr size_t kRawFifoReserve = 256u << 10;
constexpr size_t kMaxTexCacheEntries = 1536;
// ---- Salmon-square diagnostic (City Escape snowboard dust, efftex_common.prs[36..43]) ----
// Slots whose texture is RGB5A3 with a transparent salmon (170,119,102,a=0) corner pixel.
bool s_dbgSalmonSlot[kMaxTexCacheEntries + 1]{};
bool s_dbgColouredClearTex = false;  // the texture being uploaded had coloured a=0 texels (cleared)
inline u32 vmaxvq_u16_compat(uint16x8_t v) {  // nonzero if any lane is nonzero (ARMv7: no vmaxvq)
    const uint16x4_t m = vpmax_u16(vget_low_u16(v), vget_high_u16(v));
    const uint16x4_t m2 = vpmax_u16(m, m);
    return vget_lane_u32(vreinterpret_u32_u16(vpmax_u16(m2, m2)), 0);
}
u32 s_batchFscPrims = 0;   // primitives the current batch got through FastStripCache
u32 s_batchSlowPrims = 0;  // ... through the full decode path
u32 s_batchStaleHits = 0;  // ... merged on "state generation unchanged" while the real state differed
constexpr size_t kMaxTexCacheBytes = 48u << 20;     // 48 MiB VRAM budget for decoded textures
constexpr size_t kMaxBatchVerts = 30000;            // < 65535 so u16 indices never wrap
constexpr size_t kMaxBatchIndices = 65532;

inline float fastInvSqrt(float x) {
    if (x <= 1e-12f) return 0.f;
    const float xhalf = 0.5f * x;
    u32 i = __builtin_bit_cast(u32, x);
    i = 0x5F3759DFu - (i >> 1);
    float y = __builtin_bit_cast(float, i);
    return y * (1.5f - xhalf * y * y);
}

enum : u8 {
    CMD_NOP = 0x00,
    CMD_LOAD_CP = 0x08,
    CMD_LOAD_XF = 0x10,
    CMD_INDX_A = 0x20,
    CMD_INDX_B = 0x28,
    CMD_INDX_C = 0x30,
    CMD_INDX_D = 0x38,
    CMD_CALL_DL = 0x40,
    CMD_METRICS = 0x44,
    CMD_INVAL_VC = 0x48,
    CMD_LOAD_BP = 0x61,
    CMD_HUD_PROMPT = 0xFB,    // Wave 84: 9-byte frame-synced HUD PS icon prompt (1B op + 8B u64 atom)
    CMD_CHUNK_OBJ = 0xFC,     // Wave 45: 52-byte object-space prefix (flags + 3x4 matrix) for the next 0xFD/0xFE
    CMD_CHUNK_REF = 0xFD,     // Wave 43: 12-byte static Chunk mesh reference (Core 2 ChunkMeshCache)
    CMD_CHUNK_STRIPS = 0xFE,  // Wave 40/43: Self-contained Chunk Strip Handoff (24B hdr + vtx + strips)
};

enum : u32 {
    IRQ_PE_TOKEN = 18,
    IRQ_PE_FINISH = 19,
};

inline u16 be16(const u8* p) {
    u16 v;
    std::memcpy(&v, p, 2);
    return __builtin_bswap16(v);
}
inline u32 be32(const u8* p) {
    u32 v;
    std::memcpy(&v, p, 4);
    return __builtin_bswap32(v);
}
inline u64 be64(const u8* p) {
    u64 v;
    std::memcpy(&v, p, 8);
    return __builtin_bswap64(v);
}
inline float beFloat(const u8* p) {
    u32 v;
    std::memcpy(&v, p, 4);
    v = __builtin_bswap32(v);
    return __builtin_bit_cast(float, v);
}
inline float u32ToFloat(u32 v) {
    return __builtin_bit_cast(float, v);
}
inline s32 signExtend11(u32 v) {
    v &= 0x7FFu;
    return (v & 0x400u) ? s32(v | 0xFFFFF800u) : s32(v);
}

inline int texMapOf(u32 reg, u32 base) {
    if (reg >= 0x80u + base && reg < 0x84u + base) return int(reg - 0x80u - base);
    if (reg >= 0xA0u + base && reg < 0xA4u + base) return int(reg - 0xA0u - base + 4u);
    return -1;
}

inline u32 tlutSlot(u32 tmem) {
    if (tmem >= 0x300u) return 16u + (tmem - 0x300u) / 0x40u;
    return tmem >= 0x200u ? (tmem - 0x200u) / 0x10u : 0u;
}

u32 texBytes(u32 fmt, u32 w, u32 h) {
    u32 bw = 8, bh = 8, bpb = 32;
    switch (fmt) {
    case 0x0: case 0x8: case 0xE: bw = 8; bh = 8; bpb = 32; break;  // I4, C4, CMPR
    case 0x1: case 0x2: case 0x9: bw = 8; bh = 4; bpb = 32; break;  // I8, IA4, C8
    case 0x3: case 0x4: case 0x5: case 0xA: bw = 4; bh = 4; bpb = 32; break;  // IA8, RGB565, RGB5A3, C14X2
    case 0x6: bw = 4; bh = 4; bpb = 64; break;                       // RGBA8
    default: bw = 4; bh = 4; bpb = 32; break;
    }
    return ((w + bw - 1u) / bw) * ((h + bh - 1u) / bh) * bpb;
}

static constexpr u8 kCompSize[8] = {1, 1, 2, 2, 4, 0, 0, 0};
static constexpr u8 kClrSize[8] = {2, 3, 4, 2, 3, 4, 0, 0};

u32 calcVertexSize(u32 lo, u32 hi, u32 a, u32 b, u32 c) {
    u32 size = 0;
    for (u32 i = 0; i < 9; i++) size += (lo >> i) & 1u;
    auto attr = [&](u32 type, u32 direct) {
        size += (type == 1u) ? direct : (type == 2u) ? 1u : (type == 3u) ? 2u : 0u;
    };
    attr((lo >> 9) & 3u, ((a & 1u) ? 3u : 2u) * kCompSize[(a >> 1) & 7u]);
    if (const u32 t = (lo >> 11) & 3u) {
        const bool nbt = ((a >> 9) & 1u) != 0;
        if (t == 1u) size += (nbt ? 9u : 3u) * kCompSize[(a >> 10) & 7u];
        else size += ((t == 2u) ? 1u : 2u) * ((nbt && ((a >> 31) != 0)) ? 3u : 1u);
    }
    attr((lo >> 13) & 3u, kClrSize[(a >> 14) & 7u]);
    attr((lo >> 15) & 3u, kClrSize[(a >> 18) & 7u]);
    const u32 tex[8][2] = {
        {(a >> 21) & 1u, (a >> 22) & 7u}, {b & 1u, (b >> 1) & 7u},
        {(b >> 9) & 1u, (b >> 10) & 7u},  {(b >> 18) & 1u, (b >> 19) & 7u},
        {(b >> 27) & 1u, (b >> 28) & 7u}, {(c >> 5) & 1u, (c >> 6) & 7u},
        {(c >> 14) & 1u, (c >> 15) & 7u}, {(c >> 23) & 1u, (c >> 24) & 7u},
    };
    for (u32 i = 0; i < 8; i++) attr((hi >> (2u * i)) & 3u, (tex[i][0] ? 2u : 1u) * kCompSize[tex[i][1]]);
    return size;
}

// ============================================================================
//  Zero-Copy Raw GX FIFO Queue (Core 1 Producer -> Core 0 Consumer)
// ============================================================================

// Wave 13: raw FIFO buffers are written before they are read, so resize() must not zero them
// (it did: 256-512 KB of memset on Core 1 every game frame in gxEndFrame).
template <class T>
struct DefaultInitAlloc : std::allocator<T> {
    template <class U>
    struct rebind { using other = DefaultInitAlloc<U>; };
    DefaultInitAlloc() = default;
    template <class U>
    DefaultInitAlloc(const DefaultInitAlloc<U>&) noexcept {}
    template <class U>
    void construct(U* p) noexcept { ::new (static_cast<void*>(p)) U; }
    template <class U, class... A>
    void construct(U* p, A&&... a) { ::new (static_cast<void*>(p)) U(std::forward<A>(a)...); }
};
using FifoBuf = std::vector<u8, DefaultInitAlloc<u8>>;

std::mutex s_handoffMu;
std::condition_variable s_rawCv;
std::deque<FifoBuf> s_frameQueue;
std::deque<bool> s_frameQueueDraw;  // parallel to s_frameQueue: false = state-only (display skipped)
std::deque<u32> s_frameQueueMovie;  // Wave 62: newest video snapshot generation when the frame ended (0 = none)
std::deque<bool> s_frameQueueMovieStretch;  // Wave 86b: stable movie-active flag (no start-of-intro oscillation)
size_t s_presentQueued = 0;         // frames in s_frameQueue that are to be presented
std::atomic<bool> s_prepBusy{false};  // Wave 92: Core 2 is replaying a frame (reads display lists in game memory)
std::vector<FifoBuf> s_fifoPool;
constexpr size_t kMaxPooledFifos = 2;

const auto s_bootClock = std::chrono::steady_clock::now();

FifoBuf s_rawFifo;
u8* s_fifoBase = nullptr;
u8* s_fifoCur = nullptr;
u8* s_fifoEnd = nullptr;
size_t s_scanPos = 0;
size_t s_needScan = 0;
u32 s_gpFifoBase = 0;
u32 s_piFifoBase = 0;
bool s_redirected = false;

// Minimal CP-only shadows for Core-1 O(1) vertex draw command length calculation
u32 s_capVcdLo = 0, s_capVcdHi = 0;
u32 s_capVatA[8]{}, s_capVatB[8]{}, s_capVatC[8]{};
u32 s_capVtxSize[8]{};
u8 s_capVtxDirty = 0xFFu;

RT_NOINLINE void initOrGrowFifo(size_t need) {
    const size_t used = s_fifoBase ? size_t(s_fifoCur - s_fifoBase) : 0u;
    const size_t curSz = s_rawFifo.size();
    const size_t newSz = std::max(kRawFifoReserve, std::max(curSz * 2u, used + need));
    s_rawFifo.resize(newSz);
    s_fifoBase = s_rawFifo.data();
    s_fifoCur = s_fifoBase + used;
    s_fifoEnd = s_fifoBase + newSz;
}

void scanRawFifo() {
    const u8* p = s_fifoBase;
    const size_t n = size_t(s_fifoCur - s_fifoBase);
    size_t pos = s_scanPos;

    while (pos < n) {
        const u8 op = p[pos];
        const size_t rem = n - pos;
        switch (op) {
        case CMD_NOP:
        case CMD_METRICS:
        case CMD_INVAL_VC:
            pos += 1;
            break;
        case CMD_LOAD_CP: {
            if (rem < 6u) { s_needScan = 6u; s_scanPos = pos; return; }
            const u8 reg = p[pos + 1];
            const u32 v = be32(p + pos + 2);
            if (reg == 0x50u) { if (s_capVcdLo != v) { s_capVcdLo = v; s_capVtxDirty = 0xFFu; } }
            else if (reg == 0x60u) { if (s_capVcdHi != v) { s_capVcdHi = v; s_capVtxDirty = 0xFFu; } }
            else if (reg >= 0x70u && reg < 0x78u) { const u32 f = reg & 7u; if (s_capVatA[f] != v) { s_capVatA[f] = v; s_capVtxDirty |= u8(1u << f); } }
            else if (reg >= 0x80u && reg < 0x88u) { const u32 f = reg & 7u; if (s_capVatB[f] != v) { s_capVatB[f] = v; s_capVtxDirty |= u8(1u << f); } }
            else if (reg >= 0x90u && reg < 0x98u) { const u32 f = reg & 7u; if (s_capVatC[f] != v) { s_capVatC[f] = v; s_capVtxDirty |= u8(1u << f); } }
            pos += 6u;
            break;
        }
        case CMD_LOAD_XF: {
            if (rem < 5u) { s_needScan = 5u; s_scanPos = pos; return; }
            const size_t len = 5u + 4u * size_t(u32(be16(p + pos + 1)) + 1u);
            if (rem < len) { s_needScan = len; s_scanPos = pos; return; }
            pos += len;
            break;
        }
        case CMD_INDX_A:
        case CMD_INDX_B:
        case CMD_INDX_C:
        case CMD_INDX_D:
            if (rem < 5u) { s_needScan = 5u; s_scanPos = pos; return; }
            pos += 5u;
            break;
        case CMD_CALL_DL:
            if (rem < 9u) { s_needScan = 9u; s_scanPos = pos; return; }
            pos += 9u;
            break;
        case CMD_HUD_PROMPT:
            if (rem < 9u) { s_needScan = 9u; s_scanPos = pos; return; }
            pos += 9u;
            break;
        case CMD_CHUNK_OBJ:
            if (rem < 52u) { s_needScan = 52u; s_scanPos = pos; return; }
            pos += 52u;
            break;
        case CMD_CHUNK_REF:
            if (rem < 12u) { s_needScan = 12u; s_scanPos = pos; return; }
            pos += 12u;
            break;
        case CMD_CHUNK_STRIPS: {
            if (rem < 24u) { s_needScan = 24u; s_scanPos = pos; return; }
            const u32 mode = p[pos + 1];
            const size_t uStride = (mode >= 3u) ? 16u : 24u;
            u32 stripBytes = 0u;
            u16 nUniq = 0u;
            std::memcpy(&stripBytes, p + pos + 4, 4);
            std::memcpy(&nUniq, p + pos + 12, 2);
            const size_t len = 24u + size_t(nUniq) * uStride + size_t(stripBytes);
            if (rem < len) { s_needScan = len; s_scanPos = pos; return; }
            pos += len;
            break;
        }
        case CMD_LOAD_BP: {
            if (rem < 5u) { s_needScan = 5u; s_scanPos = pos; return; }
            const u32 v = be32(p + pos + 1);
            const u32 reg = v >> 24;
            if (reg == 0x45u) {
                raiseInterrupt(IRQ_PE_FINISH, [] { mmioSet16(0x100A, mmioGet16(0x100A) | 0x8u); });
            } else if (reg == 0x47u) {
                mmioSet16(0x100E, v & 0xFFFFu);
            } else if (reg == 0x48u) {
                mmioSet16(0x100E, v & 0xFFFFu);
                raiseInterrupt(IRQ_PE_TOKEN, [] { mmioSet16(0x100A, mmioGet16(0x100A) | 0x4u); });
            }
            pos += 5u;
            break;
        }
        default:
            if (op >= 0x80u && op < 0xC0u) {
                if (rem < 3u) { s_needScan = 3u; s_scanPos = pos; return; }
                const u32 fmt = op & 7u;
                const u32 count = be16(p + pos + 1);
                if (s_capVtxDirty & (1u << fmt)) [[unlikely]] {
                    s_capVtxSize[fmt] = calcVertexSize(s_capVcdLo, s_capVcdHi, s_capVatA[fmt], s_capVatB[fmt], s_capVatC[fmt]);
                    s_capVtxDirty &= u8(~(1u << fmt));
                }
                const size_t len = 3u + size_t(count) * size_t(s_capVtxSize[fmt]);
                if (rem < len) { s_needScan = len; s_scanPos = pos; return; }
                pos += len;
            } else {
                s_needScan = 0u;
                s_scanPos = n;
                return;
            }
            break;
        }
    }
    s_needScan = 0u;
    s_scanPos = pos;
}

// ============================================================================
//  Render-Thread Texture Decoder & LRU Cache (PS Vita / vitaGL)
// ============================================================================

inline u32 packRgba(u32 r, u32 g, u32 b, u32 a) {
    return (r & 0xFFu) | ((g & 0xFFu) << 8) | ((b & 0xFFu) << 16) | ((a & 0xFFu) << 24);
}
inline u32 expand3(u32 v) { return (v << 5) | (v << 2) | (v >> 1); }
inline u32 expand5(u32 v) { return (v << 3) | (v >> 2); }
inline u32 expand6(u32 v) { return (v << 2) | (v >> 4); }

inline u32 decodeRgb565(u16 v) {
    return packRgba(expand5((v >> 11) & 0x1Fu), expand6((v >> 5) & 0x3Fu), expand5(v & 0x1Fu), 255u);
}
inline u32 decodeRgb5a3(u16 v) {
    if (v & 0x8000u) {
        return packRgba(expand5((v >> 10) & 0x1Fu), expand5((v >> 5) & 0x1Fu), expand5(v & 0x1Fu), 255u);
    }
    return packRgba(((v >> 8) & 0xFu) * 17u, ((v >> 4) & 0xFu) * 17u, (v & 0xFu) * 17u, expand3((v >> 12) & 0x7u));
}
inline u32 decodeTlutEntry(u16 raw, u32 tlutFmt) {
    switch (tlutFmt) {
    case 0u: {  // IA8: hi=A, lo=I
        const u32 i = raw & 0xFFu;
        const u32 a = (raw >> 8) & 0xFFu;
        return packRgba(i, i, i, a);
    }
    case 1u: return decodeRgb565(raw);
    case 2u: return decodeRgb5a3(raw);
    default: return decodeRgb565(raw);
    }
}

void decodeGxTexture(const u8* src, size_t srcLen, u32 fmt, u32 w, u32 h,
                     const u8* tlutData, u32 tlutCount, u32 tlutFmt, u32* dst) {
    std::memset(dst, 0, size_t(w) * size_t(h) * 4u);
    if (!src || !srcLen) return;
    if (g_vitaEventShadowFix && isEvent15Shadow(src, srcLen, fmt, w, h)) {  // Wave 88
        fillEvent15Shadow(dst);
        return;
    }
    if (g_vitaEventShadowFix && isEvent15TreeShadow(src, srcLen, fmt, w, h)) {  // Wave 88b
        fillEvent15TreeShadow(src, dst);
        return;
    }

    auto lookupTlut = [&](u32 idx) -> u32 {
        if (!tlutData || idx >= tlutCount) return packRgba(255, 0, 255, 255);
        return decodeTlutEntry(be16(tlutData + idx * 2u), tlutFmt);
    };

    switch (fmt) {
    case 0x0u: {  // I4: 8x8 tile = 32 bytes
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 8) {
            for (u32 bx = 0; bx < w; bx += 8) {
                if (p + 32 > end) return;
                for (u32 y = 0; y < 8; y++) {
                    const u32 py = by + y;
                    for (u32 x = 0; x < 8; x += 2) {
                        const u8 byte = *p++;
                        if (py < h) {
                            if (bx + x < w) {
                                const u32 i0 = u32(byte >> 4) * 17u;
                                dst[py * w + bx + x] = packRgba(i0, i0, i0, i0);
                            }
                            if (bx + x + 1u < w) {
                                const u32 i1 = u32(byte & 0xFu) * 17u;
                                dst[py * w + bx + x + 1u] = packRgba(i1, i1, i1, i1);
                            }
                        }
                    }
                }
            }
        }
        break;
    }
    case 0x1u: {  // I8: 8x4 tile = 32 bytes
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 4) {
            for (u32 bx = 0; bx < w; bx += 8) {
                if (p + 32 > end) return;
                for (u32 y = 0; y < 4; y++) {
                    const u32 py = by + y;
                    for (u32 x = 0; x < 8; x++) {
                        const u32 i = *p++;
                        if (py < h && bx + x < w) dst[py * w + bx + x] = packRgba(i, i, i, i);
                    }
                }
            }
        }
        break;
    }
    case 0x2u: {  // IA4: 8x4 tile = 32 bytes (hi=A, lo=I)
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 4) {
            for (u32 bx = 0; bx < w; bx += 8) {
                if (p + 32 > end) return;
                for (u32 y = 0; y < 4; y++) {
                    const u32 py = by + y;
                    for (u32 x = 0; x < 8; x++) {
                        const u8 byte = *p++;
                        if (py < h && bx + x < w) {
                            const u32 a = u32(byte >> 4) * 17u;
                            const u32 i = u32(byte & 0xFu) * 17u;
                            dst[py * w + bx + x] = packRgba(i, i, i, a);
                        }
                    }
                }
            }
        }
        break;
    }
    case 0x3u: {  // IA8: 4x4 tile = 32 bytes (byte0=A, byte1=I)
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 4) {
            for (u32 bx = 0; bx < w; bx += 4) {
                if (p + 32 > end) return;
                for (u32 y = 0; y < 4; y++) {
                    const u32 py = by + y;
                    for (u32 x = 0; x < 4; x++) {
                        const u32 a = p[0], i = p[1];
                        p += 2;
                        if (py < h && bx + x < w) dst[py * w + bx + x] = packRgba(i, i, i, a);
                    }
                }
            }
        }
        break;
    }
    case 0x4u: {  // RGB565: 4x4 tile = 32 bytes
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 4) {
            for (u32 bx = 0; bx < w; bx += 4) {
                if (p + 32 > end) return;
                for (u32 y = 0; y < 4; y++) {
                    const u32 py = by + y;
                    for (u32 x = 0; x < 4; x++) {
                        const u16 v = be16(p);
                        p += 2;
                        if (py < h && bx + x < w) dst[py * w + bx + x] = decodeRgb565(v);
                    }
                }
            }
        }
        break;
    }
    case 0x5u: {  // RGB5A3: 4x4 tile = 32 bytes
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 4) {
            for (u32 bx = 0; bx < w; bx += 4) {
                if (p + 32 > end) return;
                for (u32 y = 0; y < 4; y++) {
                    const u32 py = by + y;
                    for (u32 x = 0; x < 4; x++) {
                        const u16 v = be16(p);
                        p += 2;
                        if (py < h && bx + x < w) dst[py * w + bx + x] = decodeRgb5a3(v);
                    }
                }
            }
        }
        break;
    }
    case 0x6u: {  // RGBA8: 4x4 tile = 64 bytes (32B AR, then 32B GB)
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 4) {
            const bool fullY = (by + 4u <= h);
            for (u32 bx = 0; bx < w; bx += 4) {
                if (p + 64 > end) return;
                const u8* ar = p;
                const u8* gb = p + 32;
                p += 64;
                if (fullY && bx + 4u <= w) {
                    u32* outRow = dst + by * w + bx;
                    for (u32 y = 0; y < 4; y++, outRow += w, ar += 8, gb += 8) {
                        outRow[0] = packRgba(ar[1], gb[0], gb[1], ar[0]);
                        outRow[1] = packRgba(ar[3], gb[2], gb[3], ar[2]);
                        outRow[2] = packRgba(ar[5], gb[4], gb[5], ar[4]);
                        outRow[3] = packRgba(ar[7], gb[6], gb[7], ar[6]);
                    }
                } else {
                    for (u32 y = 0; y < 4; y++) {
                        const u32 py = by + y;
                        if (py >= h) continue;
                        for (u32 x = 0; x < 4; x++) {
                            const u32 k = (y * 4u + x) * 2u;
                            if (bx + x < w)
                                dst[py * w + bx + x] = packRgba(ar[k + 1u], gb[k], gb[k + 1u], ar[k]);
                        }
                    }
                }
            }
        }
        break;
    }
    case 0x8u: {  // C4: 8x8 tile = 32 bytes
        u32 pal[16];
        for (u32 i = 0; i < 16; i++) pal[i] = lookupTlut(i);
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 8) {
            for (u32 bx = 0; bx < w; bx += 8) {
                if (p + 32 > end) return;
                for (u32 y = 0; y < 8; y++) {
                    const u32 py = by + y;
                    for (u32 x = 0; x < 8; x += 2) {
                        const u8 byte = *p++;
                        if (py < h) {
                            if (bx + x < w) dst[py * w + bx + x] = pal[byte >> 4];
                            if (bx + x + 1u < w) dst[py * w + bx + x + 1u] = pal[byte & 0xFu];
                        }
                    }
                }
            }
        }
        break;
    }
    case 0x9u: {  // C8: 8x4 tile = 32 bytes
        u32 pal[256];
        for (u32 i = 0; i < 256; i++) pal[i] = lookupTlut(i);
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 4) {
            for (u32 bx = 0; bx < w; bx += 8) {
                if (p + 32 > end) return;
                for (u32 y = 0; y < 4; y++) {
                    const u32 py = by + y;
                    for (u32 x = 0; x < 8; x++) {
                        const u8 idx = *p++;
                        if (py < h && bx + x < w) dst[py * w + bx + x] = pal[idx];
                    }
                }
            }
        }
        break;
    }
    case 0xAu: {  // C14X2: 4x4 tile = 32 bytes
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 4) {
            for (u32 bx = 0; bx < w; bx += 4) {
                if (p + 32 > end) return;
                for (u32 y = 0; y < 4; y++) {
                    const u32 py = by + y;
                    for (u32 x = 0; x < 4; x++) {
                        const u32 idx = be16(p) & 0x3FFFu;
                        p += 2;
                        if (py < h && bx + x < w) dst[py * w + bx + x] = lookupTlut(idx);
                    }
                }
            }
        }
        break;
    }
    case 0xEu: {  // CMPR (DXT1 big-endian): 8x8 tile = 4x (4x4 sub-block of 8 bytes)
        const u8* p = src;
        const u8* end = src + srcLen;
        for (u32 by = 0; by < h; by += 8) {
            const bool fullY = (by + 8u <= h);
            for (u32 bx = 0; bx < w; bx += 8) {
                if (p + 32 > end) return;
                const bool fullTile = fullY && (bx + 8u <= w);
                for (u32 sb = 0; sb < 4; sb++) {
                    const u32 sx = bx + ((sb & 1u) ? 4u : 0u);
                    const u32 sy = by + ((sb & 2u) ? 4u : 0u);
                    const u16 c0 = be16(p + 0);
                    const u16 c1 = be16(p + 2);
                    const u32 r0 = expand5((c0 >> 11) & 0x1Fu), g0 = expand6((c0 >> 5) & 0x3Fu), b0 = expand5(c0 & 0x1Fu);
                    const u32 r1 = expand5((c1 >> 11) & 0x1Fu), g1 = expand6((c1 >> 5) & 0x3Fu), b1 = expand5(c1 & 0x1Fu);
                    u32 pal[4];
                    pal[0] = packRgba(r0, g0, b0, 255u);
                    pal[1] = packRgba(r1, g1, b1, 255u);
                    if (c0 > c1) {
                        // Exact division by 3 for 0..765: (x * 0xAAAB) >> 17
                        pal[2] = packRgba(((2u * r0 + r1) * 0xAAABu) >> 17,
                                          ((2u * g0 + g1) * 0xAAABu) >> 17,
                                          ((2u * b0 + b1) * 0xAAABu) >> 17, 255u);
                        pal[3] = packRgba(((r0 + 2u * r1) * 0xAAABu) >> 17,
                                          ((g0 + 2u * g1) * 0xAAABu) >> 17,
                                          ((b0 + 2u * b1) * 0xAAABu) >> 17, 255u);
                    } else {
                        pal[2] = packRgba((r0 + r1) >> 1, (g0 + g1) >> 1, (b0 + b1) >> 1, 255u);
                        pal[3] = 0u;
                    }
                    if (fullTile) {
                        u32* outRow = dst + sy * w + sx;
                        for (u32 y = 0; y < 4; y++, outRow += w) {
                            const u8 row = p[4 + y];
                            outRow[0] = pal[(row >> 6) & 3u];
                            outRow[1] = pal[(row >> 4) & 3u];
                            outRow[2] = pal[(row >> 2) & 3u];
                            outRow[3] = pal[row & 3u];
                        }
                    } else {
                        for (u32 y = 0; y < 4; y++) {
                            const u8 row = p[4 + y];
                            const u32 py = sy + y;
                            if (py >= h) continue;
                            if (sx + 0u < w) dst[py * w + sx + 0u] = pal[(row >> 6) & 3u];
                            if (sx + 1u < w) dst[py * w + sx + 1u] = pal[(row >> 4) & 3u];
                            if (sx + 2u < w) dst[py * w + sx + 2u] = pal[(row >> 2) & 3u];
                            if (sx + 3u < w) dst[py * w + sx + 3u] = pal[row & 3u];
                        }
                    }
                    p += 8;
                }
            }
        }
        break;
    }
    default:
        break;
    }
}

u64 hashTextureContent(const u8* data, size_t len, const u8* tlutData, u32 tlutBytes) {
    u32 h1 = 0x811C9DC5u;
    u32 h2 = 0x9E3779B9u;
    auto mix32 = [&](u32 w) {
        h1 = (h1 ^ w) * 0x01000193u;
        h2 = ((h2 << 5) | (h2 >> 27)) ^ (w * 0x85EBCA6Bu);
    };
    if (data && len > 0) {
        if (len <= 512u) {
            size_t i = 0;
            for (; i + 4 <= len; i += 4) {
                u32 w;
                std::memcpy(&w, data + i, 4);
                mix32(w);
            }
            for (; i < len; i++) mix32(data[i]);
        } else {
            // Fast 32-bit sampled hash across the texture (32 words evenly spaced + tail word).
            const size_t step = (len - 4u) / 31u;
            for (size_t k = 0; k < 31u; k++) {
                u32 w;
                std::memcpy(&w, data + k * step, 4);
                mix32(w);
            }
            u32 tail;
            std::memcpy(&tail, data + len - 4u, 4);
            mix32(tail);
        }
    }
    if (tlutData && tlutBytes > 0) {
        const size_t cap = std::min<size_t>(tlutBytes, 512u);
        for (size_t i = 0; i + 4 <= cap; i += 4) {
            u32 w;
            std::memcpy(&w, tlutData + i, 4);
            mix32(w);
        }
    }
    return (u64(h1) << 32) | h2;
}

struct TexKey {
    u32 addr;
    u32 tlutAddr;
    u16 w;
    u16 h;
    u8 fmt;
    u8 tlutFmt;
    u64 hash;
    bool operator==(const TexKey& o) const {
        return addr == o.addr && tlutAddr == o.tlutAddr && w == o.w && h == o.h &&
               fmt == o.fmt && tlutFmt == o.tlutFmt && hash == o.hash;
    }
};

struct TexKeyHash {
    size_t operator()(const TexKey& k) const {
        u64 x = k.hash ^ (u64(k.addr) << 1) ^ (u64(k.tlutAddr) << 33);
        x ^= (u64(k.w) << 16) | (u64(k.h) << 32) | (u64(k.fmt) << 48) | (u64(k.tlutFmt) << 52);
        x ^= x >> 33;
        x *= 0xFF51AFD7ED558CCDull;
        return size_t(x ^ (x >> 33));
    }
};

struct TexEntry {
    TexKey key;
    u16 slot = 0;
    size_t bytes = 0;
    u32 srcLo = 0;  // Wave 66: guest bytes [srcLo, srcHi) the texture was decoded from (masked phys)
    u32 srcHi = 0;
    u32 lastMode0 = ~0u;
    GLint wrapS = -1;
    GLint wrapT = -1;
    GLint minF = -1;
    GLint magF = -1;
    bool hasMips = false;      // Wave 70: the GL texture currently holds a mip chain
    bool wantMips = false;     // Wave 78: full upload wants a mip chain once drained
    bool pendingFull = false;  // Wave 78: currently a 16x16 proxy waiting for full decode/upload
    u32 createId = 0;          // Wave 78: monotonic entry ID for s_pendingFullTex validation
    u32 dbgCornerPx = 0;
    u32 dbgCenterPx = 0;
    GLenum dbgGlType = GL_UNSIGNED_BYTE;
};

// Dynamic FMV video texture slot (reused in-place via glTexSubImage2D instead of VRAM alloc/delete per frame)
u16 s_videoTexSlot = 0;
u16 s_videoTexW = 0;
u16 s_videoTexH = 0;
u32 s_videoTexPhys = 0;
u32 s_videoTexFp0 = 0;
u32 s_videoTexFpLast = 0;
bool s_videoTexInit = false;

// Wave 62 (movie_snapshot): the game converts each Sofdec video frame into ONE RGBA8 texture buffer
// (eventD 0100CEF4 -> 80142790 -> sa2bYuvToRgba8Tiles), and Core 2 used to read that buffer here
// up to ~25 ms later, while Core 1 was already writing the next frame into it (torn frames), and
// to decide "new frame?" from 8 bytes at the corners (dark corners = frame never re-uploaded: the
// video lagged behind the 3D). Now the YUV HLE also writes the frame as RGB565 into a 4-slot ring,
// numbered; each Core 1 frame carries the newest number, and Core 2 uploads that copy into one of
// two GL textures used in turn (the GPU may still be reading the other one).
constexpr u32 kMovieSlots = 4;
constexpr u32 kMovieMaxPixels = 640u * 480u;
struct MovieSnapSlot {
    std::atomic<u32> gen{0};  // 0 while Core 1 writes it
    u32 phys = 0;
    u32 w = 0, h = 0;
    u16* px = nullptr;        // kMovieMaxPixels, allocated once, never freed
};
MovieSnapSlot s_movieSnap[kMovieSlots];
u32 s_movieNextGen = 1;              // Core 1
std::atomic<u32> s_movieLatest{0};   // newest complete generation (0 = the last conversion was not copied)
u64 s_movieLatestFrame = 0;          // gx frame count when it completed (Core 1)
u32 s_prepMovieGen = 0;              // Core 2: generation carried by the frame being prepared
bool s_prepMovieStretch = false;     // Core 2: Wave 86b rock-solid 16:9 movie-align flag
// Core 2 / GL side: two textures used in turn.
u16 s_movieGlSlot[2] = {0, 0};
u16 s_movieGlW[2] = {0, 0}, s_movieGlH[2] = {0, 0};
u32 s_movieGlGen[2] = {0, 0};
u32 s_movieGlPhys[2] = {0, 0};
u32 s_movieGlNext = 0;
u32 s_movieStatUploads = 0, s_movieStatReuse = 0, s_movieStatTorn = 0, s_movieStatMissing = 0;


struct TevEvalPlan {
    bool useTex = false;
    int texMap = 0;
    int texCoord = 0;
    GLint texEnvMode = GL_MODULATE;
    int colorChan = 0;  // 0 = chan0, 1 = chan1, -1 = zero
    bool useRasRgb = true;
    bool useRasA = true;
    float constRgb[3] = {1.f, 1.f, 1.f};
    float constA = 1.f;
    float scaleRgb = 1.f;
    float scaleA = 1.f;
    float biasRgb[3] = {0.f, 0.f, 0.f};
};

// ============================================================================
//  Render-Thread GX State Machine & Batched vitaGL Submission
// ============================================================================

struct BatchVertex {
    float x, y, z;
    float u, v;
    u8 r, g, b, a;
};

struct GlPipelineState {
    bool textured = false;
    GLuint texId = 0;
    GLint texEnvMode = GL_MODULATE;

    bool blendEnable = false;
    GLenum blendSrc = GL_SRC_ALPHA;
    GLenum blendDst = GL_ONE_MINUS_SRC_ALPHA;
    GLenum blendEq = GL_FUNC_ADD;

    bool depthEnable = true;
    GLenum depthFunc = GL_LEQUAL;
    bool depthMask = true;

    bool colorMaskRgb = true;
    bool colorMaskA = true;

    bool alphaTestEnable = false;
    GLenum alphaFunc = GL_ALWAYS;
    float alphaRef = 0.0f;

    bool cullEnable = false;
    GLenum cullFace = GL_BACK;
    GLenum frontFace = GL_CW;

    bool scissorEnable = false;
    GLint scX = 0, scY = 0;
    GLsizei scW = 720, scH = 408;

    GLint vpX = 0, vpY = 0;
    GLsizei vpW = 720, vpH = 408;
    float depthNear = 0.0f, depthFar = 1.0f;

    float proj[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };

    bool hasMv = false;
    bool ninja2D = false;  // Wave 78: keep 2D windows drawn through 3D matrices in strict painter's order
    u32 basePipeGen = 0;   // Wave 79: bumped on buildPipelineStateBase() for O(1) opaque state checks
    float mv[16] = {
        1, 0, 0, 0,
        0, 1, 0, 0,
        0, 0, 1, 0,
        0, 0, 0, 1,
    };

    // Custom SGX543 CG shader uniforms (used when s_cgReady == true)
    bool gpuLit = false;
    float uvScaleS = 1.f, uvScaleT = 1.f;
    float colScale[4] = {1.f, 1.f, 1.f, 1.f};
    float colBias[4] = {0.f, 0.f, 0.f, 0.f};
    u8 diffFn = 0;
    float ambRgb[3] = {0.f, 0.f, 0.f};
    float lightDir[2][3] = {{0.f, 0.f, 1.f}, {0.f, 0.f, 1.f}};
    float lightCol[2][3] = {{0.f, 0.f, 0.f}, {0.f, 0.f, 0.f}};
    float matCol[4] = {1.f, 1.f, 1.f, 1.f};
    float tevMul[3] = {1.f, 1.f, 1.f};
    float tevAdd[3] = {0.f, 0.f, 0.f};

    bool operator==(const GlPipelineState& o) const {
        return textured == o.textured &&
               (!textured || (texId == o.texId && texEnvMode == o.texEnvMode)) &&
               blendEnable == o.blendEnable &&
               (!blendEnable || (blendSrc == o.blendSrc && blendDst == o.blendDst && blendEq == o.blendEq)) &&
               depthEnable == o.depthEnable &&
               (!depthEnable || depthFunc == o.depthFunc) &&
               depthMask == o.depthMask &&
               colorMaskRgb == o.colorMaskRgb && colorMaskA == o.colorMaskA &&
               alphaTestEnable == o.alphaTestEnable &&
               (!alphaTestEnable || (alphaFunc == o.alphaFunc && alphaRef == o.alphaRef)) &&
               cullEnable == o.cullEnable &&
               (!cullEnable || (cullFace == o.cullFace && frontFace == o.frontFace)) &&
               scissorEnable == o.scissorEnable &&
               (!scissorEnable || (scX == o.scX && scY == o.scY && scW == o.scW && scH == o.scH)) &&
               vpX == o.vpX && vpY == o.vpY && vpW == o.vpW && vpH == o.vpH &&
               depthNear == o.depthNear && depthFar == o.depthFar &&
               ninja2D == o.ninja2D &&
               hasMv == o.hasMv &&
               (!hasMv || std::memcmp(mv, o.mv, sizeof(mv)) == 0) &&
               std::memcmp(proj, o.proj, sizeof(proj)) == 0 &&
               gpuLit == o.gpuLit &&
               uvScaleS == o.uvScaleS && uvScaleT == o.uvScaleT &&
               (gpuLit ? (diffFn == o.diffFn &&
                          std::memcmp(ambRgb, o.ambRgb, sizeof(ambRgb)) == 0 &&
                          std::memcmp(lightDir, o.lightDir, sizeof(lightDir)) == 0 &&
                          std::memcmp(lightCol, o.lightCol, sizeof(lightCol)) == 0 &&
                          std::memcmp(matCol, o.matCol, sizeof(matCol)) == 0 &&
                          std::memcmp(tevMul, o.tevMul, sizeof(tevMul)) == 0 &&
                          std::memcmp(tevAdd, o.tevAdd, sizeof(tevAdd)) == 0)
                       : (std::memcmp(colScale, o.colScale, sizeof(colScale)) == 0 &&
                          std::memcmp(colBias, o.colBias, sizeof(colBias)) == 0));
    }
};

struct RenTlut {
    u32 phys = 0;
    u32 count = 0;
    const u8* data = nullptr;
};

struct CachedVtxLayout {
    bool hasPmIdx = false;
    bool hasTmIdx[8]{};
    u32 tmIdxOff[8]{};
    u32 posType = 0, posOff = 0, posComps = 3, posFmt = 0, posElemBytes = 0;
    float posScale = 1.f;
    u32 nrmType = 0, nrmOff = 0, nrmFmt = 0, nrmElemBytes = 0;
    bool nrmNbt = false, nrmNbt3 = false;
    float nrmScale = 1.f;
    u32 clr0Type = 0, clr0Off = 0, clr0Fmt = 0;
    u32 clr1Type = 0, clr1Off = 0, clr1Fmt = 0;
    u32 texType[8]{}, texOff[8]{}, texComps[8]{}, texFmt[8]{};
    float texScale[8]{};
    u32 vsize = 0;
};

struct LightPrecomp {
    u32 mask = 0;
    float color[8][4]{};
    float pos[8][3]{};
    float dir[8][3]{};
    float cosAttn[8][3]{};
    float distAttn[8][3]{};
};

struct RenState {
    u32 cp[256]{};
    u32 vcdLo = 0, vcdHi = 0;
    u32 vatA[8]{}, vatB[8]{}, vatC[8]{};
    u32 cpMtxA = 0, cpMtxB = 0;
    u32 arrayBase[16]{}, arrayStride[16]{};
    const u8* arrayData[16]{};
    u32 arraySize[16]{};

    u32 xf[0x1058]{};

    u32 bp[256]{};
    std::bitset<256> bpSet;
    u32 bpMask = 0xFFFFFFu;
    s32 tevReg[4][4]{};    // C0..C3 (RGBA, signed 11-bit)
    u8 konstReg[4][4]{};   // K0..K3 (RGBA, 0..255)

    RenTlut tluts[20]{};
    u32 tlutSrc = 0;
    const u8* texSubPtr[8]{};
    u32 texSubPhys[8]{};

    bool pendingClear = false;
    float clearR = 0.0f, clearG = 0.0f, clearB = 0.0f, clearA = 1.0f;
    float clearZ = 1.0f;

    bool tevDirty = true;
    TevEvalPlan cachedTev{};
    bool pipeDirty = true;
    bool cachedPipeWs = false;
    bool cachedPipeN2d = false;
    bool cachedPipeMovie = false;  // Wave 86: aligns 3D projection 1:1 with full-screen 16:9 Sofdec movies
    GlPipelineState cachedPipe{};
    CachedVtxLayout vtxLayouts[8]{};
    u8 layoutDirtyMask = 0xFFu;
    LightPrecomp cachedLights{};
    u32 cachedLightMask = 0u;
    bool lightsDirty = true;
    bool texMapValid[8]{};
    u16 texMapSlot[8]{};
    u32 texMapW[8]{};
    u32 texMapH[8]{};
    u32 drawStateGen = 1u;
    u32 nonMtxGen = 1u;  // Wave 41: bumped on any non-PosMtx/NrmMtx state change (enables matrix-only cache refresh)

    float xff(u32 a) const { return u32ToFloat(xf[a]); }

    void reset() {
        std::memset(cp, 0, sizeof(cp));
        vcdLo = vcdHi = 0;
        std::memset(vatA, 0, sizeof(vatA));
        std::memset(vatB, 0, sizeof(vatB));
        std::memset(vatC, 0, sizeof(vatC));
        cpMtxA = cpMtxB = 0;
        std::memset(arrayBase, 0, sizeof(arrayBase));
        std::memset(arrayStride, 0, sizeof(arrayStride));
        std::memset(arrayData, 0, sizeof(arrayData));
        std::memset(arraySize, 0, sizeof(arraySize));
        std::memset(xf, 0, sizeof(xf));
        std::memset(bp, 0, sizeof(bp));
        bpSet.reset();
        bpMask = 0xFFFFFFu;
        std::memset(tevReg, 0, sizeof(tevReg));
        for (int i = 0; i < 4; i++) {
            tevReg[i][0] = tevReg[i][1] = tevReg[i][2] = tevReg[i][3] = 255;
            konstReg[i][0] = konstReg[i][1] = konstReg[i][2] = konstReg[i][3] = 255;
        }
        for (auto& t : tluts) t = {};
        tlutSrc = 0;
        std::memset(texSubPtr, 0, sizeof(texSubPtr));
        std::memset(texSubPhys, 0, sizeof(texSubPhys));
        pendingClear = false;
        clearR = clearG = clearB = 0.0f;
        clearA = 1.0f;
        clearZ = 1.0f;
        tevDirty = true;
        cachedTev = {};
        pipeDirty = true;
        cachedPipeWs = false;
        cachedPipeN2d = false;
        cachedPipeMovie = false;
        cachedPipe = {};
        layoutDirtyMask = 0xFFu;
        cachedLights = {};
        cachedLightMask = 0u;
        lightsDirty = true;
        std::memset(texMapValid, 0, sizeof(texMapValid));
    }
};

struct FrameCmd {
    enum Type : u8 { Clear, UploadTex, UpdateTex, DeleteTex, SamplerTex, Draw } type = Draw;
    GlPipelineState state;
    GLenum mode = GL_TRIANGLES;
    u32 firstVert = 0;
    u32 realFirstVert = 0;  // Wave 78: start of this batch's slice in PreparedFrame::verts even when firstVert == 0
    u32 vertCount = 0;
    u32 firstIndex = 0;
    u32 indexCount = 0;
    float clearR = 0.f, clearG = 0.f, clearB = 0.f, clearA = 1.f, clearZ = 1.f;
    u16 slot = 0;
    u16 w = 0, h = 0;
    GLenum glInternalFmt = GL_RGBA, glFmt = GL_RGBA, glType = GL_UNSIGNED_BYTE;
    GLint wrapS = GL_CLAMP_TO_EDGE, wrapT = GL_CLAMP_TO_EDGE, minF = GL_NEAREST, magF = GL_NEAREST;
    u32 dataOffset = 0;
    bool genMips = false;  // Wave 70: UploadTex builds the mip chain (glGenerateMipmap)
};

// Wave 91: copies of cached vertices shared with Core 0 (vita_draw_jobs.h). Whoever reads
// s_curPrep->verts back, moves that buffer or rewrites a cached mesh calls s_copyJobs.join() first.
CopyJobs<BatchVertex> s_copyJobs;
bool s_batchHasJobs = false;  // the current batch holds vertices that may not be written yet
constexpr size_t kCopyJobMinVerts = 12u;

// Wave 69: counts PodVec growths that failed (heap full). The frame is then dropped, see PodVec.
std::atomic<u32> g_vitaPodVecOom{0};

// Wave 69: a failed realloc used to be ignored: allocUninit/resize/push_back went on past the end
// of the old block and overwrote the heap (crash in malloc later, on another allocation). Now a
// failed growth marks the vector `failed`, keeps sz within cap, and hands out a scratch block that
// nobody reads; the renderer drops a frame whose vectors failed. Every allocUninit caller asks for
// at most kMaxBatchIndices (65532) elements.
template <typename T>
struct PodVec {
    static constexpr size_t kScratchElems = 65536u;
    T* ptr = nullptr;
    size_t sz = 0;
    size_t cap = 0;
    bool failed = false;
    PodVec() = default;
    ~PodVec() { std::free(ptr); }
    PodVec(const PodVec&) = delete;
    PodVec& operator=(const PodVec&) = delete;
    bool reserve(size_t n) {
        if (n <= cap) return true;
        if constexpr (std::is_same_v<T, BatchVertex>) s_copyJobs.join();  // realloc moves the block
        size_t nc = cap ? cap : 256u;
        while (nc < n) nc *= 2u;
        T* np = static_cast<T*>(std::realloc(ptr, nc * sizeof(T)));
        if (!np && nc > n) np = static_cast<T*>(std::realloc(ptr, n * sizeof(T))), nc = n;
        if (!np) [[unlikely]] {
            if (!failed) g_vitaPodVecOom.fetch_add(1u, std::memory_order_relaxed);
            failed = true;
            return false;
        }
        ptr = np;
        cap = nc;
        return true;
    }
    static T* scratch(size_t n) {
        alignas(16) static T s_scratch[kScratchElems];
        if (n > kScratchElems) [[unlikely]] std::abort();  // no caller asks for more
        return s_scratch;
    }
    T* allocUninit(size_t n) {
        if (sz + n > cap) [[unlikely]] {
            if (!reserve(sz + n)) return scratch(n);
        }
        T* out = ptr + sz;
        sz += n;
        return out;
    }
    void resize(size_t n) {
        if (n > cap) [[unlikely]] {
            if (!reserve(n)) return;
        }
        sz = n;
    }
    void push_back(const T& v) {
        if (sz == cap) [[unlikely]] {
            if (!reserve(sz + 1u)) return;
        }
        ptr[sz++] = v;
    }
    void clear() { sz = 0; failed = false; }
    void swap(PodVec& o) noexcept {
        std::swap(ptr, o.ptr);
        std::swap(sz, o.sz);
        std::swap(cap, o.cap);
        std::swap(failed, o.failed);
    }
    void shrinkFree() { std::free(ptr); ptr = nullptr; sz = 0; cap = 0; failed = false; }
    T* data() { return ptr; }
    const T* data() const { return ptr; }
    size_t size() const { return sz; }
    size_t capacity() const { return cap; }
    bool empty() const { return sz == 0; }
};

struct PreparedFrame {
    std::vector<FrameCmd> cmds;
    PodVec<BatchVertex> verts;
    PodVec<u16> indices;
    std::vector<u8> texData;
    u64 drawCount = 0;
    u64 rawDrawCount = 0;
    u64 vertCount = 0;
    u64 dlHits = 0;
    u64 dlMisses = 0;
    u32 texNewFull = 0;
    u32 texNewProxy = 0;
    u32 texDeferredFull = 0;
    u32 texMips = 0;
    u32 texUploadBytes = 0;
    u64 texC2DecodeUs = 0;
    u64 texC2PackUs = 0;
    u64 hudPromptAtom = 0;  // Wave 84: exact per-frame PS Action Window button replacement
    void reset() {
        cmds.clear();
        verts.clear();
        indices.clear();
        texData.clear();
        drawCount = 0;
        rawDrawCount = 0;
        vertCount = 0;
        dlHits = 0;
        dlMisses = 0;
        texNewFull = 0;
        texNewProxy = 0;
        texDeferredFull = 0;
        texMips = 0;
        texUploadBytes = 0;
        texC2DecodeUs = 0;
        texC2PackUs = 0;
        hudPromptAtom = 0;
    }
};

// Core 0 <-> Core 2 handoff & GL texture slot table
std::mutex s_prepOutMu;
std::condition_variable s_prepOutCv;
std::deque<std::unique_ptr<PreparedFrame>> s_prepReady;
std::vector<std::unique_ptr<PreparedFrame>> s_prepPool;
std::thread s_prepThread;
bool s_prepStop = false;
GLuint s_glTexSlots[kMaxTexCacheEntries + 1]{};

std::atomic<u64> s_renderedHudPromptAtom{0};

// Core 2 persistent GX state
bool s_glReady = false;
RenState s_ren;
PreparedFrame* s_curPrep = nullptr;

// Core 2 LRU texture cache
std::list<TexEntry> s_texLru;
std::unordered_map<TexKey, std::list<TexEntry>::iterator, TexKeyHash> s_texMap;
std::vector<u16> s_freeTexSlots;
size_t s_texCacheBytes = 0;
std::vector<u32> s_decodeBuf;

// Wave 66: textures the game rewrites in place. Each cutscene subtitle / message is drawn by the CPU,
// then Ninja copies the image into the same texture memory as the previous text and calls
// DCFlushRange. The fast slot (first + last word) and the sampled hash (32 words) only see blank
// texels on a text image, so the previous text stayed on screen (one stale text for one-line
// subtitles, one for two-line ones). Now DCFlushRange / DCStoreRange over memory that holds a cached
// texture (any core) queue the range, and Core 2 drops those textures before its next lookup: they are
// decoded again from memory, as the console's GPU reads them again after a flush.
constexpr u32 kTexPageShift = 10;                         // 1 KB pages
constexpr u32 kTexPages = kHostMemSize >> kTexPageShift;  // 32768 pages over 32 MB
u16 s_texPageCount[kTexPages]{};                          // Core 2 only: cached textures touching each page
std::atomic<u8> s_texPageHot[kTexPages]{};                // written by Core 2, read by the flush callers
constexpr u32 kTexDirtySlots = 256;
std::atomic<u64> s_texDirty[kTexDirtySlots]{};            // (lo << 32) | hi, 0 = free
std::atomic<u32> s_texDirtyPending{0};
std::atomic<u32> s_texDirtyNext{0};
std::atomic<u32> s_texDirtyQueued{0};
std::atomic<u32> s_texDirtyLost{0};
u32 s_texDirtyDropped = 0;
u32 s_texDirtyDrains = 0;

void texPagesAdd(const TexEntry& e) {
    if (e.srcHi <= e.srcLo) return;
    for (u32 p = e.srcLo >> kTexPageShift, last = (e.srcHi - 1u) >> kTexPageShift; p <= last; p++) {
        if (s_texPageCount[p]++ == 0u) s_texPageHot[p].store(1u, std::memory_order_relaxed);
    }
}

void texPagesRelease(const TexEntry& e) {
    if (e.srcHi <= e.srcLo) return;
    for (u32 p = e.srcLo >> kTexPageShift, last = (e.srcHi - 1u) >> kTexPageShift; p <= last; p++) {
        if (s_texPageCount[p] != 0u && --s_texPageCount[p] == 0u) s_texPageHot[p].store(0u, std::memory_order_relaxed);
    }
}

// Persistent direct-mapped texture shortcut (fingerprint-checked to avoid re-hashing static textures)
struct FastTexSlot {
    u32 gen = 0;
    u32 addr = 0;
    u32 tlutAddr = 0;
    u16 w = 0, h = 0;
    u8 fmt = 0, tlutFmt = 0;
    const u8* subPtr = nullptr;
    u32 fp0 = 0;
    u32 fpLast = 0;
    u32 tlutFp0 = 0;
    TexEntry* entry = nullptr;
};
FastTexSlot s_fastTex[2048]{};
u32 s_fastTexGen = 1;

// Display List (CMD_CALL_DL) decoded geometry cache (Core 2 only, 2048 sets x 2 ways)
struct DlVert {
    float px, py, pz;
    float nx, ny, nz;
    float u, v;
    u8 r, g, b, a;
    u8 nx8, ny8, nz8, nPad;
};

struct DlCacheEntry {
    u32 dataPhys = 0;
    u32 count = 0;
    u32 prim = 0;
    u32 fmt = 0;
    u32 vcdLo = 0, vcdHi = 0;
    u32 vatA = 0, vatB = 0, vatC = 0;
    u32 arrPosBase = 0, arrPosStride = 0;
    u32 arrNrmBase = 0, arrNrmStride = 0;
    u32 arrClrBase = 0, arrClrStride = 0;
    u32 arrTexBase = 0, arrTexStride = 0;
    u32 dataFp0 = 0, dataFpLast = 0, posFp0 = 0;
    u8 useClr1 = 0, tgSrcRow = 0, tcIdx = 0;
    bool hasNrm = false, hasClr = false, hasUv = false;
    u32 lastUsedFrame = 0;
    std::vector<DlVert> verts;
    std::vector<BatchVertex> rawVerts;
    std::vector<BatchVertex> nrmVerts;  // Wave 41: pre-packed GPU-lit vertices for 1-memcpy dlGpuLit replay
    std::vector<u16> relIdx;
};

// Wave 17/28: single-primitive DL cache + merged whole-display-list cache (2048 sets x 2 ways each).
constexpr size_t kDlCacheSets = 2048;
DlCacheEntry s_dlCache[kDlCacheSets][2]{};
u32 s_dlUseTick = 0;

struct WholeDlEntry {
    u32 dlPhys = 0;
    u32 dlSize = 0;
    u32 dlFp0 = 0;
    u32 dlFpLast = 0;
    u32 scanVcdLo = 0, scanVcdHi = 0;
    u32 scanVatA = 0, scanVatB = 0, scanVatC = 0;
    u32 fmt = 0;
    u32 firstPrimOff = 0;
    u32 totalVerts = 0;
    u32 totalIdx = 0;
    u16 primCount = 0;
    bool eligible = false;
    u32 lastUsedFrame = 0;
    WholeDlEntry* next = nullptr;  // Wave 91: the list drawn after this one last time
    DlCacheEntry cache;
};
WholeDlEntry* s_prevWholeDl = nullptr;
constexpr size_t kWholeDlSets = 2048;
WholeDlEntry s_wholeDlCache[kWholeDlSets][2]{};
u32 s_wholeDlUseTick = 0;

// Wave 43: 512-slot static Chunk mesh cache on Core 2 (1-to-1 with Core 1's s_sharedChunkMeta).
// Decoded once in object space on CMD_CHUNK_STRIPS (0xFE) and replayed in 1 memcpy on CMD_CHUNK_REF (0xFD).
struct ChunkMeshEntry {
    u32 tag = 0;
    u8 mode = 0;
    DlCacheEntry cache;
};
constexpr size_t kChunkMeshCacheCap = kChunkObjSlots;
ChunkMeshEntry s_chunkMeshCache[kChunkMeshCacheCap]{};

// Batching state (Core 2 writes directly into s_curPrep->verts / s_curPrep->indices)
std::vector<BatchVertex> s_drawVerts;
GLenum s_batchMode = GL_TRIANGLES;
GlPipelineState s_batchState;
u32 s_batchStartVert = 0;
u32 s_batchVertCount = 0;
u32 s_batchFirstIdx = 0;
u32 s_batchIdxCount = 0;
bool s_batchIndexed = false;
bool s_batchAbsIdx = false;
u32 s_batchStateGen = 0;
u32 s_batchStateNonMtxGen = 0;
u32 s_batchStateFmt = 0;
bool s_batchStateHwMv = false;
u8 s_batchStateDlKind = 0;  // 0=non-DL, 1=dlVclrHw, 2=dlConstHwCopy, 3=dlGpuLit, 4=dlOther

// Wave 28: Display-list fast state cache (skips setup + 260B state compare across consecutive DLs/strips)
struct DlFastStateCache {
    u32 gen = 0;
    u32 nonMtxGen = 0;
    u32 fmt = 0;
    bool widescreen = false;
    bool ninja2D = false;
    u8 kind = 0;  // 0=invalid, 1=vclrHw, 2=constHwCopy
    u8 useClr1 = 0, tgSrcRow = 0, tcIdx = 0;
    bool hasPosArr = false;
    u32 posOff = 0, posType = 0, posElemBytes = 0;
    u32 arrPosBase = 0, arrPosStride = 0;
    u32 arrNrmBase = 0, arrNrmStride = 0;
    u32 arrClrBase = 0, arrClrStride = 0;
    u32 arrTexBase = 0, arrTexStride = 0;
    GlPipelineState state;
};
DlFastStateCache s_dlFsc;

// Per-object consecutive-strip cache (skips ~85% of per-strip setup/lighting/pipeline overhead on Core 2)
struct FastStripCache {
    u32 gen = 0;
    u32 nonMtxGen = 0;
    u32 fmt = 0;
    bool widescreen = false;
    bool ninja2D = false;
    bool attenEnC = false;
    u8 kind = 0;  // 0=invalid, 1=constColor, 2=fastLit, 3=unlitVtxClr, 4=gpuLit
    u32 lightMaskC = 0;
    bool hwMv = false;
    bool curPmValid = false;
    bool hasTexAttr = false;
    bool hasNrmAttr = false;
    bool posFastF32 = false;
    bool nrmFastS8 = false;
    bool nrmFastF32 = false;
    bool texFastF32 = false;
    bool texFastS16 = false;
    bool rawRgba8 = false;
    bool matFromVtxC = false;
    bool matFromVtxA = false;
    bool useRasRgb = false;
    bool useRasA = false;
    u8 constR = 255, constG = 255, constB = 255, constA = 255;
    u8 fixedA = 255, defR = 255, defG = 255, defB = 255, defA = 255;
    u32 texSrcTc = 0, texSrcElem = 0, diffFnC = 0, fastLightCount = 0;
    u32 clrType = 0, clrOff = 0, clrFmt = 0, clrArr = 0, clrElemBytes = 0;
    float uMul = 1.f, vMul = 1.f, texScaleS = 1.f;
    float pm[12]{};
    float ambReg[3]{};
    float mulR = 1.f, mulG = 1.f, mulB = 1.f, addR = 0.f, addG = 0.f, addB = 0.f, mulA = 1.f;
    float flx[2]{}, fly[2]{}, flz[2]{}, flr[2]{}, flg[2]{}, flb[2]{};
};
FastStripCache s_fsc;

// Core 0 applied GL state & SGX543 custom CG shader programs
GlPipelineState s_appliedState;
bool s_glStateValid = false;

struct CgProg {
    GLuint prog = 0;
    GLint uMvp = -1;
    GLint uUvScale = -1;
    GLint uColScale = -1;
    GLint uColBias = -1;
    GLint uTex = -1;
    GLint uTexMode = -1;
    GLint uAlphaTest = -1;
    // GPU-lit vertex uniforms
    GLint uAmbDiff = -1;
    GLint uLightDir0 = -1;
    GLint uLightCol0 = -1;
    GLint uLightDir1 = -1;
    GLint uLightCol1 = -1;
    GLint uMatCol = -1;
    GLint uTevMul = -1;
    GLint uTevAdd = -1;
};

// 0: Flat+Opaque, 1: Flat+AlphaTest, 2: Lit+Opaque, 3: Lit+AlphaTest
// Wave 97: 4: Flat, texture * colour, 5: same + "alpha > reference" (0 when not built)
constexpr int kCgFastBase = 4;
CgProg s_cgProgs[6]{};
bool s_cgReady = false;
int s_boundProg = -1;
int s_boundAttrProg = -1;
// Wave 69: 6 ring buffers, not 3. vitaGL copies a whole buffer on glBufferSubData when the buffer
// was drawn from in the last FRAME_PURGE_FREQ (4) frames, and frees the old copy a few frames later.
// With 3 rings every frame made fresh multi-MB VBO/IBO copies; once vitaGL's pools were full they
// came from the game's own heap (vglUseExtraMem) and starved it (heap corruption, crash at a stage
// load). A ring reused every 6 frames is written in place.
constexpr u32 kRingCount = 6u;
GLuint s_ringVbo[kRingCount]{};
GLuint s_ringIbo[kRingCount]{};
size_t s_ringVboCap[kRingCount]{};
size_t s_ringIboCap[kRingCount]{};
u32 s_ringIdx = 0;
u32 s_boundVboOffset = ~0u;
bool s_boundLitAttr = false;

void clearFastTexCache() {
    s_fastTexGen++;
    if (s_fastTexGen == 0) {
        for (auto& fs : s_fastTex) fs = {};
        s_fastTexGen = 1;
    }
    std::memset(s_ren.texMapValid, 0, sizeof(s_ren.texMapValid));
}

// Wave 77: draws are gathered in a batch that is only sent later, but a texture command (SamplerTex,
// DeleteTex) goes into the list at once. When the batch samples that texture, it must be sent first,
// or it is drawn with the state meant for the next draw: the game uses one texture with several wrap
// modes, and a floor that repeats was drawn clamped (its last texels stretched into stripes) as soon
// as the next mesh used the same texture clamped.
void flushBatch();
void flushBatchSampling(u16 slot);

// ============================================================================
//  Wave 79: Streaming 3D Opaque Epoch Coalescer (Zero Second Pass over Verts/Cmds)
// ============================================================================
#define SA2B_WAVE78_GX 1

struct SlotSampler {
    GLint wrapS = GL_CLAMP_TO_EDGE;
    GLint wrapT = GL_CLAMP_TO_EDGE;
    GLint minF = GL_NEAREST;
    GLint magF = GL_NEAREST;
    bool valid = false;
    bool operator==(const SlotSampler& o) const {
        return valid == o.valid &&
               (!valid || (wrapS == o.wrapS && wrapT == o.wrapT && minF == o.minF && magF == o.magF));
    }
    bool operator!=(const SlotSampler& o) const { return !(*this == o); }
};

struct OpaqueSlice {
    u32 firstIdx = 0;   // offset into s_epochStageIdx
    u32 count = 0;
    u32 firstVert = 0;
    int next = -1;
};

struct OpaqueBucket {
    u16 stateIdx = 0;
    u16 slot = 0;
    SlotSampler sampler{};
    u32 minVert = ~0u;
    u32 maxEnd = 0;
    u32 totalIndices = 0;
    int headSlice = -1;
    int tailSlice = -1;
    int nextForSlot = -1;
};

struct PrevDrawSplitInfo {
    bool valid = false;
    bool cand = false;
    bool gpuLit = false;
    bool textured = false;
    u16 slot = 0;
    u16 stateIdx = 0xFFFFu;
    SlotSampler sampler{};
};

u32 s_basePipeGenSeq = 0;
SlotSampler s_c0SlotSampler[kMaxTexCacheEntries + 1]{};  // Core 0 GL state after last emitted cmd
SlotSampler s_c2SlotSampler[kMaxTexCacheEntries + 1]{};  // Core 2 TexEntry state right now
int s_epochHeadBucket[kMaxTexCacheEntries + 1]{};
bool s_epochHeadReady = false;
u8 s_epochSlotUsed[kMaxTexCacheEntries + 1]{};
u8 s_epochSamplerDirtyFlag[kMaxTexCacheEntries + 1]{};
std::vector<u16> s_epochSlots;
std::vector<u16> s_epochSamplerDirty;
std::vector<OpaqueBucket> s_epochBuckets;
std::vector<OpaqueSlice> s_epochSlices;
std::vector<GlPipelineState> s_epochStates;
PodVec<u16> s_epochStageIdx;
PrevDrawSplitInfo s_prevDrawInfo{};

inline void ensureEpochHeadReady() {
    if (!s_epochHeadReady) [[unlikely]] {
        std::fill(std::begin(s_epochHeadBucket), std::end(s_epochHeadBucket), -1);
        s_epochHeadReady = true;
    }
}

inline bool sameFloat4Bits(const float a[4], const float b[4]) {
    u32 x[4], y[4];
    std::memcpy(x, a, 16);
    std::memcpy(y, b, 16);
    return ((x[0] ^ y[0]) | (x[1] ^ y[1]) | (x[2] ^ y[2]) | (x[3] ^ y[3])) == 0u;
}

inline bool isOpaque3DState(const GlPipelineState& s) {
    if (s.blendEnable || !s.depthEnable || !s.depthMask || !s.colorMaskRgb || s.ninja2D) return false;
    if (s.depthFunc != GL_LEQUAL && s.depthFunc != GL_LESS) return false;
    if (s.proj[15] != 0.f) return false;  // perspective 3D only (orthographic 2D has proj[15] == 1)
    if (s.textured && (s.texId == 0u || s.texId > kMaxTexCacheEntries)) return false;
    return true;
}

inline bool sameOpaqueBaseState(const GlPipelineState& a, const GlPipelineState& b) {
    if (a.textured != b.textured) return false;
    if (a.textured && a.texEnvMode != b.texEnvMode) return false;
    if (a.uvScaleS != b.uvScaleS || a.uvScaleT != b.uvScaleT) return false;
    if (!sameFloat4Bits(a.colScale, b.colScale) || !sameFloat4Bits(a.colBias, b.colBias)) return false;
    if (a.basePipeGen != 0u && a.basePipeGen == b.basePipeGen) return true;
    return a.depthFunc == b.depthFunc &&
           a.colorMaskA == b.colorMaskA &&
           a.alphaTestEnable == b.alphaTestEnable &&
           (!a.alphaTestEnable || (a.alphaFunc == b.alphaFunc && a.alphaRef == b.alphaRef)) &&
           a.cullEnable == b.cullEnable &&
           (!a.cullEnable || (a.cullFace == b.cullFace && a.frontFace == b.frontFace)) &&
           a.scissorEnable == b.scissorEnable &&
           (!a.scissorEnable || (a.scX == b.scX && a.scY == b.scY && a.scW == b.scW && a.scH == b.scH)) &&
           a.vpX == b.vpX && a.vpY == b.vpY && a.vpW == b.vpW && a.vpH == b.vpH &&
           a.depthNear == b.depthNear && a.depthFar == b.depthFar &&
           std::memcmp(a.proj, b.proj, sizeof(a.proj)) == 0;
}

inline void copyRelIndicesNeonEarly(u16* outI, const u16* srcI, size_t nIdx, u16 idxBase) {
    size_t ii = 0;
    const uint16x8_t vIdxBase = vdupq_n_u16(idxBase);
    for (; ii + 8u <= nIdx; ii += 8u) {
        vst1q_u16(outI + ii, vaddq_u16(vld1q_u16(srcI + ii), vIdxBase));
    }
    for (; ii < nIdx; ii++) {
        outI[ii] = u16(idxBase + srcI[ii]);
    }
}

inline void copyTransformVertsNeon(BatchVertex* __restrict dst, const BatchVertex* __restrict src,
                                   size_t count, const float mv[16]) {
    const float32x4_t c0 = vld1q_f32(mv + 0);
    const float32x4_t c1 = vld1q_f32(mv + 4);
    const float32x4_t c2 = vld1q_f32(mv + 8);
    const float32x4_t c3 = vld1q_f32(mv + 12);
    size_t i = 0;
    for (; i + 1u < count; i += 2u) {
        __builtin_prefetch(src + i + 10u);  // Wave 91: cached meshes are cold, the A9 does not guess
        __builtin_prefetch(dst + i + 10u, 1);
        const float32x4_t p0 = vld1q_f32(&src[i].x);
        const float32x4_t p1 = vld1q_f32(&src[i + 1u].x);
        float32x4_t r0 = vmlaq_lane_f32(c3, c0, vget_low_f32(p0), 0);
        float32x4_t r1 = vmlaq_lane_f32(c3, c0, vget_low_f32(p1), 0);
        r0 = vmlaq_lane_f32(r0, c1, vget_low_f32(p0), 1);
        r1 = vmlaq_lane_f32(r1, c1, vget_low_f32(p1), 1);
        r0 = vmlaq_lane_f32(r0, c2, vget_high_f32(p0), 0);
        r1 = vmlaq_lane_f32(r1, c2, vget_high_f32(p1), 0);
        // Wave 80: 16B NEON store avoids vgetq_lane_f32 NEON->ARM pipeline stalls on Cortex-A9;
        // lane 3 overlaps dst[i].u inside the 24B BatchVertex and is overwritten immediately below.
        vst1q_f32(&dst[i].x, r0);
        std::memcpy(&dst[i].u, &src[i].u, 12);
        vst1q_f32(&dst[i + 1u].x, r1);
        std::memcpy(&dst[i + 1u].u, &src[i + 1u].u, 12);
    }
    if (i < count) {
        const float32x4_t p = vld1q_f32(&src[i].x);
        float32x4_t r = vmlaq_lane_f32(c3, c0, vget_low_f32(p), 0);
        r = vmlaq_lane_f32(r, c1, vget_low_f32(p), 1);
        r = vmlaq_lane_f32(r, c2, vget_high_f32(p), 0);
        vst1q_f32(&dst[i].x, r);
        std::memcpy(&dst[i].u, &src[i].u, 12);
    }
}

// Wave 91: same bytes as memcpy, loading ahead.
inline void copyVertsNeon(BatchVertex* __restrict dst, const BatchVertex* __restrict src, size_t count) {
    static_assert(sizeof(BatchVertex) == 24u);
    const u8* s = reinterpret_cast<const u8*>(src);
    u8* d = reinterpret_cast<u8*>(dst);
    size_t n = count * sizeof(BatchVertex);
    for (; n >= 32u; n -= 32u, s += 32, d += 32) {
        __builtin_prefetch(s + 224);
        __builtin_prefetch(d + 224, 1);
        const uint8x16_t a = vld1q_u8(s), b = vld1q_u8(s + 16);
        vst1q_u8(d, a);
        vst1q_u8(d + 16, b);
    }
    if (n) std::memcpy(d, s, n);
}

void runCopyJob(const CopyJobs<BatchVertex>::Job& j) {
    if (j.lit) bakeLitVerts(j.dst, j.src, j.count, j.mv, j.bake);
    else if (j.transform) copyTransformVertsNeon(j.dst, j.src, j.count, j.mv);
    else copyVertsNeon(j.dst, j.src, j.count);
}

// Cached vertices to the frame, here or on Core 0. mv: transformed to eye space on the way.
// bake: lit on the way too (Wave 96, needs mv).
inline void putCachedVerts(BatchVertex* dst, const BatchVertex* src, size_t count, const float* mv,
                           const LitBake* bake = nullptr) {
    if (s_copyJobs.on && count >= kCopyJobMinVerts) {
        s_copyJobs.push(dst, src, u32(count), mv, bake);
        s_batchHasJobs = true;
    } else if (bake) {
        bakeLitVerts(dst, src, count, mv, *bake);
    } else if (mv) {
        copyTransformVertsNeon(dst, src, count, mv);
    } else {
        copyVertsNeon(dst, src, count);
    }
}

inline void transformVertsInPlaceNeon(BatchVertex* verts, u32 count, const float mv[16]) {
    const float32x4_t c0 = vld1q_f32(mv + 0);
    const float32x4_t c1 = vld1q_f32(mv + 4);
    const float32x4_t c2 = vld1q_f32(mv + 8);
    const float32x4_t c3 = vld1q_f32(mv + 12);
    u32 i = 0;
    for (; i + 1u < count; i += 2u) {
        const float32x4_t p0 = vld1q_f32(&verts[i].x);
        const float32x4_t p1 = vld1q_f32(&verts[i + 1u].x);
        float32x4_t r0 = vmlaq_lane_f32(c3, c0, vget_low_f32(p0), 0);
        float32x4_t r1 = vmlaq_lane_f32(c3, c0, vget_low_f32(p1), 0);
        r0 = vmlaq_lane_f32(r0, c1, vget_low_f32(p0), 1);
        r1 = vmlaq_lane_f32(r1, c1, vget_low_f32(p1), 1);
        r0 = vmlaq_lane_f32(r0, c2, vget_high_f32(p0), 0);
        r1 = vmlaq_lane_f32(r1, c2, vget_high_f32(p1), 0);
        vst1_f32(&verts[i].x, vget_low_f32(r0));
        vst1_lane_f32(&verts[i].z, vget_high_f32(r0), 0);
        vst1_f32(&verts[i + 1u].x, vget_low_f32(r1));
        vst1_lane_f32(&verts[i + 1u].z, vget_high_f32(r1), 0);
    }
    if (i < count) {
        const float32x4_t p = vld1q_f32(&verts[i].x);
        float32x4_t r = vmlaq_lane_f32(c3, c0, vget_low_f32(p), 0);
        r = vmlaq_lane_f32(r, c1, vget_low_f32(p), 1);
        r = vmlaq_lane_f32(r, c2, vget_high_f32(p), 0);
        vst1_f32(&verts[i].x, vget_low_f32(r));
        vst1_lane_f32(&verts[i].z, vget_high_f32(r), 0);
    }
}

inline void emitSamplerCmdNow(u16 sl, const SlotSampler& want) {
    if (sl == 0u || sl > kMaxTexCacheEntries || !want.valid) return;
    if (s_c0SlotSampler[sl] != want) {
        if (s_curPrep) {
            FrameCmd& sc = s_curPrep->cmds.emplace_back();
            sc.type = FrameCmd::SamplerTex;
            sc.slot = sl;
            sc.wrapS = want.wrapS;
            sc.wrapT = want.wrapT;
            sc.minF = want.minF;
            sc.magF = want.magF;
        }
        s_c0SlotSampler[sl] = want;
    }
}

void flushOpaqueEpoch() {
    if (s_epochBuckets.empty() && s_epochSamplerDirty.empty()) return;
    C2Scope c2scope(C2_FLUSH);
    if (s_curPrep && !s_curPrep->verts.failed && !s_curPrep->indices.failed) {
        const u16* const stageIdx = s_epochStageIdx.data();
        for (const OpaqueBucket& b : s_epochBuckets) {
            emitSamplerCmdNow(b.slot, b.sampler);
            const u32 mergedBase = (b.maxEnd <= 65535u) ? 0u : b.minVert;
            const u32 newFirst = u32(s_curPrep->indices.size());
            u16* dst = s_curPrep->indices.allocUninit(b.totalIndices);
            for (int si = b.headSlice; si >= 0; si = s_epochSlices[size_t(si)].next) {
                const OpaqueSlice& sl = s_epochSlices[size_t(si)];
                const u16 delta = u16(u32(sl.firstVert) - u32(mergedBase));
                if (delta == 0u) {
                    std::memcpy(dst, stageIdx + sl.firstIdx, size_t(sl.count) * sizeof(u16));
                } else {
                    copyRelIndicesNeonEarly(dst, stageIdx + sl.firstIdx, sl.count, delta);
                }
                dst += sl.count;
            }
            FrameCmd& cmd = s_curPrep->cmds.emplace_back();
            cmd.type = FrameCmd::Draw;
            cmd.state = s_epochStates[b.stateIdx];
            cmd.state.textured = (b.slot != 0u);
            cmd.state.texId = b.slot;
            cmd.state.hasMv = false;
            cmd.mode = GL_TRIANGLES;
            cmd.firstVert = mergedBase;
            cmd.realFirstVert = b.minVert;
            cmd.vertCount = b.maxEnd - b.minVert;
            cmd.firstIndex = newFirst;
            cmd.indexCount = b.totalIndices;
            s_curPrep->drawCount++;
        }
        for (u16 sl : s_epochSamplerDirty) {
            if (s_c2SlotSampler[sl].valid) emitSamplerCmdNow(sl, s_c2SlotSampler[sl]);
            s_epochSamplerDirtyFlag[sl] = 0u;
        }
    } else {
        for (u16 sl : s_epochSamplerDirty) s_epochSamplerDirtyFlag[sl] = 0u;
    }
    s_epochSamplerDirty.clear();
    for (u16 sl : s_epochSlots) {
        s_epochHeadBucket[sl] = -1;
        s_epochSlotUsed[sl] = 0u;
    }
    s_epochSlots.clear();
    s_epochBuckets.clear();
    s_epochSlices.clear();
    s_epochStates.clear();
    s_epochStageIdx.clear();
    if (s_curPrep && s_batchVertCount == 0u && s_batchIdxCount == 0u) {
        s_batchFirstIdx = u32(s_curPrep->indices.size());
    }
}

inline void noteSamplerChange(u16 sl, const SlotSampler& smp) {
    if (sl == 0u || sl > kMaxTexCacheEntries) return;
    s_c2SlotSampler[sl] = smp;
    if (s_epochBuckets.empty()) {
        emitSamplerCmdNow(sl, smp);
    } else if (!s_epochSamplerDirtyFlag[sl]) {
        s_epochSamplerDirtyFlag[sl] = 1u;
        s_epochSamplerDirty.push_back(sl);
    }
}

inline void emitDeleteTexCmd(u16 slot) {
    if (slot <= kMaxTexCacheEntries && s_epochSlotUsed[slot]) {
        flushBatch();
        flushOpaqueEpoch();
    } else {
        flushBatchSampling(slot);
        if (slot <= kMaxTexCacheEntries && s_epochSlotUsed[slot]) flushOpaqueEpoch();
    }
    if (s_curPrep) {
        FrameCmd& cmd = s_curPrep->cmds.emplace_back();
        cmd.type = FrameCmd::DeleteTex;
        cmd.slot = slot;
    }
    if (slot <= kMaxTexCacheEntries) {
        s_c2SlotSampler[slot] = {};
        s_c0SlotSampler[slot] = {};
    }
}

inline void emitUploadTexCmd(const FrameCmd& uploadCmd) {
    const u16 slot = uploadCmd.slot;
    if (slot <= kMaxTexCacheEntries && s_epochSlotUsed[slot]) {
        flushBatch();
        flushOpaqueEpoch();
    } else {
        flushBatchSampling(slot);
        if (slot <= kMaxTexCacheEntries && s_epochSlotUsed[slot]) flushOpaqueEpoch();
    }
    if (s_curPrep) s_curPrep->cmds.push_back(uploadCmd);
    if (slot <= kMaxTexCacheEntries) {
        const SlotSampler smp{uploadCmd.wrapS, uploadCmd.wrapT, uploadCmd.minF, uploadCmd.magF, true};
        s_c2SlotSampler[slot] = smp;
        s_c0SlotSampler[slot] = smp;
    }
}

inline void emitUpdateTexCmd(const FrameCmd& updateCmd) {
    const u16 slot = updateCmd.slot;
    if (slot <= kMaxTexCacheEntries && s_epochSlotUsed[slot]) {
        flushBatch();
        flushOpaqueEpoch();
    } else {
        flushBatchSampling(slot);
        if (slot <= kMaxTexCacheEntries && s_epochSlotUsed[slot]) flushOpaqueEpoch();
    }
    if (s_curPrep) s_curPrep->cmds.push_back(updateCmd);
}

void resetOpaqueEpochState() {
    ensureEpochHeadReady();
    for (u16 sl : s_epochSlots) {
        s_epochHeadBucket[sl] = -1;
        s_epochSlotUsed[sl] = 0u;
    }
    for (u16 sl : s_epochSamplerDirty) s_epochSamplerDirtyFlag[sl] = 0u;
    s_epochSlots.clear();
    s_epochSamplerDirty.clear();
    s_epochBuckets.clear();
    s_epochSlices.clear();
    s_epochStates.clear();
    s_epochStageIdx.clear();
    for (auto& s : s_c0SlotSampler) s = {};
    for (auto& s : s_c2SlotSampler) s = {};
    s_prevDrawInfo = {};
}

// Wave 78/79: deferred full-resolution texture upload queue for spreading mid-stage texture bursts.
constexpr size_t kTexSpreadBudgetBytes = 256u << 10;  // 256 KB of full textures decoded/uploaded per drawn frame
constexpr u32 kTexSpreadMaxMips = 4u;                 // Wave 79: cap glGenerateMipmap (~2.5-3 ms each on Core 0)
constexpr size_t kTexSpreadWarmCacheMin = 32u;        // don't throttle initial boot / empty-cache loads
constexpr u32 kProxyTexDim = 16u;
struct PendingFullTex {
    u16 slot = 0;
    u32 createId = 0;
};
u32 s_texCreateSeq = 0;
TexEntry* s_slotEntry[kMaxTexCacheEntries + 1]{};
std::deque<PendingFullTex> s_pendingFullTex;

std::list<TexEntry>::iterator eraseTexEntry(std::list<TexEntry>::iterator it) {
    const TexEntry& victim = *it;
    if (victim.slot) {
        if (victim.slot <= kMaxTexCacheEntries) s_slotEntry[victim.slot] = nullptr;
        emitDeleteTexCmd(victim.slot);
        s_freeTexSlots.push_back(victim.slot);
    }
    s_texCacheBytes -= victim.bytes;
    texPagesRelease(victim);
    s_texMap.erase(victim.key);
    return s_texLru.erase(it);
}

void evictOneTex() {
    if (s_texLru.empty()) return;
    eraseTexEntry(std::prev(s_texLru.end()));
}

// Wave 66: drop the cached textures that overlap the ranges queued by DCFlushRange / DCStoreRange.
void drainTexDirty() {
    s_texDirtyPending.store(0u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_acquire);
    u32 lo[kTexDirtySlots], hi[kTexDirtySlots];
    u32 n = 0;
    for (u32 i = 0; i < kTexDirtySlots; i++) {
        if (s_texDirty[i].load(std::memory_order_relaxed) == 0u) continue;
        const u64 v = s_texDirty[i].exchange(0u, std::memory_order_acquire);
        if (v == 0u) continue;
        lo[n] = u32(v >> 32);
        hi[n] = u32(v);
        n++;
    }
    if (n == 0u) return;
    s_texDirtyDrains++;
    if ((s_texDirtyDrains & 4095u) == 0u) {
        log("[tex] flush drains %u (%u ranges queued, %u lost), %u textures dropped so far\n", s_texDirtyDrains,
            s_texDirtyQueued.load(std::memory_order_relaxed), s_texDirtyLost.load(std::memory_order_relaxed),
            s_texDirtyDropped);
    }
    u32 dropped = 0;
    u32 firstAddr = 0, firstW = 0, firstH = 0, firstFmt = 0;
    for (auto it = s_texLru.begin(); it != s_texLru.end();) {
        bool hit = false;
        for (u32 k = 0; k < n; k++) {
            if (it->srcLo < hi[k] && lo[k] < it->srcHi) {
                hit = true;
                break;
            }
        }
        if (!hit) {
            ++it;
            continue;
        }
        if (dropped == 0u) {
            firstAddr = it->srcLo;
            firstW = it->key.w;
            firstH = it->key.h;
            firstFmt = it->key.fmt;
        }
        it = eraseTexEntry(it);
        dropped++;
    }
    if (dropped == 0u) return;
    clearFastTexCache();
    g_vitaTexCount.store(u64(s_texLru.size()), std::memory_order_relaxed);
    const u32 before = s_texDirtyDropped;
    s_texDirtyDropped += dropped;
    if (before < 16u || (before >> 8) != (s_texDirtyDropped >> 8)) {
        log("[tex] flush dropped %u cached texture(s) (first %08X %ux%u fmt %u); total %u dropped, %u drains, "
            "%u ranges queued, %u lost\n",
            dropped, firstAddr, firstW, firstH, firstFmt, s_texDirtyDropped, s_texDirtyDrains,
            s_texDirtyQueued.load(std::memory_order_relaxed), s_texDirtyLost.load(std::memory_order_relaxed));
    }
}

void evictTexCacheIfNeeded() {
    const size_t before = s_texLru.size();
    while (!s_texLru.empty() && (s_texLru.size() > kMaxTexCacheEntries || s_texCacheBytes > kMaxTexCacheBytes)) {
        evictOneTex();
    }
    if (s_texLru.size() != before) clearFastTexCache();
    g_vitaTexCount.store(u64(s_texLru.size()), std::memory_order_relaxed);
}

GLint gxWrapToGl(u32 w) {
    switch (w & 3u) {
    case 0u: return GL_CLAMP_TO_EDGE;
    case 1u: return GL_REPEAT;
    case 2u: return GL_MIRRORED_REPEAT;
    default: return GL_CLAMP_TO_EDGE;
    }
}

// Wave 70: mipmaps. Without them, a texture seen far away or at a grazing angle skips texels from
// one screen pixel to the next: shimmering stripes on grass floors, wall friezes that vanish and come
// back with a tiny camera move. GX min_filter (texmode0 bits 5-7): 0 near, 1 near_mip_near,
// 2 near_mip_lin, 4 lin, 5 lin_mip_near, 6 lin_mip_lin. Mode 1 builds a chain for textures the game
// samples with a mip filter; mode 2 also for tiling ones (repeat/mirror wrap, floors and walls).
// HUD, fonts and windows clamp and are drawn near 1:1, so they keep their single level.
std::atomic<u32> s_mipTexGame{0}, s_mipTexTiling{0}, s_mipTexNone{0};

bool wantMipChain(u32 mode0, u32 w, u32 h) {
    if (g_vitaMipmaps <= 0 || w < 16u || h < 16u) return false;
    if ((w & (w - 1u)) != 0u || (h & (h - 1u)) != 0u) return false;  // power of two only
    const u32 gxMin = (mode0 >> 5) & 7u;
    if (gxMin == 1u || gxMin == 2u || gxMin == 5u || gxMin == 6u) return true;
    if (g_vitaMipmaps < 2) return false;
    return (mode0 & 3u) == 1u || (mode0 & 3u) == 2u || ((mode0 >> 2) & 3u) == 1u || ((mode0 >> 2) & 3u) == 2u;
}

GLint gxMinFilterToGl(u32 mode0, bool hasMips) {
    const u32 gxMin = (mode0 >> 5) & 7u;
    const bool lin = (gxMin & 4u) != 0u;
    if (!hasMips) return lin ? GL_LINEAR : GL_NEAREST;
    switch (gxMin) {
    case 1u: return GL_NEAREST_MIPMAP_NEAREST;
    case 2u: return GL_NEAREST_MIPMAP_LINEAR;
    case 5u: return GL_LINEAR_MIPMAP_NEAREST;
    case 0u: return GL_NEAREST_MIPMAP_NEAREST;
    default: return GL_LINEAR_MIPMAP_LINEAR;  // 4 (lin, tiling texture we gave a chain) and 6
    }
}

// Returns the GL slot holding the frame's video copy for this buffer, or 0 (then the old path runs).
u16 movieSnapshotTexture(u32 phys, u32 w, u32 h) {
    const u32 want = s_prepMovieGen;
    int best = -1;
    u32 bestGen = 0;
    for (u32 i = 0; i < kMovieSlots; i++) {
        const u32 g = s_movieSnap[i].gen.load(std::memory_order_acquire);
        if (g == 0u || g > want || g + kMovieSlots * 4u < want) continue;
        if (s_movieSnap[i].phys != phys || s_movieSnap[i].w != w || s_movieSnap[i].h != h) continue;
        if (g > bestGen) {
            bestGen = g;
            best = int(i);
        }
    }
    if (best < 0) {
        s_movieStatMissing++;
        return 0;
    }
    for (u32 k = 0; k < 2u; k++) {
        if (s_movieGlSlot[k] && s_movieGlGen[k] == bestGen && s_movieGlPhys[k] == phys &&
            s_movieGlW[k] == w && s_movieGlH[k] == h) {
            s_movieStatReuse++;
            return s_movieGlSlot[k];
        }
    }
    const MovieSnapSlot& sl = s_movieSnap[best];
    const size_t bytes = size_t(w) * size_t(h) * 2u;
    const u32 dataOffset = u32(s_curPrep->texData.size());
    s_curPrep->texData.resize(dataOffset + bytes);
    std::memcpy(s_curPrep->texData.data() + dataOffset, sl.px, bytes);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (sl.gen.load(std::memory_order_relaxed) != bestGen) {  // Core 1 reused the slot meanwhile
        s_curPrep->texData.resize(dataOffset);
        s_movieStatTorn++;
        return 0;
    }
    const u32 k = s_movieGlNext;
    s_movieGlNext ^= 1u;
    if (!s_movieGlSlot[k]) {
        if (s_freeTexSlots.empty()) {
            evictOneTex();
            clearFastTexCache();
            if (s_freeTexSlots.empty()) {
                s_curPrep->texData.resize(dataOffset);
                return 0;
            }
        }
        s_movieGlSlot[k] = s_freeTexSlots.back();
        s_freeTexSlots.pop_back();
        s_movieGlW[k] = 0;
        s_movieGlH[k] = 0;
    }
    FrameCmd cmd{};
    cmd.type = (s_movieGlW[k] == w && s_movieGlH[k] == h) ? FrameCmd::UpdateTex : FrameCmd::UploadTex;
    cmd.slot = s_movieGlSlot[k];
    cmd.w = u16(w);
    cmd.h = u16(h);
    cmd.glInternalFmt = GL_RGB;
    cmd.glFmt = GL_RGB;
    cmd.glType = GL_UNSIGNED_SHORT_5_6_5;
    cmd.wrapS = GL_CLAMP_TO_EDGE;
    cmd.wrapT = GL_CLAMP_TO_EDGE;
    cmd.minF = GL_LINEAR;
    cmd.magF = GL_LINEAR;
    cmd.dataOffset = dataOffset;
    if (cmd.type == FrameCmd::UpdateTex) emitUpdateTexCmd(cmd);
    else emitUploadTexCmd(cmd);
    s_movieGlW[k] = u16(w);
    s_movieGlH[k] = u16(h);
    s_movieGlGen[k] = bestGen;
    s_movieGlPhys[k] = phys;
    if (++s_movieStatUploads % 600u == 0u) {
        log("[movie] snapshot: 600 video frames uploaded, %u reused, %u torn, %u not found (old path)\n",
            s_movieStatReuse, s_movieStatTorn, s_movieStatMissing);
        s_movieStatReuse = s_movieStatTorn = s_movieStatMissing = 0;
    }
    return s_movieGlSlot[k];
}

u16 getOrCreateTexture(int map, u32& outW, u32& outH) {
    C2Scope c2scope(C2_TEX);
    const u32 rMode0 = (map < 4) ? (0x80u + u32(map)) : (0xA0u + u32(map - 4));
    const u32 rImg0 = (map < 4) ? (0x88u + u32(map)) : (0xA8u + u32(map - 4));
    const u32 rImg3 = (map < 4) ? (0x94u + u32(map)) : (0xB4u + u32(map - 4));
    const u32 rTlut = (map < 4) ? (0x98u + u32(map)) : (0xB8u + u32(map - 4));

    const u32 img0 = s_ren.bp[rImg0];
    const u32 w = (img0 & 0x3FFu) + 1u;
    const u32 h = ((img0 >> 10) & 0x3FFu) + 1u;
    const u32 fmt = (img0 >> 20) & 0xFu;
    const u32 phys = (s_ren.bp[rImg3] & 0x00FFFFFFu) << 5;
    outW = w;
    outH = h;

    if (!s_ren.bpSet[rImg3] || phys == 0 || !s_curPrep) return 0;
    if (s_texDirtyPending.load(std::memory_order_relaxed) != 0u) [[unlikely]] drainTexDirty();  // Wave 66

    const bool isCi = (fmt == 0x8u || fmt == 0x9u || fmt == 0xAu);
    const u32 tlutReg = s_ren.bp[rTlut];
    const u32 slot = isCi ? tlutSlot(tlutReg & 0x3FFu) : 0u;
    const u32 tlutFmt = isCi ? ((tlutReg >> 10) & 3u) : 0u;
    const u32 tlutPhys = (isCi && slot < 20u) ? s_ren.tluts[slot].phys : 0u;
    const u8* tlutData = (isCi && slot < 20u) ? s_ren.tluts[slot].data : nullptr;
    const u32 tlutCount = (isCi && slot < 20u) ? s_ren.tluts[slot].count : 0u;

    const u8* subPtr = (s_ren.texSubPtr[map] && s_ren.texSubPhys[map] == phys) ? s_ren.texSubPtr[map] : nullptr;
    const u32 mode0 = s_ren.bp[rMode0];

    auto applySampler = [&](TexEntry& e) {
        if (e.lastMode0 == mode0) return;
        e.lastMode0 = mode0;
        const GLint wrapS = gxWrapToGl(mode0 & 3u);
        const GLint wrapT = gxWrapToGl((mode0 >> 2) & 3u);
        const GLint magF = ((mode0 >> 4) & 1u) ? GL_LINEAR : GL_NEAREST;
        const GLint minF = gxMinFilterToGl(mode0, e.hasMips);
        if (e.wrapS != wrapS || e.wrapT != wrapT || e.minF != minF || e.magF != magF) {
            e.wrapS = wrapS;
            e.wrapT = wrapT;
            e.minF = minF;
            e.magF = magF;
            flushBatchSampling(e.slot);  // Wave 77: the waiting draws keep the old wrap mode
            // Another texture map that holds this texture must ask for its own mode again.
            for (int k = 0; k < 8; k++) {
                if (s_ren.texMapSlot[k] == e.slot) s_ren.texMapValid[k] = false;
            }
            noteSamplerChange(e.slot, {wrapS, wrapT, minF, magF, true});
        }
    };

    const u32 maskedPhys = phys & 0x01FFFFFFu;
    const u32 needBytes = texBytes(fmt, w, h);
    const u8* src = nullptr;
    size_t availBytes = 0;
    if (subPtr) {
        src = subPtr;
        availBytes = needBytes;
    } else if (maskedPhys < kHostMemSize) {
        src = g_mem + maskedPhys;
        availBytes = std::min<size_t>(needBytes, kHostMemSize - maskedPhys);
    } else {
        return 0;
    }

    u32 fp0 = 0, fpLast = 0, tlutFp0 = 0;
    if (availBytes >= 4u) {
        std::memcpy(&fp0, src, 4);
        std::memcpy(&fpLast, src + availBytes - 4u, 4);
    } else if (availBytes > 0u) {
        fp0 = src[0];
    }
    if (tlutData && tlutCount > 0u) {
        std::memcpy(&tlutFp0, tlutData, (tlutCount >= 2u) ? 4u : 2u);
    }

    // Fast in-place streaming path for dynamic Sofdec FMV video frames (large RGBA8 buffers like 320x240)
    // Avoids hashing, LRU churn, and glGenTextures/glDeleteTextures VRAM reallocation every video frame.
    if (fmt == 0x6u && w >= 256u && h >= 192u && !subPtr) {
        if (s_prepMovieGen != 0u) {
            const u16 ms = movieSnapshotTexture(maskedPhys, w, h);
            if (ms) return ms;
        }
        if (s_videoTexInit && s_videoTexPhys == phys && s_videoTexW == w && s_videoTexH == h &&
            s_videoTexFp0 == fp0 && s_videoTexFpLast == fpLast) {
            return s_videoTexSlot;
        }
        const bool sameSize = s_videoTexInit && (s_videoTexW == w) && (s_videoTexH == h);
        if (!s_videoTexSlot) {
            if (s_freeTexSlots.empty()) {
                evictOneTex();
                clearFastTexCache();
                if (s_freeTexSlots.empty()) return 0;
            }
            s_videoTexSlot = s_freeTexSlots.back();
            s_freeTexSlots.pop_back();
        }
        const size_t pixelCount = size_t(w) * size_t(h);
        if (s_decodeBuf.size() < pixelCount) s_decodeBuf.resize(pixelCount);
        decodeGxTexture(src, availBytes, fmt, w, h, nullptr, 0u, 0u, s_decodeBuf.data());
        const u32 dataOffset = u32(s_curPrep->texData.size());
        const size_t vramBytes = pixelCount * 2u;
        s_curPrep->texData.resize(dataOffset + vramBytes);
        u16* dst16 = reinterpret_cast<u16*>(s_curPrep->texData.data() + dataOffset);
        const u32* src32 = s_decodeBuf.data();
        size_t j = 0;
        for (; j + 8u <= pixelCount; j += 8u) {
            const uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t*>(src32 + j));
            const uint16x8_t r5 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[0], 3)), 11);
            const uint16x8_t g6 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[1], 2)), 5);
            const uint16x8_t b5 = vmovl_u8(vshr_n_u8(px.val[2], 3));
            vst1q_u16(dst16 + j, vorrq_u16(vorrq_u16(r5, g6), b5));
        }
        for (; j < pixelCount; j++) {
            const u32 p = src32[j];
            dst16[j] = u16((((p & 0xFFu) >> 3) << 11) | ((((p >> 8) & 0xFFu) >> 2) << 5) | (((p >> 16) & 0xFFu) >> 3));
        }
        FrameCmd cmd{};
        cmd.type = sameSize ? FrameCmd::UpdateTex : FrameCmd::UploadTex;
        cmd.slot = s_videoTexSlot;
        cmd.w = u16(w);
        cmd.h = u16(h);
        cmd.glInternalFmt = GL_RGB;
        cmd.glFmt = GL_RGB;
        cmd.glType = GL_UNSIGNED_SHORT_5_6_5;
        cmd.wrapS = GL_CLAMP_TO_EDGE;
        cmd.wrapT = GL_CLAMP_TO_EDGE;
        cmd.minF = GL_LINEAR;
        cmd.magF = GL_LINEAR;
        cmd.dataOffset = dataOffset;
        if (sameSize) emitUpdateTexCmd(cmd);
        else emitUploadTexCmd(cmd);
        s_videoTexW = u16(w);
        s_videoTexH = u16(h);
        s_videoTexPhys = phys;
        s_videoTexFp0 = fp0;
        s_videoTexFpLast = fpLast;
        s_videoTexInit = true;
        return s_videoTexSlot;
    }

    const u32 fastIdx = ((phys >> 5) ^ (tlutPhys >> 5) ^ (w << 2) ^ h) & 2047u;
    FastTexSlot& fs = s_fastTex[fastIdx];
    if (fs.gen == s_fastTexGen && fs.entry && fs.addr == phys && fs.tlutAddr == tlutPhys &&
        fs.w == w && fs.h == h && fs.fmt == fmt && fs.tlutFmt == tlutFmt &&
        fs.subPtr == subPtr && fs.fp0 == fp0 && fs.fpLast == fpLast && fs.tlutFp0 == tlutFp0) {
        applySampler(*fs.entry);
        return fs.entry->slot;
    }

    const u64 hash = hashTextureContent(src, availBytes, tlutData, tlutCount * 2u);
    const TexKey key{phys, tlutPhys, u16(w), u16(h), u8(fmt), u8(tlutFmt), hash};

    auto it = s_texMap.find(key);
    if (it != s_texMap.end()) {
        s_texLru.splice(s_texLru.begin(), s_texLru, it->second);
        TexEntry& e = *it->second;
        applySampler(e);
        fs = {s_fastTexGen, phys, tlutPhys, u16(w), u16(h), u8(fmt), u8(tlutFmt), subPtr, fp0, fpLast, tlutFp0, &e};
        return e.slot;
    }

    if (s_freeTexSlots.empty()) {
        evictOneTex();
        clearFastTexCache();
        if (s_freeTexSlots.empty()) return 0;
    }
    const u16 texSlot = s_freeTexSlots.back();
    s_freeTexSlots.pop_back();

    auto sampleGxProxyPixel = [](const u8* s, size_t sLen, u32 f, u32 tw0, u32 px, u32 py) -> u32 {
        u32 tileW = 4u, tileH = 4u, tileBytes = 32u;
        if (f == 0x0u || f == 0xEu) { tileW = 8u; tileH = 8u; }
        else if (f == 0x1u || f == 0x2u) { tileW = 8u; tileH = 4u; }
        else if (f == 0x6u) { tileBytes = 64u; }
        const u32 tilesX = (tw0 + tileW - 1u) / tileW;
        const size_t off = (size_t(py / tileH) * tilesX + (px / tileW)) * tileBytes;
        if (off + tileBytes > sLen) return 0u;
        const u8* p = s + off;
        const u32 lx = px % tileW, ly = py % tileH;
        u32 c = 0xFF000000u;
        switch (f) {
        case 0x0u: {
            const u8 byte = p[ly * 4u + (lx >> 1)];
            const u32 i = u32((lx & 1u) ? (byte & 0xFu) : (byte >> 4)) * 17u;
            c = packRgba(i, i, i, i);
            break;
        }
        case 0x1u: {
            const u32 i = p[ly * 8u + lx];
            c = packRgba(i, i, i, i);
            break;
        }
        case 0x2u: {
            const u8 byte = p[ly * 8u + lx];
            c = packRgba(u32(byte & 0xFu) * 17u, u32(byte & 0xFu) * 17u, u32(byte & 0xFu) * 17u, u32(byte >> 4) * 17u);
            break;
        }
        case 0x3u: {
            const u8* q = p + (ly * 4u + lx) * 2u;
            c = packRgba(q[1], q[1], q[1], q[0]);
            break;
        }
        case 0x4u: c = decodeRgb565(be16(p + (ly * 4u + lx) * 2u)); break;
        case 0x5u: c = decodeRgb5a3(be16(p + (ly * 4u + lx) * 2u)); break;
        case 0x6u: {
            const u32 k = (ly * 4u + lx) * 2u;
            c = packRgba(p[k + 1u], p[32u + k], p[33u + k], p[k]);
            break;
        }
        case 0xEu: {
            const u32 sb = ((ly >> 2) << 1) | (lx >> 2);
            const u8* q = p + sb * 8u;
            const u16 c0 = be16(q), c1 = be16(q + 2u);
            const u32 r0 = expand5((c0 >> 11) & 0x1Fu), g0 = expand6((c0 >> 5) & 0x3Fu), b0 = expand5(c0 & 0x1Fu);
            const u32 r1 = expand5((c1 >> 11) & 0x1Fu), g1 = expand6((c1 >> 5) & 0x3Fu), b1 = expand5(c1 & 0x1Fu);
            const u32 idx = (q[4u + (ly & 3u)] >> (6u - 2u * (lx & 3u))) & 3u;
            if (idx == 0u) c = packRgba(r0, g0, b0, 255u);
            else if (idx == 1u) c = packRgba(r1, g1, b1, 255u);
            else if (c0 > c1) {
                c = (idx == 2u)
                    ? packRgba(((2u * r0 + r1) * 0xAAABu) >> 17, ((2u * g0 + g1) * 0xAAABu) >> 17, ((2u * b0 + b1) * 0xAAABu) >> 17, 255u)
                    : packRgba(((r0 + 2u * r1) * 0xAAABu) >> 17, ((g0 + 2u * g1) * 0xAAABu) >> 17, ((b0 + 2u * b1) * 0xAAABu) >> 17, 255u);
            } else {
                c = (idx == 2u) ? packRgba((r0 + r1) >> 1, (g0 + g1) >> 1, (b0 + b1) >> 1, 255u) : 0u;
            }
            break;
        }
        default: break;
        }
        return (c >> 24) == 0u ? 0u : c;
    };

    const GLint wrapS = gxWrapToGl(mode0 & 3u);
    const GLint wrapT = gxWrapToGl((mode0 >> 2) & 3u);
    const GLint magF = ((mode0 >> 4) & 1u) ? GL_LINEAR : GL_NEAREST;
    const bool wantMips = wantMipChain(mode0, w, h);
    const size_t pixelCount = size_t(w) * size_t(h);

    const bool budgetReached = (s_curPrep->texUploadBytes >= kTexSpreadBudgetBytes) ||
                               (wantMips && s_curPrep->texMips >= kTexSpreadMaxMips);
    const bool canDefer = g_vitaTexBurstSpread && !isCi && !subPtr && w >= 64u && h >= 64u &&
                          s_texLru.size() >= kTexSpreadWarmCacheMin &&
                          (s_curPrep->texNewFull > 0u || s_curPrep->texDeferredFull > 0u) &&
                          budgetReached;
    if (canDefer) {
        const u64 t0 = gxTimeUs();
        const u32 dataOffset = u32(s_curPrep->texData.size());
        constexpr size_t kProxyBytes = size_t(kProxyTexDim) * size_t(kProxyTexDim) * 4u;
        s_curPrep->texData.resize(dataOffset + kProxyBytes);
        u32* dst32 = reinterpret_cast<u32*>(s_curPrep->texData.data() + dataOffset);
        for (u32 py = 0; py < kProxyTexDim; py++) {
            const u32 sy = (py * h) / kProxyTexDim;
            for (u32 px = 0; px < kProxyTexDim; px++) {
                dst32[py * kProxyTexDim + px] = sampleGxProxyPixel(src, availBytes, fmt, w, (px * w) / kProxyTexDim, sy);
            }
        }
        const GLint proxyMinF = gxMinFilterToGl(mode0, false);
        FrameCmd cmd{};
        cmd.type = FrameCmd::UploadTex;
        cmd.slot = texSlot;
        cmd.w = u16(kProxyTexDim);
        cmd.h = u16(kProxyTexDim);
        cmd.glInternalFmt = GL_RGBA;
        cmd.glFmt = GL_RGBA;
        cmd.glType = GL_UNSIGNED_BYTE;
        cmd.wrapS = wrapS;
        cmd.wrapT = wrapT;
        cmd.minF = proxyMinF;
        cmd.magF = magF;
        cmd.dataOffset = dataOffset;
        cmd.genMips = false;
        emitUploadTexCmd(cmd);
        s_curPrep->texNewProxy++;
        s_curPrep->texC2DecodeUs += gxTimeUs() - t0;
        s_texStatSpread.fetch_add(1u, std::memory_order_relaxed);

        const size_t estBase = s_tex16Bit ? pixelCount * 2u : pixelCount * 4u;
        TexEntry entry{};
        entry.key = key;
        entry.slot = texSlot;
        entry.bytes = wantMips ? estBase + estBase / 3u : estBase;
        if (availBytes > 0u) {
            entry.srcLo = maskedPhys;
            entry.srcHi = maskedPhys + u32(availBytes);
        }
        entry.lastMode0 = mode0;
        entry.wrapS = wrapS;
        entry.wrapT = wrapT;
        entry.minF = proxyMinF;
        entry.magF = magF;
        entry.hasMips = false;
        entry.wantMips = wantMips;
        entry.pendingFull = true;
        entry.createId = ++s_texCreateSeq;
        entry.dbgCornerPx = dst32[0];
        entry.dbgCenterPx = dst32[(kProxyTexDim >> 1) * kProxyTexDim + (kProxyTexDim >> 1)];
        entry.dbgGlType = GL_UNSIGNED_BYTE;
        if (texSlot <= kMaxTexCacheEntries) s_dbgSalmonSlot[texSlot] = false;

        s_texLru.push_front(entry);
        s_texMap[key] = s_texLru.begin();
        s_texCacheBytes += entry.bytes;
        texPagesAdd(entry);
        if (texSlot <= kMaxTexCacheEntries) s_slotEntry[texSlot] = &s_texLru.front();
        s_pendingFullTex.push_back({texSlot, entry.createId});

        evictTexCacheIfNeeded();
        if (texSlot <= kMaxTexCacheEntries && s_slotEntry[texSlot]) {
            fs = {s_fastTexGen, phys, tlutPhys, u16(w), u16(h), u8(fmt), u8(tlutFmt), subPtr, fp0, fpLast, tlutFp0, s_slotEntry[texSlot]};
        }
        return texSlot;
    }

    const u64 tDec0 = gxTimeUs();
    if (s_decodeBuf.size() < pixelCount) s_decodeBuf.resize(pixelCount);
    decodeGxTexture(src, availBytes, fmt, w, h, tlutData, tlutCount, tlutFmt, s_decodeBuf.data());
    const u64 tPack0 = gxTimeUs();
    s_curPrep->texC2DecodeUs += tPack0 - tDec0;

    const bool genMips = wantMips;
    const GLint minF = gxMinFilterToGl(mode0, genMips);
    if (genMips) {
        const u32 gxMin = (mode0 >> 5) & 7u;
        ((gxMin == 1u || gxMin == 2u || gxMin == 5u || gxMin == 6u) ? s_mipTexGame : s_mipTexTiling)
            .fetch_add(1u, std::memory_order_relaxed);
    } else {
        s_mipTexNone.fetch_add(1u, std::memory_order_relaxed);
    }

    const u32 dataOffset = u32(s_curPrep->texData.size());
    GLenum glInternalFmt = GL_RGBA, glFmt = GL_RGBA, glType = GL_UNSIGNED_BYTE;
    size_t vramBytes = pixelCount * 4u;
    s_dbgColouredClearTex = false;

    if (s_tex16Bit) {
        // ARM NEON alpha-channel scan (8 pixels/iter)
        const u32* src32 = s_decodeBuf.data();
        u32 alphaAnd = 0xFFu;
        bool onlyBinary = true;
        size_t i = 0;
        uint8x8_t vAnd = vdup_n_u8(0xFFu);
        const uint8x8_t vZero = vdup_n_u8(0u);
        const uint8x8_t v255 = vdup_n_u8(0xFFu);
        for (; i + 8u <= pixelCount; i += 8u) {
            const uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t*>(src32 + i));
            const uint8x8_t a = px.val[3];
            vAnd = vand_u8(vAnd, a);
            const uint8x8_t nonBin = vand_u8(vcgt_u8(a, vZero), vclt_u8(a, v255));
            const uint64_t nonBinBits = vget_lane_u64(vreinterpret_u64_u8(nonBin), 0);
            if (nonBinBits != 0u) {
                onlyBinary = false;
                break;
            }
        }
        if (onlyBinary) {
            uint8_t laneAnd[8];
            vst1_u8(laneAnd, vAnd);
            for (int k = 0; k < 8; k++) alphaAnd &= laneAnd[k];
            for (; i < pixelCount; i++) {
                const u32 a = src32[i] >> 24;
                alphaAnd &= a;
                if (a != 0u && a != 255u) {
                    onlyBinary = false;
                    break;
                }
            }
        }
        vramBytes = pixelCount * 2u;
        u32 colouredClear16 = 0;  // a=0 texels with a colour were cleared (16-bit paths)
        s_curPrep->texData.resize(dataOffset + vramBytes);
        u16* dst16 = reinterpret_cast<u16*>(s_curPrep->texData.data() + dataOffset);
        if (onlyBinary && alphaAnd == 255u) {
            glInternalFmt = GL_RGB;
            glFmt = GL_RGB;
            glType = GL_UNSIGNED_SHORT_5_6_5;
            size_t j = 0;
            for (; j + 8u <= pixelCount; j += 8u) {
                const uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t*>(src32 + j));
                const uint16x8_t r5 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[0], 3)), 11);
                const uint16x8_t g6 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[1], 2)), 5);
                const uint16x8_t b5 = vmovl_u8(vshr_n_u8(px.val[2], 3));
                vst1q_u16(dst16 + j, vorrq_u16(vorrq_u16(r5, g6), b5));
            }
            for (; j < pixelCount; j++) {
                const u32 p = src32[j];
                dst16[j] = u16((((p & 0xFFu) >> 3) << 11) | ((((p >> 8) & 0xFFu) >> 2) << 5) | (((p >> 16) & 0xFFu) >> 3));
            }
        } else if (onlyBinary) {
            glInternalFmt = GL_RGBA;
            glFmt = GL_RGBA;
            glType = GL_UNSIGNED_SHORT_5_5_5_1;
            size_t j = 0;
            for (; j + 8u <= pixelCount; j += 8u) {
                const uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t*>(src32 + j));
                const uint16x8_t r5 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[0], 3)), 11);
                const uint16x8_t g5 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[1], 3)), 6);
                const uint16x8_t b5 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[2], 3)), 1);
                const uint16x8_t a1 = vmovl_u8(vshr_n_u8(px.val[3], 7));
                // Wave 11: a=0 texels lose their colour here too (salmon fix, see the RGBA8 path).
                const uint16x8_t keep = vtstq_u16(a1, a1);
                const uint16x8_t rgb = vorrq_u16(vorrq_u16(r5, g5), b5);
                colouredClear16 |= vmaxvq_u16_compat(vbicq_u16(rgb, keep));
                vst1q_u16(dst16 + j, vandq_u16(vorrq_u16(rgb, a1), keep));
            }
            for (; j < pixelCount; j++) {
                const u32 p = src32[j];
                if ((p >> 24) == 0u) {
                    colouredClear16 |= (p & 0x00FFFFFFu);
                    dst16[j] = 0u;
                    continue;
                }
                dst16[j] = u16((((p & 0xFFu) >> 3) << 11) | ((((p >> 8) & 0xFFu) >> 3) << 6) |
                               ((((p >> 16) & 0xFFu) >> 3) << 1) | ((p >> 24) >> 7));
            }
            if (colouredClear16 != 0u) s_dbgColouredClearTex = true;
        } else if (pixelCount <= 4096u) {
            // Keep small smooth-alpha textures (<= 64x64, e.g. particles/sprites/UI icons) in full
            // 32-bit RGBA8888 to preserve gradient alpha precision and avoid any 16-bit 4444 quirks.
            vramBytes = pixelCount * 4u;
            glInternalFmt = GL_RGBA;
            glFmt = GL_RGBA;
            glType = GL_UNSIGNED_BYTE;
            s_curPrep->texData.resize(dataOffset + vramBytes);
            // Salmon-square fix (Wave 8): fully transparent texels keep whatever colour the artist
            // left there (efftex_common dust: RGB 170,119,102 at a=0). Any path that does not weight
            // the colour by alpha (additive ONE/ONE, a lost alpha, bilinear fringes at the edge of the
            // visible part) shows that colour as a square. Clear it: a=0 texels become (0,0,0,0),
            // which adds nothing and filters to a dark rather than salmon fringe.
            u32* dst32 = reinterpret_cast<u32*>(s_curPrep->texData.data() + dataOffset);
            u32 colouredClear = 0;
            size_t j = 0;
            const uint32x4_t vAMask = vdupq_n_u32(0xFF000000u);
            const uint32x4_t vZero4 = vdupq_n_u32(0u);
            for (; j + 4u <= pixelCount; j += 4u) {
                const uint32x4_t px = vld1q_u32(src32 + j);
                const uint32x4_t opaqueish = vtstq_u32(px, vAMask);  // all-ones where a != 0
                const uint32x4_t cleared = vandq_u32(px, opaqueish);
                const uint32x4_t lost = vandq_u32(vceqq_u32(opaqueish, vZero4), vtstq_u32(px, vdupq_n_u32(0x00FFFFFFu)));
                colouredClear |= vgetq_lane_u32(lost, 0) | vgetq_lane_u32(lost, 1) | vgetq_lane_u32(lost, 2) | vgetq_lane_u32(lost, 3);
                vst1q_u32(dst32 + j, cleared);
            }
            for (; j < pixelCount; j++) {
                const u32 p = src32[j];
                if ((p >> 24) == 0u) {
                    colouredClear |= (p & 0x00FFFFFFu);
                    dst32[j] = 0u;
                } else {
                    dst32[j] = p;
                }
            }
            if (colouredClear != 0u) s_dbgColouredClearTex = true;
        } else {
            glInternalFmt = GL_RGBA;
            glFmt = GL_RGBA;
            glType = GL_UNSIGNED_SHORT_4_4_4_4;
            size_t j = 0;
            for (; j + 8u <= pixelCount; j += 8u) {
                const uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t*>(src32 + j));
                const uint16x8_t r4 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[0], 4)), 12);
                const uint16x8_t g4 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[1], 4)), 8);
                const uint16x8_t b4 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[2], 4)), 4);
                const uint16x8_t a4 = vmovl_u8(vshr_n_u8(px.val[3], 4));
                // Wave 11: texels whose alpha rounds to 0 lose their colour (salmon fix).
                const uint16x8_t keep = vtstq_u16(a4, a4);
                const uint16x8_t rgb = vorrq_u16(vorrq_u16(r4, g4), b4);
                colouredClear16 |= vmaxvq_u16_compat(vbicq_u16(rgb, keep));
                vst1q_u16(dst16 + j, vandq_u16(vorrq_u16(rgb, a4), keep));
            }
            for (; j < pixelCount; j++) {
                const u32 p = src32[j];
                if ((p >> 28) == 0u) {
                    colouredClear16 |= (p & 0x00F0F0F0u);
                    dst16[j] = 0u;
                    continue;
                }
                dst16[j] = u16((((p & 0xFFu) >> 4) << 12) | ((((p >> 8) & 0xFFu) >> 4) << 8) |
                               ((((p >> 16) & 0xFFu) >> 4) << 4) | ((p >> 24) >> 4));
            }
            if (colouredClear16 != 0u) s_dbgColouredClearTex = true;
        }
    } else {
        s_curPrep->texData.resize(dataOffset + vramBytes);
        std::memcpy(s_curPrep->texData.data() + dataOffset, s_decodeBuf.data(), vramBytes);
    }

    FrameCmd cmd{};
    cmd.type = FrameCmd::UploadTex;
    cmd.slot = texSlot;
    cmd.w = u16(w);
    cmd.h = u16(h);
    cmd.glInternalFmt = glInternalFmt;
    cmd.glFmt = glFmt;
    cmd.glType = glType;
    cmd.wrapS = wrapS;
    cmd.wrapT = wrapT;
    cmd.minF = minF;
    cmd.magF = magF;
    cmd.dataOffset = dataOffset;
    cmd.genMips = genMips;
    emitUploadTexCmd(cmd);
    s_curPrep->texNewFull++;
    if (genMips) s_curPrep->texMips++;
    s_curPrep->texUploadBytes += u32(vramBytes);
    s_curPrep->texC2PackUs += gxTimeUs() - tPack0;
    s_texStatFull.fetch_add(1u, std::memory_order_relaxed);

    TexEntry entry{};
    entry.key = key;
    entry.slot = texSlot;
    entry.bytes = genMips ? vramBytes + vramBytes / 3u : vramBytes;  // Wave 70: mip chain ~ +1/3
    if (!subPtr && availBytes > 0u) {
        entry.srcLo = maskedPhys;
        entry.srcHi = maskedPhys + u32(availBytes);
    }
    entry.lastMode0 = mode0;
    entry.wrapS = wrapS;
    entry.wrapT = wrapT;
    entry.minF = minF;
    entry.magF = magF;
    entry.hasMips = genMips;
    entry.wantMips = genMips;
    entry.pendingFull = false;
    entry.createId = ++s_texCreateSeq;
    entry.dbgCornerPx = pixelCount > 0 ? s_decodeBuf[0] : 0u;
    if (texSlot <= kMaxTexCacheEntries) {
        // Wave 8: any small smooth-alpha texture whose a=0 texels carried a colour (now cleared), not
        // only the one dust frame with an exact salmon corner.
        s_dbgSalmonSlot[texSlot] = s_dbgColouredClearTex ||
                                   (fmt == 5u && pixelCount > 0 && s_decodeBuf[0] == 0x006677AAu);
    }
    entry.dbgCenterPx = pixelCount > 0 ? s_decodeBuf[(h >> 1) * w + (w >> 1)] : 0u;
    entry.dbgGlType = glType;

    s_texLru.push_front(entry);
    s_texMap[key] = s_texLru.begin();
    s_texCacheBytes += entry.bytes;
    texPagesAdd(entry);
    if (texSlot <= kMaxTexCacheEntries) s_slotEntry[texSlot] = &s_texLru.front();

    evictTexCacheIfNeeded();

    if (texSlot <= kMaxTexCacheEntries && s_slotEntry[texSlot]) {
        fs = {s_fastTexGen, phys, tlutPhys, u16(w), u16(h), u8(fmt), u8(tlutFmt), subPtr, fp0, fpLast, tlutFp0, s_slotEntry[texSlot]};
    }
    return texSlot;
}

// Wave 78: at the start of each Core 2 frame, decode and upload up to kTexSpreadBudgetBytes of
// textures that were proxied during an earlier burst frame.
void drainPendingFullTextures() {
    if (!s_curPrep) return;
    if (s_texDirtyPending.load(std::memory_order_relaxed) != 0u) drainTexDirty();
    while (!s_pendingFullTex.empty()) {
        if (g_vitaTexBurstSpread && s_curPrep->texDeferredFull > 0u &&
            (s_curPrep->texUploadBytes >= kTexSpreadBudgetBytes || s_curPrep->texMips >= kTexSpreadMaxMips)) {
            break;
        }
        const PendingFullTex item = s_pendingFullTex.front();
        s_pendingFullTex.pop_front();
        TexEntry* e = (item.slot <= kMaxTexCacheEntries) ? s_slotEntry[item.slot] : nullptr;
        if (!e || !e->pendingFull || e->createId != item.createId) continue;
        if (e->srcHi <= e->srcLo || e->srcHi > kHostMemSize) {
            e->pendingFull = false;
            continue;
        }
        C2Scope c2scope(C2_TEX);
        const u32 w = e->key.w, h = e->key.h, fmt = e->key.fmt;
        const size_t pixelCount = size_t(w) * size_t(h);
        const u64 tDec0 = gxTimeUs();
        if (s_decodeBuf.size() < pixelCount) s_decodeBuf.resize(pixelCount);
        decodeGxTexture(g_mem + e->srcLo, e->srcHi - e->srcLo, fmt, w, h, nullptr, 0u, 0u, s_decodeBuf.data());
        const u64 tPack0 = gxTimeUs();
        s_curPrep->texC2DecodeUs += tPack0 - tDec0;

        const bool genMips = e->wantMips;
        if (genMips) {
            const u32 gxMin = (e->lastMode0 >> 5) & 7u;
            ((gxMin == 1u || gxMin == 2u || gxMin == 5u || gxMin == 6u) ? s_mipTexGame : s_mipTexTiling)
                .fetch_add(1u, std::memory_order_relaxed);
        } else {
            s_mipTexNone.fetch_add(1u, std::memory_order_relaxed);
        }
        e->hasMips = genMips;
        e->wrapS = gxWrapToGl(e->lastMode0 & 3u);
        e->wrapT = gxWrapToGl((e->lastMode0 >> 2) & 3u);
        e->magF = ((e->lastMode0 >> 4) & 1u) ? GL_LINEAR : GL_NEAREST;
        e->minF = gxMinFilterToGl(e->lastMode0, genMips);

        const u32 dataOffset = u32(s_curPrep->texData.size());
        GLenum glInternalFmt = GL_RGBA, glFmt = GL_RGBA, glType = GL_UNSIGNED_BYTE;
        size_t vramBytes = pixelCount * 4u;
        bool colouredClearAny = false;
        if (s_tex16Bit) {
            const u32* src32 = s_decodeBuf.data();
            u32 alphaAnd = 0xFFu;
            bool onlyBinary = true;
            size_t i = 0;
            uint8x8_t vAnd = vdup_n_u8(0xFFu);
            const uint8x8_t vZero = vdup_n_u8(0u), v255 = vdup_n_u8(0xFFu);
            for (; i + 8u <= pixelCount; i += 8u) {
                const uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t*>(src32 + i));
                const uint8x8_t a = px.val[3];
                vAnd = vand_u8(vAnd, a);
                const uint8x8_t nonBin = vand_u8(vcgt_u8(a, vZero), vclt_u8(a, v255));
                if (vget_lane_u64(vreinterpret_u64_u8(nonBin), 0) != 0u) { onlyBinary = false; break; }
            }
            if (onlyBinary) {
                uint8_t laneAnd[8];
                vst1_u8(laneAnd, vAnd);
                for (int k = 0; k < 8; k++) alphaAnd &= laneAnd[k];
                for (; i < pixelCount; i++) {
                    const u32 a = src32[i] >> 24;
                    alphaAnd &= a;
                    if (a != 0u && a != 255u) { onlyBinary = false; break; }
                }
            }
            vramBytes = pixelCount * 2u;
            u32 colouredClear16 = 0;
            s_curPrep->texData.resize(dataOffset + vramBytes);
            u16* dst16 = reinterpret_cast<u16*>(s_curPrep->texData.data() + dataOffset);
            if (onlyBinary && alphaAnd == 255u) {
                glInternalFmt = GL_RGB; glFmt = GL_RGB; glType = GL_UNSIGNED_SHORT_5_6_5;
                size_t j = 0;
                for (; j + 8u <= pixelCount; j += 8u) {
                    const uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t*>(src32 + j));
                    const uint16x8_t r5 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[0], 3)), 11);
                    const uint16x8_t g6 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[1], 2)), 5);
                    const uint16x8_t b5 = vmovl_u8(vshr_n_u8(px.val[2], 3));
                    vst1q_u16(dst16 + j, vorrq_u16(vorrq_u16(r5, g6), b5));
                }
                for (; j < pixelCount; j++) {
                    const u32 p = src32[j];
                    dst16[j] = u16((((p & 0xFFu) >> 3) << 11) | ((((p >> 8) & 0xFFu) >> 2) << 5) | (((p >> 16) & 0xFFu) >> 3));
                }
            } else if (onlyBinary) {
                glInternalFmt = GL_RGBA; glFmt = GL_RGBA; glType = GL_UNSIGNED_SHORT_5_5_5_1;
                size_t j = 0;
                for (; j + 8u <= pixelCount; j += 8u) {
                    const uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t*>(src32 + j));
                    const uint16x8_t r5 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[0], 3)), 11);
                    const uint16x8_t g5 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[1], 3)), 6);
                    const uint16x8_t b5 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[2], 3)), 1);
                    const uint16x8_t a1 = vmovl_u8(vshr_n_u8(px.val[3], 7));
                    const uint16x8_t keep = vtstq_u16(a1, a1);
                    const uint16x8_t rgb = vorrq_u16(vorrq_u16(r5, g5), b5);
                    colouredClear16 |= vmaxvq_u16_compat(vbicq_u16(rgb, keep));
                    vst1q_u16(dst16 + j, vandq_u16(vorrq_u16(rgb, a1), keep));
                }
                for (; j < pixelCount; j++) {
                    const u32 p = src32[j];
                    if ((p >> 24) == 0u) { colouredClear16 |= (p & 0x00FFFFFFu); dst16[j] = 0u; continue; }
                    dst16[j] = u16((((p & 0xFFu) >> 3) << 11) | ((((p >> 8) & 0xFFu) >> 3) << 6) |
                                   ((((p >> 16) & 0xFFu) >> 3) << 1) | ((p >> 24) >> 7));
                }
                if (colouredClear16 != 0u) colouredClearAny = true;
            } else if (pixelCount <= 4096u) {
                vramBytes = pixelCount * 4u;
                glInternalFmt = GL_RGBA; glFmt = GL_RGBA; glType = GL_UNSIGNED_BYTE;
                s_curPrep->texData.resize(dataOffset + vramBytes);
                u32* dst32 = reinterpret_cast<u32*>(s_curPrep->texData.data() + dataOffset);
                u32 colouredClear = 0;
                for (size_t j = 0; j < pixelCount; j++) {
                    const u32 p = src32[j];
                    if ((p >> 24) == 0u) { colouredClear |= (p & 0x00FFFFFFu); dst32[j] = 0u; }
                    else dst32[j] = p;
                }
                if (colouredClear != 0u) colouredClearAny = true;
            } else {
                glInternalFmt = GL_RGBA; glFmt = GL_RGBA; glType = GL_UNSIGNED_SHORT_4_4_4_4;
                size_t j = 0;
                for (; j + 8u <= pixelCount; j += 8u) {
                    const uint8x8x4_t px = vld4_u8(reinterpret_cast<const uint8_t*>(src32 + j));
                    const uint16x8_t r4 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[0], 4)), 12);
                    const uint16x8_t g4 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[1], 4)), 8);
                    const uint16x8_t b4 = vshlq_n_u16(vmovl_u8(vshr_n_u8(px.val[2], 4)), 4);
                    const uint16x8_t a4 = vmovl_u8(vshr_n_u8(px.val[3], 4));
                    const uint16x8_t keep = vtstq_u16(a4, a4);
                    const uint16x8_t rgb = vorrq_u16(vorrq_u16(r4, g4), b4);
                    colouredClear16 |= vmaxvq_u16_compat(vbicq_u16(rgb, keep));
                    vst1q_u16(dst16 + j, vandq_u16(vorrq_u16(rgb, a4), keep));
                }
                for (; j < pixelCount; j++) {
                    const u32 p = src32[j];
                    if ((p >> 28) == 0u) { colouredClear16 |= (p & 0x00F0F0F0u); dst16[j] = 0u; continue; }
                    dst16[j] = u16((((p & 0xFFu) >> 4) << 12) | ((((p >> 8) & 0xFFu) >> 4) << 8) |
                                   ((((p >> 16) & 0xFFu) >> 4) << 4) | ((p >> 24) >> 4));
                }
                if (colouredClear16 != 0u) colouredClearAny = true;
            }
        } else {
            s_curPrep->texData.resize(dataOffset + vramBytes);
            std::memcpy(s_curPrep->texData.data() + dataOffset, s_decodeBuf.data(), vramBytes);
        }

        FrameCmd cmd{};
        cmd.type = FrameCmd::UploadTex;
        cmd.slot = e->slot;
        cmd.w = u16(w);
        cmd.h = u16(h);
        cmd.glInternalFmt = glInternalFmt;
        cmd.glFmt = glFmt;
        cmd.glType = glType;
        cmd.wrapS = e->wrapS;
        cmd.wrapT = e->wrapT;
        cmd.minF = e->minF;
        cmd.magF = e->magF;
        cmd.dataOffset = dataOffset;
        cmd.genMips = genMips;
        emitUploadTexCmd(cmd);

        const size_t newBytes = genMips ? vramBytes + vramBytes / 3u : vramBytes;
        s_texCacheBytes = s_texCacheBytes - e->bytes + newBytes;
        e->bytes = newBytes;
        e->pendingFull = false;
        e->dbgCornerPx = pixelCount > 0 ? s_decodeBuf[0] : 0u;
        e->dbgCenterPx = pixelCount > 0 ? s_decodeBuf[(h >> 1) * w + (w >> 1)] : 0u;
        e->dbgGlType = glType;
        if (e->slot <= kMaxTexCacheEntries) {
            s_dbgSalmonSlot[e->slot] = colouredClearAny || (fmt == 5u && pixelCount > 0 && s_decodeBuf[0] == 0x006677AAu);
        }
        for (int k = 0; k < 8; k++) {
            if (s_ren.texMapSlot[k] == e->slot) s_ren.texMapValid[k] = false;
        }
        s_curPrep->texDeferredFull++;
        if (genMips) s_curPrep->texMips++;
        s_curPrep->texUploadBytes += u32(vramBytes);
        s_curPrep->texC2PackUs += gxTimeUs() - tPack0;
        s_texStatFull.fetch_add(1u, std::memory_order_relaxed);
    }
}

// ============================================================================
//  SGX543 Custom CG Shaders (Hardware Transform, Lighting, UV, TEV, Alpha Test)
// ============================================================================

static const char* kCgVertFlatSrc = R"(
void main(
    float3 aPos,
    float2 aUv,
    float4 aCol,
    uniform float4x4 uMvp,
    uniform float2 uUvScale,
    uniform float4 uColScale,
    uniform float4 uColBias,
    float2 out vUv : TEXCOORD0,
    float4 out vCol : COLOR0,
    float4 out vPos : POSITION)
{
    vPos = mul(float4(aPos, 1.0f), uMvp);
    vUv = aUv * uUvScale;
    vCol = saturate(aCol * uColScale + uColBias);
}
)";

static const char* kCgVertLitSrc = R"(
void main(
    float3 aPos,
    float2 aUv,
    float4 aNrm,
    uniform float4x4 uMvp,
    uniform float2 uUvScale,
    uniform float4 uAmbDiff,
    uniform float4 uLightDir0,
    uniform float4 uLightCol0,
    uniform float4 uLightDir1,
    uniform float4 uLightCol1,
    uniform float4 uMatCol,
    uniform float4 uTevMul,
    uniform float4 uTevAdd,
    float2 out vUv : TEXCOORD0,
    float4 out vCol : COLOR0,
    float4 out vPos : POSITION)
{
    vPos = mul(float4(aPos, 1.0f), uMvp);
    vUv = aUv * uUvScale;
    float3 n = aNrm.xyz;
    float n2 = dot(n, n);
    n = (n2 > 1e-6f) ? (n * rsqrt(n2)) : float3(0.0f, 0.0f, 1.0f);
    float d0 = (uAmbDiff.w > 1.5f) ? max(0.0f, dot(n, uLightDir0.xyz)) : ((uAmbDiff.w > 0.5f) ? dot(n, uLightDir0.xyz) : 1.0f);
    float d1 = (uAmbDiff.w > 1.5f) ? max(0.0f, dot(n, uLightDir1.xyz)) : ((uAmbDiff.w > 0.5f) ? dot(n, uLightDir1.xyz) : 1.0f);
    float3 acc = saturate(uAmbDiff.xyz + uLightCol0.xyz * d0 + uLightCol1.xyz * d1) * uMatCol.rgb;
    vCol = saturate(float4(acc * uTevMul.rgb + uTevAdd.rgb, uMatCol.a));
}
)";

static const char* kCgFragOpaqueSrc = R"(
float4 main(
    float2 vUv : TEXCOORD0,
    float4 vCol : COLOR0,
    uniform sampler2D uTex,
    uniform float uTexMode) : COLOR
{
    if (uTexMode < 0.5f) return vCol;
    float4 t = tex2D(uTex, vUv);
    if (uTexMode < 1.5f) return t * vCol;
    if (uTexMode < 2.5f) return t;
    if (uTexMode < 3.5f) return float4(lerp(vCol.rgb, t.rgb, t.a), vCol.a);
    if (uTexMode < 4.5f) return float4(vCol.rgb, t.a * vCol.a);
    if (uTexMode < 5.5f) return float4(t.rgb * vCol.rgb, vCol.a);
    return float4(vCol.rgb * t.a, t.a * vCol.a);
}
)";

static const char* kCgFragAlphaSrc = R"(
float4 main(
    float2 vUv : TEXCOORD0,
    float4 vCol : COLOR0,
    uniform sampler2D uTex,
    uniform float uTexMode,
    uniform float2 uAlphaTest) : COLOR
{
    float4 c = vCol;
    if (uTexMode > 0.5f) {
        float4 t = tex2D(uTex, vUv);
        if (uTexMode < 1.5f) {
            c = t * vCol;
        } else if (uTexMode < 2.5f) {
            c = t;
        } else if (uTexMode < 3.5f) {
            c = float4(lerp(vCol.rgb, t.rgb, t.a), vCol.a);
        } else if (uTexMode < 4.5f) {
            c = float4(vCol.rgb, t.a * vCol.a);
        } else if (uTexMode < 5.5f) {
            c = float4(t.rgb * vCol.rgb, vCol.a);
        } else {
            c = float4(vCol.rgb * t.a, t.a * vCol.a);
        }
    }
    float fn = uAlphaTest.x;
    float d = c.a - uAlphaTest.y;
    float keep = 1.0f;
    if (fn < 0.5f) keep = -1.0f;
    else if (fn < 1.5f) keep = (d < 0.0f) ? 1.0f : -1.0f;
    else if (fn < 2.5f) keep = (d > -0.004f && d < 0.004f) ? 1.0f : -1.0f;
    else if (fn < 3.5f) keep = (d <= 0.0f) ? 1.0f : -1.0f;
    else if (fn < 4.5f) keep = (d > 0.0f) ? 1.0f : -1.0f;
    else if (fn < 5.5f) keep = (d <= -0.004f || d >= 0.004f) ? 1.0f : -1.0f;
    else if (fn < 6.5f) keep = (d >= 0.0f) ? 1.0f : -1.0f;
    if (keep < 0.0f) {
        discard;
    }
    return c;
}
)";

static const char* kCgFragAlphaClipSrc = R"(
float4 main(
    float2 vUv : TEXCOORD0,
    float4 vCol : COLOR0,
    uniform sampler2D uTex,
    uniform float uTexMode,
    uniform float2 uAlphaTest) : COLOR
{
    float4 c = vCol;
    if (uTexMode > 0.5f) {
        float4 t = tex2D(uTex, vUv);
        if (uTexMode < 1.5f) c = t * vCol;
        else if (uTexMode < 2.5f) c = t;
        else if (uTexMode < 3.5f) c = float4(lerp(vCol.rgb, t.rgb, t.a), vCol.a);
        else if (uTexMode < 4.5f) c = float4(vCol.rgb, t.a * vCol.a);
        else if (uTexMode < 5.5f) c = float4(t.rgb * vCol.rgb, vCol.a);
        else c = float4(vCol.rgb * t.a, t.a * vCol.a);
    }
    float fn = uAlphaTest.x;
    float d = c.a - uAlphaTest.y;
    float keep = 1.0f;
    if (fn < 0.5f) keep = -1.0f;
    else if (fn < 1.5f) keep = (d < 0.0f) ? 1.0f : -1.0f;
    else if (fn < 2.5f) keep = (d > -0.004f && d < 0.004f) ? 1.0f : -1.0f;
    else if (fn < 3.5f) keep = (d <= 0.0f) ? 1.0f : -1.0f;
    else if (fn < 4.5f) keep = (d > 0.0f) ? 1.0f : -1.0f;
    else if (fn < 5.5f) keep = (d <= -0.004f || d >= 0.004f) ? 1.0f : -1.0f;
    else if (fn < 6.5f) keep = (d >= 0.0f) ? 1.0f : -1.0f;
    clip(keep);
    return c;
}
)";

GLuint compileCgShader(GLenum type, const char* src, const char* label) {
    GLuint sh = glCreateShader(type);
    if (!sh) return 0;
    glShaderSource(sh, 1, &src, nullptr);
    glCompileShader(sh);
    GLint ok = GL_FALSE;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char info[512]{};
        GLsizei len = 0;
        glGetShaderInfoLog(sh, sizeof(info) - 1, &len, info);
        log("[vita-gx] CG shader %s compile failed: %s\n", label, info);
        glDeleteShader(sh);
        return 0;
    }
    return sh;
}

bool buildCgProgram(CgProg& out, GLuint vs, GLuint fs, bool lit, const char* label) {
    GLuint p = glCreateProgram();
    if (!p) return false;
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glBindAttribLocation(p, 0, "aPos");
    glBindAttribLocation(p, 1, "aUv");
    glBindAttribLocation(p, 2, lit ? "aNrm" : "aCol");
    glLinkProgram(p);
    GLint ok = GL_FALSE;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char info[512]{};
        GLsizei len = 0;
        glGetProgramInfoLog(p, sizeof(info) - 1, &len, info);
        log("[vita-gx] CG program %s link failed: %s\n", label, info);
        glDeleteProgram(p);
        return false;
    }
    out.prog = p;
    out.uMvp = glGetUniformLocation(p, "uMvp");
    out.uUvScale = glGetUniformLocation(p, "uUvScale");
    if (!lit) {
        out.uColScale = glGetUniformLocation(p, "uColScale");
        out.uColBias = glGetUniformLocation(p, "uColBias");
    }
    out.uTex = glGetUniformLocation(p, "uTex");
    out.uTexMode = glGetUniformLocation(p, "uTexMode");
    out.uAlphaTest = glGetUniformLocation(p, "uAlphaTest");
    if (lit) {
        out.uAmbDiff = glGetUniformLocation(p, "uAmbDiff");
        out.uLightDir0 = glGetUniformLocation(p, "uLightDir0");
        out.uLightCol0 = glGetUniformLocation(p, "uLightCol0");
        out.uLightDir1 = glGetUniformLocation(p, "uLightDir1");
        out.uLightCol1 = glGetUniformLocation(p, "uLightCol1");
        out.uMatCol = glGetUniformLocation(p, "uMatCol");
        out.uTevMul = glGetUniformLocation(p, "uTevMul");
        out.uTevAdd = glGetUniformLocation(p, "uTevAdd");
    }
    glUseProgram(p);
    if (out.uTex >= 0) glUniform1i(out.uTex, 0);
    glUseProgram(0);
    return true;
}

bool initCgShaders() {
    s_cgReady = false;
    if (!s_useCgShaders) return false;

    const GLuint vsFlat = compileCgShader(GL_CG_VERTEX_SHADER_EXT, kCgVertFlatSrc, "vsFlat");
    const GLuint vsLit = compileCgShader(GL_CG_VERTEX_SHADER_EXT, kCgVertLitSrc, "vsLit");
    const GLuint fsOpaque = compileCgShader(GL_CG_FRAGMENT_SHADER_EXT, kCgFragOpaqueSrc, "fsOpaque");
    GLuint fsAlpha = compileCgShader(GL_CG_FRAGMENT_SHADER_EXT, kCgFragAlphaSrc, "fsAlpha");
    if (!fsAlpha) {
        fsAlpha = compileCgShader(GL_CG_FRAGMENT_SHADER_EXT, kCgFragAlphaClipSrc, "fsAlphaClip");
    }
    if (!vsFlat || !vsLit || !fsOpaque || !fsAlpha) {
        if (vsFlat) glDeleteShader(vsFlat);
        if (vsLit) glDeleteShader(vsLit);
        if (fsOpaque) glDeleteShader(fsOpaque);
        if (fsAlpha) glDeleteShader(fsAlpha);
        return false;
    }

    const bool ok =
        buildCgProgram(s_cgProgs[0], vsFlat, fsOpaque, false, "flatOpaque") &&
        buildCgProgram(s_cgProgs[1], vsFlat, fsAlpha, false, "flatAlpha") &&
        buildCgProgram(s_cgProgs[2], vsLit, fsOpaque, true, "litOpaque") &&
        buildCgProgram(s_cgProgs[3], vsLit, fsAlpha, true, "litAlpha");

    if (ok && g_vitaFastPixels) {  // Wave 97: on failure the general programs stay in use
        const char* const src[2] = {kCgFragTexColSrc, kCgFragTexColGreaterSrc};
        const char* const label[2] = {"flatTexCol", "flatTexColGreater"};
        for (int i = 0; i < 2; i++) {
            const GLuint fs = compileCgShader(GL_CG_FRAGMENT_SHADER_EXT, src[i], label[i]);
            if (!fs) continue;
            if (!buildCgProgram(s_cgProgs[kCgFastBase + i], vsFlat, fs, false, label[i])) s_cgProgs[kCgFastBase + i] = {};
            glDeleteShader(fs);
        }
    }
    log("[vita-gx] fast_pixels=%d (short pixel shaders built: %d)\n", int(g_vitaFastPixels),
        int(s_cgProgs[kCgFastBase].prog != 0) + int(s_cgProgs[kCgFastBase + 1].prog != 0));

    glDeleteShader(vsFlat);
    glDeleteShader(vsLit);
    glDeleteShader(fsOpaque);
    glDeleteShader(fsAlpha);

    if (!ok) {
        for (auto& cp : s_cgProgs) {
            if (cp.prog) glDeleteProgram(cp.prog);
            cp = {};
        }
        return false;
    }

    glGenBuffers(GLsizei(kRingCount), s_ringVbo);
    glGenBuffers(GLsizei(kRingCount), s_ringIbo);
    // Pre-allocate persistent ring VBO/IBO storage once so vitaGL never frees/reallocates
    // GPU CDRAM buffers on every frame (subsequent frames use glBufferSubData).
    constexpr size_t kInitVboBytes = 40960u * sizeof(BatchVertex);  // ~960 KiB x 6
    constexpr size_t kInitIboBytes = 98304u * sizeof(u16);          // ~192 KiB x 6
    for (u32 i = 0; i < kRingCount; i++) {
        glBindBuffer(GL_ARRAY_BUFFER, s_ringVbo[i]);
        glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(kInitVboBytes), nullptr, GL_DYNAMIC_DRAW);
        s_ringVboCap[i] = kInitVboBytes;
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ringIbo[i]);
        glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(kInitIboBytes), nullptr, GL_DYNAMIC_DRAW);
        s_ringIboCap[i] = kInitIboBytes;
    }
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    s_cgReady = true;
    log("[vita-gx] Custom SGX543 CG shaders compiled OK (4 programs + %ux persistent ring VBO/IBO)\n", unsigned(kRingCount));
    return true;
}

inline void mulMat4ColMajor(const float a[16], const float b[16], float out[16]) {
    for (int col = 0; col < 4; col++) {
        const float b0 = b[col * 4 + 0], b1 = b[col * 4 + 1], b2 = b[col * 4 + 2], b3 = b[col * 4 + 3];
        out[col * 4 + 0] = a[0] * b0 + a[4] * b1 + a[8]  * b2 + a[12] * b3;
        out[col * 4 + 1] = a[1] * b0 + a[5] * b1 + a[9]  * b2 + a[13] * b3;
        out[col * 4 + 2] = a[2] * b0 + a[6] * b1 + a[10] * b2 + a[14] * b3;
        out[col * 4 + 3] = a[3] * b0 + a[7] * b1 + a[11] * b2 + a[15] * b3;
    }
}

inline float glAlphaFuncToCode(GLenum fn) {
    switch (fn) {
    case GL_NEVER:    return 0.f;
    case GL_LESS:     return 1.f;
    case GL_EQUAL:    return 2.f;
    case GL_LEQUAL:   return 3.f;
    case GL_GREATER:  return 4.f;
    case GL_NOTEQUAL: return 5.f;
    case GL_GEQUAL:   return 6.f;
    default:          return 7.f;
    }
}

// Extra internal texEnvMode codes for CG shader TEV patterns (outside standard GL_* enums)
constexpr GLint kTexEnvRgbOnlyTexA = 0x7F01;   // float4(vCol.rgb, t.a * vCol.a)
constexpr GLint kTexEnvTexRgbRasA  = 0x7F02;   // float4(t.rgb * vCol.rgb, vCol.a)
constexpr GLint kTexEnvTexAInt     = 0x7F03;   // float4(vCol.rgb * t.a, t.a * vCol.a)

inline float texEnvToCode(bool textured, GLint mode) {
    if (!textured) return 0.f;
    if (mode == GL_REPLACE) return 2.f;
    if (mode == GL_DECAL) return 3.f;
    if (mode == kTexEnvRgbOnlyTexA) return 4.f;
    if (mode == kTexEnvTexRgbRasA) return 5.f;
    if (mode == kTexEnvTexAInt) return 6.f;
    return 1.f;
}

// Wave 97: the short pixel shader when it draws the same thing, else the general one.
inline int cgProgFor(const GlPipelineState& st) {
    const PixelState ps{st.gpuLit, st.textured && texEnvToCode(true, st.texEnvMode) == 1.f, st.blendEnable,
                        st.blendSrc == GL_SRC_ALPHA,
                        (st.blendDst == GL_ONE || st.blendDst == GL_ONE_MINUS_SRC_ALPHA) && st.blendEq == GL_FUNC_ADD,
                        st.depthMask, st.alphaTestEnable, st.alphaFunc == GL_GREATER, st.alphaRef};
    const int kind = pixelFastKind(ps);
    if (kind != PIXEL_ANY && s_cgProgs[kCgFastBase + kind - 1].prog) return kCgFastBase + kind - 1;
    return (st.gpuLit ? 2 : 0) | (st.alphaTestEnable ? 1 : 0);
}

void applyCgState(const GlPipelineState& st) {
    const bool force = !s_glStateValid;
    const GlPipelineState& cur = s_appliedState;

    const int progIdx = cgProgFor(st);
    const bool progChanged = force || (progIdx != s_boundProg);
    const CgProg& cp = s_cgProgs[progIdx];
    if (progChanged) {
        glUseProgram(cp.prog);
        s_boundProg = progIdx;
    }

    if (force || st.vpX != cur.vpX || st.vpY != cur.vpY || st.vpW != cur.vpW || st.vpH != cur.vpH) {
        glViewport(st.vpX, st.vpY, st.vpW, st.vpH);
    }
    if (force || st.depthNear != cur.depthNear || st.depthFar != cur.depthFar) {
        glDepthRangef(st.depthNear, st.depthFar);
    }

    const bool mtxChanged = progChanged ||
        st.hasMv != cur.hasMv ||
        (st.hasMv && std::memcmp(st.mv, cur.mv, sizeof(st.mv)) != 0) ||
        std::memcmp(st.proj, cur.proj, sizeof(st.proj)) != 0;
    if (mtxChanged) {
        if (st.hasMv) {
            float mvp[16];
            mulMat4ColMajor(st.proj, st.mv, mvp);
            glUniformMatrix4fv(cp.uMvp, 1, GL_FALSE, mvp);
        } else {
            glUniformMatrix4fv(cp.uMvp, 1, GL_FALSE, st.proj);
        }
    }

    if (progChanged || st.uvScaleS != cur.uvScaleS || st.uvScaleT != cur.uvScaleT) {
        glUniform2f(cp.uUvScale, st.uvScaleS, st.uvScaleT);
    }

    if (!st.gpuLit) {
        if (progChanged || cur.gpuLit ||
            std::memcmp(st.colScale, cur.colScale, sizeof(st.colScale)) != 0 ||
            std::memcmp(st.colBias, cur.colBias, sizeof(st.colBias)) != 0) {
            glUniform4f(cp.uColScale, st.colScale[0], st.colScale[1], st.colScale[2], st.colScale[3]);
            glUniform4f(cp.uColBias, st.colBias[0], st.colBias[1], st.colBias[2], st.colBias[3]);
        }
    } else {
        const bool litChanged = progChanged || !cur.gpuLit ||
            st.diffFn != cur.diffFn ||
            std::memcmp(st.ambRgb, cur.ambRgb, sizeof(st.ambRgb)) != 0 ||
            std::memcmp(st.lightDir, cur.lightDir, sizeof(st.lightDir)) != 0 ||
            std::memcmp(st.lightCol, cur.lightCol, sizeof(st.lightCol)) != 0 ||
            std::memcmp(st.matCol, cur.matCol, sizeof(st.matCol)) != 0 ||
            std::memcmp(st.tevMul, cur.tevMul, sizeof(st.tevMul)) != 0 ||
            std::memcmp(st.tevAdd, cur.tevAdd, sizeof(st.tevAdd)) != 0;
        if (litChanged) {
            glUniform4f(cp.uAmbDiff, st.ambRgb[0], st.ambRgb[1], st.ambRgb[2], float(st.diffFn));
            glUniform4f(cp.uLightDir0, st.lightDir[0][0], st.lightDir[0][1], st.lightDir[0][2], 0.f);
            glUniform4f(cp.uLightCol0, st.lightCol[0][0], st.lightCol[0][1], st.lightCol[0][2], 0.f);
            glUniform4f(cp.uLightDir1, st.lightDir[1][0], st.lightDir[1][1], st.lightDir[1][2], 0.f);
            glUniform4f(cp.uLightCol1, st.lightCol[1][0], st.lightCol[1][1], st.lightCol[1][2], 0.f);
            glUniform4f(cp.uMatCol, st.matCol[0], st.matCol[1], st.matCol[2], st.matCol[3]);
            glUniform4f(cp.uTevMul, st.tevMul[0], st.tevMul[1], st.tevMul[2], 1.f);
            glUniform4f(cp.uTevAdd, st.tevAdd[0], st.tevAdd[1], st.tevAdd[2], 0.f);
        }
    }

    if (force || st.scissorEnable != cur.scissorEnable) {
        if (st.scissorEnable) glEnable(GL_SCISSOR_TEST);
        else glDisable(GL_SCISSOR_TEST);
    }
    if (st.scissorEnable && (force || !cur.scissorEnable || st.scX != cur.scX || st.scY != cur.scY || st.scW != cur.scW || st.scH != cur.scH)) {
        glScissor(st.scX, st.scY, st.scW, st.scH);
    }

    if (force || st.depthEnable != cur.depthEnable) {
        if (st.depthEnable) glEnable(GL_DEPTH_TEST);
        else glDisable(GL_DEPTH_TEST);
    }
    if (st.depthEnable && (force || !cur.depthEnable || st.depthFunc != cur.depthFunc)) {
        glDepthFunc(st.depthFunc);
    }
    if (force || st.depthMask != cur.depthMask) {
        glDepthMask(st.depthMask ? GL_TRUE : GL_FALSE);
    }

    if (force || st.colorMaskRgb != cur.colorMaskRgb || st.colorMaskA != cur.colorMaskA) {
        const GLboolean rgb = st.colorMaskRgb ? GL_TRUE : GL_FALSE;
        glColorMask(rgb, rgb, rgb, st.colorMaskA ? GL_TRUE : GL_FALSE);
    }

    if (force || st.blendEnable != cur.blendEnable) {
        if (st.blendEnable) glEnable(GL_BLEND);
        else glDisable(GL_BLEND);
    }
    if (st.blendEnable && (force || !cur.blendEnable || st.blendSrc != cur.blendSrc || st.blendDst != cur.blendDst)) {
        glBlendFunc(st.blendSrc, st.blendDst);
    }
    if (st.blendEnable && (force || !cur.blendEnable || st.blendEq != cur.blendEq)) {
        glBlendEquation(st.blendEq);
    }

    if (st.alphaTestEnable && cp.uAlphaTest != -1 && (progChanged || !cur.alphaTestEnable || st.alphaFunc != cur.alphaFunc || st.alphaRef != cur.alphaRef)) {
        glUniform2f(cp.uAlphaTest, glAlphaFuncToCode(st.alphaFunc), st.alphaRef);
    }

    if (force || st.cullEnable != cur.cullEnable) {
        if (st.cullEnable) glEnable(GL_CULL_FACE);
        else glDisable(GL_CULL_FACE);
    }
    if (st.cullEnable && (force || !cur.cullEnable || st.cullFace != cur.cullFace)) {
        glCullFace(st.cullFace);
    }
    if (st.cullEnable && (force || !cur.cullEnable || st.frontFace != cur.frontFace)) {
        glFrontFace(st.frontFace);
    }

    if (st.textured && (force || !cur.textured || st.texId != cur.texId)) {
        glBindTexture(GL_TEXTURE_2D, st.texId);
    }
    if (cp.uTexMode != -1 && (progChanged || st.textured != cur.textured || (st.textured && st.texEnvMode != cur.texEnvMode))) {
        glUniform1f(cp.uTexMode, texEnvToCode(st.textured, st.texEnvMode));
    }

    s_appliedState = st;
    s_glStateValid = true;
}

// ============================================================================
//  GL State Application & Batch Flushing
// ============================================================================

void applyGlState(const GlPipelineState& st) {
    const bool force = !s_glStateValid;
    const GlPipelineState& cur = s_appliedState;

    if (force || st.vpX != cur.vpX || st.vpY != cur.vpY || st.vpW != cur.vpW || st.vpH != cur.vpH) {
        glViewport(st.vpX, st.vpY, st.vpW, st.vpH);
    }
    if (force || st.depthNear != cur.depthNear || st.depthFar != cur.depthFar) {
        glDepthRangef(st.depthNear, st.depthFar);
    }
    if (force || std::memcmp(st.proj, cur.proj, sizeof(st.proj)) != 0) {
        glMatrixMode(GL_PROJECTION);
        glLoadMatrixf(st.proj);
    }
    if (force || st.hasMv != cur.hasMv || (st.hasMv && std::memcmp(st.mv, cur.mv, sizeof(st.mv)) != 0)) {
        glMatrixMode(GL_MODELVIEW);
        if (st.hasMv) glLoadMatrixf(st.mv);
        else glLoadIdentity();
    }

    if (force || st.scissorEnable != cur.scissorEnable) {
        if (st.scissorEnable) glEnable(GL_SCISSOR_TEST);
        else glDisable(GL_SCISSOR_TEST);
    }
    if (st.scissorEnable && (force || !cur.scissorEnable || st.scX != cur.scX || st.scY != cur.scY || st.scW != cur.scW || st.scH != cur.scH)) {
        glScissor(st.scX, st.scY, st.scW, st.scH);
    }

    if (force || st.depthEnable != cur.depthEnable) {
        if (st.depthEnable) glEnable(GL_DEPTH_TEST);
        else glDisable(GL_DEPTH_TEST);
    }
    if (st.depthEnable && (force || !cur.depthEnable || st.depthFunc != cur.depthFunc)) {
        glDepthFunc(st.depthFunc);
    }
    if (force || st.depthMask != cur.depthMask) {
        glDepthMask(st.depthMask ? GL_TRUE : GL_FALSE);
    }

    if (force || st.colorMaskRgb != cur.colorMaskRgb || st.colorMaskA != cur.colorMaskA) {
        const GLboolean rgb = st.colorMaskRgb ? GL_TRUE : GL_FALSE;
        glColorMask(rgb, rgb, rgb, st.colorMaskA ? GL_TRUE : GL_FALSE);
    }

    if (force || st.blendEnable != cur.blendEnable) {
        if (st.blendEnable) glEnable(GL_BLEND);
        else glDisable(GL_BLEND);
    }
    if (st.blendEnable && (force || !cur.blendEnable || st.blendSrc != cur.blendSrc || st.blendDst != cur.blendDst)) {
        glBlendFunc(st.blendSrc, st.blendDst);
    }
    if (st.blendEnable && (force || !cur.blendEnable || st.blendEq != cur.blendEq)) {
        glBlendEquation(st.blendEq);
    }

    if (force || st.alphaTestEnable != cur.alphaTestEnable) {
        if (st.alphaTestEnable) glEnable(GL_ALPHA_TEST);
        else glDisable(GL_ALPHA_TEST);
    }
    if (st.alphaTestEnable && (force || !cur.alphaTestEnable || st.alphaFunc != cur.alphaFunc || st.alphaRef != cur.alphaRef)) {
        glAlphaFunc(st.alphaFunc, st.alphaRef);
    }

    if (force || st.cullEnable != cur.cullEnable) {
        if (st.cullEnable) glEnable(GL_CULL_FACE);
        else glDisable(GL_CULL_FACE);
    }
    if (st.cullEnable && (force || !cur.cullEnable || st.cullFace != cur.cullFace)) {
        glCullFace(st.cullFace);
    }
    if (st.cullEnable && (force || !cur.cullEnable || st.frontFace != cur.frontFace)) {
        glFrontFace(st.frontFace);
    }

    if (force || st.textured != cur.textured) {
        if (st.textured) {
            glEnable(GL_TEXTURE_2D);
            glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        } else {
            glDisable(GL_TEXTURE_2D);
            glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        }
    }
    if (st.textured && (force || !cur.textured || st.texId != cur.texId)) {
        glBindTexture(GL_TEXTURE_2D, st.texId);
    }
    if (st.textured && (force || !cur.textured || st.texEnvMode != cur.texEnvMode)) {
        const GLint ffMode = (st.texEnvMode == GL_REPLACE || st.texEnvMode == GL_DECAL) ? st.texEnvMode : GL_MODULATE;
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, ffMode);
    }

    s_appliedState = st;
    s_glStateValid = true;
}

void flushBatch() {
    C2Scope c2scope(C2_FLUSH);
    if ((s_batchVertCount == 0 && s_batchIdxCount == 0) || !s_curPrep) return;
    PreparedFrame& f = *s_curPrep;
    f.rawDrawCount++;

    const u32 batchFirstVert = (s_batchIndexed && s_batchAbsIdx) ? 0u : s_batchStartVert;
    const u32 batchIdxCount = s_batchIndexed ? s_batchIdxCount : 0u;
    const bool cand = (s_batchMode == GL_TRIANGLES && batchIdxCount > 0u && s_batchVertCount > 0u &&
                       isOpaque3DState(s_batchState));
    const u16 sl = (s_batchState.textured && s_batchState.texId <= kMaxTexCacheEntries) ? u16(s_batchState.texId) : 0u;
    const SlotSampler curSmp = sl ? s_c2SlotSampler[sl] : SlotSampler{};

    u16 curStateIdx = 0xFFFFu;
    if (g_vitaMergeOpaque && cand && !s_batchState.gpuLit && !f.verts.failed && !f.indices.failed) {
        ensureEpochHeadReady();
        if (s_batchState.hasMv) {
            // Wave 80: do NOT mutate s_batchState.hasMv here — tryRefreshFscMatrix() reuses
            // s_batchState after flushBatch() and expects hasMv to stay intact.
            if (s_batchHasJobs) s_copyJobs.join();
            transformVertsInPlaceNeon(f.verts.data() + s_batchStartVert, s_batchVertCount, s_batchState.mv);
        }
        for (size_t si = 0; si < s_epochStates.size(); si++) {
            if (sameOpaqueBaseState(s_epochStates[si], s_batchState)) {
                curStateIdx = u16(si);
                break;
            }
        }
        if (curStateIdx == 0xFFFFu) {
            curStateIdx = u16(s_epochStates.size());
            s_epochStates.push_back(s_batchState);
            s_epochStates.back().hasMv = false;
        }
        if (s_prevDrawInfo.valid) {
            if (!s_prevDrawInfo.cand) s_splitBlend.fetch_add(1u, std::memory_order_relaxed);
            else if (s_prevDrawInfo.gpuLit) s_splitLit.fetch_add(1u, std::memory_order_relaxed);
            else if (s_batchState.textured != s_prevDrawInfo.textured || (s_batchState.textured && sl != s_prevDrawInfo.slot))
                s_splitTex.fetch_add(1u, std::memory_order_relaxed);
            else if (s_batchState.textured && curSmp != s_prevDrawInfo.sampler)
                s_splitSampler.fetch_add(1u, std::memory_order_relaxed);
            else if (s_prevDrawInfo.stateIdx != curStateIdx)
                s_splitState.fetch_add(1u, std::memory_order_relaxed);
        }
        s_prevDrawInfo = {true, true, false, s_batchState.textured, sl, curStateIdx, curSmp};

        // Stage this batch's L1-hot indices and rewind f.indices so the final IBO stays compact.
        const u32 stageOff = u32(s_epochStageIdx.size());
        u16* stDst = s_epochStageIdx.allocUninit(batchIdxCount);
        std::memcpy(stDst, f.indices.data() + s_batchFirstIdx, size_t(batchIdxCount) * sizeof(u16));
        f.indices.resize(s_batchFirstIdx);
        if (s_epochStageIdx.failed) f.indices.failed = true;

        const u32 dStart = s_batchStartVert;
        const u32 dEnd = s_batchStartVert + s_batchVertCount;
        const int sliceIdx = int(s_epochSlices.size());
        s_epochSlices.push_back({stageOff, batchIdxCount, batchFirstVert, -1});

        int found = -1;
        for (int bi = s_epochHeadBucket[sl]; bi >= 0; bi = s_epochBuckets[size_t(bi)].nextForSlot) {
            OpaqueBucket& b = s_epochBuckets[size_t(bi)];
            if (b.stateIdx != curStateIdx || b.sampler != curSmp) continue;
            const u32 nMin = std::min(b.minVert, dStart);
            const u32 nMax = std::max(b.maxEnd, dEnd);
            if (nMax - nMin > 65535u || b.totalIndices + batchIdxCount > kMaxBatchIndices) continue;
            found = bi;
            b.minVert = nMin;
            b.maxEnd = nMax;
            b.totalIndices += batchIdxCount;
            s_epochSlices[size_t(b.tailSlice)].next = sliceIdx;
            b.tailSlice = sliceIdx;
            break;
        }
        if (found < 0) {
            if (!s_epochSlotUsed[sl]) {
                s_epochSlotUsed[sl] = 1u;
                s_epochSlots.push_back(sl);
            }
            OpaqueBucket nb{};
            nb.stateIdx = curStateIdx;
            nb.slot = sl;
            nb.sampler = curSmp;
            nb.minVert = dStart;
            nb.maxEnd = dEnd;
            nb.totalIndices = batchIdxCount;
            nb.headSlice = sliceIdx;
            nb.tailSlice = sliceIdx;
            nb.nextForSlot = s_epochHeadBucket[sl];
            s_epochHeadBucket[sl] = int(s_epochBuckets.size());
            s_epochBuckets.push_back(nb);
        }
    } else {
        if (s_prevDrawInfo.valid) {
            if (!cand || !s_prevDrawInfo.cand) s_splitBlend.fetch_add(1u, std::memory_order_relaxed);
            else if (s_batchState.gpuLit || s_prevDrawInfo.gpuLit) s_splitLit.fetch_add(1u, std::memory_order_relaxed);
            else if (s_batchState.textured != s_prevDrawInfo.textured || (s_batchState.textured && sl != s_prevDrawInfo.slot))
                s_splitTex.fetch_add(1u, std::memory_order_relaxed);
            else if (s_batchState.textured && curSmp != s_prevDrawInfo.sampler)
                s_splitSampler.fetch_add(1u, std::memory_order_relaxed);
        }
        s_prevDrawInfo = {true, cand, s_batchState.gpuLit, s_batchState.textured, sl, 0xFFFFu, curSmp};

        if (g_vitaMergeOpaque && cand && s_batchState.gpuLit) {
            // Opaque 3D GPU-lit draw commutes in Z with unlit buckets: emit directly without breaking the epoch.
            emitSamplerCmdNow(sl, curSmp);
        } else {
            flushOpaqueEpoch();
        }
        FrameCmd& cmd = f.cmds.emplace_back();
        cmd.type = FrameCmd::Draw;
        cmd.state = s_batchState;
        cmd.mode = s_batchMode;
        cmd.firstVert = batchFirstVert;
        cmd.realFirstVert = s_batchStartVert;
        cmd.vertCount = s_batchVertCount;
        cmd.firstIndex = s_batchFirstIdx;
        cmd.indexCount = batchIdxCount;
        f.drawCount++;
    }
    // Salmon-square diagnostic: the GL state this batch will really be drawn with, when it samples
    // a salmon-cornered dust texture. A visible square needs texMode 5 (alpha from the vertex) or
    // no blend and no alpha test; the path counters say how the batch's primitives got in.
    if (s_batchState.textured && s_batchState.texId <= kMaxTexCacheEntries && s_dbgSalmonSlot[s_batchState.texId]) {
        static u32 s_seenN = 0;
        static u32 s_seen[24]{};
        const GlPipelineState& b = s_batchState;
        const int prog = (b.gpuLit ? 2 : 0) | (b.alphaTestEnable ? 1 : 0);
        const u32 sig = u32(prog) | (u32(texEnvToCode(true, b.texEnvMode)) << 2) | (u32(b.blendEnable) << 5) |
                        (u32(b.blendSrc & 0xFu) << 6) | (u32(b.blendDst & 0xFu) << 10) |
                        (u32(b.alphaFunc & 0xFu) << 14) | (u32(s_batchFscPrims != 0) << 18) |
                        (u32(s_batchStaleHits != 0) << 19) | (u32(b.colorMaskA) << 20) | (u32(b.depthMask) << 21);
        bool seen = false;
        for (u32 k = 0; k < s_seenN; k++) seen = seen || s_seen[k] == sig;
        if (!seen && s_seenN < 24u) {
            s_seen[s_seenN++] = sig;
            log("[ptcl-draw] slot=%u prog=%d texMode=%.0f blend=%d src=%04X dst=%04X eq=%04X aTest=%d fn=%.0f ref=%.3f "
                "maskRGB=%d maskA=%d depth=%d/%d prims: slow=%u fsc=%u stale=%u verts=%u\n",
                unsigned(b.texId), prog, texEnvToCode(true, b.texEnvMode), int(b.blendEnable),
                unsigned(b.blendSrc), unsigned(b.blendDst), unsigned(b.blendEq), int(b.alphaTestEnable),
                glAlphaFuncToCode(b.alphaFunc), double(b.alphaRef), int(b.colorMaskRgb), int(b.colorMaskA),
                int(b.depthEnable), int(b.depthMask), s_batchSlowPrims, s_batchFscPrims, s_batchStaleHits,
                unsigned(s_batchVertCount));
        }
    }
    s_batchHasJobs = false;
    s_batchFscPrims = 0;
    s_batchSlowPrims = 0;
    s_batchStaleHits = 0;
    s_batchStartVert = u32(s_curPrep->verts.size());
    s_batchVertCount = 0;
    s_batchFirstIdx = u32(s_curPrep->indices.size());
    s_batchIdxCount = 0;
    s_batchIndexed = false;
    s_batchAbsIdx = false;
    s_batchStateGen = 0;
    s_batchStateNonMtxGen = 0;
    s_batchStateDlKind = 0;
}

std::atomic<u32> s_texOrderFlushes{0};  // Wave 77: [mem] line

void flushBatchSampling(u16 slot) {
    if (s_batchVertCount == 0u && s_batchIdxCount == 0u) return;
    if (!s_batchState.textured || s_batchState.texId != slot) return;
    s_texOrderFlushes.fetch_add(1u, std::memory_order_relaxed);
    flushBatch();
}

void executeClear(bool forceFull) {
    flushBatch();
    flushOpaqueEpoch();
    s_prevDrawInfo = {};
    if (s_curPrep) {
        FrameCmd& cmd = s_curPrep->cmds.emplace_back();
        cmd.type = FrameCmd::Clear;
        cmd.clearR = s_ren.clearR;
        cmd.clearG = s_ren.clearG;
        cmd.clearB = s_ren.clearB;
        cmd.clearA = s_ren.clearA;
        cmd.clearZ = s_ren.clearZ;
    }
    if (!forceFull) s_ren.pendingClear = false;
}

// ============================================================================
//  GX Hardware Helpers for Vertex Decoding, Lighting, Texgen, TEV & BP State
// ============================================================================

inline GLenum gxCompareToGl(u32 cmp) {
    static constexpr GLenum kCmp[8] = {
        GL_NEVER, GL_LESS, GL_EQUAL, GL_LEQUAL, GL_GREATER, GL_NOTEQUAL, GL_GEQUAL, GL_ALWAYS
    };
    return kCmp[cmp & 7u];
}

inline GLenum gxSrcBlendToGl(u32 f) {
    static constexpr GLenum kSrc[8] = {
        GL_ZERO, GL_ONE, GL_DST_COLOR, GL_ONE_MINUS_DST_COLOR,
        GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA
    };
    return kSrc[f & 7u];
}

inline GLenum gxDstBlendToGl(u32 f) {
    static constexpr GLenum kDst[8] = {
        GL_ZERO, GL_ONE, GL_SRC_COLOR, GL_ONE_MINUS_SRC_COLOR,
        GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_DST_ALPHA, GL_ONE_MINUS_DST_ALPHA
    };
    return kDst[f & 7u];
}

// Wave 70: a Ninja 2D matrix moved or scaled by the game (a message window that opens from its own
// centre, a box placed off the screen centre). Same signature as the exact form above: no rotation
// (m1 m4 m8 m9 zero), x mirrored against y, and a z shear (m2, m6) that puts the screen point
// (sx, sy) at the projected position whatever the depth. A real 3D object never has that shear
// (rotation and scale keep the z column at (0, 0, s)), so the widescreen FOV widening must not apply:
// it used to squeeze such windows toward the centre while their text, drawn with the exact form,
// was stretched (Chao Garden exit box: text sticking out on the left).
bool isMovedNinja2DMatrix(const RenState& r, u32 m) {
    const float m0 = r.xff(m), m5 = r.xff(m + 5u), m10 = r.xff(m + 10u);
    if (m0 == 0.f || m5 == 0.f || m10 == 0.f) return false;
    if (r.xff(m + 1u) != 0.f || r.xff(m + 4u) != 0.f || r.xff(m + 8u) != 0.f || r.xff(m + 9u) != 0.f) return false;
    if ((m0 > 0.f) == (m5 > 0.f)) return false;
    const float ratio = std::fabs(m0 / m5);
    if (ratio < 0.25f || ratio > 4.f) return false;
    const float m2 = r.xff(m + 2u), m6 = r.xff(m + 6u);
    if (m2 == 0.f || m6 == 0.f) return false;
    const float cx = -m2 / m0, cy = -m6 / m5;  // exact form: 320, 240
    return cx > -640.f && cx < 1280.f && cy > -480.f && cy < 960.f;
}

// The exact form comes in two senses of y (a = m5): m0 = -a, m2 = 320a with y down (8011F57C, text of
// the Chao messages), and m0 = a, m2 = -320a with y up (80119FD8, the windows behind that text: Wave 77).
bool isNinja2DMatrix(const RenState& r, u32 m) {
    if (m + 11u >= 0x100u) return false;
    const float a = r.xff(m + 5u);
    const float b = r.xff(m);
    bool exact = a != 0.f && std::fabs(std::fabs(b) - std::fabs(a)) <= 1e-4f * std::fabs(a) && r.xff(m + 10u) == 1.f;
    if ((a > 0.f) == (b > 0.f) && !g_vitaWide2dFix) exact = false;
    if (exact) {
        for (u32 z : {1u, 3u, 4u, 7u, 8u, 9u, 11u}) {
            if (r.xff(m + z) != 0.f) { exact = false; break; }
        }
    }
    if (exact && std::fabs(r.xff(m + 2u) + 320.f * b) <= 1e-3f * std::fabs(320.f * a) &&
        std::fabs(r.xff(m + 6u) + 240.f * a) <= 1e-3f * std::fabs(240.f * a)) {
        return true;
    }
    if (!g_vitaWide2dFix || !isMovedNinja2DMatrix(r, m)) return false;
    static u32 s_logged[16];
    static u32 s_loggedN = 0;
    if (s_loggedN < 16u) {
        u32 h = 2166136261u;
        for (u32 k = 0; k < 12u; k++) h = (h ^ r.xf[m + k]) * 16777619u;
        bool seen = false;
        for (u32 k = 0; k < s_loggedN; k++) seen = seen || s_logged[k] == h;
        if (!seen) {
            s_logged[s_loggedN++] = h;
            log("[w70] moved 2D matrix stretched like the HUD: (%.3f %.3f %.3f %.3f)(%.3f %.3f %.3f %.3f)(%.3f %.3f %.3f %.3f)\n",
                r.xff(m), r.xff(m + 1u), r.xff(m + 2u), r.xff(m + 3u), r.xff(m + 4u), r.xff(m + 5u), r.xff(m + 6u),
                r.xff(m + 7u), r.xff(m + 8u), r.xff(m + 9u), r.xff(m + 10u), r.xff(m + 11u));
        }
    }
    return true;
}

inline float readComp(const u8* q, u32 idx, u32 cfmt, float scale) {
    switch (cfmt) {
    case 0u: return float(q[idx]) * scale;
    case 1u: return float(s8(q[idx])) * scale;
    case 2u: return float(be16(q + idx * 2u)) * scale;
    case 3u: return float(s16(be16(q + idx * 2u))) * scale;
    default: return beFloat(q + idx * 4u);
    }
}

inline void readGxColor(const u8* q, u32 cfmt, float out[4]) {
    switch (cfmt) {
    case 0u: {  // RGB565
        const u16 v = be16(q);
        out[0] = float(expand5((v >> 11) & 0x1Fu)) * (1.f / 255.f);
        out[1] = float(expand6((v >> 5) & 0x3Fu)) * (1.f / 255.f);
        out[2] = float(expand5(v & 0x1Fu)) * (1.f / 255.f);
        out[3] = 1.f;
        break;
    }
    case 1u:  // RGB8
    case 2u:  // RGBX8
        out[0] = float(q[0]) * (1.f / 255.f);
        out[1] = float(q[1]) * (1.f / 255.f);
        out[2] = float(q[2]) * (1.f / 255.f);
        out[3] = 1.f;
        break;
    case 3u: {  // RGBA4
        const u16 v = be16(q);
        out[0] = float(((v >> 12) & 0xFu) * 17u) * (1.f / 255.f);
        out[1] = float(((v >> 8) & 0xFu) * 17u) * (1.f / 255.f);
        out[2] = float(((v >> 4) & 0xFu) * 17u) * (1.f / 255.f);
        out[3] = float((v & 0xFu) * 17u) * (1.f / 255.f);
        break;
    }
    case 4u: {  // RGBA6
        const u32 v = (u32(q[0]) << 16) | (u32(q[1]) << 8) | u32(q[2]);
        out[0] = float(expand6((v >> 18) & 0x3Fu)) * (1.f / 255.f);
        out[1] = float(expand6((v >> 12) & 0x3Fu)) * (1.f / 255.f);
        out[2] = float(expand6((v >> 6) & 0x3Fu)) * (1.f / 255.f);
        out[3] = float(expand6(v & 0x3Fu)) * (1.f / 255.f);
        break;
    }
    case 5u:  // RGBA8
    default:
        out[0] = float(q[0]) * (1.f / 255.f);
        out[1] = float(q[1]) * (1.f / 255.f);
        out[2] = float(q[2]) * (1.f / 255.f);
        out[3] = float(q[3]) * (1.f / 255.f);
        break;
    }
}

inline void unpackXfColor(u32 v, float out[4]) {
    out[0] = float((v >> 24) & 0xFFu) * (1.f / 255.f);
    out[1] = float((v >> 16) & 0xFFu) * (1.f / 255.f);
    out[2] = float((v >> 8) & 0xFFu) * (1.f / 255.f);
    out[3] = float(v & 0xFFu) * (1.f / 255.f);
}

inline u8 clampU8(float v) {
    if (v <= 0.f) return 0u;
    if (v >= 1.f) return 255u;
    return u8(v * 255.f + 0.5f);
}

void getKonstColor(const RenState& r, u32 stage, float outRgb[3], float& outA) {
    const u32 ksel = r.bp[0xF6u + (stage >> 1)];
    const u32 kc = (stage & 1u) ? ((ksel >> 14) & 0x1Fu) : ((ksel >> 4) & 0x1Fu);
    const u32 ka = (stage & 1u) ? ((ksel >> 19) & 0x1Fu) : ((ksel >> 9) & 0x1Fu);

    if (kc < 8u) {
        const float v = float(8u - kc) * 0.125f;
        outRgb[0] = outRgb[1] = outRgb[2] = v;
    } else if (kc >= 12u && kc < 16u) {
        const u32 idx = kc - 12u;
        outRgb[0] = float(r.konstReg[idx][0]) * (1.f / 255.f);
        outRgb[1] = float(r.konstReg[idx][1]) * (1.f / 255.f);
        outRgb[2] = float(r.konstReg[idx][2]) * (1.f / 255.f);
    } else if (kc >= 16u) {
        const u32 comp = (kc - 16u) >> 2;
        const u32 idx = (kc - 16u) & 3u;
        const float v = float(r.konstReg[idx][comp]) * (1.f / 255.f);
        outRgb[0] = outRgb[1] = outRgb[2] = v;
    } else {
        outRgb[0] = outRgb[1] = outRgb[2] = 1.f;
    }

    if (ka < 8u) {
        outA = float(8u - ka) * 0.125f;
    } else if (ka >= 16u) {
        const u32 comp = (ka - 16u) >> 2;
        const u32 idx = (ka - 16u) & 3u;
        outA = float(r.konstReg[idx][comp]) * (1.f / 255.f);
    } else {
        outA = 1.f;
    }
}

TevEvalPlan analyzeTev(const RenState& r) {
    TevEvalPlan plan{};
    const u32 numStages = ((r.bp[0x00] >> 10) & 0xFu) + 1u;

    // Inspect stage 0 (primary texture + vertex color combiner in SA2B).
    const u32 tref0 = r.bp[0x28];
    const int map0 = int(tref0 & 7u);
    const int coord0 = int((tref0 >> 3) & 7u);
    const bool texEn0 = ((tref0 >> 6) & 1u) != 0;
    const u32 chan0 = (tref0 >> 7) & 7u;

    plan.colorChan = (chan0 == 0u) ? 0 : (chan0 == 1u) ? 1 : -1;

    const u32 cenv0 = r.bp[0xC0];
    const u32 aenv0 = r.bp[0xC1];
    const u32 cA = (cenv0 >> 12) & 0xFu;
    const u32 cB = (cenv0 >> 8) & 0xFu;
    const u32 cC = (cenv0 >> 4) & 0xFu;
    const u32 cD = cenv0 & 0xFu;
    const u32 cScale = (cenv0 >> 20) & 3u;

    const u32 aA = (aenv0 >> 13) & 7u;
    const u32 aB = (aenv0 >> 10) & 7u;
    const u32 aC = (aenv0 >> 7) & 7u;
    const u32 aD = (aenv0 >> 4) & 7u;
    const u32 aScale = (aenv0 >> 20) & 3u;

    static constexpr float kScales[4] = {1.f, 2.f, 4.f, 0.5f};
    plan.scaleRgb = kScales[cScale];
    plan.scaleA = kScales[aScale];

    float kRgb[3], kA;
    getKonstColor(r, 0u, kRgb, kA);

    auto getConstC = [&](u32 sel, float out[3]) -> bool {
        switch (sel) {
        case 2u: case 4u: case 6u: {  // C0, C1, C2
            const u32 idx = sel / 2u;
            out[0] = float(r.tevReg[idx][0]) * (1.f / 255.f);
            out[1] = float(r.tevReg[idx][1]) * (1.f / 255.f);
            out[2] = float(r.tevReg[idx][2]) * (1.f / 255.f);
            return true;
        }
        case 3u: case 5u: case 7u: {  // A0, A1, A2
            const u32 idx = (sel - 1u) / 2u;
            const float a = float(r.tevReg[idx][3]) * (1.f / 255.f);
            out[0] = out[1] = out[2] = a;
            return true;
        }
        case 12u: out[0] = out[1] = out[2] = 1.f; return true;    // ONE
        case 13u: out[0] = out[1] = out[2] = 0.5f; return true;   // HALF
        case 14u: out[0] = kRgb[0]; out[1] = kRgb[1]; out[2] = kRgb[2]; return true;  // KONST
        case 15u: out[0] = out[1] = out[2] = 0.f; return true;    // ZERO
        default: return false;
        }
    };
    auto getConstA = [&](u32 sel, float& out) -> bool {
        switch (sel) {
        case 1u: case 2u: case 3u:  // A0, A1, A2
            out = float(r.tevReg[sel][3]) * (1.f / 255.f);
            return true;
        case 6u: out = kA; return true;
        case 7u: out = 0.f; return true;
        default: return false;
        }
    };

    const bool stage0UsesTex = texEn0 &&
        (cA == 8u || cA == 9u || cB == 8u || cB == 9u || cC == 8u || cC == 9u || cD == 8u || cD == 9u ||
         aA == 4u || aB == 4u || aC == 4u || aD == 4u);

    // Check if stage 0 is untextured (e.g. GX_PASSCLR) and stage 1 introduces the primary texture.
    const u32 tref1 = (tref0 >> 12) & 0x3FFu;
    const bool texEn1 = (numStages >= 2u) && (((tref1 >> 6) & 1u) != 0);
    const u32 cenv1 = r.bp[0xC2];
    const u32 aenv1 = r.bp[0xC3];
    const u32 c1A = (cenv1 >> 12) & 0xFu, c1B = (cenv1 >> 8) & 0xFu, c1C = (cenv1 >> 4) & 0xFu, c1D = cenv1 & 0xFu;
    const u32 a1A = (aenv1 >> 13) & 7u, a1B = (aenv1 >> 10) & 7u, a1C = (aenv1 >> 7) & 7u, a1D = (aenv1 >> 4) & 7u;
    const bool stage1UsesTex = !stage0UsesTex && texEn1 &&
        (c1A == 8u || c1A == 9u || c1B == 8u || c1B == 9u || c1C == 8u || c1C == 9u || c1D == 8u || c1D == 9u ||
         a1A == 4u || a1B == 4u || a1C == 4u || a1D == 4u);

    if (stage0UsesTex) {
        plan.useTex = true;
        plan.texMap = map0;
        plan.texCoord = coord0;
        plan.texEnvMode = GL_MODULATE;

        const bool colorUsesTexC = (cA == 8u || cB == 8u || cC == 8u || cD == 8u);
        const bool colorUsesTexA = (cA == 9u || cB == 9u || cC == 9u || cD == 9u);
        const bool alphaUsesTexA = (aA == 4u || aB == 4u || aC == 4u || aD == 4u);

        // Check GX_DECAL: A=RASC(10), B=TEXC(8), C=TEXA(9), D=ZERO(15)
        if (cA == 10u && cB == 8u && cC == 9u && cD == 15u) {
            plan.texEnvMode = GL_DECAL;
            plan.useRasRgb = true;
        } else if (!colorUsesTexC && !colorUsesTexA && alphaUsesTexA) {
            // Color comes strictly from vertex/const, texture supplies alpha mask only
            plan.texEnvMode = kTexEnvRgbOnlyTexA;
            float dv[3];
            if (cA == 15u && cB == 15u && cC == 15u && cD != 10u && cD != 11u && getConstC(cD, dv)) {
                plan.useRasRgb = false;
                plan.constRgb[0] = dv[0]; plan.constRgb[1] = dv[1]; plan.constRgb[2] = dv[2];
            } else {
                plan.useRasRgb = true;
            }
        } else if (!colorUsesTexC && colorUsesTexA) {
            // Texture alpha drives color intensity (e.g., RASC * TEXA or C0 * TEXA)
            plan.texEnvMode = kTexEnvTexAInt;
            if (cA == 15u && ((cB == 9u && cC != 10u) || (cC == 9u && cB != 10u))) {
                float cv[3];
                if (getConstC((cB == 9u) ? cC : cB, cv)) {
                    plan.useRasRgb = false;
                    plan.constRgb[0] = cv[0]; plan.constRgb[1] = cv[1]; plan.constRgb[2] = cv[2];
                }
            } else {
                plan.useRasRgb = true;
            }
        } else if (cA == 15u && cB == 15u && cC == 15u && cD == 8u) {
            // Pure TEXC replace
            plan.useRasRgb = false;
            plan.constRgb[0] = plan.constRgb[1] = plan.constRgb[2] = 1.f;
        } else if (cA == 15u && ((cB == 8u && cC != 10u) || (cC == 8u && cB != 10u))) {
            // TEXC * const
            const u32 other = (cB == 8u) ? cC : cB;
            float cv[3];
            if (getConstC(other, cv)) {
                plan.useRasRgb = false;
                plan.constRgb[0] = cv[0];
                plan.constRgb[1] = cv[1];
                plan.constRgb[2] = cv[2];
            }
            float dv[3];
            if (cD != 15u && getConstC(cD, dv)) {
                plan.biasRgb[0] = dv[0];
                plan.biasRgb[1] = dv[1];
                plan.biasRgb[2] = dv[2];
            }
        } else {
            plan.useRasRgb = true;
            float dv[3];
            if (cD != 15u && cD != 8u && getConstC(cD, dv)) {
                plan.biasRgb[0] = dv[0];
                plan.biasRgb[1] = dv[1];
                plan.biasRgb[2] = dv[2];
            }
        }

        // Alpha channel combiner
        if (!alphaUsesTexA && plan.texEnvMode == GL_MODULATE) {
            plan.texEnvMode = kTexEnvTexRgbRasA;
        }
        if (aA == 7u && aB == 7u && aC == 7u && aD == 4u) {
            // Pure TEXA
            plan.useRasA = false;
            plan.constA = 1.f;
        } else if (aA == 7u && ((aB == 4u && aC != 5u) || (aC == 4u && aB != 5u))) {
            const u32 other = (aB == 4u) ? aC : aB;
            float av;
            if (getConstA(other, av)) {
                plan.useRasA = false;
                plan.constA = av;
            }
        } else if (aA == 7u && aB == 7u && aC == 7u && aD != 5u) {
            float av;
            if (getConstA(aD, av)) {
                plan.useRasA = false;
                plan.constA = av;
            }
        } else {
            plan.useRasA = true;
        }
    } else {
        // Untextured stage 0
        plan.useTex = false;
        float dv[3];
        if (cA == 15u && cB == 15u && cC == 15u && cD != 10u && cD != 11u && getConstC(cD, dv)) {
            plan.useRasRgb = false;
            plan.constRgb[0] = dv[0];
            plan.constRgb[1] = dv[1];
            plan.constRgb[2] = dv[2];
        } else if (cA == 15u && ((cB == 10u && cC != 10u) || (cC == 10u && cB != 10u))) {
            const u32 other = (cB == 10u) ? cC : cB;
            float cv[3];
            if (getConstC(other, cv)) {
                plan.useRasRgb = true;
                plan.constRgb[0] = cv[0];
                plan.constRgb[1] = cv[1];
                plan.constRgb[2] = cv[2];
            }
        }

        float av;
        if (aA == 7u && aB == 7u && aC == 7u && aD != 5u && getConstA(aD, av)) {
            plan.useRasA = false;
            plan.constA = av;
        } else if (aA == 7u && ((aB == 5u && aC != 5u) || (aC == 5u && aB != 5u))) {
            const u32 other = (aB == 5u) ? aC : aB;
            if (getConstA(other, av)) {
                plan.useRasA = true;
                plan.constA = av;
            }
        }

        // If stage 1 binds a texture (e.g. stage 0 PASSCLR -> stage 1 modulate/alpha mask), apply it.
        if (stage1UsesTex) {
            plan.useTex = true;
            plan.texMap = int(tref1 & 7u);
            plan.texCoord = int((tref1 >> 3) & 7u);
            const bool c1TexC = (c1A == 8u || c1B == 8u || c1C == 8u || c1D == 8u);
            const bool c1TexA = (c1A == 9u || c1B == 9u || c1C == 9u || c1D == 9u);
            const bool a1TexA = (a1A == 4u || a1B == 4u || a1C == 4u || a1D == 4u);
            if (!c1TexC && !c1TexA && a1TexA) plan.texEnvMode = kTexEnvRgbOnlyTexA;
            else if (!c1TexC && c1TexA) plan.texEnvMode = kTexEnvTexAInt;
            else if (!a1TexA) plan.texEnvMode = kTexEnvTexRgbRasA;
            else plan.texEnvMode = GL_MODULATE;
            const u32 c1Scale = (cenv1 >> 20) & 3u;
            const u32 a1Scale = (aenv1 >> 20) & 3u;
            plan.scaleRgb *= kScales[c1Scale];
            plan.scaleA *= kScales[a1Scale];
        }
    }

    // Check subsequent TEV stages for simple uniform tint/alpha modulation (e.g., stage 1 CPREV * KONST or C0).
    for (u32 s = 1u; s < std::min<u32>(numStages, 4u); s++) {
        const u32 ce = r.bp[0xC0u + 2u * s];
        const u32 ae = r.bp[0xC1u + 2u * s];
        const u32 sA = (ce >> 12) & 0xFu, sB = (ce >> 8) & 0xFu, sC = (ce >> 4) & 0xFu, sD = ce & 0xFu;
        const u32 saA = (ae >> 13) & 7u, saB = (ae >> 10) & 7u, saC = (ae >> 7) & 7u, saD = (ae >> 4) & 7u;
        float skRgb[3], skA;
        getKonstColor(r, s, skRgb, skA);

        auto stageConstC = [&](u32 sel, float out[3]) -> bool {
            if (sel == 14u) { out[0] = skRgb[0]; out[1] = skRgb[1]; out[2] = skRgb[2]; return true; }
            return getConstC(sel, out);
        };
        auto stageConstA = [&](u32 sel, float& out) -> bool {
            if (sel == 6u) { out = skA; return true; }
            return getConstA(sel, out);
        };

        // CPREV(0) * const
        if (sA == 15u && sD == 15u && ((sB == 0u && sC != 0u) || (sC == 0u && sB != 0u))) {
            float cv[3];
            if (stageConstC(sB == 0u ? sC : sB, cv)) {
                plan.constRgb[0] *= cv[0];
                plan.constRgb[1] *= cv[1];
                plan.constRgb[2] *= cv[2];
            }
        }
        // APREV(0) * const
        if (saA == 7u && saD == 7u && ((saB == 0u && saC != 0u) || (saC == 0u && saB != 0u))) {
            float av;
            if (stageConstA(saB == 0u ? saC : saB, av)) plan.constA *= av;
        }
    }

    return plan;
}

inline GLint fastRound(float x) {
    return GLint(x >= 0.f ? (x + 0.5f) : (x - 0.5f));
}

void buildPipelineStateBase(const RenState& r, bool widescreen, bool ninja2D, GlPipelineState& out,
                            bool movieStretch = false) {
    // ---- Viewport & Aspect Mapping ----
    const float sx = r.xff(0x101Au);
    const float sy = r.xff(0x101Bu);
    const float sz = r.xff(0x101Cu);
    const float ox = r.xff(0x101Du) - 342.f;
    const float oy = r.xff(0x101Eu) - 342.f;
    const float oz = r.xff(0x101Fu);

    const float gxW = (sx != 0.f) ? (2.f * std::fabs(sx)) : 640.f;
    const float gxH = (sy != 0.f) ? (2.f * std::fabs(sy)) : 480.f;
    const float gxLeft = (sx != 0.f) ? (ox - std::fabs(sx)) : 0.f;
    const float gxTop = (sy != 0.f) ? (oy - std::fabs(sy)) : 0.f;
    const bool flipX = (sx < 0.f);
    const bool flipY = (sy > 0.f);  // Standard GX has sy = -240 (< 0)

    // 4:3 pillarboxed vs full 16:9 scaled dynamically to current framebuffer
    const float pillarW = std::round(float(s_fbH) * (4.f / 3.f));
    const float winOffX = widescreen ? 0.f : 0.5f * (float(s_fbW) - pillarW);
    const float winScaleX = widescreen ? (float(s_fbW) / 640.f) : (pillarW / 640.f);
    const float winScaleY = float(s_fbH) / 480.f;

    out.vpX = fastRound(winOffX + gxLeft * winScaleX);
    out.vpW = std::max<GLsizei>(1, GLsizei(fastRound(gxW * winScaleX)));
    out.vpH = std::max<GLsizei>(1, GLsizei(fastRound(gxH * winScaleY)));
    out.vpY = GLint(s_fbH) - fastRound((gxTop + gxH) * winScaleY);

    if (sz != 0.f || oz != 0.f) {
        const float nearZ = (oz - sz) / 16777215.f;
        const float farZ = oz / 16777215.f;
        out.depthNear = std::clamp(nearZ, 0.f, 1.f);
        out.depthFar = std::clamp(farZ, 0.f, 1.f);
    } else {
        out.depthNear = 0.f;
        out.depthFar = 1.f;
    }

    // ---- Projection Matrix (GX NDC Z [-1, 0] -> OpenGL NDC Z [-1, +1]) ----
    const bool ortho = (r.xf[0x1026u] == 1u);
    float p0 = r.xff(0x1020u), p1 = r.xff(0x1021u);
    float p2 = r.xff(0x1022u), p3 = r.xff(0x1023u);
    const float p4 = r.xff(0x1024u), p5 = r.xff(0x1025u);

    // True widescreen FOV widening for 3D perspective views.
    // Wave 86: While a full-screen Sofdec movie (e.g. op360jp.m1v in eventD) is active on this frame,
    // keep 3D projection aligned 1:1 with the stretched 16:9 video so composite halos & city layers
    // match pixel-for-pixel in full 16:9 with zero seams or top/bottom cropping.
    const float rawP0 = p0;
    const bool wideApplied = (widescreen && !ortho && !ninja2D && gxW >= 480.f && !movieStretch);
    if (wideApplied) {
        p0 *= (4.f / 3.f) / (float(s_fbW) / float(s_fbH));
    }
    if (g_relLinked[80].load(std::memory_order_relaxed) && !ortho) {
        static int s_w86DiagN = 0;
        static int s_w86PrevKey = -1;
        static float s_w86PrevP0 = 0.f;
        static float s_w86PrevGxW = 0.f;
        const int key = (int(movieStretch) << 2) | (int(wideApplied) << 1) | int(ninja2D);
        if (s_w86DiagN < 80 &&
            (key != s_w86PrevKey || std::fabs(rawP0 - s_w86PrevP0) > 0.05f || std::fabs(gxW - s_w86PrevGxW) > 1.f)) {
            s_w86DiagN++;
            s_w86PrevKey = key;
            s_w86PrevP0 = rawP0;
            s_w86PrevGxW = gxW;
            log("[w86-c2] f=%llu ms=%d wide=%d n2d=%d gxW=%.1f vp=%d,%d rawP0=%.4f p0=%.4f p2=%.4f mgen=%u\n",
                (unsigned long long)g_vitaGxFrames.load(std::memory_order_relaxed), int(movieStretch), int(wideApplied),
                int(ninja2D), double(gxW), int(out.vpX), int(out.vpW), double(rawP0), double(p0), double(p2),
                unsigned(s_prepMovieGen));
        }
    }
    if (flipX) { p0 = -p0; p1 = -p1; }
    if (flipY) { p2 = -p2; p3 = -p3; }

    std::memset(out.proj, 0, sizeof(out.proj));
    if (ortho) {
        // Column-major 4x4: cz_gl = 2*p4*ez + (2*p5 + 1), cw = 1
        out.proj[0] = p0;
        out.proj[5] = p2;
        out.proj[10] = 2.f * p4;
        out.proj[12] = p1;
        out.proj[13] = p3;
        out.proj[14] = 2.f * p5 + 1.f;
        out.proj[15] = 1.f;
    } else {
        // Column-major 4x4: cz_gl = (2*p4 - 1)*ez + 2*p5, cw = -ez
        out.proj[0] = p0;
        out.proj[5] = p2;
        out.proj[8] = p1;
        out.proj[9] = p3;
        out.proj[10] = 2.f * p4 - 1.f;
        out.proj[11] = -1.f;
        out.proj[14] = 2.f * p5;
    }

    // ---- Scissor (BP 0x20, 0x21, 0x59) ----
    if (r.bpSet[0x20u] && r.bpSet[0x21u]) {
        const s32 tlY = s32(r.bp[0x20u] & 0x7FFu) - 342;
        const s32 tlX = s32((r.bp[0x20u] >> 12) & 0x7FFu) - 342;
        const s32 brY = s32(r.bp[0x21u] & 0x7FFu) - 342;
        const s32 brX = s32((r.bp[0x21u] >> 12) & 0x7FFu) - 342;
        s32 scOffX = 0, scOffY = 0;
        if (r.bpSet[0x59u]) {
            scOffX = s32((r.bp[0x59u] & 0x3FFu) << 1) - 342;
            scOffY = s32(((r.bp[0x59u] >> 10) & 0x3FFu) << 1) - 342;
        }
        const s32 x0 = tlX - scOffX;
        const s32 y0 = tlY - scOffY;
        const s32 x1 = brX - scOffX + 1;
        const s32 y1 = brY - scOffY + 1;
        const GLint sx0 = std::clamp<GLint>(fastRound(winOffX + float(x0) * winScaleX), 0, s_fbW);
        const GLint sx1 = std::clamp<GLint>(fastRound(winOffX + float(x1) * winScaleX), 0, s_fbW);
        const GLint syTop = std::clamp<GLint>(fastRound(float(y0) * winScaleY), 0, s_fbH);
        const GLint syBot = std::clamp<GLint>(fastRound(float(y1) * winScaleY), 0, s_fbH);
        const bool fullScreen = (sx0 <= 0 && sx1 >= s_fbW && syTop <= 0 && syBot >= s_fbH);
        out.scissorEnable = !fullScreen;
        out.scX = sx0;
        out.scY = s_fbH - syBot;
        out.scW = std::max<GLsizei>(0, sx1 - sx0);
        out.scH = std::max<GLsizei>(0, syBot - syTop);
    } else {
        out.scissorEnable = false;
    }

    // ---- ZMode (BP 0x40) ----
    const u32 zmode = r.bp[0x40u];
    out.depthEnable = (zmode & 1u) != 0;
    out.depthFunc = gxCompareToGl((zmode >> 1) & 7u);
    out.depthMask = ((zmode >> 4) & 1u) != 0;

    // ---- CMode0 (BP 0x41) ----
    const u32 cmode0 = r.bp[0x41u];
    const bool blendBit = (cmode0 & 1u) != 0;
    const bool subBit = ((cmode0 >> 11) & 1u) != 0;
    out.blendEnable = blendBit || subBit;
    if (subBit) {
        out.blendEq = GL_FUNC_REVERSE_SUBTRACT;
        out.blendSrc = GL_ONE;
        out.blendDst = GL_ONE;
    } else {
        out.blendEq = GL_FUNC_ADD;
        out.blendSrc = gxSrcBlendToGl((cmode0 >> 8) & 7u);
        out.blendDst = gxDstBlendToGl((cmode0 >> 5) & 7u);
    }
    out.colorMaskRgb = r.bpSet[0x41u] ? (((cmode0 >> 3) & 1u) != 0) : true;
    out.colorMaskA = r.bpSet[0x41u] ? (((cmode0 >> 4) & 1u) != 0) : true;

    // ---- Alpha Compare (BP 0xF3) ----
    const u32 af = r.bp[0xF3u];
    const u32 ref0 = af & 0xFFu;
    const u32 ref1 = (af >> 8) & 0xFFu;
    const u32 cmp0 = (af >> 16) & 7u;
    const u32 cmp1 = (af >> 19) & 7u;
    const u32 logic = (af >> 22) & 3u;
    out.alphaTestEnable = false;
    out.alphaFunc = GL_ALWAYS;
    out.alphaRef = 0.f;
    if (r.bpSet[0xF3u]) {
        if (logic == 0u) {  // AND
            if (cmp0 != 7u) {
                out.alphaTestEnable = true;
                out.alphaFunc = gxCompareToGl(cmp0);
                out.alphaRef = float(ref0) * (1.f / 255.f);
            } else if (cmp1 != 7u) {
                out.alphaTestEnable = true;
                out.alphaFunc = gxCompareToGl(cmp1);
                out.alphaRef = float(ref1) * (1.f / 255.f);
            }
        } else if (logic == 1u) {  // OR
            if (cmp0 == 7u || cmp1 == 7u) {
                out.alphaTestEnable = false;
            } else if (cmp0 == 0u) {
                out.alphaTestEnable = true;
                out.alphaFunc = gxCompareToGl(cmp1);
                out.alphaRef = float(ref1) * (1.f / 255.f);
            } else if (cmp1 == 0u) {
                out.alphaTestEnable = true;
                out.alphaFunc = gxCompareToGl(cmp0);
                out.alphaRef = float(ref0) * (1.f / 255.f);
            } else {
                out.alphaTestEnable = true;
                out.alphaFunc = gxCompareToGl(cmp0);
                out.alphaRef = float(ref0) * (1.f / 255.f);
            }
        }
    }

    // ---- Cull Mode (BP 0x00 bits 14..15) ----
    const u32 cull = (r.bp[0x00u] >> 14) & 3u;
    out.cullEnable = (cull == 1u || cull == 2u);
    out.cullFace = (cull == 1u) ? GL_FRONT : GL_BACK;
    out.frontFace = (flipX != flipY) ? GL_CCW : GL_CW;
    out.ninja2D = ninja2D;
    out.basePipeGen = ++s_basePipeGenSeq;
}

// ============================================================================
//  Draw Command Execution (CP -> XF -> Indexed Batch / Display List Cache)
// ============================================================================

const CachedVtxLayout& getVtxLayout(u32 fmt) {
    CachedVtxLayout& l = s_ren.vtxLayouts[fmt & 7u];
    if (!(s_ren.layoutDirtyMask & (1u << (fmt & 7u)))) return l;

    const u32 lo = s_ren.vcdLo, hi = s_ren.vcdHi;
    const u32 a = s_ren.vatA[fmt & 7u], b = s_ren.vatB[fmt & 7u], c = s_ren.vatC[fmt & 7u];
    l = {};
    l.hasPmIdx = (lo & 1u) != 0;
    u32 off = l.hasPmIdx ? 1u : 0u;
    for (u32 i = 0; i < 8u; i++) {
        l.hasTmIdx[i] = ((lo >> (1u + i)) & 1u) != 0;
        l.tmIdxOff[i] = off;
        if (l.hasTmIdx[i]) off += 1u;
    }

    auto attrAdvance = [&](u32 type, u32 directBytes, u32 indices = 1u) {
        if (type == 1u) off += directBytes;
        else if (type == 2u) off += indices;
        else if (type == 3u) off += 2u * indices;
    };

    l.posType = (lo >> 9) & 3u;
    l.posOff = off;
    l.posComps = (a & 1u) ? 3u : 2u;
    l.posFmt = (a >> 1) & 7u;
    l.posElemBytes = l.posComps * kCompSize[l.posFmt];
    l.posScale = (l.posFmt == 4u) ? 1.f : (1.f / float(1u << ((a >> 4) & 31u)));
    attrAdvance(l.posType, l.posElemBytes);

    l.nrmType = (lo >> 11) & 3u;
    l.nrmOff = off;
    l.nrmNbt = ((a >> 9) & 1u) != 0;
    l.nrmNbt3 = l.nrmNbt && ((a >> 31) != 0);
    l.nrmFmt = (a >> 10) & 7u;
    l.nrmElemBytes = 3u * kCompSize[l.nrmFmt];
    l.nrmScale = (l.nrmFmt == 1u) ? (1.f / 64.f) : (l.nrmFmt == 3u) ? (1.f / 16384.f) : 1.f;
    if (l.nrmType == 1u) attrAdvance(1u, (l.nrmNbt ? 9u : 3u) * kCompSize[l.nrmFmt]);
    else attrAdvance(l.nrmType, ((l.nrmNbt && !l.nrmNbt3) ? 9u : 3u) * kCompSize[l.nrmFmt], l.nrmNbt3 ? 3u : 1u);

    l.clr0Type = (lo >> 13) & 3u;
    l.clr0Off = off;
    l.clr0Fmt = (a >> 14) & 7u;
    attrAdvance(l.clr0Type, kClrSize[l.clr0Fmt]);

    l.clr1Type = (lo >> 15) & 3u;
    l.clr1Off = off;
    l.clr1Fmt = (a >> 18) & 7u;
    attrAdvance(l.clr1Type, kClrSize[l.clr1Fmt]);

    const u32 texVat[8][3] = {
        {(a >> 21) & 1u, (a >> 22) & 7u, (a >> 25) & 31u},
        {b & 1u, (b >> 1) & 7u, (b >> 4) & 31u},
        {(b >> 9) & 1u, (b >> 10) & 7u, (b >> 13) & 31u},
        {(b >> 18) & 1u, (b >> 19) & 7u, (b >> 22) & 31u},
        {(b >> 27) & 1u, (b >> 28) & 7u, c & 31u},
        {(c >> 5) & 1u, (c >> 6) & 7u, (c >> 9) & 31u},
        {(c >> 14) & 1u, (c >> 15) & 7u, (c >> 18) & 31u},
        {(c >> 23) & 1u, (c >> 24) & 7u, (c >> 27) & 31u},
    };
    for (u32 i = 0; i < 8u; i++) {
        l.texType[i] = (hi >> (2u * i)) & 3u;
        l.texOff[i] = off;
        l.texComps[i] = texVat[i][0] ? 2u : 1u;
        l.texFmt[i] = texVat[i][1];
        l.texScale[i] = (l.texFmt[i] == 4u) ? 1.f : (1.f / float(1u << texVat[i][2]));
        attrAdvance(l.texType[i], l.texComps[i] * kCompSize[l.texFmt[i]]);
    }
    l.vsize = off;
    s_ren.layoutDirtyMask &= u8(~(1u << (fmt & 7u)));
    return l;
}

inline size_t triIdxCount(u32 prim, size_t nv) {
    switch (prim) {
    case 0x80u:
    case 0x88u:
        return (nv / 4u) * 6u;
    case 0x90u:
        return (nv / 3u) * 3u;
    case 0x98u:
    case 0xA0u:
        return (nv >= 3u) ? (nv - 2u) * 3u : 0u;
    default:
        return 0u;
    }
}

void appendRelTriIndices(std::vector<u16>& out, u16 baseV, u32 prim, size_t nv) {
    const size_t cnt = triIdxCount(prim, nv);
    if (cnt == 0u) return;
    const size_t oldSz = out.size();
    out.resize(oldSz + cnt);
    u16* p = out.data() + oldSz;
    switch (prim) {
    case 0x80u:
    case 0x88u: {
        const size_t nq = nv / 4u;
        for (size_t q = 0; q < nq; q++) {
            const u16 b = u16(baseV + q * 4u);
            *p++ = b; *p++ = u16(b + 1u); *p++ = u16(b + 2u);
            *p++ = b; *p++ = u16(b + 2u); *p++ = u16(b + 3u);
        }
        break;
    }
    case 0x90u: {
        for (size_t i = 0; i < cnt; i++) *p++ = u16(baseV + i);
        break;
    }
    case 0x98u: {
        for (size_t i = 2; i < nv; i++) {
            if ((i & 1u) == 0u) {
                *p++ = u16(baseV + i - 2u); *p++ = u16(baseV + i - 1u); *p++ = u16(baseV + i);
            } else {
                *p++ = u16(baseV + i - 1u); *p++ = u16(baseV + i - 2u); *p++ = u16(baseV + i);
            }
        }
        break;
    }
    case 0xA0u: {
        for (size_t i = 2; i < nv; i++) {
            *p++ = baseV; *p++ = u16(baseV + i - 1u); *p++ = u16(baseV + i);
        }
        break;
    }
    }
}

void buildRelTriIndices(u32 prim, size_t nv, std::vector<u16>& out) {
    out.clear();
    appendRelTriIndices(out, 0u, prim, nv);
}

inline void copyRelIndicesNeon(u16* outI, const u16* srcI, size_t nIdx, u16 idxBase) {
    size_t ii = 0;
    const uint16x8_t vIdxBase = vdupq_n_u16(idxBase);
    for (; ii + 8u <= nIdx; ii += 8u) {
        vst1q_u16(outI + ii, vaddq_u16(vld1q_u16(srcI + ii), vIdxBase));
    }
    for (; ii < nIdx; ii++) {
        outI[ii] = u16(idxBase + srcI[ii]);
    }
}

inline void appendPrimIndices(PodVec<u16>& dst, u16 relBase, size_t nv, u32 prim) {
    const size_t cnt = triIdxCount(prim, nv);
    if (cnt == 0u) return;
    u16* p = dst.allocUninit(cnt);
    switch (prim) {
    case 0x80u:
    case 0x88u: {
        const size_t nq = nv / 4u;
        for (size_t q = 0; q < nq; q++) {
            const u16 b = u16(relBase + q * 4u);
            *p++ = b; *p++ = u16(b + 1u); *p++ = u16(b + 2u);
            *p++ = b; *p++ = u16(b + 2u); *p++ = u16(b + 3u);
        }
        break;
    }
    case 0x90u: {
        for (size_t i = 0; i < cnt; i++) *p++ = u16(relBase + i);
        break;
    }
    case 0x98u: {
        // Wave 34: 2-triangle unrolled branchless strip triangulation
        size_t i = 2;
        for (; i + 1u < nv; i += 2u) {
            const u16 a = u16(relBase + i - 2u);
            const u16 b = u16(relBase + i - 1u);
            const u16 c = u16(relBase + i);
            const u16 d = u16(relBase + i + 1u);
            p[0] = a; p[1] = b; p[2] = c;
            p[3] = c; p[4] = b; p[5] = d;
            p += 6;
        }
        if (i < nv) {
            p[0] = u16(relBase + i - 2u);
            p[1] = u16(relBase + i - 1u);
            p[2] = u16(relBase + i);
        }
        break;
    }
    case 0xA0u: {
        for (size_t i = 2; i < nv; i++) {
            *p++ = relBase; *p++ = u16(relBase + i - 1u); *p++ = u16(relBase + i);
        }
        break;
    }
    }
}

void loadLightPrecomp(const RenState& r, u32 mask, LightPrecomp& lp) {
    lp.mask = mask;
    for (u32 i = 0; i < 8u; i++) {
        if (!(mask & (1u << i))) continue;
        const u32 base = 0x600u + i * 16u;
        unpackXfColor(r.xf[base + 3u], lp.color[i]);
        lp.cosAttn[i][0] = r.xff(base + 4u);
        lp.cosAttn[i][1] = r.xff(base + 5u);
        lp.cosAttn[i][2] = r.xff(base + 6u);
        lp.distAttn[i][0] = r.xff(base + 7u);
        lp.distAttn[i][1] = r.xff(base + 8u);
        lp.distAttn[i][2] = r.xff(base + 9u);
        lp.pos[i][0] = r.xff(base + 10u);
        lp.pos[i][1] = r.xff(base + 11u);
        lp.pos[i][2] = r.xff(base + 12u);
        lp.dir[i][0] = r.xff(base + 13u);
        lp.dir[i][1] = r.xff(base + 14u);
        lp.dir[i][2] = r.xff(base + 15u);
    }
}

// Wave 41: Matrix-only FastStripCache refresh. When only PosMtx/NrmMtx changed (nonMtxGen matches)
// and the current batch still belongs to s_fsc, reload the 12 PosMtx floats (and 1-2 light dirs for
// gpuLit) and skip 100% of C2_SETUP. For SW-transformed strips (!hwMv), consecutive meshes with
// different matrices even merge into the SAME SGX543 draw call without flushing!
inline bool tryRefreshFscMatrix(u32 fmt, bool widescreen, u32 nextVerts) {
    FastStripCache& c = s_fsc;
    if (c.kind == 0u || c.kind == 2u || c.fmt != fmt || c.widescreen != widescreen || c.ninja2D) return false;
    if (c.nonMtxGen != s_ren.nonMtxGen || c.gen == s_ren.drawStateGen) return false;
    if (!s_batchIndexed || s_batchMode != GL_TRIANGLES || s_batchStateGen != c.gen ||
        s_batchStateFmt != fmt || s_batchStateDlKind != 0u || s_batchStateHwMv != c.hwMv) {
        return false;
    }
    const u32 curPmIdx = s_ren.cpMtxA & 0x3Fu;
    const u32 m = curPmIdx * 4u;
    if (m + 11u >= 0x100u) return false;
    if (s_ren.xf[0x1026u] == 0u && isNinja2DMatrix(s_ren, m)) return false;

    const float pm0  = s_ren.xff(m + 0u),  pm1  = s_ren.xff(m + 1u),  pm2  = s_ren.xff(m + 2u),  pm3  = s_ren.xff(m + 3u);
    const float pm4  = s_ren.xff(m + 4u),  pm5  = s_ren.xff(m + 5u),  pm6  = s_ren.xff(m + 6u),  pm7  = s_ren.xff(m + 7u);
    const float pm8  = s_ren.xff(m + 8u),  pm9  = s_ren.xff(m + 9u),  pm10 = s_ren.xff(m + 10u), pm11 = s_ren.xff(m + 11u);

    if (c.kind == 4u) {
        // gpuLit: require valid NrmMtx & non-attenuated cached lights
        if (!c.hwMv || c.attenEnC || s_ren.lightsDirty) return false;
        const u32 nm = 0x400u + curPmIdx * 3u;
        if (nm + 8u >= 0x460u) return false;
        const float nm0 = s_ren.xff(nm + 0u), nm1 = s_ren.xff(nm + 1u), nm2 = s_ren.xff(nm + 2u);
        const float nm3 = s_ren.xff(nm + 3u), nm4 = s_ren.xff(nm + 4u), nm5 = s_ren.xff(nm + 5u);
        const float nm6 = s_ren.xff(nm + 6u), nm7 = s_ren.xff(nm + 7u), nm8 = s_ren.xff(nm + 8u);
        if (s_batchVertCount > 0u || s_batchIdxCount > 0u) flushBatch();
        const LightPrecomp& lights = s_ren.cachedLights;
        u32 flCnt = 0u;
        for (u32 li = 0u; li < 8u && flCnt < 2u; li++) {
            if (!(c.lightMaskC & (1u << li))) continue;
            float lx = lights.pos[li][0] - pm3;
            float ly = lights.pos[li][1] - pm7;
            float lz = lights.pos[li][2] - pm11;
            const float invD = fastInvSqrt(lx * lx + ly * ly + lz * lz);
            lx *= invD; ly *= invD; lz *= invD;
            const float olx = nm0 * lx + nm3 * ly + nm6 * lz;
            const float oly = nm1 * lx + nm4 * ly + nm7 * lz;
            const float olz = nm2 * lx + nm5 * ly + nm8 * lz;
            const float invO = fastInvSqrt(olx * olx + oly * oly + olz * olz);
            s_batchState.lightDir[flCnt][0] = olx * invO;
            s_batchState.lightDir[flCnt][1] = oly * invO;
            s_batchState.lightDir[flCnt][2] = olz * invO;
            flCnt++;
        }
        s_batchState.mv[0] = pm0;  s_batchState.mv[4] = pm1;  s_batchState.mv[8]  = pm2;  s_batchState.mv[12] = pm3;
        s_batchState.mv[1] = pm4;  s_batchState.mv[5] = pm5;  s_batchState.mv[9]  = pm6;  s_batchState.mv[13] = pm7;
        s_batchState.mv[2] = pm8;  s_batchState.mv[6] = pm9;  s_batchState.mv[10] = pm10; s_batchState.mv[14] = pm11;
        s_batchState.mv[3] = 0.f;  s_batchState.mv[7] = 0.f;  s_batchState.mv[11] = 0.f;  s_batchState.mv[15] = 1.f;
        s_batchState.hasMv = true;
        s_batchAbsIdx = s_cgReady && (s_batchStartVert + nextVerts <= 65535u);
        s_batchMode = GL_TRIANGLES;
        s_batchIndexed = true;
        s_batchStateGen = s_ren.drawStateGen;
        s_batchStateFmt = fmt;
        s_batchStateHwMv = true;
        s_batchStateDlKind = 0u;
    } else if (c.hwMv) {
        if (s_batchVertCount > 0u || s_batchIdxCount > 0u) flushBatch();
        s_batchState.mv[0] = pm0;  s_batchState.mv[4] = pm1;  s_batchState.mv[8]  = pm2;  s_batchState.mv[12] = pm3;
        s_batchState.mv[1] = pm4;  s_batchState.mv[5] = pm5;  s_batchState.mv[9]  = pm6;  s_batchState.mv[13] = pm7;
        s_batchState.mv[2] = pm8;  s_batchState.mv[6] = pm9;  s_batchState.mv[10] = pm10; s_batchState.mv[14] = pm11;
        s_batchState.mv[3] = 0.f;  s_batchState.mv[7] = 0.f;  s_batchState.mv[11] = 0.f;  s_batchState.mv[15] = 1.f;
        s_batchState.hasMv = true;
        s_batchAbsIdx = s_cgReady && (s_batchStartVert + nextVerts <= 65535u);
        s_batchMode = GL_TRIANGLES;
        s_batchIndexed = true;
        s_batchStateGen = s_ren.drawStateGen;
        s_batchStateFmt = fmt;
        s_batchStateHwMv = true;
        s_batchStateDlKind = 0u;
    } else {
        // SW eye-space transform: NO flush needed! Consecutive objects with different matrices merge in 1 draw!
        s_batchStateGen = s_ren.drawStateGen;
    }
    c.pm[0] = pm0;  c.pm[1] = pm1;  c.pm[2]  = pm2;  c.pm[3]  = pm3;
    c.pm[4] = pm4;  c.pm[5] = pm5;  c.pm[6]  = pm6;  c.pm[7]  = pm7;
    c.pm[8] = pm8;  c.pm[9] = pm9;  c.pm[10] = pm10; c.pm[11] = pm11;
    c.curPmValid = true;
    c.gen = s_ren.drawStateGen;
    return true;
}

bool drawPrimitive(const u8* data, u32 count, u32 prim, u32 fmt, bool widescreen, bool inDl,
                   WholeDlEntry* wholeDl = nullptr, bool multiStripHint = false,
                   DlCacheEntry* prebuiltDl = nullptr) {
    C2Scope c2scope(C2_FAST);
    // Cull all -> skip completely
    if (((s_ren.bp[0x00u] >> 14) & 3u) == 3u) return true;

    if (s_ren.pendingClear) executeClear(false);

    const CachedVtxLayout& vl = getVtxLayout(fmt);
    if (vl.posType == 0u || vl.vsize == 0u) return true;

    // Wave 28/41: Ultra-fast display-list shortcut (s_dlFsc). Also handles matrix-only updates
    // (nonMtxGen matches) by refreshing s_dlFsc.state.mv in-place without re-running C2_SETUP!
    if (s_fastStateReuse && s_curPrep && inDl && s_dlFsc.kind != 0u &&
        s_dlFsc.gen != s_ren.drawStateGen && s_dlFsc.nonMtxGen == s_ren.nonMtxGen &&
        s_dlFsc.fmt == fmt && s_dlFsc.widescreen == widescreen && !s_dlFsc.ninja2D && !vl.hasPmIdx) {
        const u32 pmIdx = s_ren.cpMtxA & 0x3Fu;
        const u32 m = pmIdx * 4u;
        if (m + 11u < 0x100u && !(s_ren.xf[0x1026u] == 0u && isNinja2DMatrix(s_ren, m))) {
            s_dlFsc.state.mv[0] = s_ren.xff(m + 0u);  s_dlFsc.state.mv[4] = s_ren.xff(m + 1u);
            s_dlFsc.state.mv[8] = s_ren.xff(m + 2u);  s_dlFsc.state.mv[12] = s_ren.xff(m + 3u);
            s_dlFsc.state.mv[1] = s_ren.xff(m + 4u);  s_dlFsc.state.mv[5] = s_ren.xff(m + 5u);
            s_dlFsc.state.mv[9] = s_ren.xff(m + 6u);  s_dlFsc.state.mv[13] = s_ren.xff(m + 7u);
            s_dlFsc.state.mv[2] = s_ren.xff(m + 8u);  s_dlFsc.state.mv[6] = s_ren.xff(m + 9u);
            s_dlFsc.state.mv[10] = s_ren.xff(m + 10u); s_dlFsc.state.mv[14] = s_ren.xff(m + 11u);
            s_dlFsc.state.mv[3] = 0.f; s_dlFsc.state.mv[7] = 0.f; s_dlFsc.state.mv[11] = 0.f; s_dlFsc.state.mv[15] = 1.f;
            s_dlFsc.gen = s_ren.drawStateGen;
        }
    }
    if (s_fastStateReuse && s_curPrep && inDl && s_dlFsc.kind != 0u &&
        s_dlFsc.gen == s_ren.drawStateGen && s_dlFsc.fmt == fmt && s_dlFsc.widescreen == widescreen &&
        count >= 4u && count <= 4096u &&
        (wholeDl != nullptr || prim == 0x98u || prim == 0x90u || prim == 0x80u || prim == 0x88u || prim == 0xA0u)) [[likely]] {
        const DlFastStateCache& dc = s_dlFsc;
        const u8* const memBase = g_mem;
        DlCacheEntry* hit = nullptr;
        auto matchEntry = [&](DlCacheEntry& e, u32 dPhys, u32 dCount, u32 dPrim, u32 fp0, u32 fpLast, u32 pFp0) -> bool {
            return e.dataPhys == dPhys && e.count == dCount && e.prim == dPrim && e.fmt == fmt &&
                   e.vcdLo == s_ren.vcdLo && e.vcdHi == s_ren.vcdHi &&
                   e.vatA == s_ren.vatA[fmt] && e.vatB == s_ren.vatB[fmt] && e.vatC == s_ren.vatC[fmt] &&
                   e.useClr1 == dc.useClr1 && e.tgSrcRow == dc.tgSrcRow && e.tcIdx == dc.tcIdx &&
                   e.arrPosBase == dc.arrPosBase && e.arrPosStride == dc.arrPosStride &&
                   e.arrNrmBase == dc.arrNrmBase && e.arrNrmStride == dc.arrNrmStride &&
                   e.arrClrBase == dc.arrClrBase && e.arrClrStride == dc.arrClrStride &&
                   e.arrTexBase == dc.arrTexBase && e.arrTexStride == dc.arrTexStride &&
                   e.dataFp0 == fp0 && e.dataFpLast == fpLast && e.posFp0 == pFp0;
        };
        auto readPosFp0 = [&](const u8* firstVertPtr) -> u32 {
            if (!dc.hasPosArr) return 0u;
            u32 pFp0 = 0u;
            const u32 stride = s_ren.arrayStride[0];
            if (stride > 0u) {
                const u32 idx = (dc.posType == 2u) ? firstVertPtr[dc.posOff] : be16(firstVertPtr + dc.posOff);
                const u32 off = (s_ren.arrayBase[0] + idx * stride) & 0x01FFFFFFu;
                if (off + dc.posElemBytes <= kHostMemSize) {
                    const u8* p0 = memBase + off;
                    if (dc.posElemBytes >= 4u) std::memcpy(&pFp0, p0, 4);
                    else pFp0 = p0[0];
                }
            }
            return pFp0;
        };
        if (prebuiltDl != nullptr) {
            if (!dc.state.textured || prebuiltDl->hasUv) hit = prebuiltDl;
        } else if (wholeDl != nullptr) {
            const u32 pFp0 = readPosFp0(data + wholeDl->firstPrimOff);
            if (matchEntry(wholeDl->cache, wholeDl->dlPhys, wholeDl->totalVerts, 0x90u,
                           wholeDl->dlFp0, wholeDl->dlFpLast, pFp0)) {
                hit = &wholeDl->cache;
            }
        } else {
            const size_t streamBytes = size_t(count) * size_t(vl.vsize);
            if (data >= memBase && data + streamBytes <= memBase + kHostMemSize) {
                const u32 dPhys = u32(data - memBase);
                u32 fp0 = 0u, fpLast = 0u;
                if (streamBytes >= 4u) {
                    std::memcpy(&fp0, data, 4);
                    std::memcpy(&fpLast, data + streamBytes - 4u, 4);
                } else if (streamBytes > 0u) {
                    fp0 = data[0];
                }
                const u32 pFp0 = readPosFp0(data);
                const u32 setIdx = u32((dPhys ^ (count << 21) ^ (prim << 13)) * 2654435761u) >> (32u - 11u);
                DlCacheEntry* set = s_dlCache[setIdx];
                for (int w = 0; w < 2; w++) {
                    if (matchEntry(set[w], dPhys, count, prim, fp0, fpLast, pFp0)) {
                        hit = &set[w];
                        break;
                    }
                }
            }
        }
        if (hit && (dc.kind == 2u || hit->hasClr)) [[likely]] {
            const size_t nv = hit->rawVerts.size();
            const size_t nIdx = hit->relIdx.size();
            if (nv > 0u && nIdx > 0u && nv <= kMaxBatchVerts && nIdx <= kMaxBatchIndices) {
                hit->lastUsedFrame = ++s_dlUseTick;
                s_curPrep->dlHits++;
                const bool fuseEye = g_vitaMergeOpaque && dc.state.hasMv && isOpaque3DState(dc.state);
                const bool canMerge = s_batchIndexed && s_batchMode == GL_TRIANGLES &&
                                      s_batchStateFmt == fmt && s_batchStateDlKind == dc.kind &&
                                      ((s_batchStateGen == s_ren.drawStateGen && s_batchStateHwMv == !fuseEye) ||
                                       (fuseEye && !s_batchStateHwMv && s_batchStateNonMtxGen == s_ren.nonMtxGen)) &&
                                      s_batchVertCount + nv <= kMaxBatchVerts &&
                                      s_batchIdxCount + nIdx <= kMaxBatchIndices &&
                                      (!s_batchAbsIdx || s_batchStartVert + s_batchVertCount + nv <= 65535u);
                if (!canMerge) {
                    if (s_batchVertCount > 0u || s_batchIdxCount > 0u) flushBatch();
                    s_batchAbsIdx = s_cgReady && (s_batchStartVert + nv <= 65535u);
                    s_batchMode = GL_TRIANGLES;
                    s_batchState = dc.state;
                    if (fuseEye) s_batchState.hasMv = false;
                    s_batchIndexed = true;
                    s_batchStateGen = s_ren.drawStateGen;
                    s_batchStateNonMtxGen = s_ren.nonMtxGen;
                    s_batchStateFmt = fmt;
                    s_batchStateHwMv = !fuseEye;
                    s_batchStateDlKind = dc.kind;
                }
                const u16 idxBase = s_batchAbsIdx ? u16(s_batchStartVert + s_batchVertCount) : u16(s_batchVertCount);
                BatchVertex* outV = s_curPrep->verts.allocUninit(nv);
                putCachedVerts(outV, hit->rawVerts.data(), nv, fuseEye ? dc.state.mv : nullptr);
                u16* outI = s_curPrep->indices.allocUninit(nIdx);
                copyRelIndicesNeon(outI, hit->relIdx.data(), nIdx, idxBase);
                s_batchVertCount += u32(nv);
                s_batchIdxCount += u32(nIdx);
                s_curPrep->vertCount += nv;
                dlPathAdd(dc.kind == 1u ? DH_VCLR_HW : DH_CONST_HW, nv);
                vtxPathAdd(VP_DL, nv);
                return true;
            }
        }
    }

    // Ultra-fast consecutive-strip shortcut: when an SA2B chunk model emits 5-40 strips in a row
    // with zero BP/XF/CP changes (or only a PosMtx/NrmMtx change via Wave 41 nonMtxGen refresh!),
    // skip all TEV/texture/lighting/pipeline setup and 260B state compare!
    if (s_fastStateReuse && s_curPrep && !inDl && !vl.hasPmIdx && s_fsc.kind != 0u &&
        s_fsc.gen != s_ren.drawStateGen && s_fsc.nonMtxGen == s_ren.nonMtxGen) {
        tryRefreshFscMatrix(fmt, widescreen, count);
    }
    // Wave 34: if the first strip of a multi-strip mesh activated hwMv (via multiStripHint or count>=48),
    // keep fscWantHwMv=true across all subsequent strips of the same drawStateGen (including the last strip).
    const bool fscWantHwMv = s_fsc.curPmValid &&
        (count >= 48u || (s_cgReady && s_fsc.hwMv && s_batchStateHwMv && s_batchStateGen == s_ren.drawStateGen));
    if (s_fastStateReuse && s_curPrep && !inDl && !vl.hasPmIdx && s_fsc.kind != 0u &&
        s_fsc.gen == s_ren.drawStateGen && s_fsc.fmt == fmt && s_fsc.widescreen == widescreen &&
        s_fsc.hwMv == fscWantHwMv &&
        s_batchIndexed && s_batchMode == GL_TRIANGLES && s_batchStateGen == s_ren.drawStateGen &&
        s_batchStateFmt == fmt && s_batchStateHwMv == fscWantHwMv && s_batchStateDlKind == 0u &&
        (prim == 0x98u || prim == 0x90u || prim == 0x80u || prim == 0x88u || prim == 0xA0u)) [[likely]] {
        const size_t maxIdx = triIdxCount(prim, count);
        if (s_batchVertCount + count <= kMaxBatchVerts && s_batchIdxCount + maxIdx <= kMaxBatchIndices &&
            (!s_batchAbsIdx || s_batchStartVert + s_batchVertCount + count <= 65535u)) [[likely]] {
            const FastStripCache& c = s_fsc;
            const u8* const memBase = g_mem;
            const size_t vInsertBase = s_curPrep->verts.size();
            BatchVertex* const dv = s_curPrep->verts.allocUninit(count);
            size_t nv = 0;

            const u32 posArrOff = s_ren.arrayBase[0] & 0x01FFFFFFu;
            const u32 posArrStride = s_ren.arrayStride[0];
            const u8* const posArrBase = memBase + posArrOff;
            const u32 posMaxIdx = (vl.posType >= 2u && posArrStride > 0u && posArrOff + vl.posElemBytes <= kHostMemSize)
                                      ? ((kHostMemSize - posArrOff - vl.posElemBytes) / posArrStride)
                                      : 0u;
            const u32 texArrId = 4u + c.texSrcTc;
            const u32 texArrOff = s_ren.arrayBase[texArrId] & 0x01FFFFFFu;
            const u32 texArrStride = s_ren.arrayStride[texArrId];
            const u8* const texArrBase = memBase + texArrOff;
            const u32 texMaxIdx = (c.hasTexAttr && vl.texType[c.texSrcTc] >= 2u && texArrStride > 0u && texArrOff + c.texSrcElem <= kHostMemSize)
                                      ? ((kHostMemSize - texArrOff - c.texSrcElem) / texArrStride)
                                      : 0u;
            const float col0[4] = {c.pm[0], c.pm[4], c.pm[8], 0.f};
            const float col1[4] = {c.pm[1], c.pm[5], c.pm[9], 0.f};
            const float col2[4] = {c.pm[2], c.pm[6], c.pm[10], 0.f};
            const float col3[4] = {c.pm[3], c.pm[7], c.pm[11], 0.f};
            const float32x4_t vC0 = vld1q_f32(col0);
            const float32x4_t vC1 = vld1q_f32(col1);
            const float32x4_t vC2 = vld1q_f32(col2);
            const float32x4_t vC3 = vld1q_f32(col3);

            auto getPos = [&](const u8* vp) __attribute__((always_inline)) -> const u8* {
                if (vl.posType == 1u) return vp + vl.posOff;
                const u32 idx = (vl.posType == 3u) ? u32(be16(vp + vl.posOff)) : u32(vp[vl.posOff]);
                if (idx == ((vl.posType == 3u) ? 0xFFFFu : 0xFFu) || idx > posMaxIdx) [[unlikely]] return nullptr;
                return posArrBase + idx * posArrStride;
            };
            auto getTex = [&](const u8* vp) __attribute__((always_inline)) -> const u8* {
                const u32 tType = vl.texType[c.texSrcTc];
                if (tType == 1u) return vp + vl.texOff[c.texSrcTc];
                const u32 idx = (tType == 3u) ? u32(be16(vp + vl.texOff[c.texSrcTc])) : u32(vp[vl.texOff[c.texSrcTc]]);
                if (idx > texMaxIdx) [[unlikely]] return nullptr;
                return texArrBase + idx * texArrStride;
            };

            const u32 vStride = vl.vsize;
            const u8* vp = data;
            const u32 posOff = vl.posOff;
            const u32 texOff = c.hasTexAttr ? vl.texOff[c.texSrcTc] : 0u;
            const float uStepS16 = c.texScaleS * c.uMul;
            const float vStepS16 = c.texScaleS * c.vMul;
            const float uvStepArr[2] = {uStepS16, vStepS16};
            const float32x2_t vUvStep = vld1_f32(uvStepArr);
            const float32x2_t vUvZero = vdup_n_f32(0.f);
            auto decodeUvS16Neon = [vUvStep](const u8* p) __attribute__((always_inline)) -> float32x2_t {
                u32 raw;
                std::memcpy(&raw, p, 4);
                const uint8x8_t b = vreinterpret_u8_u32(vdup_n_u32(raw));
                const int16x4_t s16v = vreinterpret_s16_u8(vrev16_u8(b));
                return vmul_f32(vcvt_f32_s32(vget_low_s32(vmovl_s16(s16v))), vUvStep);
            };
            auto loadBeF32x3 = [](const u8* p) __attribute__((always_inline)) -> float32x4_t {
                u32 w2;
                std::memcpy(&w2, p + 8, 4);
                const uint8x8_t lo = vld1_u8(p);
                const uint8x8_t hi = vreinterpret_u8_u32(vset_lane_u32(0u, vdup_n_u32(w2), 1));
                return vreinterpretq_f32_u8(vrev32q_u8(vcombine_u8(lo, hi)));
            };
            auto packNrm8PairNeon = [](float32x4_t n0, float32x4_t n1) __attribute__((always_inline)) -> uint32x2_t {
                const float32x4_t sq0 = vmulq_f32(n0, n0);
                const float32x4_t sq1 = vmulq_f32(n1, n1);
                const float32x2_t s0 = vpadd_f32(vget_low_f32(sq0), vget_high_f32(sq0));
                const float32x2_t s1 = vpadd_f32(vget_low_f32(sq1), vget_high_f32(sq1));
                const float32x2_t len2 = vpadd_f32(s0, s1);
                const uint32x2_t nzMask = vcgt_f32(len2, vdup_n_f32(1e-12f));
                const float32x2_t safeLen2 = vbsl_f32(nzMask, len2, vdup_n_f32(1.f));
                float32x2_t inv = vrsqrte_f32(safeLen2);
                inv = vmul_f32(inv, vrsqrts_f32(vmul_f32(safeLen2, inv), inv));
                inv = vmul_f32(inv, vrsqrts_f32(vmul_f32(safeLen2, inv), inv));
                const float32x2_t sc = vreinterpret_f32_u32(
                    vand_u32(vreinterpret_u32_f32(vmul_f32(inv, vdup_n_f32(127.f))), nzMask));
                const float32x4_t vMin = vdupq_n_f32(-127.f);
                const float32x4_t vMax = vdupq_n_f32(127.f);
                const float32x4_t pn0 = vminq_f32(vmaxq_f32(vmulq_lane_f32(n0, sc, 0), vMin), vMax);
                const float32x4_t pn1 = vminq_f32(vmaxq_f32(vmulq_lane_f32(n1, sc, 1), vMin), vMax);
                const int16x8_t i16 = vcombine_s16(vmovn_s32(vcvtq_s32_f32(pn0)), vmovn_s32(vcvtq_s32_f32(pn1)));
                return vreinterpret_u32_s8(vmovn_s16(i16));
            };
            auto tintRgba8PairNeon = [](const u8* p0, const u8* p1, float32x4_t vMul, float32x4_t vAdd) __attribute__((always_inline)) -> uint32x2_t {
                u32 r0, r1;
                std::memcpy(&r0, p0, 4);
                std::memcpy(&r1, p1, 4);
                const uint16x8_t u16 = vmovl_u8(vreinterpret_u8_u32(vset_lane_u32(r1, vdup_n_u32(r0), 1)));
                const float32x4_t f0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(u16)));
                const float32x4_t f1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(u16)));
                const float32x4_t vZero = vdupq_n_f32(0.f);
                const float32x4_t v255 = vdupq_n_f32(255.f);
                const float32x4_t o0 = vminq_f32(vmaxq_f32(vmlaq_f32(vAdd, f0, vMul), vZero), v255);
                const float32x4_t o1 = vminq_f32(vmaxq_f32(vmlaq_f32(vAdd, f1, vMul), vZero), v255);
                const uint16x8_t q16 = vcombine_u16(vmovn_u32(vcvtq_u32_f32(o0)), vmovn_u32(vcvtq_u32_f32(o1)));
                return vreinterpret_u32_u8(vmovn_u16(q16));
            };
            if (c.kind == 1u) {
                if (vl.posType == 1u && c.posFastF32 && (c.hwMv || c.curPmValid) && posOff + 16u <= vStride &&
                    (!c.hasTexAttr || (vl.texType[c.texSrcTc] == 1u && c.texFastS16))) [[likely]] {
                    const u32 constRgba = u32(c.constR) | (u32(c.constG) << 8) |
                                          (u32(c.constB) << 16) | (u32(c.constA) << 24);
                    const bool hasTex = c.hasTexAttr;
                    if (c.hwMv) {
                        u32 v = 0u;
                        for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                            const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                            const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + posOff)));
                            BatchVertex& out0 = dv[nv++];
                            BatchVertex& out1 = dv[nv++];
                            vst1q_f32(&out0.x, p0);
                            vst1q_f32(&out1.x, p1);
                            if (hasTex) {
                                vst1_f32(&out0.u, decodeUvS16Neon(vp + texOff));
                                vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + texOff));
                            } else {
                                vst1_f32(&out0.u, vUvZero);
                                vst1_f32(&out1.u, vUvZero);
                            }
                            std::memcpy(&out0.r, &constRgba, 4);
                            std::memcpy(&out1.r, &constRgba, 4);
                        }
                        if (v < count) {
                            const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                            BatchVertex& out = dv[nv++];
                            vst1q_f32(&out.x, p);
                            vst1_f32(&out.u, hasTex ? decodeUvS16Neon(vp + texOff) : vUvZero);
                            std::memcpy(&out.r, &constRgba, 4);
                        }
                    } else {
                        u32 v = 0u;
                        for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                            const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                            const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + posOff)));
                            float32x4_t r0 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p0), 0);
                            float32x4_t r1 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p1), 0);
                            r0 = vmlaq_lane_f32(r0, vC1, vget_low_f32(p0), 1);
                            r1 = vmlaq_lane_f32(r1, vC1, vget_low_f32(p1), 1);
                            r0 = vmlaq_lane_f32(r0, vC2, vget_high_f32(p0), 0);
                            r1 = vmlaq_lane_f32(r1, vC2, vget_high_f32(p1), 0);
                            BatchVertex& out0 = dv[nv++];
                            BatchVertex& out1 = dv[nv++];
                            vst1q_f32(&out0.x, r0);
                            vst1q_f32(&out1.x, r1);
                            if (hasTex) {
                                vst1_f32(&out0.u, decodeUvS16Neon(vp + texOff));
                                vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + texOff));
                            } else {
                                vst1_f32(&out0.u, vUvZero);
                                vst1_f32(&out1.u, vUvZero);
                            }
                            std::memcpy(&out0.r, &constRgba, 4);
                            std::memcpy(&out1.r, &constRgba, 4);
                        }
                        if (v < count) {
                            const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                            float32x4_t r = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p), 0);
                            r = vmlaq_lane_f32(r, vC1, vget_low_f32(p), 1);
                            r = vmlaq_lane_f32(r, vC2, vget_high_f32(p), 0);
                            BatchVertex& out = dv[nv++];
                            vst1q_f32(&out.x, r);
                            vst1_f32(&out.u, hasTex ? decodeUvS16Neon(vp + texOff) : vUvZero);
                            std::memcpy(&out.r, &constRgba, 4);
                        }
                    }
                } else {
                    for (u32 v = 0; v < count; v++, vp += vStride) {
                        const u8* posPtr = getPos(vp);
                        if (!posPtr) [[unlikely]] continue;
                        float px, py, pz;
                        if (c.posFastF32) {
                            px = beFloat(posPtr + 0u); py = beFloat(posPtr + 4u); pz = beFloat(posPtr + 8u);
                        } else {
                            px = readComp(posPtr, 0u, vl.posFmt, vl.posScale);
                            py = readComp(posPtr, 1u, vl.posFmt, vl.posScale);
                            pz = (vl.posComps == 3u) ? readComp(posPtr, 2u, vl.posFmt, vl.posScale) : 0.f;
                        }
                        BatchVertex& out = dv[nv++];
                        if (!c.hwMv && c.curPmValid) {
                            float32x4_t r = vmlaq_n_f32(vC3, vC0, px);
                            r = vmlaq_n_f32(r, vC1, py);
                            r = vmlaq_n_f32(r, vC2, pz);
                            vst1q_f32(&out.x, r);
                        } else {
                            out.x = px; out.y = py; out.z = pz;
                        }
                        float u = 0.f, vtc = 0.f;
                        if (c.hasTexAttr) {
                            if (const u8* tPtr = getTex(vp)) {
                                if (c.texFastF32) {
                                    u = beFloat(tPtr + 0u) * c.uMul; vtc = beFloat(tPtr + 4u) * c.vMul;
                                } else if (c.texFastS16) {
                                    u = float(s16(be16(tPtr + 0u))) * uStepS16;
                                    vtc = float(s16(be16(tPtr + 2u))) * vStepS16;
                                } else {
                                    u = readComp(tPtr, 0u, vl.texFmt[c.texSrcTc], c.texScaleS) * c.uMul;
                                    vtc = (vl.texComps[c.texSrcTc] == 2u) ? readComp(tPtr, 1u, vl.texFmt[c.texSrcTc], c.texScaleS) * c.vMul : 0.f;
                                }
                            }
                        }
                        out.u = u; out.v = vtc;
                        out.r = c.constR; out.g = c.constG; out.b = c.constB; out.a = c.constA;
                    }
                }
            } else if (c.kind == 2u) {
                if (vl.posType == 1u && c.posFastF32 && c.curPmValid && posOff + 16u <= vStride &&
                    c.hasNrmAttr && vl.nrmType == 1u && c.nrmFastF32 &&
                    (!c.hasTexAttr || (vl.texType[c.texSrcTc] == 1u && c.texFastS16))) [[likely]] {
                    const u32 nrmOff = vl.nrmOff;
                    const bool hasTex = c.hasTexAttr;
                    const u32 flCnt = c.fastLightCount;
                    const u32 dfFn = c.diffFnC;
                    const float aR0 = c.ambReg[0], aG0 = c.ambReg[1], aB0 = c.ambReg[2];
                    const float mR = c.mulR, mG = c.mulG, mB = c.mulB;
                    const float adR = c.addR, adG = c.addG, adB = c.addB;
                    const u8 fixA = c.fixedA;
                    const float lx0 = c.flx[0], ly0 = c.fly[0], lz0 = c.flz[0];
                    const float lr0 = c.flr[0], lg0 = c.flg[0], lb0 = c.flb[0];
                    const float lx1 = c.flx[1], ly1 = c.fly[1], lz1 = c.flz[1];
                    const float lr1 = c.flr[1], lg1 = c.flg[1], lb1 = c.flb[1];
                    for (u32 v = 0; v < count; v++, vp += vStride) {
                        const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                        float32x4_t r = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p), 0);
                        r = vmlaq_lane_f32(r, vC1, vget_low_f32(p), 1);
                        r = vmlaq_lane_f32(r, vC2, vget_high_f32(p), 0);
                        BatchVertex& out = dv[nv++];
                        vst1q_f32(&out.x, r);

                        const u8* nPtr = vp + nrmOff;
                        const float nx = beFloat(nPtr + 0u), ny = beFloat(nPtr + 4u), nz = beFloat(nPtr + 8u);
                        const float inv = fastInvSqrt(nx * nx + ny * ny + nz * nz);
                        const float unx = nx * inv, uny = ny * inv, unz = nz * inv;

                        float ar = aR0, ag = aG0, ab = aB0;
                        if (flCnt >= 1u) {
                            float d0 = 1.f;
                            if (dfFn == 2u) { const float dt = unx * lx0 + uny * ly0 + unz * lz0; d0 = dt > 0.f ? dt : 0.f; }
                            else if (dfFn == 1u) d0 = unx * lx0 + uny * ly0 + unz * lz0;
                            ar += lr0 * d0; ag += lg0 * d0; ab += lb0 * d0;
                            if (flCnt >= 2u) {
                                float d1 = 1.f;
                                if (dfFn == 2u) { const float dt = unx * lx1 + uny * ly1 + unz * lz1; d1 = dt > 0.f ? dt : 0.f; }
                                else if (dfFn == 1u) d1 = unx * lx1 + uny * ly1 + unz * lz1;
                                ar += lr1 * d1; ag += lg1 * d1; ab += lb1 * d1;
                            }
                        }
                        vst1_f32(&out.u, hasTex ? decodeUvS16Neon(vp + texOff) : vUvZero);
                        out.r = clampU8(std::clamp(ar, 0.f, 1.f) * mR + adR);
                        out.g = clampU8(std::clamp(ag, 0.f, 1.f) * mG + adG);
                        out.b = clampU8(std::clamp(ab, 0.f, 1.f) * mB + adB);
                        out.a = fixA;
                    }
                } else {
                    const u32 nrmArrOff = s_ren.arrayBase[1] & 0x01FFFFFFu;
                    const u32 nrmArrStride = s_ren.arrayStride[1];
                    const u8* const nrmArrBase = memBase + nrmArrOff;
                    const u32 nrmMaxIdx = (vl.nrmType >= 2u && nrmArrStride > 0u && nrmArrOff + vl.nrmElemBytes <= kHostMemSize)
                                              ? ((kHostMemSize - nrmArrOff - vl.nrmElemBytes) / nrmArrStride)
                                              : 0u;
                    for (u32 v = 0; v < count; v++, vp += vStride) {
                        const u8* posPtr = getPos(vp);
                        if (!posPtr) [[unlikely]] continue;
                        float px, py, pz;
                        if (c.posFastF32) {
                            px = beFloat(posPtr + 0u); py = beFloat(posPtr + 4u); pz = beFloat(posPtr + 8u);
                        } else {
                            px = readComp(posPtr, 0u, vl.posFmt, vl.posScale);
                            py = readComp(posPtr, 1u, vl.posFmt, vl.posScale);
                            pz = (vl.posComps == 3u) ? readComp(posPtr, 2u, vl.posFmt, vl.posScale) : 0.f;
                        }
                        BatchVertex& out = dv[nv++];
                        if (c.curPmValid) {
                            float32x4_t r = vmlaq_n_f32(vC3, vC0, px);
                            r = vmlaq_n_f32(r, vC1, py);
                            r = vmlaq_n_f32(r, vC2, pz);
                            vst1q_f32(&out.x, r);
                        } else {
                            out.x = px; out.y = py; out.z = pz;
                        }
                        float unx = 0.f, uny = 0.f, unz = 1.f;
                        if (c.hasNrmAttr) {
                            const u8* nPtr = nullptr;
                            if (vl.nrmType == 1u) nPtr = vp + vl.nrmOff;
                            else {
                                const u32 idx = (vl.nrmType == 3u) ? u32(be16(vp + vl.nrmOff)) : u32(vp[vl.nrmOff]);
                                if (idx <= nrmMaxIdx) nPtr = nrmArrBase + idx * nrmArrStride;
                            }
                            if (nPtr) {
                                float nx, ny, nz;
                                if (c.nrmFastF32) {
                                    nx = beFloat(nPtr + 0u); ny = beFloat(nPtr + 4u); nz = beFloat(nPtr + 8u);
                                } else {
                                    nx = readComp(nPtr, 0u, vl.nrmFmt, vl.nrmScale);
                                    ny = readComp(nPtr, 1u, vl.nrmFmt, vl.nrmScale);
                                    nz = readComp(nPtr, 2u, vl.nrmFmt, vl.nrmScale);
                                }
                                const float inv = fastInvSqrt(nx * nx + ny * ny + nz * nz);
                                unx = nx * inv; uny = ny * inv; unz = nz * inv;
                            }
                        }
                        float ar = c.ambReg[0], ag = c.ambReg[1], ab = c.ambReg[2];
                        for (u32 k = 0; k < c.fastLightCount; k++) {
                            float diff = 1.f;
                            if (c.diffFnC == 1u) diff = unx * c.flx[k] + uny * c.fly[k] + unz * c.flz[k];
                            else if (c.diffFnC == 2u) diff = std::max(0.f, unx * c.flx[k] + uny * c.fly[k] + unz * c.flz[k]);
                            ar += c.flr[k] * diff; ag += c.flg[k] * diff; ab += c.flb[k] * diff;
                        }
                        float u = 0.f, vtc = 0.f;
                        if (c.hasTexAttr) {
                            if (const u8* tPtr = getTex(vp)) {
                                if (c.texFastF32) {
                                    u = beFloat(tPtr + 0u) * c.uMul; vtc = beFloat(tPtr + 4u) * c.vMul;
                                } else if (c.texFastS16) {
                                    u = float(s16(be16(tPtr + 0u))) * uStepS16;
                                    vtc = float(s16(be16(tPtr + 2u))) * vStepS16;
                                } else {
                                    u = readComp(tPtr, 0u, vl.texFmt[c.texSrcTc], c.texScaleS) * c.uMul;
                                    vtc = (vl.texComps[c.texSrcTc] == 2u) ? readComp(tPtr, 1u, vl.texFmt[c.texSrcTc], c.texScaleS) * c.vMul : 0.f;
                                }
                            }
                        }
                        out.u = u; out.v = vtc;
                        out.r = clampU8(std::clamp(ar, 0.f, 1.f) * c.mulR + c.addR);
                        out.g = clampU8(std::clamp(ag, 0.f, 1.f) * c.mulG + c.addG);
                        out.b = clampU8(std::clamp(ab, 0.f, 1.f) * c.mulB + c.addB);
                        out.a = c.fixedA;
                    }
                }
            } else if (c.kind == 4u) {
                // Wave 34: SGX543 GPU-lit consecutive-strip cache (0 matrix mul, 0 CPU lighting, pure NEON!)
                if (vl.posType == 1u && c.posFastF32 && posOff + 16u <= vStride &&
                    vl.nrmType == 1u && c.nrmFastF32 &&
                    (!c.hasTexAttr || (vl.texType[c.texSrcTc] == 1u && c.texFastS16))) [[likely]] {
                    const u32 nrmOff = vl.nrmOff;
                    const bool hasTex = c.hasTexAttr;
                    u32 v = 0u;
                    for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                        const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                        const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + posOff)));
                        const float32x4_t n0 = loadBeF32x3(vp + nrmOff);
                        const float32x4_t n1 = loadBeF32x3(vp + vStride + nrmOff);
                        const uint32x2_t nPk = packNrm8PairNeon(n0, n1);
                        BatchVertex& out0 = dv[nv++];
                        BatchVertex& out1 = dv[nv++];
                        vst1q_f32(&out0.x, p0);
                        vst1q_f32(&out1.x, p1);
                        if (hasTex) {
                            vst1_f32(&out0.u, decodeUvS16Neon(vp + texOff));
                            vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + texOff));
                        } else {
                            vst1_f32(&out0.u, vUvZero);
                            vst1_f32(&out1.u, vUvZero);
                        }
                        vst1_lane_u32(reinterpret_cast<uint32_t*>(&out0.r), nPk, 0);
                        vst1_lane_u32(reinterpret_cast<uint32_t*>(&out1.r), nPk, 1);
                    }
                    if (v < count) {
                        const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                        const float32x4_t n = loadBeF32x3(vp + nrmOff);
                        const uint32x2_t nPk = packNrm8PairNeon(n, n);
                        BatchVertex& out = dv[nv++];
                        vst1q_f32(&out.x, p);
                        vst1_f32(&out.u, hasTex ? decodeUvS16Neon(vp + texOff) : vUvZero);
                        vst1_lane_u32(reinterpret_cast<uint32_t*>(&out.r), nPk, 0);
                    }
                } else {
                    const u32 nrmArrOff = s_ren.arrayBase[1] & 0x01FFFFFFu;
                    const u32 nrmArrStride = s_ren.arrayStride[1];
                    const u8* const nrmArrBase = memBase + nrmArrOff;
                    const u32 nrmMaxIdx = (vl.nrmType >= 2u && nrmArrStride > 0u && nrmArrOff + vl.nrmElemBytes <= kHostMemSize)
                                              ? ((kHostMemSize - nrmArrOff - vl.nrmElemBytes) / nrmArrStride)
                                              : 0u;
                    auto packNrm8Local = [](float x) -> u8 {
                        const int iv = int(x * 127.f);
                        return u8(s8(iv < -127 ? -127 : (iv > 127 ? 127 : iv)));
                    };
                    for (u32 v = 0; v < count; v++, vp += vStride) {
                        const u8* posPtr = getPos(vp);
                        if (!posPtr) [[unlikely]] continue;
                        float px, py, pz;
                        if (c.posFastF32) {
                            px = beFloat(posPtr + 0u); py = beFloat(posPtr + 4u); pz = beFloat(posPtr + 8u);
                        } else {
                            px = readComp(posPtr, 0u, vl.posFmt, vl.posScale);
                            py = readComp(posPtr, 1u, vl.posFmt, vl.posScale);
                            pz = (vl.posComps == 3u) ? readComp(posPtr, 2u, vl.posFmt, vl.posScale) : 0.f;
                        }
                        u8 nx8 = 0u, ny8 = 0u, nz8 = 127u;
                        const u8* nPtr = nullptr;
                        if (vl.nrmType == 1u) nPtr = vp + vl.nrmOff;
                        else if (vl.nrmType >= 2u) {
                            const u32 idx = (vl.nrmType == 3u) ? u32(be16(vp + vl.nrmOff)) : u32(vp[vl.nrmOff]);
                            if (idx <= nrmMaxIdx) nPtr = nrmArrBase + idx * nrmArrStride;
                        }
                        if (nPtr) {
                            if (c.nrmFastS8) {
                                nx8 = nPtr[0]; ny8 = nPtr[1]; nz8 = nPtr[2];
                            } else if (c.nrmFastF32) {
                                const float nx = beFloat(nPtr + 0u), ny = beFloat(nPtr + 4u), nz = beFloat(nPtr + 8u);
                                const float inv = fastInvSqrt(nx * nx + ny * ny + nz * nz);
                                nx8 = packNrm8Local(nx * inv); ny8 = packNrm8Local(ny * inv); nz8 = packNrm8Local(nz * inv);
                            } else {
                                const float nx = readComp(nPtr, 0u, vl.nrmFmt, vl.nrmScale);
                                const float ny = readComp(nPtr, 1u, vl.nrmFmt, vl.nrmScale);
                                const float nz = readComp(nPtr, 2u, vl.nrmFmt, vl.nrmScale);
                                const float inv = fastInvSqrt(nx * nx + ny * ny + nz * nz);
                                nx8 = packNrm8Local(nx * inv); ny8 = packNrm8Local(ny * inv); nz8 = packNrm8Local(nz * inv);
                            }
                        }
                        float u = 0.f, vtc = 0.f;
                        if (c.hasTexAttr) {
                            if (const u8* tPtr = getTex(vp)) {
                                if (c.texFastF32) {
                                    u = beFloat(tPtr + 0u); vtc = beFloat(tPtr + 4u);
                                } else if (c.texFastS16) {
                                    u = float(s16(be16(tPtr + 0u))) * c.texScaleS;
                                    vtc = float(s16(be16(tPtr + 2u))) * c.texScaleS;
                                } else {
                                    u = readComp(tPtr, 0u, vl.texFmt[c.texSrcTc], c.texScaleS);
                                    vtc = (vl.texComps[c.texSrcTc] == 2u) ? readComp(tPtr, 1u, vl.texFmt[c.texSrcTc], c.texScaleS) : 0.f;
                                }
                            }
                        }
                        dv[nv++] = BatchVertex{px, py, pz, u, vtc, nx8, ny8, nz8, 0u};
                    }
                }
            } else {
                if (vl.posType == 1u && c.posFastF32 && (c.hwMv || c.curPmValid) && posOff + 16u <= vStride &&
                    c.clrType == 1u && c.clrFmt == 5u &&
                    (!c.hasTexAttr || (vl.texType[c.texSrcTc] == 1u && c.texFastS16))) [[likely]] {
                    const u32 clrOff = c.clrOff;
                    const bool hasTex = c.hasTexAttr;
                    if (c.rawRgba8) {
                        if (c.hwMv) {
                            u32 v = 0u;
                            for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                                const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                                const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + posOff)));
                                BatchVertex& out0 = dv[nv++];
                                BatchVertex& out1 = dv[nv++];
                                vst1q_f32(&out0.x, p0);
                                vst1q_f32(&out1.x, p1);
                                if (hasTex) {
                                    vst1_f32(&out0.u, decodeUvS16Neon(vp + texOff));
                                    vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + texOff));
                                } else {
                                    vst1_f32(&out0.u, vUvZero);
                                    vst1_f32(&out1.u, vUvZero);
                                }
                                std::memcpy(&out0.r, vp + clrOff, 4);
                                std::memcpy(&out1.r, vp + vStride + clrOff, 4);
                            }
                            if (v < count) {
                                const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                                BatchVertex& out = dv[nv++];
                                vst1q_f32(&out.x, p);
                                vst1_f32(&out.u, hasTex ? decodeUvS16Neon(vp + texOff) : vUvZero);
                                std::memcpy(&out.r, vp + clrOff, 4);
                            }
                        } else {
                            u32 v = 0u;
                            for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                                const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                                const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + posOff)));
                                float32x4_t r0 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p0), 0);
                                float32x4_t r1 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p1), 0);
                                r0 = vmlaq_lane_f32(r0, vC1, vget_low_f32(p0), 1);
                                r1 = vmlaq_lane_f32(r1, vC1, vget_low_f32(p1), 1);
                                r0 = vmlaq_lane_f32(r0, vC2, vget_high_f32(p0), 0);
                                r1 = vmlaq_lane_f32(r1, vC2, vget_high_f32(p1), 0);
                                BatchVertex& out0 = dv[nv++];
                                BatchVertex& out1 = dv[nv++];
                                vst1q_f32(&out0.x, r0);
                                vst1q_f32(&out1.x, r1);
                                if (hasTex) {
                                    vst1_f32(&out0.u, decodeUvS16Neon(vp + texOff));
                                    vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + texOff));
                                } else {
                                    vst1_f32(&out0.u, vUvZero);
                                    vst1_f32(&out1.u, vUvZero);
                                }
                                std::memcpy(&out0.r, vp + clrOff, 4);
                                std::memcpy(&out1.r, vp + vStride + clrOff, 4);
                            }
                            if (v < count) {
                                const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                                float32x4_t r = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p), 0);
                                r = vmlaq_lane_f32(r, vC1, vget_low_f32(p), 1);
                                r = vmlaq_lane_f32(r, vC2, vget_high_f32(p), 0);
                                BatchVertex& out = dv[nv++];
                                vst1q_f32(&out.x, r);
                                vst1_f32(&out.u, hasTex ? decodeUvS16Neon(vp + texOff) : vUvZero);
                                std::memcpy(&out.r, vp + clrOff, 4);
                            }
                        }
                    } else {
                        // Wave 34: Pure-NEON tinted/biased RGBA8 path (catches all !rawRgba8 chunk strips!)
                        const float mArr[4] = {
                            (c.matFromVtxC && c.useRasRgb) ? c.mulR : 0.f,
                            (c.matFromVtxC && c.useRasRgb) ? c.mulG : 0.f,
                            (c.matFromVtxC && c.useRasRgb) ? c.mulB : 0.f,
                            (c.matFromVtxA && c.useRasA)   ? c.mulA : 0.f,
                        };
                        const float aArr[4] = {
                            (c.matFromVtxC && c.useRasRgb) ? (c.addR * 255.f + 0.5f) : (float(c.defR) + 0.5f),
                            (c.matFromVtxC && c.useRasRgb) ? (c.addG * 255.f + 0.5f) : (float(c.defG) + 0.5f),
                            (c.matFromVtxC && c.useRasRgb) ? (c.addB * 255.f + 0.5f) : (float(c.defB) + 0.5f),
                            (c.matFromVtxA && c.useRasA)   ? 0.5f                    : (float(c.defA) + 0.5f),
                        };
                        const float32x4_t vMul = vld1q_f32(mArr);
                        const float32x4_t vAdd = vld1q_f32(aArr);
                        if (c.hwMv) {
                            u32 v = 0u;
                            for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                                const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                                const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + posOff)));
                                const uint32x2_t cPk = tintRgba8PairNeon(vp + clrOff, vp + vStride + clrOff, vMul, vAdd);
                                BatchVertex& out0 = dv[nv++];
                                BatchVertex& out1 = dv[nv++];
                                vst1q_f32(&out0.x, p0);
                                vst1q_f32(&out1.x, p1);
                                if (hasTex) {
                                    vst1_f32(&out0.u, decodeUvS16Neon(vp + texOff));
                                    vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + texOff));
                                } else {
                                    vst1_f32(&out0.u, vUvZero);
                                    vst1_f32(&out1.u, vUvZero);
                                }
                                vst1_lane_u32(reinterpret_cast<uint32_t*>(&out0.r), cPk, 0);
                                vst1_lane_u32(reinterpret_cast<uint32_t*>(&out1.r), cPk, 1);
                            }
                            if (v < count) {
                                const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                                const uint32x2_t cPk = tintRgba8PairNeon(vp + clrOff, vp + clrOff, vMul, vAdd);
                                BatchVertex& out = dv[nv++];
                                vst1q_f32(&out.x, p);
                                vst1_f32(&out.u, hasTex ? decodeUvS16Neon(vp + texOff) : vUvZero);
                                vst1_lane_u32(reinterpret_cast<uint32_t*>(&out.r), cPk, 0);
                            }
                        } else {
                            u32 v = 0u;
                            for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                                const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                                const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + posOff)));
                                float32x4_t r0 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p0), 0);
                                float32x4_t r1 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p1), 0);
                                r0 = vmlaq_lane_f32(r0, vC1, vget_low_f32(p0), 1);
                                r1 = vmlaq_lane_f32(r1, vC1, vget_low_f32(p1), 1);
                                r0 = vmlaq_lane_f32(r0, vC2, vget_high_f32(p0), 0);
                                r1 = vmlaq_lane_f32(r1, vC2, vget_high_f32(p1), 0);
                                const uint32x2_t cPk = tintRgba8PairNeon(vp + clrOff, vp + vStride + clrOff, vMul, vAdd);
                                BatchVertex& out0 = dv[nv++];
                                BatchVertex& out1 = dv[nv++];
                                vst1q_f32(&out0.x, r0);
                                vst1q_f32(&out1.x, r1);
                                if (hasTex) {
                                    vst1_f32(&out0.u, decodeUvS16Neon(vp + texOff));
                                    vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + texOff));
                                } else {
                                    vst1_f32(&out0.u, vUvZero);
                                    vst1_f32(&out1.u, vUvZero);
                                }
                                vst1_lane_u32(reinterpret_cast<uint32_t*>(&out0.r), cPk, 0);
                                vst1_lane_u32(reinterpret_cast<uint32_t*>(&out1.r), cPk, 1);
                            }
                            if (v < count) {
                                const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + posOff)));
                                float32x4_t r = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p), 0);
                                r = vmlaq_lane_f32(r, vC1, vget_low_f32(p), 1);
                                r = vmlaq_lane_f32(r, vC2, vget_high_f32(p), 0);
                                const uint32x2_t cPk = tintRgba8PairNeon(vp + clrOff, vp + clrOff, vMul, vAdd);
                                BatchVertex& out = dv[nv++];
                                vst1q_f32(&out.x, r);
                                vst1_f32(&out.u, hasTex ? decodeUvS16Neon(vp + texOff) : vUvZero);
                                vst1_lane_u32(reinterpret_cast<uint32_t*>(&out.r), cPk, 0);
                            }
                        }
                    }
                } else {
                    const u32 clrArrOff = s_ren.arrayBase[c.clrArr] & 0x01FFFFFFu;
                    const u32 clrArrStride = s_ren.arrayStride[c.clrArr];
                    const u8* const clrArrBase = memBase + clrArrOff;
                    const u32 clrMaxIdx = (c.clrType >= 2u && clrArrStride > 0u && clrArrOff + c.clrElemBytes <= kHostMemSize)
                                              ? ((kHostMemSize - clrArrOff - c.clrElemBytes) / clrArrStride)
                                              : 0u;
                    for (u32 v = 0; v < count; v++, vp += vStride) {
                        const u8* posPtr = getPos(vp);
                        if (!posPtr) [[unlikely]] continue;
                        float px, py, pz;
                        if (c.posFastF32) {
                            px = beFloat(posPtr + 0u); py = beFloat(posPtr + 4u); pz = beFloat(posPtr + 8u);
                        } else {
                            px = readComp(posPtr, 0u, vl.posFmt, vl.posScale);
                            py = readComp(posPtr, 1u, vl.posFmt, vl.posScale);
                            pz = (vl.posComps == 3u) ? readComp(posPtr, 2u, vl.posFmt, vl.posScale) : 0.f;
                        }
                        BatchVertex& out = dv[nv++];
                        if (!c.hwMv && c.curPmValid) {
                            float32x4_t r = vmlaq_n_f32(vC3, vC0, px);
                            r = vmlaq_n_f32(r, vC1, py);
                            r = vmlaq_n_f32(r, vC2, pz);
                            vst1q_f32(&out.x, r);
                        } else {
                            out.x = px; out.y = py; out.z = pz;
                        }
                        u8 vR = c.defR, vG = c.defG, vB = c.defB, vA = c.defA;
                        const u8* cPtr = nullptr;
                        if (c.clrType == 1u) cPtr = vp + c.clrOff;
                        else {
                            const u32 idx = (c.clrType == 3u) ? u32(be16(vp + c.clrOff)) : u32(vp[c.clrOff]);
                            if (idx <= clrMaxIdx) cPtr = clrArrBase + idx * clrArrStride;
                        }
                        if (cPtr) {
                            if (c.rawRgba8) {
                                vR = cPtr[0]; vG = cPtr[1]; vB = cPtr[2]; vA = cPtr[3];
                            } else {
                                float vc[4];
                                readGxColor(cPtr, c.clrFmt, vc);
                                if (c.matFromVtxC && c.useRasRgb) {
                                    vR = clampU8(vc[0] * c.mulR + c.addR);
                                    vG = clampU8(vc[1] * c.mulG + c.addG);
                                    vB = clampU8(vc[2] * c.mulB + c.addB);
                                }
                                if (c.matFromVtxA && c.useRasA) vA = clampU8(vc[3] * c.mulA);
                            }
                        }
                        float u = 0.f, vtc = 0.f;
                        if (c.hasTexAttr) {
                            if (const u8* tPtr = getTex(vp)) {
                                if (c.texFastF32) {
                                    u = beFloat(tPtr + 0u) * c.uMul; vtc = beFloat(tPtr + 4u) * c.vMul;
                                } else if (c.texFastS16) {
                                    u = float(s16(be16(tPtr + 0u))) * uStepS16;
                                    vtc = float(s16(be16(tPtr + 2u))) * vStepS16;
                                } else {
                                    u = readComp(tPtr, 0u, vl.texFmt[c.texSrcTc], c.texScaleS) * c.uMul;
                                    vtc = (vl.texComps[c.texSrcTc] == 2u) ? readComp(tPtr, 1u, vl.texFmt[c.texSrcTc], c.texScaleS) * c.vMul : 0.f;
                                }
                            }
                        }
                        out.u = u; out.v = vtc;
                        out.r = vR; out.g = vG; out.b = vB; out.a = vA;
                    }
                }
            }
            if (nv < count) s_curPrep->verts.resize(vInsertBase + nv);
            const size_t nIdx = triIdxCount(prim, nv);
            if (nv == 0u || nIdx == 0u) {
                if (nv > 0u) s_curPrep->verts.resize(vInsertBase);
                return true;
            }
            const u16 idxBase = s_batchAbsIdx ? u16(s_batchStartVert + s_batchVertCount) : u16(s_batchVertCount);
            appendPrimIndices(s_curPrep->indices, idxBase, nv, prim);
            s_batchVertCount += u32(nv);
            s_batchIdxCount += u32(nIdx);
            s_curPrep->vertCount += nv;
            s_batchFscPrims++;
            vtxPathAdd(VP_FSC, nv);
            return true;
        }
    }

    // Resolve TEV plan & texture
    c2set(C2_SETUP);
    if (s_ren.tevDirty) {
        s_ren.cachedTev = analyzeTev(s_ren);
        s_ren.tevDirty = false;
    }
    const TevEvalPlan& tev = s_ren.cachedTev;
    u32 texW = 1, texH = 1;
    u16 texSlot = 0;
    if (tev.useTex) {
        const int tm = tev.texMap & 7;
        if (s_ren.texMapValid[tm]) {
            texSlot = s_ren.texMapSlot[tm];
            texW = s_ren.texMapW[tm];
            texH = s_ren.texMapH[tm];
        } else {
            texSlot = getOrCreateTexture(tm, texW, texH);
            s_ren.texMapSlot[tm] = texSlot;
            s_ren.texMapW[tm] = texW;
            s_ren.texMapH[tm] = texH;
            s_ren.texMapValid[tm] = true;
        }
    }

    // Check whether this draw uses Ninja's 2D sprite matrix under perspective projection
    const u32 firstMtxIdx = vl.hasPmIdx ? (data[0] & 0x3Fu) : (s_ren.cpMtxA & 0x3Fu);
    const bool ninja2D = (s_ren.xf[0x1026u] == 0u) && isNinja2DMatrix(s_ren, firstMtxIdx * 4u);

    // Precompute XF color channel 0/1 & lighting state
    const int chan = tev.colorChan;
    const u32 colCtrl = (chan >= 0) ? s_ren.xf[0x100Eu + u32(chan)] : 0u;
    const u32 alpCtrl = (chan >= 0) ? s_ren.xf[0x1010u + u32(chan)] : 0u;
    const bool matFromVtxC = (colCtrl & 1u) != 0;
    const bool lightEnC = ((colCtrl >> 1) & 1u) != 0;
    const bool ambFromVtxC = ((colCtrl >> 6) & 1u) != 0;
    const u32 diffFnC = (colCtrl >> 7) & 3u;
    const bool attenEnC = ((colCtrl >> 9) & 1u) != 0;
    const bool attenSpotC = ((colCtrl >> 10) & 1u) != 0;
    const u32 lightMaskC = lightEnC ? (((colCtrl >> 2) & 0xFu) | (((colCtrl >> 11) & 0xFu) << 4)) : 0u;

    const bool matFromVtxA = (alpCtrl & 1u) != 0;
    const bool lightEnA = ((alpCtrl >> 1) & 1u) != 0;
    const u32 lightMaskA = lightEnA ? (((alpCtrl >> 2) & 0xFu) | (((alpCtrl >> 11) & 0xFu) << 4)) : 0u;

    float matReg[4] = {1.f, 1.f, 1.f, 1.f};
    float ambReg[4] = {0.f, 0.f, 0.f, 1.f};
    if (chan >= 0) {
        unpackXfColor(s_ren.xf[0x100Cu + u32(chan)], matReg);
        unpackXfColor(s_ren.xf[0x100Au + u32(chan)], ambReg);
    }

    const u32 needLightMask = lightMaskC | lightMaskA;
    if (needLightMask && (s_ren.lightsDirty || (s_ren.cachedLightMask & needLightMask) != needLightMask)) {
        loadLightPrecomp(s_ren, needLightMask, s_ren.cachedLights);
        s_ren.cachedLightMask = needLightMask;
        s_ren.lightsDirty = false;
    }
    const LightPrecomp& lights = s_ren.cachedLights;

    u32 curPmIdx = s_ren.cpMtxA & 0x3Fu;
    float pm0 = 1.f, pm1 = 0.f, pm2 = 0.f, pm3 = 0.f;
    float pm4 = 0.f, pm5 = 1.f, pm6 = 0.f, pm7 = 0.f;
    float pm8 = 0.f, pm9 = 0.f, pm10 = 1.f, pm11 = 0.f;
    float nm0 = 1.f, nm1 = 0.f, nm2 = 0.f;
    float nm3 = 0.f, nm4 = 1.f, nm5 = 0.f;
    float nm6 = 0.f, nm7 = 0.f, nm8 = 1.f;
    bool curPmValid = false, curNmValid = false;
    auto loadPmNm = [&](u32 pmIdx) {
        const u32 m = pmIdx * 4u;
        curPmValid = (m + 11u < 0x100u);
        if (curPmValid) {
            pm0 = s_ren.xff(m + 0u);  pm1 = s_ren.xff(m + 1u);  pm2 = s_ren.xff(m + 2u);   pm3 = s_ren.xff(m + 3u);
            pm4 = s_ren.xff(m + 4u);  pm5 = s_ren.xff(m + 5u);  pm6 = s_ren.xff(m + 6u);   pm7 = s_ren.xff(m + 7u);
            pm8 = s_ren.xff(m + 8u);  pm9 = s_ren.xff(m + 9u);  pm10 = s_ren.xff(m + 10u); pm11 = s_ren.xff(m + 11u);
        }
        const u32 nm = 0x400u + pmIdx * 3u;
        curNmValid = lightMaskC && (nm + 8u < 0x460u);
        if (curNmValid) {
            nm0 = s_ren.xff(nm + 0u); nm1 = s_ren.xff(nm + 1u); nm2 = s_ren.xff(nm + 2u);
            nm3 = s_ren.xff(nm + 3u); nm4 = s_ren.xff(nm + 4u); nm5 = s_ren.xff(nm + 5u);
            nm6 = s_ren.xff(nm + 6u); nm7 = s_ren.xff(nm + 7u); nm8 = s_ren.xff(nm + 8u);
        }
    };
    loadPmNm(curPmIdx);

    // Build target GL pipeline state using cached base state + hardware GL_MODELVIEW when beneficial
    const bool movieStretch = s_prepMovieStretch;
    if (s_ren.pipeDirty || s_ren.cachedPipeWs != widescreen || s_ren.cachedPipeN2d != ninja2D ||
        s_ren.cachedPipeMovie != movieStretch) {
        buildPipelineStateBase(s_ren, widescreen, ninja2D, s_ren.cachedPipe, movieStretch);
        s_ren.cachedPipeWs = widescreen;
        s_ren.cachedPipeN2d = ninja2D;
        s_ren.cachedPipeMovie = movieStretch;
        s_ren.pipeDirty = false;
    }
    GlPipelineState targetState = s_ren.cachedPipe;
    targetState.textured = tev.useTex && (texSlot != 0);
    targetState.texId = targetState.textured ? GLuint(texSlot) : 0;
    targetState.texEnvMode = tev.texEnvMode;

    // Wave 26/28: for cached display lists on CG shaders, lower hardware-MV threshold to 4 vertices
    // so 4-7 vertex stage strips also run on GPU and merge with neighboring 8+ vertex strips into
    // a single draw call instead of breaking batching on hasMv flips.
    // Wave 34: for consecutive immediate GX_TRIANGLESTRIP commands sharing the same opcode/state
    // (multiStripHint from 1-byte FIFO lookahead), also lower threshold to 3 vertices so chunk
    // models run 100% of matrix transforms and lighting on SGX543 without splitting single quads.
    const u32 peekClrType = (chan == 1) ? vl.clr1Type : vl.clr0Type;
    const bool peekNeedVtxClr = (tev.useRasRgb || tev.useRasA) && (chan >= 0) &&
                                (matFromVtxC || ambFromVtxC || matFromVtxA) && (peekClrType != 0u);
    const bool allowMultiHwMv = s_cgReady && multiStripHint &&
                                (lightMaskC == 0u ||
                                 (s_fastLighting && !lightEnA && !peekNeedVtxClr && vl.nrmType != 0u && tev.useRasRgb));
    const u32 hwMvMinVerts = allowMultiHwMv ? 3u : ((s_cgReady && inDl) ? 4u : 48u);
    const bool useHwMv = !vl.hasPmIdx && curPmValid && (prim != 0xB8u) && (count >= hwMvMinVerts) && (s_fastLighting || lightMaskC == 0u);
    if (useHwMv) {
        targetState.hasMv = true;
        targetState.mv[0] = pm0;  targetState.mv[4] = pm1;  targetState.mv[8]  = pm2;  targetState.mv[12] = pm3;
        targetState.mv[1] = pm4;  targetState.mv[5] = pm5;  targetState.mv[9]  = pm6;  targetState.mv[13] = pm7;
        targetState.mv[2] = pm8;  targetState.mv[6] = pm9;  targetState.mv[10] = pm10; targetState.mv[14] = pm11;
        targetState.mv[3] = 0.f;  targetState.mv[7] = 0.f;  targetState.mv[11] = 0.f;  targetState.mv[15] = 1.f;
    } else {
        targetState.hasMv = false;
    }
    // Wave 27: expand GX_POINTS (0xB8, e.g. njDrawPoint3D sparks) into screen-aligned 2-triangle
    // quads in eye space rather than emitting GL_POINTS (SceGxm Cg vertex shader lacks : PSIZE,
    // causing ~40x40 salmon-orange square artifacts on board sparks & laser hits).
    if (prim == 0xB8u) targetState.cullEnable = false;
    targetState.gpuLit = false;
    targetState.uvScaleS = 1.f;
    targetState.uvScaleT = 1.f;

    const GLenum glMode = (prim == 0xA8u || prim == 0xB0u) ? GL_LINES : GL_TRIANGLES;
    const bool isTriPrim = (prim == 0x80u || prim == 0x88u || prim == 0x90u || prim == 0x98u || prim == 0xA0u);

    struct FastLight {
        float lx, ly, lz;
        float r, g, b;
    };
    FastLight fastLights[2]{};
    u32 fastLightCount = 0;
    const bool useFastLit = s_fastLighting && (lightMaskC != 0u);
    if (useFastLit) {
        for (u32 li = 0; li < 8u && fastLightCount < 2u; li++) {
            if (!(lightMaskC & (1u << li))) continue;
            float lx = lights.pos[li][0] - pm3;
            float ly = lights.pos[li][1] - pm7;
            float lz = lights.pos[li][2] - pm11;
            const float d2 = lx * lx + ly * ly + lz * lz;
            const float invD = fastInvSqrt(d2);
            lx *= invD; ly *= invD; lz *= invD;
            float w = 1.f;
            if (attenEnC && attenSpotC) {
                const float cosA = std::max(0.f, -(lx * lights.dir[li][0] + ly * lights.dir[li][1] + lz * lights.dir[li][2]));
                const float fa = std::max(0.f, lights.cosAttn[li][0] + lights.cosAttn[li][1] * cosA + lights.cosAttn[li][2] * cosA * cosA);
                const float dist = (invD > 0.f) ? (d2 * invD) : 0.f;
                const float denom = lights.distAttn[li][0] + lights.distAttn[li][1] * dist + lights.distAttn[li][2] * d2;
                w = (denom > 1e-6f) ? (fa / denom) : fa;
            }
            if (!vl.hasPmIdx && curNmValid) {
                // Transform eye-space light direction ONCE into object space (NM^T * L_eye)
                const float olx = nm0 * lx + nm3 * ly + nm6 * lz;
                const float oly = nm1 * lx + nm4 * ly + nm7 * lz;
                const float olz = nm2 * lx + nm5 * ly + nm8 * lz;
                const float invO = fastInvSqrt(olx * olx + oly * oly + olz * olz);
                lx = olx * invO;
                ly = oly * invO;
                lz = olz * invO;
            }
            fastLights[fastLightCount++] = {lx, ly, lz, lights.color[li][0] * w, lights.color[li][1] * w, lights.color[li][2] * w};
        }
    }

    // Precompute texgen state for primary texcoord
    const int tcIdx = tev.texCoord & 7;
    const u32 texGen = s_ren.xf[0x1040u + u32(tcIdx)];
    const u32 tgProj = (texGen >> 1) & 1u;
    const u32 tgSrcRow = (texGen >> 7) & 0x1Fu;
    const bool dualTexEn = (s_ren.xf[0x1012u] & 1u) != 0;
    const u32 dualTexReg = s_ren.xf[0x1050u + u32(tcIdx)];
    const u32 dualMtxIdx = dualTexReg & 0x3Fu;
    const bool dualNorm = ((dualTexReg >> 8) & 1u) != 0;
    // Wave 14: the generic decode applies the post-transform only below index 61 (GX_PTIDENTITY is
    // 61), so an enabled dual transform with PTIDENTITY was already a no-op there. Only an active one
    // must keep a draw off the fast paths (SA2B enables dual transform with PTIDENTITY on nearly
    // every draw: ~96 % of the generic vertices in Wave 13). A post matrix that is numerically the
    // 3x4 identity, without normalisation, is a no-op too.
    bool dualActive = dualTexEn && dualMtxIdx < 61u;
    if (dualActive && !dualNorm) {
        const u32 dm = 0x500u + dualMtxIdx * 4u;
        if (dm + 11u < 0x600u &&
            s_ren.xff(dm + 0u) == 1.f && s_ren.xff(dm + 1u) == 0.f && s_ren.xff(dm + 2u) == 0.f && s_ren.xff(dm + 3u) == 0.f &&
            s_ren.xff(dm + 4u) == 0.f && s_ren.xff(dm + 5u) == 1.f && s_ren.xff(dm + 6u) == 0.f && s_ren.xff(dm + 7u) == 0.f &&
            s_ren.xff(dm + 8u) == 0.f && s_ren.xff(dm + 9u) == 0.f && s_ren.xff(dm + 10u) == 1.f && s_ren.xff(dm + 11u) == 0.f) {
            dualActive = false;
        }
    }
    const u32 defaultTexMtx = (tcIdx < 4) ? ((s_ren.cpMtxA >> (6u + 6u * u32(tcIdx))) & 0x3Fu)
                                          : ((s_ren.cpMtxB >> (6u * u32(tcIdx - 4))) & 0x3Fu);

    // SU_SSIZE / SU_TSIZE coordinate normalization
    float uvScaleS = 1.f, uvScaleT = 1.f;
    if (targetState.textured && texW > 0 && texH > 0) {
        const u32 rS = 0x30u + 2u * u32(tcIdx);
        const u32 rT = 0x31u + 2u * u32(tcIdx);
        if (s_ren.bpSet[rS]) uvScaleS = float((s_ren.bp[rS] & 0xFFFFu) + 1u) / float(texW);
        if (s_ren.bpSet[rT]) uvScaleT = float((s_ren.bp[rT] & 0xFFFFu) + 1u) / float(texH);
    }

    const u8* const memBase = g_mem;
    auto resolveAttr = [&](const u8* vp, u32 attrOff, u32 type, u32 arrIdx, u32 elemBytes, bool& skipVert) -> const u8* {
        if (type == 1u) return vp + attrOff;
        if (type >= 2u) {
            const u32 idx = (type == 2u) ? u32(vp[attrOff]) : be16(vp + attrOff);
            if (arrIdx == 0u && idx == (type == 2u ? 0xFFu : 0xFFFFu)) {
                skipVert = true;
                return nullptr;
            }
            const u32 phys = (s_ren.arrayBase[arrIdx] + idx * s_ren.arrayStride[arrIdx]) & 0x01FFFFFFu;
            if (phys + elemBytes <= kHostMemSize) return memBase + phys;
        }
        return nullptr;
    };

    const u32 clrElemBytes = (chan == 1) ? kClrSize[vl.clr1Fmt] : kClrSize[vl.clr0Fmt];
    const u32 clrType = (chan == 1) ? vl.clr1Type : vl.clr0Type;
    const u32 clrOff = (chan == 1) ? vl.clr1Off : vl.clr0Off;
    const u32 clrFmt = (chan == 1) ? vl.clr1Fmt : vl.clr0Fmt;
    const u32 clrArr = (chan == 1) ? 3u : 2u;

    const bool needTex = targetState.textured;
    const bool needNrm = (lightMaskC != 0u) || (needTex && tgSrcRow == 1u);
    const bool needVtxClr = (tev.useRasRgb || tev.useRasA) && (chan >= 0) && (matFromVtxC || ambFromVtxC || matFromVtxA) && (clrType != 0u);
    const bool constColor = !needVtxClr && (!lightEnC || lightMaskC == 0u);
    u8 constR = 255u, constG = 255u, constB = 255u, constA = 255u;
    if (constColor) {
        float cr = 1.f, cg = 1.f, cb = 1.f, ca = 1.f;
        if (tev.useRasRgb || tev.useRasA) {
            if (chan < 0) {
                cr = cg = cb = ca = 0.f;
            } else {
                cr = lightEnC ? (std::clamp(ambReg[0], 0.f, 1.f) * matReg[0]) : matReg[0];
                cg = lightEnC ? (std::clamp(ambReg[1], 0.f, 1.f) * matReg[1]) : matReg[1];
                cb = lightEnC ? (std::clamp(ambReg[2], 0.f, 1.f) * matReg[2]) : matReg[2];
                ca = lightEnA ? (std::clamp(ambReg[3], 0.f, 1.f) * matReg[3]) : matReg[3];
            }
        }
        const float outR = ((tev.useRasRgb ? cr * tev.constRgb[0] : tev.constRgb[0]) + tev.biasRgb[0]) * tev.scaleRgb;
        const float outG = ((tev.useRasRgb ? cg * tev.constRgb[1] : tev.constRgb[1]) + tev.biasRgb[1]) * tev.scaleRgb;
        const float outB = ((tev.useRasRgb ? cb * tev.constRgb[2] : tev.constRgb[2]) + tev.biasRgb[2]) * tev.scaleRgb;
        const float outA = (tev.useRasA ? (ca * tev.constA) : tev.constA) * tev.scaleA;
        constR = clampU8(outR);
        constG = clampU8(outG);
        constB = clampU8(outB);
        constA = clampU8(outA);
    }

    u32 curTmIdx = needTex ? defaultTexMtx : 60u;
    float tm0 = 1.f, tm1 = 0.f, tm2 = 0.f, tm3 = 0.f;
    float tm4 = 0.f, tm5 = 1.f, tm6 = 0.f, tm7 = 0.f;
    float tm8 = 0.f, tm9 = 0.f, tm10 = 1.f, tm11 = 0.f;
    bool curTmIdentity = true;
    auto loadTm = [&](u32 tmIdx) {
        const u32 tm = tmIdx * 4u;
        if (tmIdx == 60u || tm + 7u >= 0x100u) {
            curTmIdentity = true;
        } else {
            curTmIdentity = false;
            tm0 = s_ren.xff(tm + 0u); tm1 = s_ren.xff(tm + 1u); tm2 = s_ren.xff(tm + 2u); tm3 = s_ren.xff(tm + 3u);
            tm4 = s_ren.xff(tm + 4u); tm5 = s_ren.xff(tm + 5u); tm6 = s_ren.xff(tm + 6u); tm7 = s_ren.xff(tm + 7u);
            if (tgProj && tm + 11u < 0x100u) {
                tm8 = s_ren.xff(tm + 8u); tm9 = s_ren.xff(tm + 9u); tm10 = s_ren.xff(tm + 10u); tm11 = s_ren.xff(tm + 11u);
            }
            // Wave 13: a 2x4 matrix whose rows are exactly (1 0 0 0)(0 1 0 0) maps (s,t,1) to (s,t):
            // treat it as GX_IDENTITY so the draw keeps the GPU UV / fast vertex paths.
            if (!tgProj && tm0 == 1.f && tm1 == 0.f && tm2 == 0.f && tm3 == 0.f &&
                tm4 == 0.f && tm5 == 1.f && tm6 == 0.f && tm7 == 0.f) {
                curTmIdentity = true;
            }
        }
    };
    if (needTex) loadTm(curTmIdx);

    const bool texDirectSrc = (needTex && tgSrcRow >= 5u && tgSrcRow <= 12u);
    const u32 texSrcTc = texDirectSrc ? (tgSrcRow - 5u) : 0u;
    const u32 texSrcElem = texDirectSrc ? (vl.texComps[texSrcTc] * kCompSize[vl.texFmt[texSrcTc]]) : 0u;

    const bool simpleDirectUv = !needTex || (texDirectSrc && !vl.hasTmIdx[tcIdx] && !dualActive && !tgProj && curTmIdentity);
    const bool useGpuUv = s_cgReady && simpleDirectUv;
    // Wave 16: gpuLitBase is everything the GPU lit shader needs from the lighting side. The decode
    // path also needs direct UVs (the shader only scales them) and no alpha lighting; a display-list
    // cache hit needs neither: its UVs are already decoded (texgen included) and the CPU hit path it
    // replaces ignores alpha lighting too (alpha = material alpha x TEV, as the shader does).
    const bool gpuLitBase = s_cgReady && useFastLit && useHwMv && (fastLightCount > 0u) && !needVtxClr && tev.useRasRgb && (vl.nrmType != 0u);
    const bool useGpuLit = gpuLitBase && !lightEnA && simpleDirectUv;
    if (useGpuUv && needTex) {
        targetState.uvScaleS = uvScaleS;
        targetState.uvScaleT = uvScaleT;
    }
    auto fillGpuLitState = [&](GlPipelineState& st) {
        st.gpuLit = true;
        st.diffFn = u8(diffFnC);
        st.ambRgb[0] = ambReg[0];
        st.ambRgb[1] = ambReg[1];
        st.ambRgb[2] = ambReg[2];
        st.lightDir[0][0] = fastLights[0].lx;
        st.lightDir[0][1] = fastLights[0].ly;
        st.lightDir[0][2] = fastLights[0].lz;
        st.lightCol[0][0] = fastLights[0].r;
        st.lightCol[0][1] = fastLights[0].g;
        st.lightCol[0][2] = fastLights[0].b;
        st.lightDir[1][0] = fastLights[1].lx;
        st.lightDir[1][1] = fastLights[1].ly;
        st.lightDir[1][2] = fastLights[1].lz;
        st.lightCol[1][0] = fastLights[1].r;
        st.lightCol[1][1] = fastLights[1].g;
        st.lightCol[1][2] = fastLights[1].b;
        st.matCol[0] = matReg[0];
        st.matCol[1] = matReg[1];
        st.matCol[2] = matReg[2];
        st.matCol[3] = std::clamp((tev.useRasA ? (matReg[3] * tev.constA) : tev.constA) * tev.scaleA, 0.f, 1.f);
        st.tevMul[0] = tev.constRgb[0] * tev.scaleRgb;
        st.tevMul[1] = tev.constRgb[1] * tev.scaleRgb;
        st.tevMul[2] = tev.constRgb[2] * tev.scaleRgb;
        st.tevAdd[0] = tev.biasRgb[0] * tev.scaleRgb;
        st.tevAdd[1] = tev.biasRgb[1] * tev.scaleRgb;
        st.tevAdd[2] = tev.biasRgb[2] * tev.scaleRgb;
    };
    if (useGpuLit) fillGpuLitState(targetState);

    auto packNrm8 = [](float x) -> u8 {
        const int iv = int(x * 127.f);
        return u8(s8(iv < -127 ? -127 : (iv > 127 ? 127 : iv)));
    };

    // ---- Display List Decoded Geometry Cache ----
    c2set(C2_DLCACHE);
    const size_t streamBytes = (prebuiltDl != nullptr) ? 0u : (wholeDl ? size_t(wholeDl->dlSize) : (size_t(count) * size_t(vl.vsize)));
    const bool canCacheDl = prebuiltDl
        ? (s_curPrep && !vl.hasPmIdx && (!needTex || (!vl.hasTmIdx[tcIdx] && !dualActive && !tgProj && curTmIdentity)))
        : (s_curPrep && inDl && isTriPrim && count >= 4u && count <= 4096u &&
           !vl.hasPmIdx && (!needTex || (!vl.hasTmIdx[tcIdx] && !dualActive && !tgProj && curTmIdentity)) &&
           (data >= memBase && data + streamBytes <= memBase + kHostMemSize));

    if (wholeDl != nullptr && !canCacheDl) return false;

    // Wave 43: Fallback for static Chunk mesh (CMD_CHUNK_REF) under scrolling TexMtx / sphere env-map
    if (prebuiltDl != nullptr && !canCacheDl) {
        if (!s_curPrep) return true;
        const size_t nv = prebuiltDl->verts.size();
        const size_t nIdx = prebuiltDl->relIdx.size();
        if (nv == 0u || nIdx == 0u || nv > kMaxBatchVerts || nIdx > kMaxBatchIndices) return true;
        targetState.hasMv = false;
        targetState.gpuLit = false;
        targetState.uvScaleS = 1.f;
        targetState.uvScaleT = 1.f;
        targetState.colScale[0] = targetState.colScale[1] = targetState.colScale[2] = targetState.colScale[3] = 1.f;
        targetState.colBias[0]  = targetState.colBias[1]  = targetState.colBias[2]  = targetState.colBias[3]  = 0.f;
        if ((s_batchVertCount > 0u || s_batchIdxCount > 0u) &&
            (s_batchMode != GL_TRIANGLES || !s_batchIndexed || !(s_batchState == targetState) ||
             s_batchVertCount + nv > kMaxBatchVerts || s_batchIdxCount + nIdx > kMaxBatchIndices ||
             (s_batchAbsIdx && s_batchStartVert + s_batchVertCount + nv > 65535u))) {
            flushBatch();
        }
        if (s_batchVertCount == 0u) {
            s_batchAbsIdx = s_cgReady && (s_batchStartVert + nv <= 65535u);
            s_batchMode = GL_TRIANGLES;
            s_batchState = targetState;
            s_batchIndexed = true;
            s_batchStateGen = 0u;
            s_batchStateFmt = fmt;
            s_batchStateHwMv = false;
            s_batchStateDlKind = 4u;
        }
        const u16 idxBase = s_batchAbsIdx ? u16(s_batchStartVert + s_batchVertCount) : u16(s_batchVertCount);
        BatchVertex* outV = s_curPrep->verts.allocUninit(nv);
        const DlVert* srcV = prebuiltDl->verts.data();
        const float mulR = tev.constRgb[0] * tev.scaleRgb, mulG = tev.constRgb[1] * tev.scaleRgb, mulB = tev.constRgb[2] * tev.scaleRgb;
        const float addR = tev.biasRgb[0] * tev.scaleRgb, addG = tev.biasRgb[1] * tev.scaleRgb, addB = tev.biasRgb[2] * tev.scaleRgb;
        const float mulA = tev.constA * tev.scaleA;
        const u8 fixedA = clampU8((tev.useRasA ? (matReg[3] * tev.constA) : tev.constA) * tev.scaleA);
        for (size_t i = 0; i < nv; i++) {
            const DlVert& s = srcV[i];
            float ex = s.px, ey = s.py, ez = s.pz;
            if (curPmValid) {
                ex = pm0 * s.px + pm1 * s.py + pm2 * s.pz + pm3;
                ey = pm4 * s.px + pm5 * s.py + pm6 * s.pz + pm7;
                ez = pm8 * s.px + pm9 * s.py + pm10 * s.pz + pm11;
            }
            float tu = s.u, tv = s.v;
            if (needTex) {
                float sx = s.u, sy = s.v, sz = 1.f;
                if (tgSrcRow == 0u) { sx = s.px; sy = s.py; sz = s.pz; }
                else if (tgSrcRow == 1u) { sx = s.nx; sy = s.ny; sz = s.nz; }
                if (!curTmIdentity) {
                    const float qx = tm0 * sx + tm1 * sy + tm2 * sz + tm3;
                    const float qy = tm4 * sx + tm5 * sy + tm6 * sz + tm7;
                    if (tgProj) {
                        const float qz = tm8 * sx + tm9 * sy + tm10 * sz + tm11;
                        const float invQ = (std::fabs(qz) > 1e-6f) ? (1.f / qz) : 1.f;
                        tu = qx * invQ; tv = qy * invQ;
                    } else { tu = qx; tv = qy; }
                } else { tu = sx; tv = sy; }
                if (dualActive) {
                    const u32 dm = 0x500u + dualMtxIdx * 4u;
                    if (dm + 11u < 0x600u) {
                        float dx = tu, dy = tv, dz = tgProj ? 1.f : 0.f;
                        if (dualNorm) {
                            const float invD = fastInvSqrt(dx * dx + dy * dy + dz * dz);
                            dx *= invD; dy *= invD; dz *= invD;
                        }
                        const float px2 = s_ren.xff(dm + 0) * dx + s_ren.xff(dm + 1) * dy + s_ren.xff(dm + 2) * dz + s_ren.xff(dm + 3);
                        const float py2 = s_ren.xff(dm + 4) * dx + s_ren.xff(dm + 5) * dy + s_ren.xff(dm + 6) * dz + s_ren.xff(dm + 7);
                        const float pz2 = s_ren.xff(dm + 8) * dx + s_ren.xff(dm + 9) * dy + s_ren.xff(dm + 10) * dz + s_ren.xff(dm + 11);
                        const float invP = (std::fabs(pz2) > 1e-6f) ? (1.f / pz2) : 1.f;
                        tu = px2 * invP; tv = py2 * invP;
                    }
                }
                tu *= uvScaleS; tv *= uvScaleT;
            }
            u8 cr = constR, cg = constG, cb = constB, ca = constA;
            if (!constColor) {
                if (useFastLit && !needVtxClr) {
                    float ar = ambReg[0], ag = ambReg[1], ab = ambReg[2];
                    for (u32 k = 0; k < fastLightCount; k++) {
                        float d = 1.f;
                        if (diffFnC == 2u) { const float dt = s.nx * fastLights[k].lx + s.ny * fastLights[k].ly + s.nz * fastLights[k].lz; d = dt > 0.f ? dt : 0.f; }
                        else if (diffFnC == 1u) d = s.nx * fastLights[k].lx + s.ny * fastLights[k].ly + s.nz * fastLights[k].lz;
                        ar += fastLights[k].r * d; ag += fastLights[k].g * d; ab += fastLights[k].b * d;
                    }
                    cr = clampU8(std::clamp(ar, 0.f, 1.f) * matReg[0] * mulR + addR);
                    cg = clampU8(std::clamp(ag, 0.f, 1.f) * matReg[1] * mulG + addG);
                    cb = clampU8(std::clamp(ab, 0.f, 1.f) * matReg[2] * mulB + addB);
                    ca = fixedA;
                } else {
                    cr = clampU8((float(s.r) * (1.f / 255.f)) * mulR + addR);
                    cg = clampU8((float(s.g) * (1.f / 255.f)) * mulG + addG);
                    cb = clampU8((float(s.b) * (1.f / 255.f)) * mulB + addB);
                    ca = clampU8((float(s.a) * (1.f / 255.f)) * mulA);
                }
            }
            outV[i] = BatchVertex{ex, ey, ez, tu, tv, cr, cg, cb, ca};
        }
        u16* outI = s_curPrep->indices.allocUninit(nIdx);
        copyRelIndicesNeon(outI, prebuiltDl->relIdx.data(), nIdx, idxBase);
        s_batchVertCount += u32(nv);
        s_batchIdxCount += u32(nIdx);
        s_curPrep->vertCount += nv;
        return true;
    }

    if (canCacheDl) {
        const u32 dataPhys = prebuiltDl ? 0u : (wholeDl ? wholeDl->dlPhys : u32(data - memBase));
        const u8 useClr1 = (chan == 1) ? 1u : 0u;
        const u32 arrPosBase = (vl.posType >= 2u) ? s_ren.arrayBase[0] : 0u;
        const u32 arrPosStride = (vl.posType >= 2u) ? s_ren.arrayStride[0] : 0u;
        const u32 arrNrmBase = (vl.nrmType >= 2u) ? s_ren.arrayBase[1] : 0u;
        const u32 arrNrmStride = (vl.nrmType >= 2u) ? s_ren.arrayStride[1] : 0u;
        const u32 arrClrBase = (clrType >= 2u) ? s_ren.arrayBase[clrArr] : 0u;
        const u32 arrClrStride = (clrType >= 2u) ? s_ren.arrayStride[clrArr] : 0u;
        const u32 arrTexBase = (texDirectSrc && vl.texType[texSrcTc] >= 2u) ? s_ren.arrayBase[4u + texSrcTc] : 0u;
        const u32 arrTexStride = (texDirectSrc && vl.texType[texSrcTc] >= 2u) ? s_ren.arrayStride[4u + texSrcTc] : 0u;

        u32 dataFp0 = 0, dataFpLast = 0, posFp0 = 0;
        if (!prebuiltDl) {
            if (wholeDl) {
                dataFp0 = wholeDl->dlFp0;
                dataFpLast = wholeDl->dlFpLast;
            } else if (streamBytes >= 4u) {
                std::memcpy(&dataFp0, data, 4);
                std::memcpy(&dataFpLast, data + streamBytes - 4u, 4);
            } else if (streamBytes > 0u) {
                dataFp0 = data[0];
            }
            if (vl.posType >= 2u) {
                bool dummySkip = false;
                const u8* firstVertPtr = wholeDl ? (data + wholeDl->firstPrimOff) : data;
                if (const u8* p0 = resolveAttr(firstVertPtr, vl.posOff, vl.posType, 0u, vl.posElemBytes, dummySkip)) {
                    if (vl.posElemBytes >= 4u) std::memcpy(&posFp0, p0, 4);
                    else posFp0 = p0[0];
                }
            }
        }

        auto tagMatches = [&](const DlCacheEntry& e) -> bool {
            return e.dataPhys == dataPhys && e.count == count && e.prim == prim && e.fmt == fmt &&
                   e.vcdLo == s_ren.vcdLo && e.vcdHi == s_ren.vcdHi &&
                   e.vatA == s_ren.vatA[fmt] && e.vatB == s_ren.vatB[fmt] && e.vatC == s_ren.vatC[fmt] &&
                   e.useClr1 == useClr1 && e.tgSrcRow == tgSrcRow && e.tcIdx == tcIdx &&
                   e.arrPosBase == arrPosBase && e.arrPosStride == arrPosStride &&
                   e.arrNrmBase == arrNrmBase && e.arrNrmStride == arrNrmStride &&
                   e.arrClrBase == arrClrBase && e.arrClrStride == arrClrStride &&
                   e.arrTexBase == arrTexBase && e.arrTexStride == arrTexStride &&
                   e.dataFp0 == dataFp0 && e.dataFpLast == dataFpLast && e.posFp0 == posFp0;
        };

        DlCacheEntry* set = nullptr;
        DlCacheEntry* hit = prebuiltDl;
        if (!hit) {
            if (wholeDl) {
                if (tagMatches(wholeDl->cache)) hit = &wholeDl->cache;
            } else {
                const u32 setIdx = u32((dataPhys ^ (count << 21) ^ (prim << 13)) * 2654435761u) >> (32u - 11u);
                static_assert(kDlCacheSets == (1u << 11), "setIdx takes 11 bits");
                set = s_dlCache[setIdx];
                for (int w = 0; w < 2; w++) {
                    if (tagMatches(set[w])) {
                        hit = &set[w];
                        break;
                    }
                }
            }
        }

        if (!hit) {
            c2set(C2_DL_MISS);
            s_curPrep->dlMisses++;
            DlCacheEntry& dst = wholeDl ? wholeDl->cache
                                        : ((set[0].dataPhys == 0u || set[0].lastUsedFrame <= set[1].lastUsedFrame) ? set[0] : set[1]);
            if (!dst.rawVerts.empty()) s_copyJobs.join();  // Wave 91: its old vertices may still be copied
            dst.dataPhys = dataPhys;
            dst.count = count;
            dst.prim = prim;
            dst.fmt = fmt;
            dst.vcdLo = s_ren.vcdLo;
            dst.vcdHi = s_ren.vcdHi;
            dst.vatA = s_ren.vatA[fmt];
            dst.vatB = s_ren.vatB[fmt];
            dst.vatC = s_ren.vatC[fmt];
            dst.arrPosBase = arrPosBase; dst.arrPosStride = arrPosStride;
            dst.arrNrmBase = arrNrmBase; dst.arrNrmStride = arrNrmStride;
            dst.arrClrBase = arrClrBase; dst.arrClrStride = arrClrStride;
            dst.arrTexBase = arrTexBase; dst.arrTexStride = arrTexStride;
            dst.dataFp0 = dataFp0; dst.dataFpLast = dataFpLast; dst.posFp0 = posFp0;
            dst.useClr1 = useClr1;
            dst.tgSrcRow = u8(tgSrcRow);
            dst.tcIdx = u8(tcIdx);
            dst.hasNrm = (vl.nrmType != 0u);
            dst.hasClr = (clrType != 0u);
            dst.hasUv = (texDirectSrc && vl.texType[texSrcTc] != 0u);

            dst.verts.resize(count);
            dst.relIdx.clear();
            DlVert* dvOut = dst.verts.data();
            size_t nv = 0;
            const bool posFastF32 = (vl.posFmt == 4u && vl.posComps == 3u);
            const bool texFastF32 = (dst.hasUv && vl.texFmt[texSrcTc] == 4u && vl.texComps[texSrcTc] == 2u);

            auto decodeVertRange = [&](const u8* vData, u32 vCount, u32 vPrim) {
                const size_t baseV = nv;
                for (u32 v = 0; v < vCount; v++) {
                    const u8* vp = vData + v * vl.vsize;
                    bool skip = false;
                    const u8* posPtr = resolveAttr(vp, vl.posOff, vl.posType, 0u, vl.posElemBytes, skip);
                    if (skip || !posPtr) continue;

                    DlVert& dv = dvOut[nv++];
                    if (posFastF32) {
                        dv.px = beFloat(posPtr + 0u);
                        dv.py = beFloat(posPtr + 4u);
                        dv.pz = beFloat(posPtr + 8u);
                    } else {
                        dv.px = readComp(posPtr, 0u, vl.posFmt, vl.posScale);
                        dv.py = readComp(posPtr, 1u, vl.posFmt, vl.posScale);
                        dv.pz = (vl.posComps == 3u) ? readComp(posPtr, 2u, vl.posFmt, vl.posScale) : 0.f;
                    }

                    if (dst.hasNrm) {
                        bool dummySkip = false;
                        if (const u8* nPtr = resolveAttr(vp, vl.nrmOff, vl.nrmType, 1u, vl.nrmElemBytes, dummySkip)) {
                            float nx = readComp(nPtr, 0u, vl.nrmFmt, vl.nrmScale);
                            float ny = readComp(nPtr, 1u, vl.nrmFmt, vl.nrmScale);
                            float nz = readComp(nPtr, 2u, vl.nrmFmt, vl.nrmScale);
                            const float inv = fastInvSqrt(nx * nx + ny * ny + nz * nz);
                            dv.nx = nx * inv; dv.ny = ny * inv; dv.nz = nz * inv;
                            dv.nx8 = packNrm8(dv.nx); dv.ny8 = packNrm8(dv.ny); dv.nz8 = packNrm8(dv.nz); dv.nPad = 0u;
                        } else {
                            dv.nx = 0.f; dv.ny = 0.f; dv.nz = 1.f;
                            dv.nx8 = 0u; dv.ny8 = 0u; dv.nz8 = 127u; dv.nPad = 0u;
                        }
                    } else {
                        dv.nx = 0.f; dv.ny = 0.f; dv.nz = 1.f;
                        dv.nx8 = 0u; dv.ny8 = 0u; dv.nz8 = 127u; dv.nPad = 0u;
                    }

                    if (dst.hasClr) {
                        bool dummySkip = false;
                        if (const u8* cPtr = resolveAttr(vp, clrOff, clrType, clrArr, clrElemBytes, dummySkip)) {
                            float vtxClr[4];
                            readGxColor(cPtr, clrFmt, vtxClr);
                            dv.r = clampU8(vtxClr[0]);
                            dv.g = clampU8(vtxClr[1]);
                            dv.b = clampU8(vtxClr[2]);
                            dv.a = clampU8(vtxClr[3]);
                        } else {
                            dv.r = dv.g = dv.b = dv.a = 255u;
                        }
                    } else {
                        dv.r = dv.g = dv.b = dv.a = 255u;
                    }

                    if (dst.hasUv) {
                        bool dummySkip = false;
                        if (const u8* tPtr = resolveAttr(vp, vl.texOff[texSrcTc], vl.texType[texSrcTc], 4u + texSrcTc, texSrcElem, dummySkip)) {
                            if (texFastF32) {
                                dv.u = beFloat(tPtr + 0u);
                                dv.v = beFloat(tPtr + 4u);
                            } else {
                                dv.u = readComp(tPtr, 0u, vl.texFmt[texSrcTc], vl.texScale[texSrcTc]);
                                dv.v = (vl.texComps[texSrcTc] == 2u) ? readComp(tPtr, 1u, vl.texFmt[texSrcTc], vl.texScale[texSrcTc]) : 0.f;
                            }
                        } else {
                            dv.u = dv.v = 0.f;
                        }
                    } else if (tgSrcRow == 0u) {
                        dv.u = dv.px; dv.v = dv.py;
                    } else if (tgSrcRow == 1u) {
                        dv.u = dv.nx; dv.v = dv.ny;
                    } else {
                        dv.u = dv.v = 0.f;
                    }
                }
                appendRelTriIndices(dst.relIdx, u16(baseV), vPrim, nv - baseV);
            };

            if (wholeDl) {
                dst.relIdx.reserve(wholeDl->totalIdx);
                size_t off = 0;
                const size_t sz = wholeDl->dlSize;
                while (off < sz) {
                    const u8 op = data[off];
                    if (op == CMD_NOP) { off++; continue; }
                    if (off + 3u > sz) break;
                    const u32 pPrim = op & 0xF8u;
                    const u32 pCount = be16(data + off + 1u);
                    const size_t pLen = 3u + size_t(pCount) * size_t(vl.vsize);
                    if (off + pLen > sz) break;
                    decodeVertRange(data + off + 3u, pCount, pPrim);
                    off += pLen;
                }
            } else {
                decodeVertRange(data, count, prim);
            }
            dst.verts.resize(nv);
            dst.rawVerts.resize(nv);
            dst.nrmVerts.clear();
            BatchVertex* rvOut = dst.rawVerts.data();
            for (size_t i = 0; i < nv; i++) {
                const DlVert& d = dvOut[i];
                rvOut[i] = BatchVertex{d.px, d.py, d.pz, d.u, d.v, d.r, d.g, d.b, d.a};
            }
            hit = &dst;
            dlPathAdd(DH_MISS, nv);
            c2set(C2_DLCACHE);
        } else {
            s_curPrep->dlHits++;
        }

        hit->lastUsedFrame = ++s_dlUseTick;
        const size_t nv = hit->verts.size();
        const size_t nIdx = hit->relIdx.size();
        if (nv == 0u || nIdx == 0u) return true;

        // Wave 16: a large hit (hardware MODELVIEW) with fast lighting goes to the GPU lit shader even
        // when the decode path could not (texgen UVs, alpha lighting): see gpuLitBase.
        const bool dlGpuLitNew = !useGpuLit && gpuLitBase && hit->hasNrm;
        if (nv <= kMaxBatchVerts && nIdx <= kMaxBatchIndices) {
            // Wave 26: GPU-side vertex-color & constant-color transforms via kCgVertFlatSrc
            // uColScale/uColBias so cached display lists become a single memcpy on Core 2.
            const bool dlConstHw = !useGpuLit && !dlGpuLitNew && constColor && useHwMv;
            const bool dlConstHwCopy = dlConstHw && s_cgReady && (!needTex || useGpuUv);
            const bool dlFastHw = !useGpuLit && !dlGpuLitNew && !dlConstHw && useFastLit && useHwMv && !needVtxClr && tev.useRasRgb;
            const bool dlConstSw = !useGpuLit && !dlGpuLitNew && !dlConstHw && !dlFastHw && !useHwMv && constColor;
            const bool dlFastSw = !useGpuLit && !dlGpuLitNew && !dlConstHw && !dlFastHw && !dlConstSw &&
                                  !useHwMv && useFastLit && !needVtxClr && tev.useRasRgb && chan >= 0 &&
                                  !(lightEnA && ((alpCtrl >> 6) & 1u) != 0u && clrType != 0u);
            const bool dlVclr = !useGpuLit && !dlGpuLitNew && !dlConstHw && !dlFastHw && !dlConstSw && !dlFastSw &&
                                needVtxClr && hit->hasClr && chan >= 0 && (!lightEnC || lightMaskC == 0u || useFastLit);
            const bool dlVclrHw = dlVclr && useHwMv && s_cgReady && !lightEnC && !lightEnA && (!needTex || useGpuUv);

            if (dlGpuLitNew) fillGpuLitState(targetState);
            if (dlConstHwCopy) {
                constexpr float k255 = 1.f / 255.f;
                targetState.colScale[0] = targetState.colScale[1] = targetState.colScale[2] = targetState.colScale[3] = 0.f;
                targetState.colBias[0] = float(constR) * k255;
                targetState.colBias[1] = float(constG) * k255;
                targetState.colBias[2] = float(constB) * k255;
                targetState.colBias[3] = float(constA) * k255;
            } else if (dlVclrHw) {
                const float mulR = tev.useRasRgb ? tev.constRgb[0] * tev.scaleRgb : 0.f;
                const float mulG = tev.useRasRgb ? tev.constRgb[1] * tev.scaleRgb : 0.f;
                const float mulB = tev.useRasRgb ? tev.constRgb[2] * tev.scaleRgb : 0.f;
                const float addR = (tev.useRasRgb ? tev.biasRgb[0] : tev.constRgb[0] + tev.biasRgb[0]) * tev.scaleRgb;
                const float addG = (tev.useRasRgb ? tev.biasRgb[1] : tev.constRgb[1] + tev.biasRgb[1]) * tev.scaleRgb;
                const float addB = (tev.useRasRgb ? tev.biasRgb[2] : tev.constRgb[2] + tev.biasRgb[2]) * tev.scaleRgb;
                const float mulA = tev.useRasA ? tev.constA * tev.scaleA : 0.f;
                const float addA = tev.useRasA ? 0.f : tev.constA * tev.scaleA;
                targetState.colScale[0] = matFromVtxC ? mulR : 0.f;
                targetState.colScale[1] = matFromVtxC ? mulG : 0.f;
                targetState.colScale[2] = matFromVtxC ? mulB : 0.f;
                targetState.colScale[3] = matFromVtxA ? mulA : 0.f;
                targetState.colBias[0] = matFromVtxC ? addR : (matReg[0] * mulR + addR);
                targetState.colBias[1] = matFromVtxC ? addG : (matReg[1] * mulG + addG);
                targetState.colBias[2] = matFromVtxC ? addB : (matReg[2] * mulB + addB);
                targetState.colBias[3] = matFromVtxA ? addA : (matReg[3] * mulA + addA);
            }
            const u8 dlKind = (useGpuLit || dlGpuLitNew) ? 3u : dlVclrHw ? 1u : dlConstHwCopy ? 2u : 4u;
            // Wave 96: a lit mesh of the 3D scene gets its light with the copy and joins the unlit ones.
            // Translucent ones too: a second layer on an opaque mesh must land on the same depth values.
            const bool bakeLit = g_vitaMergeOpaque && g_vitaMergeLit && useHwMv && dlKind == 3u &&
                                 targetState.proj[15] == 0.f && !targetState.ninja2D;
            LitBake bake;
            if (bakeLit) {
                for (u32 i = 0; i < 3u; i++) {
                    bake.amb[i] = targetState.ambRgb[i];
                    bake.dir0[i] = targetState.lightDir[0][i];
                    bake.col0[i] = targetState.lightCol[0][i];
                    bake.dir1[i] = targetState.lightDir[1][i];
                    bake.col1[i] = targetState.lightCol[1][i];
                    bake.mul[i] = targetState.matCol[i] * targetState.tevMul[i];
                    bake.add[i] = targetState.tevAdd[i];
                    targetState.colScale[i] = 1.f;
                    targetState.colBias[i] = 0.f;
                }
                bake.amb[3] = bake.dir0[3] = bake.col0[3] = bake.dir1[3] = bake.col1[3] = bake.mul[3] = 0.f;
                bake.add[3] = targetState.matCol[3];
                bake.diffFn = targetState.diffFn;
                targetState.colScale[3] = 1.f;
                targetState.colBias[3] = 0.f;
                targetState.gpuLit = false;
            }
            const bool fuseEye = bakeLit || (g_vitaMergeOpaque && useHwMv && (dlKind == 1u || dlKind == 2u) &&
                                             isOpaque3DState(targetState));
            const bool effHwMv = useHwMv && !fuseEye;
            if (dlKind == 1u || dlKind == 2u) {
                s_dlFsc.gen = s_ren.drawStateGen;
                s_dlFsc.nonMtxGen = s_ren.nonMtxGen;
                s_dlFsc.fmt = fmt;
                s_dlFsc.widescreen = widescreen;
                s_dlFsc.ninja2D = ninja2D;
                s_dlFsc.kind = dlKind;
                s_dlFsc.useClr1 = useClr1;
                s_dlFsc.tgSrcRow = u8(tgSrcRow);
                s_dlFsc.tcIdx = u8(tcIdx);
                s_dlFsc.hasPosArr = (vl.posType >= 2u);
                s_dlFsc.posOff = vl.posOff;
                s_dlFsc.posType = vl.posType;
                s_dlFsc.posElemBytes = vl.posElemBytes;
                s_dlFsc.arrPosBase = arrPosBase; s_dlFsc.arrPosStride = arrPosStride;
                s_dlFsc.arrNrmBase = arrNrmBase; s_dlFsc.arrNrmStride = arrNrmStride;
                s_dlFsc.arrClrBase = arrClrBase; s_dlFsc.arrClrStride = arrClrStride;
                s_dlFsc.arrTexBase = arrTexBase; s_dlFsc.arrTexStride = arrTexStride;
                s_dlFsc.state = targetState;
            }
            if (fuseEye) targetState.hasMv = false;
            const bool dlStateSame = (s_fastStateReuse && dlKind <= 3u && s_batchStateGen != 0u &&
                                      s_batchStateFmt == fmt && s_batchStateDlKind == dlKind &&
                                      ((s_batchStateGen == s_ren.drawStateGen && s_batchStateHwMv == effHwMv) ||
                                       (fuseEye && !s_batchStateHwMv && s_batchStateNonMtxGen == s_ren.nonMtxGen)));
            if ((s_batchVertCount > 0u || s_batchIdxCount > 0u) &&
                (s_batchMode != glMode || !s_batchIndexed || (!dlStateSame && !(s_batchState == targetState)) ||
                 s_batchVertCount + nv > kMaxBatchVerts || s_batchIdxCount + nIdx > kMaxBatchIndices ||
                 (s_batchAbsIdx && s_batchStartVert + s_batchVertCount + nv > 65535u))) {
                flushBatch();
            }
            if (s_batchVertCount == 0u) {
                s_batchAbsIdx = s_cgReady && (s_batchStartVert + nv <= 65535u);
                s_batchMode = glMode;
                s_batchState = targetState;
                s_batchIndexed = true;
                s_batchStateGen = s_ren.drawStateGen;
                s_batchStateNonMtxGen = s_ren.nonMtxGen;
                s_batchStateFmt = fmt;
                s_batchStateHwMv = effHwMv;
                s_batchStateDlKind = dlKind;
            }

            const u16 idxBase = s_batchAbsIdx ? u16(s_batchStartVert + s_batchVertCount) : u16(s_batchVertCount);
            BatchVertex* outV = s_curPrep->verts.allocUninit(nv);
            const DlVert* srcV = hit->verts.data();

            if (useGpuLit || dlGpuLitNew) {
                dlPathAdd(dlGpuLitNew ? DH_GPULIT_NEW : DH_GPULIT, nv);
                // SGX543 GPU computes transform, 2-light diffuse, TEV color & UV scaling in hardware!
                if (needTex) {
                    const float us = useGpuUv ? 1.f : uvScaleS;
                    const float vs = useGpuUv ? 1.f : uvScaleT;
                    if (useGpuUv) {
                        if (hit->nrmVerts.size() != nv) [[unlikely]] {
                            hit->nrmVerts.resize(nv);
                            BatchVertex* nvOut = hit->nrmVerts.data();
                            for (size_t i = 0; i < nv; i++) {
                                const DlVert& s = srcV[i];
                                nvOut[i] = BatchVertex{s.px, s.py, s.pz, s.u, s.v, s.nx8, s.ny8, s.nz8, 0u};
                            }
                        }
                        putCachedVerts(outV, hit->nrmVerts.data(), nv, bakeLit ? targetState.mv : nullptr,
                                       bakeLit ? &bake : nullptr);
                    } else {
                        for (size_t i = 0; i < nv; i++) {
                            const DlVert& s = srcV[i];
                            outV[i] = BatchVertex{s.px, s.py, s.pz, s.u * us, s.v * vs, s.nx8, s.ny8, s.nz8, 0u};
                        }
                    }
                } else {
                    for (size_t i = 0; i < nv; i++) {
                        const DlVert& s = srcV[i];
                        outV[i] = BatchVertex{s.px, s.py, s.pz, 0.f, 0.f, s.nx8, s.ny8, s.nz8, 0u};
                    }
                }
                if (bakeLit && !(needTex && useGpuUv)) bakeLitVerts(outV, outV, nv, targetState.mv, bake);
            } else if (dlConstHw) {
                dlPathAdd(DH_CONST_HW, nv);
                if (dlConstHwCopy) {
                    putCachedVerts(outV, hit->rawVerts.data(), nv, fuseEye ? targetState.mv : nullptr);
                } else if (needTex) {
                    if (useGpuUv) {
                        for (size_t i = 0; i < nv; i++) {
                            const DlVert& s = srcV[i];
                            outV[i] = BatchVertex{s.px, s.py, s.pz, s.u, s.v, constR, constG, constB, constA};
                        }
                    } else {
                        for (size_t i = 0; i < nv; i++) {
                            const DlVert& s = srcV[i];
                            outV[i] = BatchVertex{s.px, s.py, s.pz, s.u * uvScaleS, s.v * uvScaleT, constR, constG, constB, constA};
                        }
                    }
                } else {
                    for (size_t i = 0; i < nv; i++) {
                        const DlVert& s = srcV[i];
                        outV[i] = BatchVertex{s.px, s.py, s.pz, 0.f, 0.f, constR, constG, constB, constA};
                    }
                }
            } else if (dlVclrHw) {
                dlPathAdd(DH_VCLR_HW, nv);
                putCachedVerts(outV, hit->rawVerts.data(), nv, fuseEye ? targetState.mv : nullptr);
            } else if (dlFastHw) {
                dlPathAdd(DH_FAST_HW, nv);
                // Tight object-space fast lighting with hardware MODELVIEW transform
                for (size_t i = 0; i < nv; i++) {
                    const DlVert& s = srcV[i];
                    float ar = ambReg[0], ag = ambReg[1], ab = ambReg[2];
                    for (u32 k = 0; k < fastLightCount; k++) {
                        const FastLight& fl = fastLights[k];
                        float diff = 1.f;
                        if (diffFnC == 1u) diff = s.nx * fl.lx + s.ny * fl.ly + s.nz * fl.lz;
                        else if (diffFnC == 2u) diff = std::max(0.f, s.nx * fl.lx + s.ny * fl.ly + s.nz * fl.lz);
                        ar += fl.r * diff;
                        ag += fl.g * diff;
                        ab += fl.b * diff;
                    }
                    const float cr = std::clamp(ar, 0.f, 1.f) * matReg[0];
                    const float cg = std::clamp(ag, 0.f, 1.f) * matReg[1];
                    const float cb = std::clamp(ab, 0.f, 1.f) * matReg[2];
                    const u8 vR = clampU8((cr * tev.constRgb[0] + tev.biasRgb[0]) * tev.scaleRgb);
                    const u8 vG = clampU8((cg * tev.constRgb[1] + tev.biasRgb[1]) * tev.scaleRgb);
                    const u8 vB = clampU8((cb * tev.constRgb[2] + tev.biasRgb[2]) * tev.scaleRgb);
                    const u8 vA = clampU8(((tev.useRasA ? matReg[3] * tev.constA : tev.constA)) * tev.scaleA);
                    const float uOut = needTex ? (useGpuUv ? s.u : s.u * uvScaleS) : 0.f;
                    const float vOut = needTex ? (useGpuUv ? s.v : s.v * uvScaleT) : 0.f;
                    outV[i] = BatchVertex{s.px, s.py, s.pz, uOut, vOut, vR, vG, vB, vA};
                }
            } else if (!useHwMv && constColor) {
                // Wave 16/24: small hits with a constant colour; NEON 3x4 transform.
                c2set(C2_DL_SW);
                dlPathAdd(DH_CONST_SW, nv);
                const float us = needTex ? (useGpuUv ? 1.f : uvScaleS) : 0.f;
                const float vs = needTex ? (useGpuUv ? 1.f : uvScaleT) : 0.f;
                const u32 rgba = u32(constR) | (u32(constG) << 8) | (u32(constB) << 16) | (u32(constA) << 24);
                if (curPmValid) {
                    const float c0a[4] = {pm0, pm4, pm8, 0.f};
                    const float c1a[4] = {pm1, pm5, pm9, 0.f};
                    const float c2a[4] = {pm2, pm6, pm10, 0.f};
                    const float cta[4] = {pm3, pm7, pm11, 0.f};
                    const float32x4_t c0 = vld1q_f32(c0a), c1 = vld1q_f32(c1a), c2 = vld1q_f32(c2a), ct = vld1q_f32(cta);
                    for (size_t i = 0; i < nv; i++) {
                        const DlVert& s = srcV[i];
                        const float32x4_t vp = vld1q_f32(&s.px);
                        float32x4_t tp = vaddq_f32(vmulq_lane_f32(c0, vget_low_f32(vp), 0),
                                                   vmulq_lane_f32(c1, vget_low_f32(vp), 1));
                        tp = vaddq_f32(tp, vmulq_lane_f32(c2, vget_high_f32(vp), 0));
                        tp = vaddq_f32(tp, ct);
                        vst1q_f32(&outV[i].x, tp);
                        outV[i].u = s.u * us;
                        outV[i].v = s.v * vs;
                        std::memcpy(&outV[i].r, &rgba, 4);
                    }
                } else {
                    for (size_t i = 0; i < nv; i++) {
                        const DlVert& s = srcV[i];
                        outV[i] = BatchVertex{s.px, s.py, s.pz, s.u * us, s.v * vs, constR, constG, constB, constA};
                    }
                }
                c2set(C2_DLCACHE);
            } else if (!useHwMv && useFastLit && !needVtxClr && tev.useRasRgb && chan >= 0 &&
                       !(lightEnA && ((alpCtrl >> 6) & 1u) != 0u && clrType != 0u)) {
                // Wave 16: small hits with fast lighting (the common case). Matches the generic loop
                // for this case: lightMaskC != 0 implies lightEnC; !needVtxClr means material and
                // ambient come from the registers; alpha is constant per draw.
                c2set(C2_DL_SW);
                dlPathAdd(DH_FAST_SW, nv);
                const float us = needTex ? (useGpuUv ? 1.f : uvScaleS) : 0.f;
                const float vs = needTex ? (useGpuUv ? 1.f : uvScaleT) : 0.f;
                const float caFix = lightEnA ? std::clamp(ambReg[3], 0.f, 1.f) * matReg[3] : matReg[3];
                const u8 fixedA = clampU8((tev.useRasA ? (caFix * tev.constA) : tev.constA) * tev.scaleA);
                const float mulR = matReg[0] * tev.constRgb[0] * tev.scaleRgb;
                const float mulG = matReg[1] * tev.constRgb[1] * tev.scaleRgb;
                const float mulB = matReg[2] * tev.constRgb[2] * tev.scaleRgb;
                const float addR = tev.biasRgb[0] * tev.scaleRgb;
                const float addG = tev.biasRgb[1] * tev.scaleRgb;
                const float addB = tev.biasRgb[2] * tev.scaleRgb;
                const u32 nl = fastLightCount;
                const FastLight l0 = fastLights[0], l1 = fastLights[1];
                const float t0 = curPmValid ? pm0 : 1.f, t1 = curPmValid ? pm1 : 0.f, t2 = curPmValid ? pm2 : 0.f, t3 = curPmValid ? pm3 : 0.f;
                const float t4 = curPmValid ? pm4 : 0.f, t5 = curPmValid ? pm5 : 1.f, t6 = curPmValid ? pm6 : 0.f, t7 = curPmValid ? pm7 : 0.f;
                const float t8 = curPmValid ? pm8 : 0.f, t9 = curPmValid ? pm9 : 0.f, t10 = curPmValid ? pm10 : 1.f, t11 = curPmValid ? pm11 : 0.f;
                for (size_t i = 0; i < nv; i++) {
                    const DlVert& s = srcV[i];
                    float d0 = 1.f, d1 = 1.f;
                    if (diffFnC == 1u || diffFnC == 2u) {
                        d0 = s.nx * l0.lx + s.ny * l0.ly + s.nz * l0.lz;
                        d1 = s.nx * l1.lx + s.ny * l1.ly + s.nz * l1.lz;
                        if (diffFnC == 2u) {
                            d0 = std::max(0.f, d0);
                            d1 = std::max(0.f, d1);
                        }
                    }
                    float ar = ambReg[0] + l0.r * d0, ag = ambReg[1] + l0.g * d0, ab = ambReg[2] + l0.b * d0;
                    if (nl > 1u) {
                        ar += l1.r * d1;
                        ag += l1.g * d1;
                        ab += l1.b * d1;
                    }
                    const float x = s.px, y = s.py, z = s.pz;
                    outV[i] = BatchVertex{t0 * x + t1 * y + t2 * z + t3, t4 * x + t5 * y + t6 * z + t7,
                                          t8 * x + t9 * y + t10 * z + t11, s.u * us, s.v * vs,
                                          clampU8(std::clamp(ar, 0.f, 1.f) * mulR + addR),
                                          clampU8(std::clamp(ag, 0.f, 1.f) * mulG + addG),
                                          clampU8(std::clamp(ab, 0.f, 1.f) * mulB + addB), fixedA};
                }
                c2set(C2_DLCACHE);
            } else if (needVtxClr && hit->hasClr && chan >= 0 && (!lightEnC || lightMaskC == 0u || useFastLit)) {
                // Wave 17/24: vertex-coloured hits (City Escape's buildings & roads: ~27k verts/frame,
                // 91 % of all Core 2 vertices). Specializes unlit pass-through and unlit tinted loops
                // with pure NEON 3x4 position transforms and zero per-vertex branches.
                c2set(C2_DL_SW);
                dlPathAdd(DH_VCLR, nv);
                constexpr float k255 = 1.f / 255.f;
                const bool matVC = matFromVtxC, matVA = matFromVtxA, ambVC = ambFromVtxC;
                const bool ambVA = ((alpCtrl >> 6) & 1u) != 0u;
                const bool litC = lightEnC, litA = lightEnA;
                const u32 nl = (lightEnC && useFastLit) ? fastLightCount : 0u;
                const FastLight l0 = fastLights[0], l1 = fastLights[1];
                const bool useDot = (diffFnC == 1u || diffFnC == 2u), clampDot = (diffFnC == 2u);
                const float mulR = tev.useRasRgb ? tev.constRgb[0] * tev.scaleRgb : 0.f;
                const float mulG = tev.useRasRgb ? tev.constRgb[1] * tev.scaleRgb : 0.f;
                const float mulB = tev.useRasRgb ? tev.constRgb[2] * tev.scaleRgb : 0.f;
                const float addR = (tev.useRasRgb ? tev.biasRgb[0] : tev.constRgb[0] + tev.biasRgb[0]) * tev.scaleRgb;
                const float addG = (tev.useRasRgb ? tev.biasRgb[1] : tev.constRgb[1] + tev.biasRgb[1]) * tev.scaleRgb;
                const float addB = (tev.useRasRgb ? tev.biasRgb[2] : tev.constRgb[2] + tev.biasRgb[2]) * tev.scaleRgb;
                const float mulA = tev.useRasA ? tev.constA * tev.scaleA : 0.f;
                const float addA = tev.useRasA ? 0.f : tev.constA * tev.scaleA;
                const bool copyRgb = !litC && matVC && mulR == 1.f && mulG == 1.f && mulB == 1.f &&
                                     addR == 0.f && addG == 0.f && addB == 0.f;
                const bool copyA = !litA && matVA && mulA == 1.f && addA == 0.f;
                const bool xf = !useHwMv && curPmValid;
                const float us = needTex ? (useGpuUv ? 1.f : uvScaleS) : 0.f;
                const float vs = needTex ? (useGpuUv ? 1.f : uvScaleT) : 0.f;
                const float c0a[4] = {pm0, pm4, pm8, 0.f};
                const float c1a[4] = {pm1, pm5, pm9, 0.f};
                const float c2a[4] = {pm2, pm6, pm10, 0.f};
                const float cta[4] = {pm3, pm7, pm11, 0.f};
                const float32x4_t c0 = vld1q_f32(c0a), c1 = vld1q_f32(c1a), c2 = vld1q_f32(c2a), ct = vld1q_f32(cta);

                if (copyRgb && copyA) {
                    if (xf) {
                        if (us == 1.f && vs == 1.f) {
                            for (size_t i = 0; i < nv; i++) {
                                const DlVert& s = srcV[i];
                                const float32x4_t vp = vld1q_f32(&s.px);
                                float32x4_t tp = vaddq_f32(vmulq_lane_f32(c0, vget_low_f32(vp), 0),
                                                           vmulq_lane_f32(c1, vget_low_f32(vp), 1));
                                tp = vaddq_f32(tp, vmulq_lane_f32(c2, vget_high_f32(vp), 0));
                                tp = vaddq_f32(tp, ct);
                                vst1q_f32(&outV[i].x, tp);
                                outV[i].u = s.u;
                                outV[i].v = s.v;
                                std::memcpy(&outV[i].r, &s.r, 4);
                            }
                        } else {
                            for (size_t i = 0; i < nv; i++) {
                                const DlVert& s = srcV[i];
                                const float32x4_t vp = vld1q_f32(&s.px);
                                float32x4_t tp = vaddq_f32(vmulq_lane_f32(c0, vget_low_f32(vp), 0),
                                                           vmulq_lane_f32(c1, vget_low_f32(vp), 1));
                                tp = vaddq_f32(tp, vmulq_lane_f32(c2, vget_high_f32(vp), 0));
                                tp = vaddq_f32(tp, ct);
                                vst1q_f32(&outV[i].x, tp);
                                outV[i].u = s.u * us;
                                outV[i].v = s.v * vs;
                                std::memcpy(&outV[i].r, &s.r, 4);
                            }
                        }
                    } else {
                        for (size_t i = 0; i < nv; i++) {
                            const DlVert& s = srcV[i];
                            outV[i] = BatchVertex{s.px, s.py, s.pz, s.u * us, s.v * vs, s.r, s.g, s.b, s.a};
                        }
                    }
                } else if (!litC && !litA) {
                    const float scArr[4] = {matVC ? mulR : 0.f, matVC ? mulG : 0.f, matVC ? mulB : 0.f, matVA ? mulA : 0.f};
                    const float bsArr[4] = {
                        (matVC ? addR : (matReg[0] * mulR + addR)) * 255.f,
                        (matVC ? addG : (matReg[1] * mulG + addG)) * 255.f,
                        (matVC ? addB : (matReg[2] * mulB + addB)) * 255.f,
                        (matVA ? addA : (matReg[3] * mulA + addA)) * 255.f,
                    };
                    const float32x4_t vSc = vld1q_f32(scArr);
                    const float32x4_t vBs = vld1q_f32(bsArr);
                    const float32x4_t vZero = vdupq_n_f32(0.f);
                    const float32x4_t v255 = vdupq_n_f32(255.f);
                    const float32x4_t vHalf = vdupq_n_f32(0.5f);
                    for (size_t i = 0; i < nv; i++) {
                        const DlVert& s = srcV[i];
                        if (xf) {
                            const float32x4_t vp = vld1q_f32(&s.px);
                            float32x4_t tp = vaddq_f32(vmulq_lane_f32(c0, vget_low_f32(vp), 0),
                                                       vmulq_lane_f32(c1, vget_low_f32(vp), 1));
                            tp = vaddq_f32(tp, vmulq_lane_f32(c2, vget_high_f32(vp), 0));
                            tp = vaddq_f32(tp, ct);
                            vst1q_f32(&outV[i].x, tp);
                        } else {
                            outV[i].x = s.px; outV[i].y = s.py; outV[i].z = s.pz;
                        }
                        outV[i].u = s.u * us;
                        outV[i].v = s.v * vs;
                        u32 rawRgba;
                        std::memcpy(&rawRgba, &s.r, 4);
                        const uint8x8_t c8 = vreinterpret_u8_u32(vdup_n_u32(rawRgba));
                        const float32x4_t cf = vcvtq_f32_u32(vmovl_u16(vget_low_u16(vmovl_u8(c8))));
                        const float32x4_t r = vaddq_f32(vminq_f32(vmaxq_f32(vaddq_f32(vmulq_f32(cf, vSc), vBs), vZero), v255), vHalf);
                        const uint16x4_t r16 = vmovn_u32(vcvtq_u32_f32(r));
                        const uint8x8_t r8 = vmovn_u16(vcombine_u16(r16, r16));
                        vst1_lane_u32(reinterpret_cast<u32*>(&outV[i].r), vreinterpret_u32_u8(r8), 0);
                    }
                } else {
                    for (size_t i = 0; i < nv; i++) {
                        const DlVert& s = srcV[i];
                        if (xf) {
                            const float32x4_t vp = vld1q_f32(&s.px);
                            float32x4_t tp = vaddq_f32(vmulq_lane_f32(c0, vget_low_f32(vp), 0),
                                                       vmulq_lane_f32(c1, vget_low_f32(vp), 1));
                            tp = vaddq_f32(tp, vmulq_lane_f32(c2, vget_high_f32(vp), 0));
                            tp = vaddq_f32(tp, ct);
                            vst1q_f32(&outV[i].x, tp);
                        } else {
                            outV[i].x = s.px; outV[i].y = s.py; outV[i].z = s.pz;
                        }
                        outV[i].u = s.u * us;
                        outV[i].v = s.v * vs;
                        u8 vR, vG, vB, vA;
                        if (copyRgb) {
                            vR = s.r; vG = s.g; vB = s.b;
                        } else {
                            float mr = matVC ? float(s.r) * k255 : matReg[0];
                            float mg = matVC ? float(s.g) * k255 : matReg[1];
                            float mb = matVC ? float(s.b) * k255 : matReg[2];
                            if (litC) {
                                float ar = ambVC ? float(s.r) * k255 : ambReg[0];
                                float ag = ambVC ? float(s.g) * k255 : ambReg[1];
                                float ab = ambVC ? float(s.b) * k255 : ambReg[2];
                                if (nl) {
                                    float d0 = 1.f, d1 = 1.f;
                                    if (useDot) {
                                        d0 = s.nx * l0.lx + s.ny * l0.ly + s.nz * l0.lz;
                                        d1 = s.nx * l1.lx + s.ny * l1.ly + s.nz * l1.lz;
                                        if (clampDot) {
                                            d0 = std::max(0.f, d0);
                                            d1 = std::max(0.f, d1);
                                        }
                                    }
                                    ar += l0.r * d0; ag += l0.g * d0; ab += l0.b * d0;
                                    if (nl > 1u) {
                                        ar += l1.r * d1; ag += l1.g * d1; ab += l1.b * d1;
                                    }
                                }
                                mr *= std::clamp(ar, 0.f, 1.f);
                                mg *= std::clamp(ag, 0.f, 1.f);
                                mb *= std::clamp(ab, 0.f, 1.f);
                            }
                            vR = clampU8(mr * mulR + addR);
                            vG = clampU8(mg * mulG + addG);
                            vB = clampU8(mb * mulB + addB);
                        }
                        if (copyA) {
                            vA = s.a;
                        } else {
                            float ma = matVA ? float(s.a) * k255 : matReg[3];
                            if (litA) ma *= std::clamp(ambVA ? float(s.a) * k255 : ambReg[3], 0.f, 1.f);
                            vA = clampU8(ma * mulA + addA);
                        }
                        outV[i].r = vR; outV[i].g = vG; outV[i].b = vB; outV[i].a = vA;
                    }
                }
                c2set(C2_DLCACHE);
            } else {
                c2set(C2_DL_GEN);
                dlPathAdd(DH_GENERIC, nv);
                for (size_t i = 0; i < nv; i++) {
                    const DlVert& s = srcV[i];
                    float ex = s.px, ey = s.py, ez = s.pz;
                    if (!useHwMv && curPmValid) {
                        ex = pm0 * s.px + pm1 * s.py + pm2 * s.pz + pm3;
                        ey = pm4 * s.px + pm5 * s.py + pm6 * s.pz + pm7;
                        ez = pm8 * s.px + pm9 * s.py + pm10 * s.pz + pm11;
                    }
                    u8 vR = constR, vG = constG, vB = constB, vA = constA;
                    if (!constColor) {
                        float cr = 1.f, cg = 1.f, cb = 1.f, ca = 1.f;
                        if (tev.useRasRgb || tev.useRasA) {
                            if (chan < 0) {
                                cr = cg = cb = ca = 0.f;
                            } else {
                                constexpr float kInv255 = 1.f / 255.f;
                                const float vtxClr[4] = {
                                    float(s.r) * kInv255, float(s.g) * kInv255,
                                    float(s.b) * kInv255, float(s.a) * kInv255
                                };
                                const float* matC = (matFromVtxC && clrType != 0u) ? vtxClr : matReg;
                                const float matA = (matFromVtxA && clrType != 0u) ? vtxClr[3] : matReg[3];
                                if (lightEnC) {
                                    const float* ambC = (ambFromVtxC && clrType != 0u) ? vtxClr : ambReg;
                                    float ar = ambC[0], ag = ambC[1], ab = ambC[2];
                                    if (useFastLit) {
                                        for (u32 k = 0; k < fastLightCount; k++) {
                                            const FastLight& fl = fastLights[k];
                                            float diff = 1.f;
                                            if (diffFnC == 1u) diff = s.nx * fl.lx + s.ny * fl.ly + s.nz * fl.lz;
                                            else if (diffFnC == 2u) diff = std::max(0.f, s.nx * fl.lx + s.ny * fl.ly + s.nz * fl.lz);
                                            ar += fl.r * diff;
                                            ag += fl.g * diff;
                                            ab += fl.b * diff;
                                        }
                                    } else if (lightMaskC) {
                                        float enx = s.nx, eny = s.ny, enz = s.nz;
                                        if (curNmValid) {
                                            enx = nm0 * s.nx + nm1 * s.ny + nm2 * s.nz;
                                            eny = nm3 * s.nx + nm4 * s.ny + nm5 * s.nz;
                                            enz = nm6 * s.nx + nm7 * s.ny + nm8 * s.nz;
                                            const float nlen = std::sqrt(enx * enx + eny * eny + enz * enz);
                                            if (nlen > 1e-6f) {
                                                const float invN = 1.f / nlen;
                                                enx *= invN; eny *= invN; enz *= invN;
                                            }
                                        }
                                        for (u32 li = 0; li < 8u; li++) {
                                            if (!(lightMaskC & (1u << li))) continue;
                                            float lx = lights.pos[li][0] - ex;
                                            float ly = lights.pos[li][1] - ey;
                                            float lz = lights.pos[li][2] - ez;
                                            const float d2 = lx * lx + ly * ly + lz * lz;
                                            const float dist = std::sqrt(d2);
                                            if (dist > 1e-6f) {
                                                const float invD = 1.f / dist;
                                                lx *= invD; ly *= invD; lz *= invD;
                                            }
                                            float diff = 1.f;
                                            if (diffFnC == 1u) diff = enx * lx + eny * ly + enz * lz;
                                            else if (diffFnC == 2u) diff = std::max(0.f, enx * lx + eny * ly + enz * lz);
                                            float atten = 1.f;
                                            if (attenEnC) {
                                                if (attenSpotC) {
                                                    const float cosA = std::max(0.f, -(lx * lights.dir[li][0] + ly * lights.dir[li][1] + lz * lights.dir[li][2]));
                                                    const float fa = std::max(0.f, lights.cosAttn[li][0] + lights.cosAttn[li][1] * cosA + lights.cosAttn[li][2] * cosA * cosA);
                                                    const float denom = lights.distAttn[li][0] + lights.distAttn[li][1] * dist + lights.distAttn[li][2] * d2;
                                                    atten = (denom > 1e-6f) ? (fa / denom) : fa;
                                                } else {
                                                    const float dot = std::max(0.f, enx * lights.dir[li][0] + eny * lights.dir[li][1] + enz * lights.dir[li][2]);
                                                    atten = std::max(0.f, lights.cosAttn[li][0] + lights.cosAttn[li][1] * dot + lights.cosAttn[li][2] * dot * dot);
                                                }
                                            }
                                            const float w = diff * atten;
                                            ar += lights.color[li][0] * w;
                                            ag += lights.color[li][1] * w;
                                            ab += lights.color[li][2] * w;
                                        }
                                    }
                                    cr = std::clamp(ar, 0.f, 1.f) * matC[0];
                                    cg = std::clamp(ag, 0.f, 1.f) * matC[1];
                                    cb = std::clamp(ab, 0.f, 1.f) * matC[2];
                                } else {
                                    cr = matC[0]; cg = matC[1]; cb = matC[2];
                                }
                                ca = matA;
                                if (lightEnA) {
                                    const bool ambFromVtxA = ((alpCtrl >> 6) & 1u) != 0;
                                    const float ambA = (ambFromVtxA && clrType != 0u) ? vtxClr[3] : ambReg[3];
                                    ca = std::clamp(ambA, 0.f, 1.f) * matA;
                                }
                            }
                        }
                        vR = clampU8(((tev.useRasRgb ? cr * tev.constRgb[0] : tev.constRgb[0]) + tev.biasRgb[0]) * tev.scaleRgb);
                        vG = clampU8(((tev.useRasRgb ? cg * tev.constRgb[1] : tev.constRgb[1]) + tev.biasRgb[1]) * tev.scaleRgb);
                        vB = clampU8(((tev.useRasRgb ? cb * tev.constRgb[2] : tev.constRgb[2]) + tev.biasRgb[2]) * tev.scaleRgb);
                        vA = clampU8((tev.useRasA ? (ca * tev.constA) : tev.constA) * tev.scaleA);
                    }
                    const float uOut = needTex ? (useGpuUv ? s.u : s.u * uvScaleS) : 0.f;
                    const float vOut = needTex ? (useGpuUv ? s.v : s.v * uvScaleT) : 0.f;
                    outV[i] = BatchVertex{ex, ey, ez, uOut, vOut, vR, vG, vB, vA};
                }
            }

            u16* outI = s_curPrep->indices.allocUninit(nIdx);
            copyRelIndicesNeon(outI, hit->relIdx.data(), nIdx, idxBase);
            s_batchVertCount += u32(nv);
            s_batchIdxCount += u32(nIdx);
            s_curPrep->vertCount += nv;
            vtxPathAdd(VP_DL, nv);
            return true;
        }
        if (wholeDl != nullptr) return false;
    }

    // ---- Non-Cached Vertex Decode Path ----
    c2set(C2_VERTS);
    if (!s_curPrep) return true;
    const size_t maxIdx = isTriPrim ? triIdxCount(prim, count) : 0u;
    const bool useIndexed = isTriPrim && (count <= kMaxBatchVerts) && (maxIdx <= kMaxBatchIndices);

    BatchVertex* dv = nullptr;
    size_t vInsertBase = 0;
    if (useIndexed) {
        const bool stateSame = (s_fastStateReuse && s_batchStateGen != 0u && s_batchStateGen == s_ren.drawStateGen &&
                                s_batchStateFmt == fmt && s_batchStateHwMv == useHwMv && s_batchStateDlKind == 0u && !vl.hasPmIdx);
        // Detector for stale state: the merge below trusts stateSame and skips the comparison.
        const bool staleMerge = stateSame && (s_batchVertCount > 0u || s_batchIdxCount > 0u) &&
                                !(s_batchState == targetState);
        if (staleMerge) {
            g_vitaStaleMerges.fetch_add(1, std::memory_order_relaxed);
            const auto salmon = [](const GlPipelineState& st) {
                return st.textured && st.texId <= kMaxTexCacheEntries && s_dbgSalmonSlot[st.texId];
            };
            static u32 s_staleLogs = 0;
            if ((salmon(targetState) || salmon(s_batchState)) && s_staleLogs < 16u) {
                s_staleLogs++;
                const GlPipelineState& a = s_batchState;
                const GlPipelineState& t = targetState;
                log("[ptcl-stale] batch(tex=%u mode=%.0f blend=%d %04X/%04X aT=%d) vs real(tex=%u mode=%.0f blend=%d %04X/%04X aT=%d) gen=%u\n",
                    unsigned(a.texId), texEnvToCode(a.textured, a.texEnvMode), int(a.blendEnable), unsigned(a.blendSrc),
                    unsigned(a.blendDst), int(a.alphaTestEnable), unsigned(t.texId), texEnvToCode(t.textured, t.texEnvMode),
                    int(t.blendEnable), unsigned(t.blendSrc), unsigned(t.blendDst), int(t.alphaTestEnable),
                    unsigned(s_ren.drawStateGen));
            }
        }
        if ((s_batchVertCount > 0u || s_batchIdxCount > 0u) &&
            (s_batchMode != glMode || !s_batchIndexed || (!stateSame && !(s_batchState == targetState)) ||
             s_batchVertCount + count > kMaxBatchVerts || s_batchIdxCount + maxIdx > kMaxBatchIndices ||
             (s_batchAbsIdx && s_batchStartVert + s_batchVertCount + count > 65535u))) {
            flushBatch();
        }
        s_batchSlowPrims++;
        if (staleMerge && (s_batchVertCount > 0u || s_batchIdxCount > 0u)) s_batchStaleHits++;
        if (s_batchVertCount == 0u) {
            s_batchAbsIdx = s_cgReady && (s_batchStartVert + count <= 65535u);
            s_batchMode = glMode;
            s_batchState = targetState;
            s_batchIndexed = true;
            s_batchStateGen = vl.hasPmIdx ? 0u : s_ren.drawStateGen;
            s_batchStateFmt = fmt;
            s_batchStateHwMv = useHwMv;
            s_batchStateDlKind = 0u;
        }
        vInsertBase = s_curPrep->verts.size();
        dv = s_curPrep->verts.allocUninit(count);
    } else {
        if ((s_batchVertCount > 0u || s_batchIdxCount > 0u) &&
            (s_batchMode != glMode || s_batchIndexed || !(s_batchState == targetState))) {
            flushBatch();
        }
        s_batchMode = glMode;
        s_batchState = targetState;
        s_batchIndexed = false;
        s_drawVerts.resize(count);
        dv = s_drawVerts.data();
    }
    size_t nv = 0;

    // Wave 12: loop-invariant layout fields in a local that never escapes. BatchVertex has u8
    // colour fields (char type, aliases anything), so with the global `vl` every vertex store forced
    // GCC to reload the attribute types/offsets/formats on the next vertex.
    struct HotVl {
        u32 posType, posOff, posComps, posFmt;
        float posScale;
        u32 nrmType, nrmOff, nrmFmt;
        float nrmScale;
        u32 texType, texOff, texComps, texFmt;
        float texScale;
    };
    const HotVl hv{vl.posType, vl.posOff, vl.posComps, vl.posFmt, vl.posScale,
                   vl.nrmType, vl.nrmOff, vl.nrmFmt, vl.nrmScale,
                   vl.texType[texSrcTc], vl.texOff[texSrcTc], vl.texComps[texSrcTc], vl.texFmt[texSrcTc],
                   vl.texScale[texSrcTc]};

    const bool posFastF32 = (hv.posFmt == 4u && hv.posComps == 3u);
    const bool texFastF32 = (texDirectSrc && hv.texFmt == 4u && hv.texComps == 2u);
    const bool texFastS16 = (texDirectSrc && hv.texFmt == 3u && hv.texComps == 2u);
    const float texScaleS = texDirectSrc ? hv.texScale : 1.f;

    // Precompute attribute array pointers/strides ONCE outside the vertex loop.
    const u32 posArrOff = s_ren.arrayBase[0] & 0x01FFFFFFu;
    const u32 posArrStride = s_ren.arrayStride[0];
    const u8* const posArrBase = memBase + posArrOff;
    const u32 posMaxIdx = (hv.posType >= 2u && posArrStride > 0u && posArrOff + vl.posElemBytes <= kHostMemSize)
                              ? ((kHostMemSize - posArrOff - vl.posElemBytes) / posArrStride)
                              : 0u;

    const u32 nrmArrOff = s_ren.arrayBase[1] & 0x01FFFFFFu;
    const u32 nrmArrStride = s_ren.arrayStride[1];
    const u8* const nrmArrBase = memBase + nrmArrOff;
    const u32 nrmMaxIdx = (hv.nrmType >= 2u && nrmArrStride > 0u && nrmArrOff + vl.nrmElemBytes <= kHostMemSize)
                              ? ((kHostMemSize - nrmArrOff - vl.nrmElemBytes) / nrmArrStride)
                              : 0u;

    const u32 texArrId = 4u + texSrcTc;
    const u32 texArrOff = s_ren.arrayBase[texArrId] & 0x01FFFFFFu;
    const u32 texArrStride = s_ren.arrayStride[texArrId];
    const u8* const texArrBase = memBase + texArrOff;
    const u32 texMaxIdx = (texDirectSrc && hv.texType >= 2u && texArrStride > 0u && texArrOff + texSrcElem <= kHostMemSize)
                              ? ((kHostMemSize - texArrOff - texSrcElem) / texArrStride)
                              : 0u;

    auto fastPosPtr = [&](const u8* vp) __attribute__((always_inline)) -> const u8* {
        if (hv.posType == 1u) return vp + hv.posOff;
        const u32 idx = (hv.posType == 3u) ? u32(be16(vp + hv.posOff)) : u32(vp[hv.posOff]);
        if (idx == ((hv.posType == 3u) ? 0xFFFFu : 0xFFu) || idx > posMaxIdx) [[unlikely]] return nullptr;
        return posArrBase + idx * posArrStride;
    };
    auto fastNrmPtr = [&](const u8* vp) __attribute__((always_inline)) -> const u8* {
        if (hv.nrmType == 1u) return vp + hv.nrmOff;
        const u32 idx = (hv.nrmType == 3u) ? u32(be16(vp + hv.nrmOff)) : u32(vp[hv.nrmOff]);
        if (idx > nrmMaxIdx) [[unlikely]] return nullptr;
        return nrmArrBase + idx * nrmArrStride;
    };
    auto fastTexPtr = [&](const u8* vp) __attribute__((always_inline)) -> const u8* {
        const u32 tType = hv.texType;
        if (tType == 1u) return vp + hv.texOff;
        const u32 idx = (tType == 3u) ? u32(be16(vp + hv.texOff)) : u32(vp[hv.texOff]);
        if (idx > texMaxIdx) [[unlikely]] return nullptr;
        return texArrBase + idx * texArrStride;
    };

    const u32 vStride = vl.vsize;
    u8 vPath = VP_GENERIC;
    c2set(C2_V_GENERIC);
    if (useGpuLit && simpleDirectUv) {
        c2set(C2_V_GPULIT);
        vPath = VP_GPULIT;
        // Fast SGX543 GPU-lit path: zero matrix transform, zero lighting, zero TEV, zero UV scaling on Core 2!
        const bool nrmFastS8 = (hv.nrmFmt == 1u);
        const bool nrmFastF32 = (hv.nrmFmt == 4u);
        const bool hasTexAttr = needTex && (hv.texType != 0u);
        if (useIndexed && !inDl) {
            s_fsc.gen = s_ren.drawStateGen; s_fsc.nonMtxGen = s_ren.nonMtxGen; s_fsc.ninja2D = ninja2D;
            s_fsc.attenEnC = attenEnC; s_fsc.lightMaskC = lightMaskC;
            s_fsc.fmt = fmt; s_fsc.widescreen = widescreen; s_fsc.kind = 4u; s_fsc.hwMv = true;
            s_fsc.curPmValid = curPmValid; s_fsc.hasTexAttr = hasTexAttr; s_fsc.hasNrmAttr = true;
            s_fsc.posFastF32 = posFastF32; s_fsc.nrmFastS8 = nrmFastS8; s_fsc.nrmFastF32 = nrmFastF32;
            s_fsc.texFastF32 = texFastF32; s_fsc.texFastS16 = texFastS16;
            s_fsc.texSrcTc = texSrcTc; s_fsc.texSrcElem = texSrcElem;
            s_fsc.uMul = 1.f; s_fsc.vMul = 1.f; s_fsc.texScaleS = texScaleS;
        }
        const u8* vp = data;
        if (hv.posType == 1u && posFastF32 && hv.posOff + 16u <= vStride &&
            hv.nrmType == 1u && nrmFastF32 &&
            (!hasTexAttr || (hv.texType == 1u && texFastS16))) [[likely]] {
            const u32 pOff = hv.posOff;
            const u32 nOff = hv.nrmOff;
            const u32 tOff = hv.texOff;
            const float32x2_t vUvStep = vdup_n_f32(texScaleS);
            const float32x2_t vUvZero = vdup_n_f32(0.f);
            auto decodeUvS16Neon = [vUvStep](const u8* p) __attribute__((always_inline)) -> float32x2_t {
                u32 raw;
                std::memcpy(&raw, p, 4);
                const uint8x8_t b = vreinterpret_u8_u32(vdup_n_u32(raw));
                const int16x4_t s16v = vreinterpret_s16_u8(vrev16_u8(b));
                return vmul_f32(vcvt_f32_s32(vget_low_s32(vmovl_s16(s16v))), vUvStep);
            };
            auto loadBeF32x3 = [](const u8* p) __attribute__((always_inline)) -> float32x4_t {
                u32 w2;
                std::memcpy(&w2, p + 8, 4);
                const uint8x8_t lo = vld1_u8(p);
                const uint8x8_t hi = vreinterpret_u8_u32(vset_lane_u32(0u, vdup_n_u32(w2), 1));
                return vreinterpretq_f32_u8(vrev32q_u8(vcombine_u8(lo, hi)));
            };
            auto packNrm8PairNeon = [](float32x4_t n0, float32x4_t n1) __attribute__((always_inline)) -> uint32x2_t {
                const float32x4_t sq0 = vmulq_f32(n0, n0);
                const float32x4_t sq1 = vmulq_f32(n1, n1);
                const float32x2_t s0 = vpadd_f32(vget_low_f32(sq0), vget_high_f32(sq0));
                const float32x2_t s1 = vpadd_f32(vget_low_f32(sq1), vget_high_f32(sq1));
                const float32x2_t len2 = vpadd_f32(s0, s1);
                const uint32x2_t nzMask = vcgt_f32(len2, vdup_n_f32(1e-12f));
                const float32x2_t safeLen2 = vbsl_f32(nzMask, len2, vdup_n_f32(1.f));
                float32x2_t inv = vrsqrte_f32(safeLen2);
                inv = vmul_f32(inv, vrsqrts_f32(vmul_f32(safeLen2, inv), inv));
                inv = vmul_f32(inv, vrsqrts_f32(vmul_f32(safeLen2, inv), inv));
                const float32x2_t sc = vreinterpret_f32_u32(
                    vand_u32(vreinterpret_u32_f32(vmul_f32(inv, vdup_n_f32(127.f))), nzMask));
                const float32x4_t vMin = vdupq_n_f32(-127.f);
                const float32x4_t vMax = vdupq_n_f32(127.f);
                const float32x4_t pn0 = vminq_f32(vmaxq_f32(vmulq_lane_f32(n0, sc, 0), vMin), vMax);
                const float32x4_t pn1 = vminq_f32(vmaxq_f32(vmulq_lane_f32(n1, sc, 1), vMin), vMax);
                const int16x8_t i16 = vcombine_s16(vmovn_s32(vcvtq_s32_f32(pn0)), vmovn_s32(vcvtq_s32_f32(pn1)));
                return vreinterpret_u32_s8(vmovn_s16(i16));
            };
            u32 v = 0u;
            for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + pOff)));
                const float32x4_t n0 = loadBeF32x3(vp + nOff);
                const float32x4_t n1 = loadBeF32x3(vp + vStride + nOff);
                const uint32x2_t nPk = packNrm8PairNeon(n0, n1);
                BatchVertex& out0 = dv[nv++];
                BatchVertex& out1 = dv[nv++];
                vst1q_f32(&out0.x, p0);
                vst1q_f32(&out1.x, p1);
                if (hasTexAttr) {
                    vst1_f32(&out0.u, decodeUvS16Neon(vp + tOff));
                    vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + tOff));
                } else {
                    vst1_f32(&out0.u, vUvZero);
                    vst1_f32(&out1.u, vUvZero);
                }
                vst1_lane_u32(reinterpret_cast<uint32_t*>(&out0.r), nPk, 0);
                vst1_lane_u32(reinterpret_cast<uint32_t*>(&out1.r), nPk, 1);
            }
            if (v < count) {
                const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                const float32x4_t n = loadBeF32x3(vp + nOff);
                const uint32x2_t nPk = packNrm8PairNeon(n, n);
                BatchVertex& out = dv[nv++];
                vst1q_f32(&out.x, p);
                vst1_f32(&out.u, hasTexAttr ? decodeUvS16Neon(vp + tOff) : vUvZero);
                vst1_lane_u32(reinterpret_cast<uint32_t*>(&out.r), nPk, 0);
            }
        } else for (u32 v = 0; v < count; v++, vp += vStride) {
            const u8* posPtr = fastPosPtr(vp);
            if (!posPtr) [[unlikely]] continue;

            float px, py, pz;
            if (posFastF32) {
                px = beFloat(posPtr + 0u);
                py = beFloat(posPtr + 4u);
                pz = beFloat(posPtr + 8u);
            } else {
                px = readComp(posPtr, 0u, hv.posFmt, hv.posScale);
                py = readComp(posPtr, 1u, hv.posFmt, hv.posScale);
                pz = (hv.posComps == 3u) ? readComp(posPtr, 2u, hv.posFmt, hv.posScale) : 0.f;
            }

            u8 nx8 = 0u, ny8 = 0u, nz8 = 127u;
            if (const u8* nPtr = fastNrmPtr(vp)) {
                if (nrmFastS8) {
                    nx8 = nPtr[0];
                    ny8 = nPtr[1];
                    nz8 = nPtr[2];
                } else if (nrmFastF32) {
                    const float nx = beFloat(nPtr + 0u);
                    const float ny = beFloat(nPtr + 4u);
                    const float nz = beFloat(nPtr + 8u);
                    const float inv = fastInvSqrt(nx * nx + ny * ny + nz * nz);
                    nx8 = packNrm8(nx * inv);
                    ny8 = packNrm8(ny * inv);
                    nz8 = packNrm8(nz * inv);
                } else {
                    const float nx = readComp(nPtr, 0u, hv.nrmFmt, hv.nrmScale);
                    const float ny = readComp(nPtr, 1u, hv.nrmFmt, hv.nrmScale);
                    const float nz = readComp(nPtr, 2u, hv.nrmFmt, hv.nrmScale);
                    const float inv = fastInvSqrt(nx * nx + ny * ny + nz * nz);
                    nx8 = packNrm8(nx * inv);
                    ny8 = packNrm8(ny * inv);
                    nz8 = packNrm8(nz * inv);
                }
            }

            float u = 0.f, vtc = 0.f;
            if (hasTexAttr) {
                if (const u8* tPtr = fastTexPtr(vp)) {
                    if (texFastF32) {
                        u = beFloat(tPtr + 0u);
                        vtc = beFloat(tPtr + 4u);
                    } else if (texFastS16) {
                        u = float(s16(be16(tPtr + 0u))) * texScaleS;
                        vtc = float(s16(be16(tPtr + 2u))) * texScaleS;
                    } else {
                        u = readComp(tPtr, 0u, hv.texFmt, texScaleS);
                        vtc = (hv.texComps == 2u) ? readComp(tPtr, 1u, hv.texFmt, texScaleS) : 0.f;
                    }
                }
            }
            dv[nv++] = BatchVertex{px, py, pz, u, vtc, nx8, ny8, nz8, 0u};
        }
    } else if (constColor && useHwMv && simpleDirectUv) {
        c2set(C2_V_CONSTHW);
        vPath = VP_CONSTHW;
        // Fast constant-color + hardware MV path (UI, skybox, flat models, effects)
        const bool hasTexAttr = needTex && (hv.texType != 0u);
        const float uMul = useGpuUv ? 1.f : uvScaleS;
        const float vMul = useGpuUv ? 1.f : uvScaleT;
        if (useIndexed && !inDl) {
            s_fsc.gen = s_ren.drawStateGen; s_fsc.nonMtxGen = s_ren.nonMtxGen; s_fsc.ninja2D = ninja2D;
            s_fsc.fmt = fmt; s_fsc.widescreen = widescreen; s_fsc.kind = 1u; s_fsc.hwMv = true;
            s_fsc.curPmValid = curPmValid; s_fsc.hasTexAttr = hasTexAttr;
            s_fsc.posFastF32 = posFastF32; s_fsc.texFastF32 = texFastF32; s_fsc.texFastS16 = texFastS16;
            s_fsc.constR = constR; s_fsc.constG = constG; s_fsc.constB = constB; s_fsc.constA = constA;
            s_fsc.texSrcTc = texSrcTc; s_fsc.texSrcElem = texSrcElem;
            s_fsc.uMul = uMul; s_fsc.vMul = vMul; s_fsc.texScaleS = texScaleS;
        }
        const u8* vp = data;
        if (hv.posType == 1u && posFastF32 && hv.posOff + 16u <= vStride &&
            (!hasTexAttr || (hv.texType == 1u && texFastS16))) [[likely]] {
            const u32 pOff = hv.posOff;
            const u32 tOff = hv.texOff;
            const u32 constRgba = u32(constR) | (u32(constG) << 8) | (u32(constB) << 16) | (u32(constA) << 24);
            const float uvStepArr[2] = {texScaleS * uMul, texScaleS * vMul};
            const float32x2_t vUvStep = vld1_f32(uvStepArr);
            const float32x2_t vUvZero = vdup_n_f32(0.f);
            auto decodeUvS16Neon = [vUvStep](const u8* p) __attribute__((always_inline)) -> float32x2_t {
                u32 raw;
                std::memcpy(&raw, p, 4);
                const uint8x8_t b = vreinterpret_u8_u32(vdup_n_u32(raw));
                const int16x4_t s16v = vreinterpret_s16_u8(vrev16_u8(b));
                return vmul_f32(vcvt_f32_s32(vget_low_s32(vmovl_s16(s16v))), vUvStep);
            };
            u32 v = 0u;
            for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + pOff)));
                BatchVertex& out0 = dv[nv++];
                BatchVertex& out1 = dv[nv++];
                vst1q_f32(&out0.x, p0);
                vst1q_f32(&out1.x, p1);
                if (hasTexAttr) {
                    vst1_f32(&out0.u, decodeUvS16Neon(vp + tOff));
                    vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + tOff));
                } else {
                    vst1_f32(&out0.u, vUvZero);
                    vst1_f32(&out1.u, vUvZero);
                }
                std::memcpy(&out0.r, &constRgba, 4);
                std::memcpy(&out1.r, &constRgba, 4);
            }
            if (v < count) {
                const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                BatchVertex& out = dv[nv++];
                vst1q_f32(&out.x, p);
                vst1_f32(&out.u, hasTexAttr ? decodeUvS16Neon(vp + tOff) : vUvZero);
                std::memcpy(&out.r, &constRgba, 4);
            }
        } else for (u32 v = 0; v < count; v++, vp += vStride) {
            const u8* posPtr = fastPosPtr(vp);
            if (!posPtr) [[unlikely]] continue;

            float px, py, pz;
            if (posFastF32) {
                px = beFloat(posPtr + 0u);
                py = beFloat(posPtr + 4u);
                pz = beFloat(posPtr + 8u);
            } else {
                px = readComp(posPtr, 0u, hv.posFmt, hv.posScale);
                py = readComp(posPtr, 1u, hv.posFmt, hv.posScale);
                pz = (hv.posComps == 3u) ? readComp(posPtr, 2u, hv.posFmt, hv.posScale) : 0.f;
            }

            float u = 0.f, vtc = 0.f;
            if (hasTexAttr) {
                if (const u8* tPtr = fastTexPtr(vp)) {
                    if (texFastF32) {
                        u = beFloat(tPtr + 0u) * uMul;
                        vtc = beFloat(tPtr + 4u) * vMul;
                    } else if (texFastS16) {
                        u = float(s16(be16(tPtr + 0u))) * (texScaleS * uMul);
                        vtc = float(s16(be16(tPtr + 2u))) * (texScaleS * vMul);
                    } else {
                        u = readComp(tPtr, 0u, hv.texFmt, texScaleS) * uMul;
                        vtc = (hv.texComps == 2u) ? readComp(tPtr, 1u, hv.texFmt, texScaleS) * vMul : 0.f;
                    }
                }
            }
            dv[nv++] = BatchVertex{px, py, pz, u, vtc, constR, constG, constB, constA};
        }
    } else if (constColor && !useHwMv && !vl.hasPmIdx && simpleDirectUv) {
        c2set(C2_V_CONSTEYE);
        vPath = VP_CONSTEYE;
        // Fast batched eye-space constant-color path (particles, small quads, UI) with NEON 3x4 transform
        const bool hasTexAttr = needTex && (hv.texType != 0u);
        const float uMul = useGpuUv ? 1.f : uvScaleS;
        const float vMul = useGpuUv ? 1.f : uvScaleT;
        const float col0[4] = {pm0, pm4, pm8, 0.f};
        const float col1[4] = {pm1, pm5, pm9, 0.f};
        const float col2[4] = {pm2, pm6, pm10, 0.f};
        const float col3[4] = {pm3, pm7, pm11, 0.f};
        const float32x4_t vC0 = vld1q_f32(col0);
        const float32x4_t vC1 = vld1q_f32(col1);
        const float32x4_t vC2 = vld1q_f32(col2);
        const float32x4_t vC3 = vld1q_f32(col3);
        if (useIndexed && !inDl) {
            s_fsc.gen = s_ren.drawStateGen; s_fsc.nonMtxGen = s_ren.nonMtxGen; s_fsc.ninja2D = ninja2D;
            s_fsc.fmt = fmt; s_fsc.widescreen = widescreen; s_fsc.kind = 1u; s_fsc.hwMv = false;
            s_fsc.curPmValid = curPmValid; s_fsc.hasTexAttr = hasTexAttr;
            s_fsc.posFastF32 = posFastF32; s_fsc.texFastF32 = texFastF32; s_fsc.texFastS16 = texFastS16;
            s_fsc.constR = constR; s_fsc.constG = constG; s_fsc.constB = constB; s_fsc.constA = constA;
            s_fsc.texSrcTc = texSrcTc; s_fsc.texSrcElem = texSrcElem;
            s_fsc.uMul = uMul; s_fsc.vMul = vMul; s_fsc.texScaleS = texScaleS;
            s_fsc.pm[0]=pm0; s_fsc.pm[1]=pm1; s_fsc.pm[2]=pm2; s_fsc.pm[3]=pm3;
            s_fsc.pm[4]=pm4; s_fsc.pm[5]=pm5; s_fsc.pm[6]=pm6; s_fsc.pm[7]=pm7;
            s_fsc.pm[8]=pm8; s_fsc.pm[9]=pm9; s_fsc.pm[10]=pm10; s_fsc.pm[11]=pm11;
        }
        const u8* vp = data;
        for (u32 v = 0; v < count; v++, vp += vStride) {
            const u8* posPtr = fastPosPtr(vp);
            if (!posPtr) [[unlikely]] continue;

            float px, py, pz;
            if (posFastF32) {
                px = beFloat(posPtr + 0u);
                py = beFloat(posPtr + 4u);
                pz = beFloat(posPtr + 8u);
            } else {
                px = readComp(posPtr, 0u, hv.posFmt, hv.posScale);
                py = readComp(posPtr, 1u, hv.posFmt, hv.posScale);
                pz = (hv.posComps == 3u) ? readComp(posPtr, 2u, hv.posFmt, hv.posScale) : 0.f;
            }
            float ex = px, ey = py, ez = pz;
            if (curPmValid) {
                float32x4_t r = vmlaq_n_f32(vC3, vC0, px);
                r = vmlaq_n_f32(r, vC1, py);
                r = vmlaq_n_f32(r, vC2, pz);
                ex = vgetq_lane_f32(r, 0);
                ey = vgetq_lane_f32(r, 1);
                ez = vgetq_lane_f32(r, 2);
            }
            float u = 0.f, vtc = 0.f;
            if (hasTexAttr) {
                if (const u8* tPtr = fastTexPtr(vp)) {
                    if (texFastF32) {
                        u = beFloat(tPtr + 0u) * uMul;
                        vtc = beFloat(tPtr + 4u) * vMul;
                    } else if (texFastS16) {
                        u = float(s16(be16(tPtr + 0u))) * (texScaleS * uMul);
                        vtc = float(s16(be16(tPtr + 2u))) * (texScaleS * vMul);
                    } else {
                        u = readComp(tPtr, 0u, hv.texFmt, texScaleS) * uMul;
                        vtc = (hv.texComps == 2u) ? readComp(tPtr, 1u, hv.texFmt, texScaleS) * vMul : 0.f;
                    }
                }
            }
            dv[nv++] = BatchVertex{ex, ey, ez, u, vtc, constR, constG, constB, constA};
        }
    } else if (useFastLit && !useHwMv && !vl.hasPmIdx && !needVtxClr && !lightEnA && tev.useRasRgb && simpleDirectUv) {
        c2set(C2_V_FASTLIT);
        vPath = VP_FASTLIT;
        // Fast batched eye-space lit path for small meshes (<48 verts) using NEON 3x4 transform & hoisted ptrs
        const bool hasTexAttr = needTex && (hv.texType != 0u);
        const bool hasNrmAttr = (hv.nrmType != 0u);
        const bool nrmFastF32 = (hv.nrmFmt == 4u);
        const float uMul = useGpuUv ? 1.f : uvScaleS;
        const float vMul = useGpuUv ? 1.f : uvScaleT;
        const u8 fixedA = clampU8((tev.useRasA ? (matReg[3] * tev.constA) : tev.constA) * tev.scaleA);
        const float mulR = matReg[0] * tev.constRgb[0] * tev.scaleRgb;
        const float mulG = matReg[1] * tev.constRgb[1] * tev.scaleRgb;
        const float mulB = matReg[2] * tev.constRgb[2] * tev.scaleRgb;
        const float addR = tev.biasRgb[0] * tev.scaleRgb;
        const float addG = tev.biasRgb[1] * tev.scaleRgb;
        const float addB = tev.biasRgb[2] * tev.scaleRgb;
        const float col0[4] = {pm0, pm4, pm8, 0.f};
        const float col1[4] = {pm1, pm5, pm9, 0.f};
        const float col2[4] = {pm2, pm6, pm10, 0.f};
        const float col3[4] = {pm3, pm7, pm11, 0.f};
        const float32x4_t vC0 = vld1q_f32(col0);
        const float32x4_t vC1 = vld1q_f32(col1);
        const float32x4_t vC2 = vld1q_f32(col2);
        const float32x4_t vC3 = vld1q_f32(col3);
        if (useIndexed && !inDl) {
            s_fsc.gen = s_ren.drawStateGen; s_fsc.nonMtxGen = s_ren.nonMtxGen; s_fsc.ninja2D = ninja2D;
            s_fsc.fmt = fmt; s_fsc.widescreen = widescreen; s_fsc.kind = 2u; s_fsc.hwMv = false;
            s_fsc.curPmValid = curPmValid; s_fsc.hasTexAttr = hasTexAttr; s_fsc.hasNrmAttr = hasNrmAttr;
            s_fsc.posFastF32 = posFastF32; s_fsc.nrmFastF32 = nrmFastF32; s_fsc.texFastF32 = texFastF32; s_fsc.texFastS16 = texFastS16;
            s_fsc.fixedA = fixedA; s_fsc.texSrcTc = texSrcTc; s_fsc.texSrcElem = texSrcElem;
            s_fsc.diffFnC = diffFnC; s_fsc.fastLightCount = fastLightCount;
            s_fsc.uMul = uMul; s_fsc.vMul = vMul; s_fsc.texScaleS = texScaleS;
            s_fsc.ambReg[0]=ambReg[0]; s_fsc.ambReg[1]=ambReg[1]; s_fsc.ambReg[2]=ambReg[2];
            s_fsc.mulR=mulR; s_fsc.mulG=mulG; s_fsc.mulB=mulB; s_fsc.addR=addR; s_fsc.addG=addG; s_fsc.addB=addB;
            for (u32 k = 0; k < fastLightCount; k++) {
                s_fsc.flx[k]=fastLights[k].lx; s_fsc.fly[k]=fastLights[k].ly; s_fsc.flz[k]=fastLights[k].lz;
                s_fsc.flr[k]=fastLights[k].r; s_fsc.flg[k]=fastLights[k].g; s_fsc.flb[k]=fastLights[k].b;
            }
            s_fsc.pm[0]=pm0; s_fsc.pm[1]=pm1; s_fsc.pm[2]=pm2; s_fsc.pm[3]=pm3;
            s_fsc.pm[4]=pm4; s_fsc.pm[5]=pm5; s_fsc.pm[6]=pm6; s_fsc.pm[7]=pm7;
            s_fsc.pm[8]=pm8; s_fsc.pm[9]=pm9; s_fsc.pm[10]=pm10; s_fsc.pm[11]=pm11;
        }
        const u8* vp = data;
        for (u32 v = 0; v < count; v++, vp += vStride) {
            const u8* posPtr = fastPosPtr(vp);
            if (!posPtr) [[unlikely]] continue;

            float px, py, pz;
            if (posFastF32) {
                px = beFloat(posPtr + 0u);
                py = beFloat(posPtr + 4u);
                pz = beFloat(posPtr + 8u);
            } else {
                px = readComp(posPtr, 0u, hv.posFmt, hv.posScale);
                py = readComp(posPtr, 1u, hv.posFmt, hv.posScale);
                pz = (hv.posComps == 3u) ? readComp(posPtr, 2u, hv.posFmt, hv.posScale) : 0.f;
            }
            BatchVertex& out = dv[nv++];
            if (curPmValid) {
                float32x4_t r = vmlaq_n_f32(vC3, vC0, px);
                r = vmlaq_n_f32(r, vC1, py);
                r = vmlaq_n_f32(r, vC2, pz);
                vst1q_f32(&out.x, r);
            } else {
                out.x = px; out.y = py; out.z = pz;
            }
            float unx = 0.f, uny = 0.f, unz = 1.f;
            if (hasNrmAttr) {
                if (const u8* nPtr = fastNrmPtr(vp)) {
                    float nx, ny, nz;
                    if (nrmFastF32) {
                        nx = beFloat(nPtr + 0u);
                        ny = beFloat(nPtr + 4u);
                        nz = beFloat(nPtr + 8u);
                    } else {
                        nx = readComp(nPtr, 0u, hv.nrmFmt, hv.nrmScale);
                        ny = readComp(nPtr, 1u, hv.nrmFmt, hv.nrmScale);
                        nz = readComp(nPtr, 2u, hv.nrmFmt, hv.nrmScale);
                    }
                    const float inv = fastInvSqrt(nx * nx + ny * ny + nz * nz);
                    unx = nx * inv; uny = ny * inv; unz = nz * inv;
                }
            }
            float ar = ambReg[0], ag = ambReg[1], ab = ambReg[2];
            for (u32 k = 0; k < fastLightCount; k++) {
                const FastLight& fl = fastLights[k];
                float diff = 1.f;
                if (diffFnC == 1u) diff = unx * fl.lx + uny * fl.ly + unz * fl.lz;
                else if (diffFnC == 2u) diff = std::max(0.f, unx * fl.lx + uny * fl.ly + unz * fl.lz);
                ar += fl.r * diff;
                ag += fl.g * diff;
                ab += fl.b * diff;
            }
            float u = 0.f, vtc = 0.f;
            if (hasTexAttr) {
                if (const u8* tPtr = fastTexPtr(vp)) {
                    if (texFastF32) {
                        u = beFloat(tPtr + 0u) * uMul;
                        vtc = beFloat(tPtr + 4u) * vMul;
                    } else if (texFastS16) {
                        u = float(s16(be16(tPtr + 0u))) * (texScaleS * uMul);
                        vtc = float(s16(be16(tPtr + 2u))) * (texScaleS * vMul);
                    } else {
                        u = readComp(tPtr, 0u, hv.texFmt, texScaleS) * uMul;
                        vtc = (hv.texComps == 2u) ? readComp(tPtr, 1u, hv.texFmt, texScaleS) * vMul : 0.f;
                    }
                }
            }
            out.u = u; out.v = vtc;
            out.r = clampU8(std::clamp(ar, 0.f, 1.f) * mulR + addR);
            out.g = clampU8(std::clamp(ag, 0.f, 1.f) * mulG + addG);
            out.b = clampU8(std::clamp(ab, 0.f, 1.f) * mulB + addB);
            out.a = fixedA;
        }
    } else if (needVtxClr && !lightEnC && !lightEnA && !vl.hasPmIdx && simpleDirectUv && (chan >= 0)) {
        c2set(C2_V_VTXCLR);
        vPath = VP_VTXCLR;
        // Ultra-fast unlit vertex-colored path (SA2B stage landtable, buildings, roads, trees, particles!)
        // Eliminates resolveAttr branching, float color conversion, and uses HW MV or NEON 3x4 transform.
        const bool hasTexAttr = needTex && (hv.texType != 0u);
        const float uMul = useGpuUv ? 1.f : uvScaleS;
        const float vMul = useGpuUv ? 1.f : uvScaleT;
        const u32 clrArrOff = s_ren.arrayBase[clrArr] & 0x01FFFFFFu;
        const u32 clrArrStride = s_ren.arrayStride[clrArr];
        const u8* const clrArrBase = memBase + clrArrOff;
        const u32 clrMaxIdx = (clrType >= 2u && clrArrStride > 0u && clrArrOff + clrElemBytes <= kHostMemSize)
                                  ? ((kHostMemSize - clrArrOff - clrElemBytes) / clrArrStride)
                                  : 0u;
        auto fastClrPtr = [&](const u8* vp) __attribute__((always_inline)) -> const u8* {
            if (clrType == 1u) return vp + clrOff;
            const u32 idx = (clrType == 3u) ? u32(be16(vp + clrOff)) : u32(vp[clrOff]);
            if (idx > clrMaxIdx) [[unlikely]] return nullptr;
            return clrArrBase + idx * clrArrStride;
        };
        const bool rawRgba8 = (clrFmt == 5u) && matFromVtxC && matFromVtxA && tev.useRasRgb && tev.useRasA &&
                              tev.constRgb[0] == 1.f && tev.constRgb[1] == 1.f && tev.constRgb[2] == 1.f &&
                              tev.biasRgb[0] == 0.f && tev.biasRgb[1] == 0.f && tev.biasRgb[2] == 0.f &&
                              tev.scaleRgb == 1.f && tev.constA == 1.f && tev.scaleA == 1.f;
        const bool doCpuPm = !useHwMv && curPmValid;
        const float col0[4] = {pm0, pm4, pm8, 0.f};
        const float col1[4] = {pm1, pm5, pm9, 0.f};
        const float col2[4] = {pm2, pm6, pm10, 0.f};
        const float col3[4] = {pm3, pm7, pm11, 0.f};
        const float32x4_t vC0 = vld1q_f32(col0);
        const float32x4_t vC1 = vld1q_f32(col1);
        const float32x4_t vC2 = vld1q_f32(col2);
        const float32x4_t vC3 = vld1q_f32(col3);
        const float mulR = tev.constRgb[0] * tev.scaleRgb;
        const float mulG = tev.constRgb[1] * tev.scaleRgb;
        const float mulB = tev.constRgb[2] * tev.scaleRgb;
        const float addR = tev.biasRgb[0] * tev.scaleRgb;
        const float addG = tev.biasRgb[1] * tev.scaleRgb;
        const float addB = tev.biasRgb[2] * tev.scaleRgb;
        const float mulA = tev.constA * tev.scaleA;
        const u8 defR = clampU8(((tev.useRasRgb ? matReg[0] * tev.constRgb[0] : tev.constRgb[0]) + tev.biasRgb[0]) * tev.scaleRgb);
        const u8 defG = clampU8(((tev.useRasRgb ? matReg[1] * tev.constRgb[1] : tev.constRgb[1]) + tev.biasRgb[1]) * tev.scaleRgb);
        const u8 defB = clampU8(((tev.useRasRgb ? matReg[2] * tev.constRgb[2] : tev.constRgb[2]) + tev.biasRgb[2]) * tev.scaleRgb);
        const u8 defA = clampU8((tev.useRasA ? (matReg[3] * tev.constA) : tev.constA) * tev.scaleA);
        if (useIndexed && !inDl) {
            s_fsc.gen = s_ren.drawStateGen; s_fsc.nonMtxGen = s_ren.nonMtxGen; s_fsc.ninja2D = ninja2D;
            s_fsc.fmt = fmt; s_fsc.widescreen = widescreen; s_fsc.kind = 3u; s_fsc.hwMv = useHwMv;
            s_fsc.curPmValid = curPmValid; s_fsc.hasTexAttr = hasTexAttr;
            s_fsc.posFastF32 = posFastF32; s_fsc.texFastF32 = texFastF32; s_fsc.texFastS16 = texFastS16;
            s_fsc.rawRgba8 = rawRgba8; s_fsc.matFromVtxC = matFromVtxC; s_fsc.matFromVtxA = matFromVtxA;
            s_fsc.useRasRgb = tev.useRasRgb; s_fsc.useRasA = tev.useRasA;
            s_fsc.defR = defR; s_fsc.defG = defG; s_fsc.defB = defB; s_fsc.defA = defA;
            s_fsc.texSrcTc = texSrcTc; s_fsc.texSrcElem = texSrcElem;
            s_fsc.clrType = clrType; s_fsc.clrOff = clrOff; s_fsc.clrFmt = clrFmt; s_fsc.clrArr = clrArr; s_fsc.clrElemBytes = clrElemBytes;
            s_fsc.uMul = uMul; s_fsc.vMul = vMul; s_fsc.texScaleS = texScaleS;
            s_fsc.mulR = mulR; s_fsc.mulG = mulG; s_fsc.mulB = mulB;
            s_fsc.addR = addR; s_fsc.addG = addG; s_fsc.addB = addB; s_fsc.mulA = mulA;
            s_fsc.pm[0]=pm0; s_fsc.pm[1]=pm1; s_fsc.pm[2]=pm2; s_fsc.pm[3]=pm3;
            s_fsc.pm[4]=pm4; s_fsc.pm[5]=pm5; s_fsc.pm[6]=pm6; s_fsc.pm[7]=pm7;
            s_fsc.pm[8]=pm8; s_fsc.pm[9]=pm9; s_fsc.pm[10]=pm10; s_fsc.pm[11]=pm11;
        }
        const u8* vp = data;
        if (hv.posType == 1u && posFastF32 && (useHwMv || curPmValid) && hv.posOff + 16u <= vStride &&
            clrType == 1u && clrFmt == 5u && (!hasTexAttr || (hv.texType == 1u && texFastS16))) [[likely]] {
            const u32 pOff = hv.posOff;
            const u32 tOff = hv.texOff;
            const float uvStepArr[2] = {texScaleS * uMul, texScaleS * vMul};
            const float32x2_t vUvStep = vld1_f32(uvStepArr);
            const float32x2_t vUvZero = vdup_n_f32(0.f);
            auto decodeUvS16Neon = [vUvStep](const u8* p) __attribute__((always_inline)) -> float32x2_t {
                u32 raw;
                std::memcpy(&raw, p, 4);
                const uint8x8_t b = vreinterpret_u8_u32(vdup_n_u32(raw));
                const int16x4_t s16v = vreinterpret_s16_u8(vrev16_u8(b));
                return vmul_f32(vcvt_f32_s32(vget_low_s32(vmovl_s16(s16v))), vUvStep);
            };
            auto tintRgba8PairNeon = [](const u8* p0, const u8* p1, float32x4_t vMul, float32x4_t vAdd) __attribute__((always_inline)) -> uint32x2_t {
                u32 r0, r1;
                std::memcpy(&r0, p0, 4);
                std::memcpy(&r1, p1, 4);
                const uint16x8_t u16 = vmovl_u8(vreinterpret_u8_u32(vset_lane_u32(r1, vdup_n_u32(r0), 1)));
                const float32x4_t f0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(u16)));
                const float32x4_t f1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(u16)));
                const float32x4_t vZero = vdupq_n_f32(0.f);
                const float32x4_t v255 = vdupq_n_f32(255.f);
                const float32x4_t o0 = vminq_f32(vmaxq_f32(vmlaq_f32(vAdd, f0, vMul), vZero), v255);
                const float32x4_t o1 = vminq_f32(vmaxq_f32(vmlaq_f32(vAdd, f1, vMul), vZero), v255);
                const uint16x8_t q16 = vcombine_u16(vmovn_u32(vcvtq_u32_f32(o0)), vmovn_u32(vcvtq_u32_f32(o1)));
                return vreinterpret_u32_u8(vmovn_u16(q16));
            };
            if (rawRgba8) {
                if (useHwMv) {
                    u32 v = 0u;
                    for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                        const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                        const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + pOff)));
                        BatchVertex& out0 = dv[nv++];
                        BatchVertex& out1 = dv[nv++];
                        vst1q_f32(&out0.x, p0);
                        vst1q_f32(&out1.x, p1);
                        if (hasTexAttr) {
                            vst1_f32(&out0.u, decodeUvS16Neon(vp + tOff));
                            vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + tOff));
                        } else {
                            vst1_f32(&out0.u, vUvZero);
                            vst1_f32(&out1.u, vUvZero);
                        }
                        std::memcpy(&out0.r, vp + clrOff, 4);
                        std::memcpy(&out1.r, vp + vStride + clrOff, 4);
                    }
                    if (v < count) {
                        const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                        BatchVertex& out = dv[nv++];
                        vst1q_f32(&out.x, p);
                        vst1_f32(&out.u, hasTexAttr ? decodeUvS16Neon(vp + tOff) : vUvZero);
                        std::memcpy(&out.r, vp + clrOff, 4);
                    }
                } else {
                    u32 v = 0u;
                    for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                        const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                        const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + pOff)));
                        float32x4_t r0 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p0), 0);
                        float32x4_t r1 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p1), 0);
                        r0 = vmlaq_lane_f32(r0, vC1, vget_low_f32(p0), 1);
                        r1 = vmlaq_lane_f32(r1, vC1, vget_low_f32(p1), 1);
                        r0 = vmlaq_lane_f32(r0, vC2, vget_high_f32(p0), 0);
                        r1 = vmlaq_lane_f32(r1, vC2, vget_high_f32(p1), 0);
                        BatchVertex& out0 = dv[nv++];
                        BatchVertex& out1 = dv[nv++];
                        vst1q_f32(&out0.x, r0);
                        vst1q_f32(&out1.x, r1);
                        if (hasTexAttr) {
                            vst1_f32(&out0.u, decodeUvS16Neon(vp + tOff));
                            vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + tOff));
                        } else {
                            vst1_f32(&out0.u, vUvZero);
                            vst1_f32(&out1.u, vUvZero);
                        }
                        std::memcpy(&out0.r, vp + clrOff, 4);
                        std::memcpy(&out1.r, vp + vStride + clrOff, 4);
                    }
                    if (v < count) {
                        const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                        float32x4_t r = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p), 0);
                        r = vmlaq_lane_f32(r, vC1, vget_low_f32(p), 1);
                        r = vmlaq_lane_f32(r, vC2, vget_high_f32(p), 0);
                        BatchVertex& out = dv[nv++];
                        vst1q_f32(&out.x, r);
                        vst1_f32(&out.u, hasTexAttr ? decodeUvS16Neon(vp + tOff) : vUvZero);
                        std::memcpy(&out.r, vp + clrOff, 4);
                    }
                }
            } else {
                const float mArr[4] = {
                    (matFromVtxC && tev.useRasRgb) ? mulR : 0.f,
                    (matFromVtxC && tev.useRasRgb) ? mulG : 0.f,
                    (matFromVtxC && tev.useRasRgb) ? mulB : 0.f,
                    (matFromVtxA && tev.useRasA)   ? mulA : 0.f,
                };
                const float aArr[4] = {
                    (matFromVtxC && tev.useRasRgb) ? (addR * 255.f + 0.5f) : (float(defR) + 0.5f),
                    (matFromVtxC && tev.useRasRgb) ? (addG * 255.f + 0.5f) : (float(defG) + 0.5f),
                    (matFromVtxC && tev.useRasRgb) ? (addB * 255.f + 0.5f) : (float(defB) + 0.5f),
                    (matFromVtxA && tev.useRasA)   ? 0.5f                  : (float(defA) + 0.5f),
                };
                const float32x4_t vMul = vld1q_f32(mArr);
                const float32x4_t vAdd = vld1q_f32(aArr);
                if (useHwMv) {
                    u32 v = 0u;
                    for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                        const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                        const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + pOff)));
                        const uint32x2_t cPk = tintRgba8PairNeon(vp + clrOff, vp + vStride + clrOff, vMul, vAdd);
                        BatchVertex& out0 = dv[nv++];
                        BatchVertex& out1 = dv[nv++];
                        vst1q_f32(&out0.x, p0);
                        vst1q_f32(&out1.x, p1);
                        if (hasTexAttr) {
                            vst1_f32(&out0.u, decodeUvS16Neon(vp + tOff));
                            vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + tOff));
                        } else {
                            vst1_f32(&out0.u, vUvZero);
                            vst1_f32(&out1.u, vUvZero);
                        }
                        vst1_lane_u32(reinterpret_cast<uint32_t*>(&out0.r), cPk, 0);
                        vst1_lane_u32(reinterpret_cast<uint32_t*>(&out1.r), cPk, 1);
                    }
                    if (v < count) {
                        const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                        const uint32x2_t cPk = tintRgba8PairNeon(vp + clrOff, vp + clrOff, vMul, vAdd);
                        BatchVertex& out = dv[nv++];
                        vst1q_f32(&out.x, p);
                        vst1_f32(&out.u, hasTexAttr ? decodeUvS16Neon(vp + tOff) : vUvZero);
                        vst1_lane_u32(reinterpret_cast<uint32_t*>(&out.r), cPk, 0);
                    }
                } else {
                    u32 v = 0u;
                    for (; v + 1u < count; v += 2u, vp += vStride * 2u) {
                        const float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                        const float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + vStride + pOff)));
                        float32x4_t r0 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p0), 0);
                        float32x4_t r1 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p1), 0);
                        r0 = vmlaq_lane_f32(r0, vC1, vget_low_f32(p0), 1);
                        r1 = vmlaq_lane_f32(r1, vC1, vget_low_f32(p1), 1);
                        r0 = vmlaq_lane_f32(r0, vC2, vget_high_f32(p0), 0);
                        r1 = vmlaq_lane_f32(r1, vC2, vget_high_f32(p1), 0);
                        const uint32x2_t cPk = tintRgba8PairNeon(vp + clrOff, vp + vStride + clrOff, vMul, vAdd);
                        BatchVertex& out0 = dv[nv++];
                        BatchVertex& out1 = dv[nv++];
                        vst1q_f32(&out0.x, r0);
                        vst1q_f32(&out1.x, r1);
                        if (hasTexAttr) {
                            vst1_f32(&out0.u, decodeUvS16Neon(vp + tOff));
                            vst1_f32(&out1.u, decodeUvS16Neon(vp + vStride + tOff));
                        } else {
                            vst1_f32(&out0.u, vUvZero);
                            vst1_f32(&out1.u, vUvZero);
                        }
                        vst1_lane_u32(reinterpret_cast<uint32_t*>(&out0.r), cPk, 0);
                        vst1_lane_u32(reinterpret_cast<uint32_t*>(&out1.r), cPk, 1);
                    }
                    if (v < count) {
                        const float32x4_t p = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp + pOff)));
                        float32x4_t r = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p), 0);
                        r = vmlaq_lane_f32(r, vC1, vget_low_f32(p), 1);
                        r = vmlaq_lane_f32(r, vC2, vget_high_f32(p), 0);
                        const uint32x2_t cPk = tintRgba8PairNeon(vp + clrOff, vp + clrOff, vMul, vAdd);
                        BatchVertex& out = dv[nv++];
                        vst1q_f32(&out.x, r);
                        vst1_f32(&out.u, hasTexAttr ? decodeUvS16Neon(vp + tOff) : vUvZero);
                        vst1_lane_u32(reinterpret_cast<uint32_t*>(&out.r), cPk, 0);
                    }
                }
            }
        } else for (u32 v = 0; v < count; v++, vp += vStride) {
            const u8* posPtr = fastPosPtr(vp);
            if (!posPtr) [[unlikely]] continue;

            float px, py, pz;
            if (posFastF32) {
                px = beFloat(posPtr + 0u);
                py = beFloat(posPtr + 4u);
                pz = beFloat(posPtr + 8u);
            } else {
                px = readComp(posPtr, 0u, hv.posFmt, hv.posScale);
                py = readComp(posPtr, 1u, hv.posFmt, hv.posScale);
                pz = (hv.posComps == 3u) ? readComp(posPtr, 2u, hv.posFmt, hv.posScale) : 0.f;
            }
            BatchVertex& out = dv[nv++];
            if (doCpuPm) {
                float32x4_t r = vmlaq_n_f32(vC3, vC0, px);
                r = vmlaq_n_f32(r, vC1, py);
                r = vmlaq_n_f32(r, vC2, pz);
                vst1q_f32(&out.x, r);
            } else {
                out.x = px; out.y = py; out.z = pz;
            }

            u8 vR = defR, vG = defG, vB = defB, vA = defA;
            if (const u8* cPtr = fastClrPtr(vp)) {
                if (rawRgba8) {
                    vR = cPtr[0];
                    vG = cPtr[1];
                    vB = cPtr[2];
                    vA = cPtr[3];
                } else {
                    float vc[4];
                    readGxColor(cPtr, clrFmt, vc);
                    if (matFromVtxC && tev.useRasRgb) {
                        vR = clampU8(vc[0] * mulR + addR);
                        vG = clampU8(vc[1] * mulG + addG);
                        vB = clampU8(vc[2] * mulB + addB);
                    }
                    if (matFromVtxA && tev.useRasA) {
                        vA = clampU8(vc[3] * mulA);
                    }
                }
            }

            float u = 0.f, vtc = 0.f;
            if (hasTexAttr) {
                if (const u8* tPtr = fastTexPtr(vp)) {
                    if (texFastF32) {
                        u = beFloat(tPtr + 0u) * uMul;
                        vtc = beFloat(tPtr + 4u) * vMul;
                    } else if (texFastS16) {
                        u = float(s16(be16(tPtr + 0u))) * (texScaleS * uMul);
                        vtc = float(s16(be16(tPtr + 2u))) * (texScaleS * vMul);
                    } else {
                        u = readComp(tPtr, 0u, hv.texFmt, texScaleS) * uMul;
                        vtc = (hv.texComps == 2u) ? readComp(tPtr, 1u, hv.texFmt, texScaleS) * vMul : 0.f;
                    }
                }
            }
            out.u = u; out.v = vtc;
            out.r = vR; out.g = vG; out.b = vB; out.a = vA;
        }
    } else for (u32 v = 0; v < count; v++) {
        const u8* vp = data + v * vStride;
        bool skip = false;
        const u8* posPtr = resolveAttr(vp, hv.posOff, hv.posType, 0u, vl.posElemBytes, skip);
        if (skip || !posPtr) continue;

        float px, py, pz;
        if (posFastF32) {
            px = beFloat(posPtr + 0u);
            py = beFloat(posPtr + 4u);
            pz = beFloat(posPtr + 8u);
        } else {
            px = readComp(posPtr, 0u, hv.posFmt, hv.posScale);
            py = readComp(posPtr, 1u, hv.posFmt, hv.posScale);
            pz = (hv.posComps == 3u) ? readComp(posPtr, 2u, hv.posFmt, hv.posScale) : 0.f;
        }

        if (vl.hasPmIdx) {
            const u32 pmIdx = vp[0] & 0x3Fu;
            if (pmIdx != curPmIdx) {
                curPmIdx = pmIdx;
                loadPmNm(pmIdx);
            }
        }
        float ex = px, ey = py, ez = pz;
        if (!useHwMv && curPmValid) {
            ex = pm0 * px + pm1 * py + pm2 * pz + pm3;
            ey = pm4 * px + pm5 * py + pm6 * pz + pm7;
            ez = pm8 * px + pm9 * py + pm10 * pz + pm11;
        }

        float nx = 0.f, ny = 0.f, nz = 1.f;
        if (needNrm && hv.nrmType != 0u) {
            bool dummySkip = false;
            if (const u8* nPtr = resolveAttr(vp, hv.nrmOff, hv.nrmType, 1u, vl.nrmElemBytes, dummySkip)) {
                nx = readComp(nPtr, 0u, hv.nrmFmt, hv.nrmScale);
                ny = readComp(nPtr, 1u, hv.nrmFmt, hv.nrmScale);
                nz = readComp(nPtr, 2u, hv.nrmFmt, hv.nrmScale);
            }
        }

        u8 vR = constR, vG = constG, vB = constB, vA = constA;
        if (!constColor) {
            float cr = 1.f, cg = 1.f, cb = 1.f, ca = 1.f;
            if (tev.useRasRgb || tev.useRasA) {
                if (chan < 0) {
                    cr = cg = cb = ca = 0.f;
                } else {
                    float vtxClr[4] = {1.f, 1.f, 1.f, 1.f};
                    if (needVtxClr) {
                        bool dummySkip = false;
                        if (const u8* cPtr = resolveAttr(vp, clrOff, clrType, clrArr, clrElemBytes, dummySkip)) {
                            readGxColor(cPtr, clrFmt, vtxClr);
                        }
                    }
                    const float* matC = (matFromVtxC && clrType != 0u) ? vtxClr : matReg;
                    const float matA = (matFromVtxA && clrType != 0u) ? vtxClr[3] : matReg[3];

                    if (lightEnC) {
                        const float* ambC = (ambFromVtxC && clrType != 0u) ? vtxClr : ambReg;
                        float ar = ambC[0], ag = ambC[1], ab = ambC[2];
                        if (lightMaskC) {
                            if (useFastLit && !vl.hasPmIdx) {
                                const float invN = fastInvSqrt(nx * nx + ny * ny + nz * nz);
                                const float unx = nx * invN, uny = ny * invN, unz = nz * invN;
                                for (u32 k = 0; k < fastLightCount; k++) {
                                    const FastLight& fl = fastLights[k];
                                    float diff = 1.f;
                                    if (diffFnC == 1u) diff = unx * fl.lx + uny * fl.ly + unz * fl.lz;
                                    else if (diffFnC == 2u) diff = std::max(0.f, unx * fl.lx + uny * fl.ly + unz * fl.lz);
                                    ar += fl.r * diff;
                                    ag += fl.g * diff;
                                    ab += fl.b * diff;
                                }
                            } else {
                                float enx = nx, eny = ny, enz = nz;
                                if (curNmValid) {
                                    enx = nm0 * nx + nm1 * ny + nm2 * nz;
                                    eny = nm3 * nx + nm4 * ny + nm5 * nz;
                                    enz = nm6 * nx + nm7 * ny + nm8 * nz;
                                }
                                if (useFastLit) {
                                    const float invN = fastInvSqrt(enx * enx + eny * eny + enz * enz);
                                    enx *= invN; eny *= invN; enz *= invN;
                                    for (u32 k = 0; k < fastLightCount; k++) {
                                        const FastLight& fl = fastLights[k];
                                        float diff = 1.f;
                                        if (diffFnC == 1u) diff = enx * fl.lx + eny * fl.ly + enz * fl.lz;
                                        else if (diffFnC == 2u) diff = std::max(0.f, enx * fl.lx + eny * fl.ly + enz * fl.lz);
                                        ar += fl.r * diff;
                                        ag += fl.g * diff;
                                        ab += fl.b * diff;
                                    }
                                } else {
                                    const float nlen = std::sqrt(enx * enx + eny * eny + enz * enz);
                                    if (nlen > 1e-6f) {
                                        const float invN = 1.f / nlen;
                                        enx *= invN; eny *= invN; enz *= invN;
                                    }
                                    for (u32 li = 0; li < 8u; li++) {
                                        if (!(lightMaskC & (1u << li))) continue;
                                        float lx = lights.pos[li][0] - ex;
                                        float ly = lights.pos[li][1] - ey;
                                        float lz = lights.pos[li][2] - ez;
                                        const float d2 = lx * lx + ly * ly + lz * lz;
                                        const float dist = std::sqrt(d2);
                                        if (dist > 1e-6f) {
                                            const float invD = 1.f / dist;
                                            lx *= invD; ly *= invD; lz *= invD;
                                        }
                                        float diff = 1.f;
                                        if (diffFnC == 1u) diff = enx * lx + eny * ly + enz * lz;
                                        else if (diffFnC == 2u) diff = std::max(0.f, enx * lx + eny * ly + enz * lz);

                                        float atten = 1.f;
                                        if (attenEnC) {
                                            if (attenSpotC) {
                                                const float cosA = std::max(0.f, -(lx * lights.dir[li][0] + ly * lights.dir[li][1] + lz * lights.dir[li][2]));
                                                const float fa = std::max(0.f, lights.cosAttn[li][0] + lights.cosAttn[li][1] * cosA + lights.cosAttn[li][2] * cosA * cosA);
                                                const float denom = lights.distAttn[li][0] + lights.distAttn[li][1] * dist + lights.distAttn[li][2] * d2;
                                                atten = (denom > 1e-6f) ? (fa / denom) : fa;
                                            } else {
                                                const float dot = std::max(0.f, enx * lights.dir[li][0] + eny * lights.dir[li][1] + enz * lights.dir[li][2]);
                                                atten = std::max(0.f, lights.cosAttn[li][0] + lights.cosAttn[li][1] * dot + lights.cosAttn[li][2] * dot * dot);
                                            }
                                        }
                                        const float w = diff * atten;
                                        ar += lights.color[li][0] * w;
                                        ag += lights.color[li][1] * w;
                                        ab += lights.color[li][2] * w;
                                    }
                                }
                            }
                        }
                        cr = std::clamp(ar, 0.f, 1.f) * matC[0];
                        cg = std::clamp(ag, 0.f, 1.f) * matC[1];
                        cb = std::clamp(ab, 0.f, 1.f) * matC[2];
                    } else {
                        cr = matC[0];
                        cg = matC[1];
                        cb = matC[2];
                    }

                    ca = matA;
                    if (lightEnA) {
                        const bool ambFromVtxA = ((alpCtrl >> 6) & 1u) != 0;
                        const float ambA = (ambFromVtxA && clrType != 0u) ? vtxClr[3] : ambReg[3];
                        ca = std::clamp(ambA, 0.f, 1.f) * matA;
                    }
                }
            }

            const float outR = ((tev.useRasRgb ? cr * tev.constRgb[0] : tev.constRgb[0]) + tev.biasRgb[0]) * tev.scaleRgb;
            const float outG = ((tev.useRasRgb ? cg * tev.constRgb[1] : tev.constRgb[1]) + tev.biasRgb[1]) * tev.scaleRgb;
            const float outB = ((tev.useRasRgb ? cb * tev.constRgb[2] : tev.constRgb[2]) + tev.biasRgb[2]) * tev.scaleRgb;
            const float outA = (tev.useRasA ? (ca * tev.constA) : tev.constA) * tev.scaleA;
            vR = clampU8(outR);
            vG = clampU8(outG);
            vB = clampU8(outB);
            vA = clampU8(outA);
        }

        float u = 0.f, vtc = 0.f;
        if (needTex) {
            float ix = 0.f, iy = 0.f, iz = 1.f;
            if (tgSrcRow == 0u) {
                ix = px; iy = py; iz = pz;
            } else if (tgSrcRow == 1u) {
                ix = nx; iy = ny; iz = nz;
            } else if (texDirectSrc) {
                if (hv.texType != 0u) {
                    bool dummySkip = false;
                    if (const u8* tPtr = resolveAttr(vp, hv.texOff, hv.texType, 4u + texSrcTc, texSrcElem, dummySkip)) {
                        if (texFastF32) {
                            ix = beFloat(tPtr + 0u);
                            iy = beFloat(tPtr + 4u);
                        } else {
                            ix = readComp(tPtr, 0u, hv.texFmt, hv.texScale);
                            iy = (hv.texComps == 2u) ? readComp(tPtr, 1u, hv.texFmt, hv.texScale) : 0.f;
                        }
                    }
                }
            }

            if (vl.hasTmIdx[tcIdx]) {
                const u32 tmIdx = vp[vl.tmIdxOff[tcIdx]] & 0x3Fu;
                if (tmIdx != curTmIdx) {
                    curTmIdx = tmIdx;
                    loadTm(tmIdx);
                }
            }
            float q = 1.f;
            if (curTmIdentity) {
                u = ix; vtc = iy; q = iz;
            } else {
                u = tm0 * ix + tm1 * iy + tm2 * iz + tm3;
                vtc = tm4 * ix + tm5 * iy + tm6 * iz + tm7;
                if (tgProj && curTmIdx * 4u + 11u < 0x100u) {
                    q = tm8 * ix + tm9 * iy + tm10 * iz + tm11;
                }
            }

            if (dualActive) {
                float dx = u, dy = vtc, dz = tgProj ? q : 1.f;
                if (dualNorm) {
                    const float inv = fastInvSqrt(dx * dx + dy * dy + dz * dz);
                    dx *= inv; dy *= inv; dz *= inv;
                }
                const u32 dm = 0x500u + dualMtxIdx * 4u;
                if (dm + 11u < 0x600u) {
                    u = s_ren.xff(dm + 0u) * dx + s_ren.xff(dm + 1u) * dy + s_ren.xff(dm + 2u) * dz + s_ren.xff(dm + 3u);
                    vtc = s_ren.xff(dm + 4u) * dx + s_ren.xff(dm + 5u) * dy + s_ren.xff(dm + 6u) * dz + s_ren.xff(dm + 7u);
                    q = s_ren.xff(dm + 8u) * dx + s_ren.xff(dm + 9u) * dy + s_ren.xff(dm + 10u) * dz + s_ren.xff(dm + 11u);
                }
                if (std::fabs(q) > 1e-6f) {
                    u /= q; vtc /= q;
                }
            } else if (tgProj && std::fabs(q) > 1e-6f) {
                u /= q; vtc /= q;
            }

            if (!useGpuUv) {
                u *= uvScaleS;
                vtc *= uvScaleT;
            }
        }

        dv[nv++] = BatchVertex{ex, ey, ez, u, vtc, vR, vG, vB, vA};
    }
    c2set(C2_VERTS);
    vtxPathAdd(vPath, nv);
    if (vPath == VP_GENERIC && nv != 0u) {
        auto why = [&](u8 r) { g_vitaGenWhy[r].fetch_add(nv, std::memory_order_relaxed); };
        if (vl.hasPmIdx) why(GW_PMIDX);
        if (needTex && !texDirectSrc) why(GW_TGSRC);
        if (needTex && texDirectSrc && !curTmIdentity) why(GW_TEXMTX);
        if (needTex && texDirectSrc && vl.hasTmIdx[tcIdx]) why(GW_TMIDX);
        if (needTex && texDirectSrc && dualActive) why(GW_DUAL);
        if (needTex && texDirectSrc && tgProj) why(GW_PROJ);
        if (needVtxClr && lightEnC) why(GW_VCLRLIT);
        if (lightEnA) why(GW_LITA);
        if (!tev.useRasRgb) why(GW_NORAS);
        if (lightEnC && !useFastLit) why(GW_LITNOFAST);
        if (!useHwMv) why(GW_SWMV);
        if (!needTex) why(GW_NOTEX);
    }

    // Targeted snowboard dust particle diagnostic (efftex_common.prs[36..43] = 32x32 RGB5A3 fmt=5)
    if (nv >= 3u && targetState.textured && texW == 32u && texH == 32u && s_texLru.size() >= 320u) {
        const u32 rImg0 = (tev.texMap < 4) ? (0x88u + u32(tev.texMap)) : (0xA8u + u32(tev.texMap - 4));
        const u32 texFmt = (s_ren.bp[rImg0] >> 20) & 0xFu;
        if (texFmt == 5u) {
            static u32 s_ptclDbgCount = 0;
            static u64 s_ptclDbgSeen[16]{};
            if (s_ptclDbgCount < 16u) {
                const u32 cm0 = s_ren.bp[0x41u];
                const u32 c0 = s_ren.bp[0xC0u], a0 = s_ren.bp[0xC1u];
                u32 cPx = 0, mPx = 0;
                GLenum glT = 0;
                for (const TexEntry& te : s_texLru) {
                    if (te.slot == texSlot) { cPx = te.dbgCornerPx; mPx = te.dbgCenterPx; glT = te.dbgGlType; break; }
                }
                const u64 sig = (u64(cPx) << 32) ^ (u64(cm0 & 0xFFFu) << 16) ^ u64(c0 & 0xFFFFu);
                bool found = false;
                for (u32 k = 0; k < s_ptclDbgCount; k++) {
                    if (s_ptclDbgSeen[k] == sig) { found = true; break; }
                }
                if (!found) {
                    s_ptclDbgSeen[s_ptclDbgCount++] = sig;
                    const u32 numSt = ((s_ren.bp[0x00] >> 10) & 0xFu) + 1u;
                    log("[ptcl-dbg] p=%02X fmt=%u %ux%u tm=%.0f glT=%X st=%u cm0=%06X af=%06X c0=%06X a0=%06X c1=%06X a1=%06X uv0=(%.2f,%.2f) uv1=(%.2f,%.2f) col0=(%u,%u,%u,%u) pxC=%08X pxM=%08X cnt=%u\n",
                        prim, texFmt, texW, texH, texEnvToCode(targetState.textured, targetState.texEnvMode),
                        unsigned(glT), numSt, cm0, s_ren.bp[0xF3u], c0, a0, s_ren.bp[0xC2u], s_ren.bp[0xC3u],
                        dv[0].u, dv[0].v, dv[nv - 1u].u, dv[nv - 1u].v,
                        dv[0].r, dv[0].g, dv[0].b, dv[0].a, cPx, mPx, count);
                }
            }
        }
    }

    if (useIndexed) {
        if (nv < count) {
            s_curPrep->verts.resize(vInsertBase + nv);
        }
        const size_t nIdx = triIdxCount(prim, nv);
        if (nv == 0u || nIdx == 0u) {
            if (nv > 0u) s_curPrep->verts.resize(vInsertBase);
            return true;
        }
        const u16 idxBase = s_batchAbsIdx ? u16(s_batchStartVert + s_batchVertCount) : u16(s_batchVertCount);
        appendPrimIndices(s_curPrep->indices, idxBase, nv, prim);
        s_batchVertCount += u32(nv);
        s_batchIdxCount += u32(nIdx);
        s_curPrep->vertCount += nv;
        return true;
    }

    if (nv == 0u) return true;

    auto pushTri = [&](const BatchVertex& v0, const BatchVertex& v1, const BatchVertex& v2) __attribute__((always_inline)) {
        if (s_batchVertCount + 3u > kMaxBatchVerts) flushBatch();
        s_curPrep->verts.push_back(v0);
        s_curPrep->verts.push_back(v1);
        s_curPrep->verts.push_back(v2);
        s_batchVertCount += 3u;
        s_curPrep->vertCount += 3u;
    };

    switch (prim) {
    case 0x80u:
    case 0x88u:
        for (size_t i = 0; i + 3 < nv; i += 4) {
            pushTri(dv[i + 0], dv[i + 1], dv[i + 2]);
            pushTri(dv[i + 0], dv[i + 2], dv[i + 3]);
        }
        break;
    case 0x90u:
        for (size_t i = 0; i + 2 < nv; i += 3) {
            pushTri(dv[i + 0], dv[i + 1], dv[i + 2]);
        }
        break;
    case 0x98u:
        for (size_t i = 2; i < nv; i++) {
            if ((i & 1u) == 0u) pushTri(dv[i - 2], dv[i - 1], dv[i]);
            else pushTri(dv[i - 1], dv[i - 2], dv[i]);
        }
        break;
    case 0xA0u:
        for (size_t i = 2; i < nv; i++) {
            pushTri(dv[0], dv[i - 1], dv[i]);
        }
        break;
    case 0xA8u:  // GX_LINES
        for (size_t i = 0; i + 1 < nv; i += 2) {
            if (s_batchVertCount + 2u > kMaxBatchVerts) flushBatch();
            s_curPrep->verts.push_back(dv[i]);
            s_curPrep->verts.push_back(dv[i + 1]);
            s_batchVertCount += 2u;
            s_curPrep->vertCount += 2u;
        }
        break;
    case 0xB0u:  // GX_LINESTRIP
        for (size_t i = 1; i < nv; i++) {
            if (s_batchVertCount + 2u > kMaxBatchVerts) flushBatch();
            s_curPrep->verts.push_back(dv[i - 1]);
            s_curPrep->verts.push_back(dv[i]);
            s_batchVertCount += 2u;
            s_curPrep->vertCount += 2u;
        }
        break;
    case 0xB8u: {  // GX_POINTS -> screen-aligned 2-triangle quads sized from BP 0x22 (GXSetPointSize)
        const u32 ptRaw = (s_ren.bp[0x22u] >> 8) & 0xFFu;
        const float ptPx = std::max(1.5f, float(ptRaw ? ptRaw : 6u) / 6.f);
        const float ndcHalfY = ptPx / 480.f;
        const float vpAspect = (targetState.vpH > 0) ? (float(targetState.vpW) / float(targetState.vpH)) : (4.f / 3.f);
        const float ndcHalfX = ndcHalfY / vpAspect;
        const float absP0 = std::fabs(targetState.proj[0]);
        const float absP2 = std::fabs(targetState.proj[5]);
        if (absP0 < 1e-6f || absP2 < 1e-6f) break;
        const float sx = ndcHalfX / absP0;
        const float sy = ndcHalfY / absP2;
        const bool persp = (targetState.proj[11] < -0.5f);
        for (size_t i = 0; i < nv; i++) {
            const BatchVertex& p = dv[i];
            float dx = sx, dy = sy;
            if (persp) {
                const float w = -p.z;
                if (w <= 1e-4f) continue;
                dx = sx * w;
                dy = sy * w;
            }
            BatchVertex v0 = p, v1 = p, v2 = p, v3 = p;
            v0.x = p.x - dx; v0.y = p.y - dy;
            v1.x = p.x + dx; v1.y = p.y - dy;
            v2.x = p.x + dx; v2.y = p.y + dy;
            v3.x = p.x - dx; v3.y = p.y + dy;
            pushTri(v0, v1, v2);
            pushTri(v0, v2, v3);
        }
        break;
    }
    default:
        break;
    }
    return true;
}

bool tryReplayWholeDl(u32 phys, size_t safeSize, bool widescreen) {
    if (!s_curPrep || !s_cgReady || safeSize < 8u || safeSize > 0x200000u) return false;
    const u8* const dlPtr = hostp(0x80000000u | phys);
    u32 fp0 = 0u, fpLast = 0u;
    std::memcpy(&fp0, dlPtr, 4);
    std::memcpy(&fpLast, dlPtr + safeSize - 4u, 4);

    const u32 setIdx = u32((phys ^ (u32(safeSize) << 15)) * 2654435761u) >> (32u - 11u);
    static_assert(kWholeDlSets == (1u << 11), "setIdx takes 11 bits");
    WholeDlEntry* set = s_wholeDlCache[setIdx];
    WholeDlEntry* entry = nullptr;
    for (int w = 0; w < 2; w++) {
        WholeDlEntry& e = set[w];
        if (e.dlPhys == phys && e.dlSize == u32(safeSize) &&
            e.dlFp0 == fp0 && e.dlFpLast == fpLast &&
            e.scanVcdLo == s_ren.vcdLo && e.scanVcdHi == s_ren.vcdHi &&
            e.scanVatA == s_ren.vatA[e.fmt] && e.scanVatB == s_ren.vatB[e.fmt] && e.scanVatC == s_ren.vatC[e.fmt]) {
            entry = &e;
            break;
        }
    }
    if (!entry) {
        WholeDlEntry& dst = (set[0].dlPhys == 0u || set[0].lastUsedFrame <= set[1].lastUsedFrame) ? set[0] : set[1];
        dst.dlPhys = phys;
        dst.dlSize = u32(safeSize);
        dst.dlFp0 = fp0;
        dst.dlFpLast = fpLast;
        dst.scanVcdLo = s_ren.vcdLo;
        dst.scanVcdHi = s_ren.vcdHi;
        dst.eligible = false;
        dst.cache.dataPhys = 0u;

        bool ok = true;
        bool hasFmt = false;
        u32 commonFmt = 0u, vsize = 0u, firstOff = 0u, totV = 0u, totI = 0u;
        u16 nPrims = 0u;
        size_t off = 0u;
        while (off < safeSize) {
            const u8 op = dlPtr[off];
            if (op == CMD_NOP) {
                while (off < safeSize && dlPtr[off] == CMD_NOP) off++;
                continue;
            }
            const u32 prim = op & 0xF8u;
            if (prim != 0x80u && prim != 0x88u && prim != 0x90u && prim != 0x98u && prim != 0xA0u) {
                ok = false;
                break;
            }
            if (off + 3u > safeSize) { ok = false; break; }
            const u32 f = op & 7u;
            if (!hasFmt) {
                hasFmt = true;
                commonFmt = f;
                vsize = getVtxLayout(f).vsize;
                firstOff = u32(off + 3u);
                if (vsize == 0u) { ok = false; break; }
            } else if (f != commonFmt) {
                ok = false;
                break;
            }
            const u32 cnt = be16(dlPtr + off + 1u);
            const size_t len = 3u + size_t(cnt) * size_t(vsize);
            if (off + len > safeSize) { ok = false; break; }
            totV += cnt;
            totI += u32(triIdxCount(prim, cnt));
            nPrims++;
            if (totV > 4096u || totI > 12288u) { ok = false; break; }
            off += len;
        }
        dst.fmt = commonFmt;
        dst.scanVatA = s_ren.vatA[commonFmt];
        dst.scanVatB = s_ren.vatB[commonFmt];
        dst.scanVatC = s_ren.vatC[commonFmt];
        if (ok && hasFmt && nPrims >= 1u && totV >= 4u && totI > 0u) {
            dst.firstPrimOff = firstOff;
            dst.totalVerts = totV;
            dst.totalIdx = totI;
            dst.primCount = nPrims;
            dst.eligible = true;
        }
        entry = &dst;
    }
    entry->lastUsedFrame = ++s_wholeDlUseTick;
    if (!entry->eligible) return false;
    // Wave 91: frames draw the same lists in the same order. Load what the next one reads (its entry
    // was loaded one list earlier), and the entry of the one after it. A wrong guess costs nothing else.
    if (s_prevWholeDl) s_prevWholeDl->next = entry;
    s_prevWholeDl = entry;
    if (const WholeDlEntry* n1 = entry->next) {
        const u8* const nextDl = hostp(0x80000000u | n1->dlPhys);
        __builtin_prefetch(nextDl);
        __builtin_prefetch(nextDl + n1->dlSize - 4u);
        const u8* const ri = reinterpret_cast<const u8*>(n1->cache.relIdx.data());
        __builtin_prefetch(ri);
        __builtin_prefetch(ri + 32);
        if (const WholeDlEntry* n2 = n1->next) {
            const u8* const e = reinterpret_cast<const u8*>(n2);
            for (size_t o = 0; o < sizeof(WholeDlEntry); o += 32u) __builtin_prefetch(e + o);
        }
    }
    return drawPrimitive(dlPtr, entry->totalVerts, 0x90u, entry->fmt, widescreen, true, entry);
}

void replayBp(u32 v, bool allowClear) {
    C2Scope c2scope(C2_BP);
    const u32 reg = v >> 24;
    const u32 val = v & 0xFFFFFFu;
    if (reg == 0xFEu) {
        s_ren.bpMask = val;
        return;
    }

    if (reg >= 0xE0u && reg <= 0xE7u) {
        const u32 idx = (reg - 0xE0u) >> 1;
        const bool isHi = ((reg - 0xE0u) & 1u) != 0;
        const bool isKonst = (val & 0x800000u) != 0;
        // TEV colour/konst registers feed per-draw constants (particle fades, tints): a change must
        // end FastStripCache / same-generation batch reuse like any other state change.
        u8 oldK[4];
        s16 oldR[4];
        std::memcpy(oldK, s_ren.konstReg[idx], sizeof(oldK));
        for (int k = 0; k < 4; k++) oldR[k] = s16(s_ren.tevReg[idx][k]);
        if (isKonst) {
            if (!isHi) {
                s_ren.konstReg[idx][0] = u8(val & 0xFFu);
                s_ren.konstReg[idx][3] = u8((val >> 12) & 0xFFu);
            } else {
                s_ren.konstReg[idx][2] = u8(val & 0xFFu);
                s_ren.konstReg[idx][1] = u8((val >> 12) & 0xFFu);
            }
        } else {
            if (!isHi) {
                s_ren.tevReg[idx][0] = signExtend11(val & 0x7FFu);
                s_ren.tevReg[idx][3] = signExtend11((val >> 12) & 0x7FFu);
            } else {
                s_ren.tevReg[idx][2] = signExtend11(val & 0x7FFu);
                s_ren.tevReg[idx][1] = signExtend11((val >> 12) & 0x7FFu);
            }
        }
        bool regChanged = std::memcmp(oldK, s_ren.konstReg[idx], sizeof(oldK)) != 0;
        for (int k = 0; k < 4; k++) regChanged = regChanged || oldR[k] != s16(s_ren.tevReg[idx][k]);
        if (regChanged) { s_ren.drawStateGen++; s_ren.nonMtxGen++; }
        s_ren.tevDirty = true;
        s_ren.bpMask = 0xFFFFFFu;
        return;
    }

    const u32 oldVal = s_ren.bp[reg];
    const u32 newVal = (oldVal & ~s_ren.bpMask) | (val & s_ren.bpMask);
    const bool wasSet = s_ren.bpSet.test(reg);
    s_ren.bp[reg] = newVal;
    s_ren.bpSet.set(reg);
    s_ren.bpMask = 0xFFFFFFu;
    if (!wasSet || newVal != oldVal) {
        s_ren.drawStateGen++;
        s_ren.nonMtxGen++;
        if (reg == 0x00u || (reg >= 0x28u && reg <= 0x2Fu) || (reg >= 0xC0u && reg <= 0xDFu) || (reg >= 0xF6u && reg <= 0xFDu)) {
            s_ren.tevDirty = true;
        }
        if (reg == 0x00u || reg == 0x20u || reg == 0x21u || reg == 0x40u || reg == 0x41u || reg == 0x59u || reg == 0xF3u) {
            s_ren.pipeDirty = true;
        }
        if ((reg >= 0x80u && reg <= 0x9Fu) || (reg >= 0xA0u && reg <= 0xBFu)) {
            const int map = (reg < 0xA0u) ? int(reg & 3u) : int(4u + (reg & 3u));
            s_ren.texMapValid[map] = false;
        }
    }

    switch (reg) {
    case 0x4Fu:  // COPY_CLEAR_AR
        s_ren.clearR = float(s_ren.bp[0x4Fu] & 0xFFu) * (1.f / 255.f);
        s_ren.clearA = float((s_ren.bp[0x4Fu] >> 8) & 0xFFu) * (1.f / 255.f);
        break;
    case 0x50u:  // COPY_CLEAR_GB
        s_ren.clearB = float(s_ren.bp[0x50u] & 0xFFu) * (1.f / 255.f);
        s_ren.clearG = float((s_ren.bp[0x50u] >> 8) & 0xFFu) * (1.f / 255.f);
        break;
    case 0x51u:  // COPY_CLEAR_Z
        s_ren.clearZ = std::clamp(float(s_ren.bp[0x51u] & 0xFFFFFFu) / 16777215.f, 0.f, 1.f);
        break;
    case 0x52u:  // COPY_EXECUTE
        if (allowClear && ((val >> 11) & 1u)) {
            // Defer actual glClear until a subsequent draw occurs in this frame,
            // so end-of-frame display copies never wipe the rendered image.
            flushBatch();
            s_ren.pendingClear = true;
        }
        break;
    case 0x64u:  // LOADTLUT0: source physical address >> 5
        s_ren.tlutSrc = val;
        break;
    case 0x65u: {  // LOADTLUT1: destination TMEM + entry count
        const u32 slot = tlutSlot(val & 0x3FFu);
        if (slot < 20u) {
            const u32 phys = (s_ren.tlutSrc & 0x1FFFFFu) << 5;
            const u32 cnt = ((val >> 10) & 0x7FFu) * 16u;
            const u8* ptr = (phys < kHostMemSize && cnt * 2u <= kHostMemSize - phys)
                                ? hostp(0x80000000u | phys)
                                : nullptr;
            if (s_ren.tluts[slot].phys != phys || s_ren.tluts[slot].count != cnt) {
                s_ren.tluts[slot] = {phys, cnt, ptr};
                clearFastTexCache();
            }
        }
        break;
    }
    case 0x66u:  // TEX_INVALIDATE: per-frame fastTex is already reset at frame start; TLUT updates handle palette changes
        break;
    default:
        break;
    }
}

// Wave 43: Decode a CMD_CHUNK_STRIPS (0xFE) packet once in object space into s_chunkMeshCache[slot].
// Runs even when allowDraws==false (gpuFrameskip) so subsequent CMD_CHUNK_REF (0xFD) hits 100%!
void populateChunkMeshCache(const u8* hdr, const u8* vtxBuf, const u8* stripBuf, u32 stripBytes) {
    u16 slot = 0u;
    u32 tag = 0u;
    std::memcpy(&slot, hdr + 16, 2);
    std::memcpy(&tag, hdr + 20, 4);
    if (tag == 0u || slot >= kChunkMeshCacheCap) return;
    ChunkMeshEntry& ce = s_chunkMeshCache[slot];
    if (ce.tag == tag) return;

    const u32 mode = hdr[1];
    const u32 extraSkip = hdr[2];
    const bool uv1024 = (hdr[3] != 0u);
    u16 nStrips, minIdx, nUnique, totalVerts;
    std::memcpy(&nStrips, hdr + 8, 2);
    std::memcpy(&minIdx, hdr + 10, 2);
    std::memcpy(&nUnique, hdr + 12, 2);
    std::memcpy(&totalVerts, hdr + 14, 2);
    if (mode > 4u || nStrips == 0u || nUnique == 0u || nUnique > 1024u || totalVerts > 4096u || stripBytes < 2u) {
        ce.tag = 0u;
        return;
    }

    const bool hasNrm = (mode <= 2u);
    const bool hasUv = (mode == 2u || mode == 4u);
    const u32 spStep = (mode == 2u) ? 6u : (mode == 4u) ? (6u + extraSkip) : (2u + extraSkip);
    const u32 uStride = hasNrm ? 24u : 16u;
    const float uvScale = uv1024 ? (1.f / 4096.f) : (1.f / 256.f);

    struct ObjUnique {
        float px, py, pz;
        float nx, ny, nz;
        u8 r, g, b, a;
        u8 nx8, ny8, nz8, pad;
    };
    static ObjUnique s_ou[1024];
    auto packNrm8 = [](float x) -> u8 {
        const int iv = int(x * 127.f);
        return u8(s8(iv < -127 ? -127 : (iv > 127 ? 127 : iv)));
    };
    const u8* vp = vtxBuf;
    for (u32 u = 0u; u < nUnique; u++, vp += uStride) {
        ObjUnique& o = s_ou[u];
        o.px = beFloat(vp + 0u);
        o.py = beFloat(vp + 4u);
        o.pz = beFloat(vp + 8u);
        if (hasNrm) {
            const float nx = beFloat(vp + 12u), ny = beFloat(vp + 16u), nz = beFloat(vp + 20u);
            const float inv = fastInvSqrt(nx * nx + ny * ny + nz * nz);
            o.nx = nx * inv; o.ny = ny * inv; o.nz = nz * inv;
            o.nx8 = packNrm8(o.nx); o.ny8 = packNrm8(o.ny); o.nz8 = packNrm8(o.nz); o.pad = 0u;
            o.r = o.g = o.b = o.a = 255u;
        } else {
            o.nx = 0.f; o.ny = 0.f; o.nz = 1.f;
            o.nx8 = 0u; o.ny8 = 0u; o.nz8 = 127u; o.pad = 0u;
            o.r = vp[12]; o.g = vp[13]; o.b = vp[14]; o.a = vp[15];
        }
    }

    DlCacheEntry& dst = ce.cache;
    if (!dst.rawVerts.empty()) s_copyJobs.join();  // Wave 91: its old vertices may still be copied
    dst.hasNrm = hasNrm;
    dst.hasClr = !hasNrm;
    dst.hasUv = hasUv;
    dst.verts.clear();
    dst.rawVerts.clear();
    dst.nrmVerts.clear();
    dst.relIdx.clear();
    dst.verts.reserve(totalVerts);
    dst.rawVerts.reserve(totalVerts);
    if (hasNrm) dst.nrmVerts.reserve(totalVerts);
    dst.relIdx.reserve(size_t(totalVerts) * 3u);

    const u8* sp = stripBuf;
    const u8* const spEnd = stripBuf + stripBytes;
    for (u32 s = 0u; s < nStrips; s++) {
        if (sp + 2 > spEnd) break;
        s32 cnt = s32(s16(be16(sp)));
        sp += 2;
        if (cnt < 0) cnt = -cnt;
        const u32 nv = u32(cnt & 0xFFFF);
        if (sp + size_t(nv) * spStep > spEnd) break;
        if (nv < 3u) { sp += size_t(nv) * spStep; continue; }
        const size_t baseV = dst.verts.size();
        for (u32 v = 0u; v < nv; v++, sp += spStep) {
            const u32 ui = u32(s32(s16(be16(sp))) - s32(minIdx));
            const ObjUnique& o = s_ou[ui < nUnique ? ui : 0u];
            float u = 0.f, vv = 0.f;
            if (hasUv) {
                u = float(s16(be16(sp + 2))) * uvScale;
                vv = float(s16(be16(sp + 4))) * uvScale;
            }
            dst.verts.push_back(DlVert{o.px, o.py, o.pz, o.nx, o.ny, o.nz, u, vv, o.r, o.g, o.b, o.a, o.nx8, o.ny8, o.nz8, 0u});
            dst.rawVerts.push_back(BatchVertex{o.px, o.py, o.pz, u, vv, o.r, o.g, o.b, o.a});
            if (hasNrm) dst.nrmVerts.push_back(BatchVertex{o.px, o.py, o.pz, u, vv, o.nx8, o.ny8, o.nz8, 0u});
        }
        appendRelTriIndices(dst.relIdx, u16(baseV), 0x98u, nv);
    }
    if (!dst.verts.empty() && !dst.relIdx.empty()) {
        ce.mode = u8(mode);
        ce.tag = tag;
    } else {
        ce.tag = 0u;
    }
}

// Wave 45: object-space Chunk meshes. Ninja transforms every Chunk VList on the CPU with the
// model-view matrix and draws it with an identity PosMtx, so the vertices Core 1 used to send were
// view-space and changed whenever the camera moved: CMD_CHUNK_REF never hit in gameplay (Wave 44
// Dry Lagoon: ref=0). Core 1 now sends the untransformed VList plus that matrix G (CMD_CHUNK_OBJ,
// 0xFC) right before the 0xFD/0xFE packet. For that one draw Core 2 composes PosMtx = Cur*G,
// NrmMtx = N*G3 and, for POS/NRM-source texgens, TexMtx = T*G (T*G3), then restores them: the
// result is the same transform the CPU path produced, but the mesh itself is static and cached.
struct OscPending {
    bool pending = false;
    u8 flags = 0u;
    float g[12]{};  // GX row-major 3x4
};
OscPending s_osc;

struct OscSaved {
    u32 n = 0u;
    bool tm = false;
    u16 addr[128];
    u32 val[128];
};

// 0: composed; 1: composed, but a texgen could not be folded (approximate); -1: not applied.
int oscApply(OscSaved& sv) {
    sv.n = 0u;
    sv.tm = false;
    const float* const G = s_osc.g;
    const u32 pmIdx = s_ren.cpMtxA & 0x3Fu;
    const u32 pm = pmIdx * 4u;
    if (pm + 11u >= 0x100u) return -1;
    if (s_ren.xf[0x1026u] == 0u && isNinja2DMatrix(s_ren, pm)) return -1;
    auto put = [&](u32 a, float v) {
        sv.addr[sv.n] = u16(a);
        sv.val[sv.n] = s_ren.xf[a];
        sv.n++;
        s_ren.xf[a] = __builtin_bit_cast(u32, v);
    };

    float cur[12], out[12];
    for (u32 k = 0u; k < 12u; k++) cur[k] = s_ren.xff(pm + k);
    for (u32 r = 0u; r < 3u; r++) {
        const float a = cur[r * 4u], b = cur[r * 4u + 1u], cc = cur[r * 4u + 2u];
        out[r * 4u + 0u] = a * G[0] + b * G[4] + cc * G[8];
        out[r * 4u + 1u] = a * G[1] + b * G[5] + cc * G[9];
        out[r * 4u + 2u] = a * G[2] + b * G[6] + cc * G[10];
        out[r * 4u + 3u] = a * G[3] + b * G[7] + cc * G[11] + cur[r * 4u + 3u];
    }
    for (u32 k = 0u; k < 12u; k++) put(pm + k, out[k]);

    const u32 nm = 0x400u + pmIdx * 3u;
    if (nm + 8u < 0x460u) {
        float nIn[9], nOut[9];
        for (u32 k = 0u; k < 9u; k++) nIn[k] = s_ren.xff(nm + k);
        for (u32 r = 0u; r < 3u; r++) {
            const float a = nIn[r * 3u], b = nIn[r * 3u + 1u], cc = nIn[r * 3u + 2u];
            nOut[r * 3u + 0u] = a * G[0] + b * G[4] + cc * G[8];
            nOut[r * 3u + 1u] = a * G[1] + b * G[5] + cc * G[9];
            nOut[r * 3u + 2u] = a * G[2] + b * G[6] + cc * G[10];
        }
        for (u32 k = 0u; k < 9u; k++) put(nm + k, nOut[k]);
    }

    int res = 0;
    const u32 numTg = std::min<u32>(s_ren.xf[0x103Fu] & 0xFu, 8u);
    u8 doneIdx[8], doneSrc[8];
    u32 nDone = 0u;
    for (u32 i = 0u; i < numTg; i++) {
        const u32 tg = s_ren.xf[0x1040u + i];
        const u32 type = (tg >> 4) & 7u;
        const u32 src = (tg >> 7) & 0x1Fu;
        if (type >= 2u) continue;               // colour texgens: no position/normal input
        if (type == 0u && src >= 5u) continue;  // texcoord source: unaffected by the space change
        if (type != 0u || src > 1u || ((tg >> 2) & 1u) == 0u) { res = 1; continue; }
        const u32 idx = (i < 4u) ? ((s_ren.cpMtxA >> (6u + 6u * i)) & 0x3Fu)
                                 : ((s_ren.cpMtxB >> (6u * (i - 4u))) & 0x3Fu);
        const u32 rows = ((tg >> 1) & 1u) ? 3u : 2u;
        const u32 tm = idx * 4u;
        if (idx >= 60u || tm + rows * 4u > 0x100u) { res = 1; continue; }
        bool dup = false;
        for (u32 j = 0u; j < nDone; j++) {
            if (doneIdx[j] == idx) {
                dup = true;
                if (doneSrc[j] != src) res = 1;
            }
        }
        if (dup) continue;
        doneIdx[nDone] = u8(idx);
        doneSrc[nDone] = u8(src);
        nDone++;
        float t[12], o[12];
        for (u32 k = 0u; k < rows * 4u; k++) t[k] = s_ren.xff(tm + k);
        for (u32 r = 0u; r < rows; r++) {
            const float a = t[r * 4u], b = t[r * 4u + 1u], cc = t[r * 4u + 2u];
            o[r * 4u + 0u] = a * G[0] + b * G[4] + cc * G[8];
            o[r * 4u + 1u] = a * G[1] + b * G[5] + cc * G[9];
            o[r * 4u + 2u] = a * G[2] + b * G[6] + cc * G[10];
            o[r * 4u + 3u] = t[r * 4u + 3u] + (src == 0u ? (a * G[3] + b * G[7] + cc * G[11]) : 0.f);
        }
        for (u32 k = 0u; k < rows * 4u; k++) put(tm + k, o[k]);
        sv.tm = true;
    }
    s_ren.drawStateGen++;
    if (sv.tm) s_ren.nonMtxGen++;
    return res;
}

void oscRestore(OscSaved& sv) {
    if (sv.n == 0u) return;
    for (u32 k = sv.n; k-- > 0u;) s_ren.xf[sv.addr[k]] = sv.val[k];
    s_ren.drawStateGen++;
    if (sv.tm) s_ren.nonMtxGen++;
    sv.n = 0u;
    sv.tm = false;
}

// View-space copy of an object-space 0xFE vertex block (same BE layout), for the draws that cannot
// use a composed matrix: exactly what the game's CPU transform produced.
const u8* oscViewSpaceVerts(const u8* vtxBuf, u32 nUniq, bool hasNrm) {
    static std::vector<u8> s_tmp;
    const u32 stride = hasNrm ? 24u : 16u;
    if (s_tmp.size() < size_t(nUniq) * stride) s_tmp.resize(size_t(nUniq) * stride);
    const float* const G = s_osc.g;
    auto wr = [](u8* d, float v) {
        const u32 b = __builtin_bswap32(__builtin_bit_cast(u32, v));
        std::memcpy(d, &b, 4);
    };
    for (u32 u = 0u; u < nUniq; u++) {
        const u8* const sp = vtxBuf + size_t(u) * stride;
        u8* const d = s_tmp.data() + size_t(u) * stride;
        const float x = beFloat(sp), y = beFloat(sp + 4), z = beFloat(sp + 8);
        wr(d + 0, G[0] * x + G[1] * y + G[2] * z + G[3]);
        wr(d + 4, G[4] * x + G[5] * y + G[6] * z + G[7]);
        wr(d + 8, G[8] * x + G[9] * y + G[10] * z + G[11]);
        if (hasNrm) {
            const float nx = beFloat(sp + 12), ny = beFloat(sp + 16), nz = beFloat(sp + 20);
            wr(d + 12, G[0] * nx + G[1] * ny + G[2] * nz);
            wr(d + 16, G[4] * nx + G[5] * ny + G[6] * nz);
            wr(d + 20, G[8] * nx + G[9] * ny + G[10] * nz);
        } else {
            std::memcpy(d + 12, sp + 12, 4);
        }
    }
    return s_tmp.data();
}

inline void oscMarkUnsafe(u16 slot) {
    if (slot < kChunkObjSlots) g_chunkObjUnsafe[slot] = 1u;
    g_oscCore2Unsafe.fetch_add(1u, std::memory_order_relaxed);
}

void replayChunkRef(const u8* hdr, bool widescreen) {
    C2Scope c2scope(C2_DLCACHE);
    u16 slot = 0u;
    u32 tag = 0u;
    std::memcpy(&slot, hdr + 2, 2);
    std::memcpy(&tag, hdr + 4, 4);
    if (tag == 0u || slot >= kChunkMeshCacheCap) return;
    ChunkMeshEntry& ce = s_chunkMeshCache[slot];
    if (ce.tag != tag || ce.cache.verts.empty()) {
        // Wave 53b: the upload never arrived (its frame was dropped): ask Core 1 to resend it.
        g_chunkRefMiss[slot] = 1u;
        g_chunkRefMissCount.fetch_add(1u, std::memory_order_relaxed);
        return;
    }
    static const u8 kDummy[4]{};
    drawPrimitive(kDummy, u32(ce.cache.verts.size()), 0x90u, 0u, widescreen, true, nullptr, true, &ce.cache);
}

void replayChunkStrips(const u8* hdr, const u8* vtxBuf, const u8* stripBuf, u32 stripBytes, bool widescreen) {
    C2Scope c2scope(C2_FAST);
    if (((s_ren.bp[0x00u] >> 14) & 3u) == 3u) return;
    if (s_ren.pendingClear) executeClear(false);

    const u32 mode = hdr[1];
    const u32 extraSkip = hdr[2];
    u16 nStrips, minIdx, nUnique, totalVerts;
    std::memcpy(&nStrips, hdr + 8, 2);
    std::memcpy(&minIdx, hdr + 10, 2);
    std::memcpy(&nUnique, hdr + 12, 2);
    std::memcpy(&totalVerts, hdr + 14, 2);
    if (mode > 4u || nStrips == 0u || nUnique == 0u || nUnique > 1024u || stripBytes < 2u) return;

    const bool hasNrm = (mode <= 2u);
    const bool hasUv = (mode == 2u || mode == 4u);
    const u32 kVtxBytes = (mode == 2u) ? 28u : (mode == 4u) ? 20u : (hasNrm ? 24u : 16u);
    const u32 spStep = (mode == 2u) ? 6u : (mode == 4u) ? (6u + extraSkip) : (2u + extraSkip);
    const u32 uStride = hasNrm ? 24u : 16u;

    const u8* sp = stripBuf;
    const u8* const spEnd = stripBuf + stripBytes;
    static std::vector<u8> s_chunkTmp;

    auto expandOneStrip = [&](const u8*& spRef, u32& outNv) -> bool {
        if (spRef + 2 > spEnd) { outNv = 0u; return false; }
        s32 cnt = s32(s16(be16(spRef)));
        spRef += 2;
        if (cnt < 0) cnt = -cnt;
        outNv = u32(cnt & 0xFFFF);
        if (outNv == 0u) return true;
        if (spRef + size_t(outNv) * spStep > spEnd) { outNv = 0u; return false; }
        const size_t bytes = size_t(outNv) * size_t(kVtxBytes);
        if (s_chunkTmp.size() < bytes) s_chunkTmp.resize(bytes);
        u8* dst = s_chunkTmp.data();
        for (u32 v = 0u; v < outNv; v++, spRef += spStep, dst += kVtxBytes) {
            const u32 ui = u32(s32(s16(be16(spRef))) - s32(minIdx));
            const u8* vp = vtxBuf + (ui < nUnique ? ui : 0u) * uStride;
            if (mode == 4u) {
                std::memcpy(dst, vp, 16);
                std::memcpy(dst + 16, spRef + 2, 4);
            } else if (mode == 2u) {
                std::memcpy(dst, vp, 24);
                std::memcpy(dst + 24, spRef + 2, 4);
            } else if (mode == 3u) {
                std::memcpy(dst, vp, 16);
            } else {
                std::memcpy(dst, vp, 24);
            }
        }
        return true;
    };

    const CachedVtxLayout& vl = getVtxLayout(0u);
    auto isFastReady = [&]() -> bool {
        if (!s_fastStateReuse || !s_curPrep || vl.hasPmIdx || vl.posType != 1u) return false;
        if (s_fsc.gen != s_ren.drawStateGen && s_fsc.nonMtxGen == s_ren.nonMtxGen) {
            tryRefreshFscMatrix(0u, widescreen, totalVerts);
        }
        const FastStripCache& c = s_fsc;
        if (c.gen != s_ren.drawStateGen || c.fmt != 0u || c.widescreen != widescreen) return false;
        if (!s_batchIndexed || s_batchMode != GL_TRIANGLES || s_batchStateGen != s_ren.drawStateGen ||
            s_batchStateFmt != 0u || s_batchStateDlKind != 0u) return false;
        if (c.hwMv != s_batchStateHwMv) return false;
        if (!c.posFastF32 || (!c.hwMv && !c.curPmValid)) return false;
        if (c.hasTexAttr && (!hasUv || vl.texType[c.texSrcTc] != 1u || !c.texFastS16)) return false;
        if (c.kind == 1u) return true;
        if (c.kind == 3u) return (!hasNrm && c.clrType == 1u && c.clrFmt == 5u);
        if (c.kind == 4u) return (hasNrm && vl.nrmType == 1u && c.nrmFastF32);
        return false;
    };

    u32 s = 0u;
    if (!isFastReady()) {
        u32 nv0 = 0u;
        if (!expandOneStrip(sp, nv0)) return;
        if (nv0 > 0u) {
            drawPrimitive(s_chunkTmp.data(), nv0, 0x98u, 0u, widescreen, false, nullptr,
                          /*multiStripHint=*/(nStrips > 1u || totalVerts >= 16u));
        }
        s = 1u;
    }

    if (s < nStrips && isFastReady()) [[likely]] {
        const FastStripCache& c = s_fsc;
        // Pre-decode ONLY the nUnique vertices ONCE (NEON 2x unrolled) into an L1D-hot 16B/vert table!
        struct alignas(16) UniqueVtx {
            float x, y, z;
            u32 rgbaOrNrm;
        };
        alignas(16) static UniqueVtx uBuf[1024];

        const float col0[4] = {c.pm[0], c.pm[4], c.pm[8], 0.f};
        const float col1[4] = {c.pm[1], c.pm[5], c.pm[9], 0.f};
        const float col2[4] = {c.pm[2], c.pm[6], c.pm[10], 0.f};
        const float col3[4] = {c.pm[3], c.pm[7], c.pm[11], 0.f};
        const float32x4_t vC0 = vld1q_f32(col0);
        const float32x4_t vC1 = vld1q_f32(col1);
        const float32x4_t vC2 = vld1q_f32(col2);
        const float32x4_t vC3 = vld1q_f32(col3);

        auto loadBeF32x3 = [](const u8* q) __attribute__((always_inline)) -> float32x4_t {
            u32 w2;
            std::memcpy(&w2, q + 8, 4);
            const uint8x8_t lo = vld1_u8(q);
            const uint8x8_t hi = vreinterpret_u8_u32(vset_lane_u32(0u, vdup_n_u32(w2), 1));
            return vreinterpretq_f32_u8(vrev32q_u8(vcombine_u8(lo, hi)));
        };
        auto packNrm8PairNeon = [](float32x4_t n0, float32x4_t n1) __attribute__((always_inline)) -> uint32x2_t {
            const float32x4_t sq0 = vmulq_f32(n0, n0);
            const float32x4_t sq1 = vmulq_f32(n1, n1);
            const float32x2_t s0 = vpadd_f32(vget_low_f32(sq0), vget_high_f32(sq0));
            const float32x2_t s1 = vpadd_f32(vget_low_f32(sq1), vget_high_f32(sq1));
            const float32x2_t len2 = vpadd_f32(s0, s1);
            const uint32x2_t nzMask = vcgt_f32(len2, vdup_n_f32(1e-12f));
            const float32x2_t safeLen2 = vbsl_f32(nzMask, len2, vdup_n_f32(1.f));
            float32x2_t inv = vrsqrte_f32(safeLen2);
            inv = vmul_f32(inv, vrsqrts_f32(vmul_f32(safeLen2, inv), inv));
            inv = vmul_f32(inv, vrsqrts_f32(vmul_f32(safeLen2, inv), inv));
            const float32x2_t sc = vreinterpret_f32_u32(
                vand_u32(vreinterpret_u32_f32(vmul_f32(inv, vdup_n_f32(127.f))), nzMask));
            const float32x4_t vMin = vdupq_n_f32(-127.f);
            const float32x4_t vMax = vdupq_n_f32(127.f);
            const float32x4_t pn0 = vminq_f32(vmaxq_f32(vmulq_lane_f32(n0, sc, 0), vMin), vMax);
            const float32x4_t pn1 = vminq_f32(vmaxq_f32(vmulq_lane_f32(n1, sc, 1), vMin), vMax);
            const int16x8_t i16 = vcombine_s16(vmovn_s32(vcvtq_s32_f32(pn0)), vmovn_s32(vcvtq_s32_f32(pn1)));
            return vreinterpret_u32_s8(vmovn_s16(i16));
        };
        auto tintRgba8PairNeon = [](const u8* p0, const u8* p1, float32x4_t vMul, float32x4_t vAdd) __attribute__((always_inline)) -> uint32x2_t {
            u32 r0, r1;
            std::memcpy(&r0, p0, 4);
            std::memcpy(&r1, p1, 4);
            const uint16x8_t u16 = vmovl_u8(vreinterpret_u8_u32(vset_lane_u32(r1, vdup_n_u32(r0), 1)));
            const float32x4_t f0 = vcvtq_f32_u32(vmovl_u16(vget_low_u16(u16)));
            const float32x4_t f1 = vcvtq_f32_u32(vmovl_u16(vget_high_u16(u16)));
            const float32x4_t vZero = vdupq_n_f32(0.f);
            const float32x4_t v255 = vdupq_n_f32(255.f);
            const float32x4_t o0 = vminq_f32(vmaxq_f32(vmlaq_f32(vAdd, f0, vMul), vZero), v255);
            const float32x4_t o1 = vminq_f32(vmaxq_f32(vmlaq_f32(vAdd, f1, vMul), vZero), v255);
            const uint16x8_t q16 = vcombine_u16(vmovn_u32(vcvtq_u32_f32(o0)), vmovn_u32(vcvtq_u32_f32(o1)));
            return vreinterpret_u32_u8(vmovn_u16(q16));
        };

        const u32 constRgba = u32(c.constR) | (u32(c.constG) << 8) | (u32(c.constB) << 16) | (u32(c.constA) << 24);
        const float mArr[4] = {
            (c.matFromVtxC && c.useRasRgb) ? c.mulR : 0.f,
            (c.matFromVtxC && c.useRasRgb) ? c.mulG : 0.f,
            (c.matFromVtxC && c.useRasRgb) ? c.mulB : 0.f,
            (c.matFromVtxA && c.useRasA)   ? c.mulA : 0.f,
        };
        const float aArr[4] = {
            (c.matFromVtxC && c.useRasRgb) ? (c.addR * 255.f + 0.5f) : (float(c.defR) + 0.5f),
            (c.matFromVtxC && c.useRasRgb) ? (c.addG * 255.f + 0.5f) : (float(c.defG) + 0.5f),
            (c.matFromVtxC && c.useRasRgb) ? (c.addB * 255.f + 0.5f) : (float(c.defB) + 0.5f),
            (c.matFromVtxA && c.useRasA)   ? 0.5f                    : (float(c.defA) + 0.5f),
        };
        const float32x4_t vMul = vld1q_f32(mArr);
        const float32x4_t vAdd = vld1q_f32(aArr);

        const u8* vp = vtxBuf;
        u32 u = 0u;
        const u32 step2 = uStride * 2u;
        for (; u + 1u < nUnique; u += 2u, vp += step2) {
            const u8* const vp1 = vp + uStride;
            float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp)));
            float32x4_t p1 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp1)));
            if (!c.hwMv) {
                float32x4_t r0 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p0), 0);
                float32x4_t r1 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p1), 0);
                r0 = vmlaq_lane_f32(r0, vC1, vget_low_f32(p0), 1);
                r1 = vmlaq_lane_f32(r1, vC1, vget_low_f32(p1), 1);
                p0 = vmlaq_lane_f32(r0, vC2, vget_high_f32(p0), 0);
                p1 = vmlaq_lane_f32(r1, vC2, vget_high_f32(p1), 0);
            }
            vst1q_f32(&uBuf[u].x, p0);
            vst1q_f32(&uBuf[u + 1u].x, p1);
            if (c.kind == 1u) {
                uBuf[u].rgbaOrNrm = constRgba;
                uBuf[u + 1u].rgbaOrNrm = constRgba;
            } else if (c.kind == 4u) {
                const uint32x2_t nPk = packNrm8PairNeon(loadBeF32x3(vp + 12u), loadBeF32x3(vp1 + 12u));
                uBuf[u].rgbaOrNrm = vget_lane_u32(nPk, 0);
                uBuf[u + 1u].rgbaOrNrm = vget_lane_u32(nPk, 1);
            } else if (c.rawRgba8) {
                std::memcpy(&uBuf[u].rgbaOrNrm, vp + 12u, 4);
                std::memcpy(&uBuf[u + 1u].rgbaOrNrm, vp1 + 12u, 4);
            } else {
                const uint32x2_t cPk = tintRgba8PairNeon(vp + 12u, vp1 + 12u, vMul, vAdd);
                uBuf[u].rgbaOrNrm = vget_lane_u32(cPk, 0);
                uBuf[u + 1u].rgbaOrNrm = vget_lane_u32(cPk, 1);
            }
        }
        if (u < nUnique) {
            float32x4_t p0 = vreinterpretq_f32_u8(vrev32q_u8(vld1q_u8(vp)));
            if (!c.hwMv) {
                float32x4_t r0 = vmlaq_lane_f32(vC3, vC0, vget_low_f32(p0), 0);
                r0 = vmlaq_lane_f32(r0, vC1, vget_low_f32(p0), 1);
                p0 = vmlaq_lane_f32(r0, vC2, vget_high_f32(p0), 0);
            }
            vst1q_f32(&uBuf[u].x, p0);
            if (c.kind == 1u) {
                uBuf[u].rgbaOrNrm = constRgba;
            } else if (c.kind == 4u) {
                const float32x4_t n0 = loadBeF32x3(vp + 12u);
                uBuf[u].rgbaOrNrm = vget_lane_u32(packNrm8PairNeon(n0, n0), 0);
            } else if (c.rawRgba8) {
                std::memcpy(&uBuf[u].rgbaOrNrm, vp + 12u, 4);
            } else {
                uBuf[u].rgbaOrNrm = vget_lane_u32(tintRgba8PairNeon(vp + 12u, vp + 12u, vMul, vAdd), 0);
            }
        }

        const float uvStepArr[2] = {c.texScaleS * c.uMul, c.texScaleS * c.vMul};
        const float32x2_t vUvStep = vld1_f32(uvStepArr);
        const float32x2_t vUvZero = vdup_n_f32(0.f);
        const bool wantTex = c.hasTexAttr;
        auto decodeUvS16Neon = [vUvStep](const u8* q) __attribute__((always_inline)) -> float32x2_t {
            u32 raw;
            std::memcpy(&raw, q, 4);
            const uint8x8_t b = vreinterpret_u8_u32(vdup_n_u32(raw));
            const int16x4_t s16v = vreinterpret_s16_u8(vrev16_u8(b));
            return vmul_f32(vcvt_f32_s32(vget_low_s32(vmovl_s16(s16v))), vUvStep);
        };

        for (; s < nStrips; s++) {
            const u8* const stripStart = sp;
            if (sp + 2 > spEnd) { s = nStrips; break; }
            s32 cnt = s32(s16(be16(sp)));
            sp += 2;
            if (cnt < 0) cnt = -cnt;
            const u32 nv = u32(cnt & 0xFFFF);
            if (sp + size_t(nv) * spStep > spEnd) { s = nStrips; break; }
            if (nv < 3u) {
                sp += size_t(nv) * spStep;
                continue;
            }
            const size_t nIdx = triIdxCount(0x98u, nv);
            if (s_batchVertCount + nv > kMaxBatchVerts || s_batchIdxCount + nIdx > kMaxBatchIndices ||
                (s_batchAbsIdx && s_batchStartVert + s_batchVertCount + nv > 65535u)) [[unlikely]] {
                sp = stripStart;
                break;
            }
            BatchVertex* const dv = s_curPrep->verts.allocUninit(nv);
            if (wantTex) {
                for (u32 v = 0u; v < nv; v++, sp += spStep) {
                    const u32 ui = u32(s32(s16(be16(sp))) - s32(minIdx));
                    const UniqueVtx& src = uBuf[ui < nUnique ? ui : 0u];
                    BatchVertex& out = dv[v];
                    vst1q_f32(&out.x, vld1q_f32(&src.x));
                    vst1_f32(&out.u, decodeUvS16Neon(sp + 2));
                    std::memcpy(&out.r, &src.rgbaOrNrm, 4);
                }
            } else {
                for (u32 v = 0u; v < nv; v++, sp += spStep) {
                    const u32 ui = u32(s32(s16(be16(sp))) - s32(minIdx));
                    const UniqueVtx& src = uBuf[ui < nUnique ? ui : 0u];
                    BatchVertex& out = dv[v];
                    vst1q_f32(&out.x, vld1q_f32(&src.x));
                    vst1_f32(&out.u, vUvZero);
                    std::memcpy(&out.r, &src.rgbaOrNrm, 4);
                }
            }
            const u16 idxBase = s_batchAbsIdx ? u16(s_batchStartVert + s_batchVertCount) : u16(s_batchVertCount);
            appendPrimIndices(s_curPrep->indices, idxBase, nv, 0x98u);
            s_batchVertCount += nv;
            s_batchIdxCount += u32(nIdx);
            s_curPrep->vertCount += nv;
            s_batchFscPrims++;
            vtxPathAdd(VP_FSC, nv);
        }
    }

    // Fallback for any remaining strips (e.g. env-map, SW-lit, or batch boundary overflow)
    for (; s < nStrips; s++) {
        u32 nv = 0u;
        if (!expandOneStrip(sp, nv)) break;
        if (nv > 0u) {
            drawPrimitive(s_chunkTmp.data(), nv, 0x98u, 0u, widescreen, false, nullptr,
                          /*multiStripHint=*/(s + 1u < nStrips));
        }
    }
}

// Wave 92: the largest real frame in all the logs has 46 000 vertices; the ones above 130 000 were all read from
// memory the game had reused. Such a frame is given up (dropped in vitaGxRenderFrame, the screen keeps the last one).
constexpr size_t kMaxFrameVerts = 160000u;

void replayStream(const u8* p, size_t n, bool allowDraws, bool widescreen, int depth) {
    size_t i = 0;

    while (i < n) {
        if (allowDraws && s_curPrep && (s_curPrep->verts.sz > kMaxFrameVerts || s_curPrep->verts.failed)) [[unlikely]] {
            s_curPrep->verts.failed = true;
            allowDraws = false;
            if (depth > 0) return;  // the rest of a display list that is not one
        }
        __builtin_prefetch(p + i + 192);  // Wave 91: up to 700 KB a frame, written by Core 1 a frame ago
        const u8 op = p[i];
        switch (op) {
        case CMD_NOP:
            while (i < n && p[i] == CMD_NOP) i++;
            break;
        case CMD_METRICS:
        case CMD_INVAL_VC:
            i += 1;
            break;
        case CMD_LOAD_CP: {
            if (i + 6 > n) return;
            const u32 reg = p[i + 1];
            const u32 v = be32(p + i + 2);
            const bool cpChanged = (s_ren.cp[reg] != v);
            s_ren.cp[reg] = v;
            if (cpChanged) {
                s_ren.drawStateGen++;
                s_ren.nonMtxGen++;
                if (reg == 0x30u) s_ren.cpMtxA = v;
                else if (reg == 0x40u) s_ren.cpMtxB = v;
                else if (reg == 0x50u) { if (s_ren.vcdLo != v) { s_ren.vcdLo = v; s_ren.layoutDirtyMask = 0xFFu; } }
                else if (reg == 0x60u) { if (s_ren.vcdHi != v) { s_ren.vcdHi = v; s_ren.layoutDirtyMask = 0xFFu; } }
                else if (reg >= 0x70u && reg < 0x78u) { if (s_ren.vatA[reg & 7u] != v) { s_ren.vatA[reg & 7u] = v; s_ren.layoutDirtyMask |= u8(1u << (reg & 7u)); } }
                else if (reg >= 0x80u && reg < 0x88u) { if (s_ren.vatB[reg & 7u] != v) { s_ren.vatB[reg & 7u] = v; s_ren.layoutDirtyMask |= u8(1u << (reg & 7u)); } }
                else if (reg >= 0x90u && reg < 0x98u) { if (s_ren.vatC[reg & 7u] != v) { s_ren.vatC[reg & 7u] = v; s_ren.layoutDirtyMask |= u8(1u << (reg & 7u)); } }
                else if (reg >= 0xA0u && reg < 0xB0u) s_ren.arrayBase[reg & 0xFu] = v;
                else if (reg >= 0xB0u && reg < 0xC0u) s_ren.arrayStride[reg & 0xFu] = v & 0xFFu;
            }
            i += 6;
            break;
        }
        case CMD_LOAD_XF: {
            if (i + 5 > n) return;
            const u32 count = u32(be16(p + i + 1)) + 1u;
            const size_t len = 5u + 4u * size_t(count);
            if (i + len > n) return;
            const u32 addr = be16(p + i + 3);
            const u32 safeCnt = (addr < 0x1058u) ? std::min(count, 0x1058u - addr) : 0u;
            bool changed = false;
            u32* const xfDst = &s_ren.xf[addr];
            const u8* xfSrc = p + i + 5;
            u32 k = 0u;
            if (safeCnt >= 4u) {
                uint32x4_t diffAcc = vdupq_n_u32(0u);
                for (; k + 4u <= safeCnt; k += 4u, xfSrc += 16u) {
                    const uint32x4_t nv = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(xfSrc)));
                    const uint32x4_t ov = vld1q_u32(xfDst + k);
                    diffAcc = vorrq_u32(diffAcc, veorq_u32(nv, ov));
                    vst1q_u32(xfDst + k, nv);
                }
                const uint32x2_t dOr = vorr_u32(vget_low_u32(diffAcc), vget_high_u32(diffAcc));
                if (vget_lane_u32(vorr_u32(dOr, vrev64_u32(dOr)), 0) != 0u) changed = true;
            }
            for (; k < safeCnt; k++, xfSrc += 4u) {
                const u32 nv = be32(xfSrc);
                if (xfDst[k] != nv) {
                    xfDst[k] = nv;
                    changed = true;
                }
            }
            if (changed) {
                s_ren.drawStateGen++;
                // Pure PosMtx (0x00..0x77, below TexMtx at 0x78) or NrmMtx (0x400..0x45F) does NOT bump nonMtxGen!
                const bool isPmOrNm = (addr + safeCnt <= 0x78u) || (addr >= 0x400u && addr + safeCnt <= 0x460u);
                if (!isPmOrNm) s_ren.nonMtxGen++;
                if (addr <= 0x1018u && addr + safeCnt > 0x1018u) s_ren.cpMtxA = s_ren.xf[0x1018u];
                if (addr <= 0x1019u && addr + safeCnt > 0x1019u) s_ren.cpMtxB = s_ren.xf[0x1019u];
                if (addr <= 0x1026u && addr + safeCnt > 0x101Au) s_ren.pipeDirty = true;
                if (addr < 0x680u && addr + safeCnt > 0x600u) s_ren.lightsDirty = true;
            }
            i += len;
            break;
        }
        case CMD_INDX_A:
        case CMD_INDX_B:
        case CMD_INDX_C:
        case CMD_INDX_D: {
            if (i + 5 > n) return;
            s_ren.drawStateGen++;
            const u32 array = 12u + (op - CMD_INDX_A) / 8u;
            const u32 idx = be16(p + i + 1);
            const u32 raw = be16(p + i + 3);
            const u32 xa = raw & 0xFFFu;
            const u32 count = (raw >> 12) + 1u;
            const u32 src = s_ren.arrayBase[array] + idx * s_ren.arrayStride[array];
            const u32 safeCnt = (xa < 0x1058u) ? std::min(count, 0x1058u - xa) : 0u;
            const bool isPmOrNm = (xa + safeCnt <= 0x78u) || (xa >= 0x400u && xa + safeCnt <= 0x460u);
            if (!isPmOrNm) s_ren.nonMtxGen++;
            const u8* const memBase = g_mem;
            for (u32 k = 0; k < safeCnt; k++) {
                s_ren.xf[xa + k] = be32(memBase + ((src + k * 4u) & 0x01FFFFFFu));
            }
            if (xa <= 0x1018u && xa + safeCnt > 0x1018u) s_ren.cpMtxA = s_ren.xf[0x1018u];
            if (xa <= 0x1019u && xa + safeCnt > 0x1019u) s_ren.cpMtxB = s_ren.xf[0x1019u];
            if (xa <= 0x1026u && xa + safeCnt > 0x101Au) s_ren.pipeDirty = true;
            if (xa < 0x680u && xa + safeCnt > 0x600u) s_ren.lightsDirty = true;
            i += 5;
            break;
        }
        case CMD_CALL_DL: {
            if (i + 9 > n) return;
            const u32 addr = be32(p + i + 1);
            const u32 size = be32(p + i + 5);
            const u32 phys = addr & 0x01FFFFFFu;
            if (depth < 4 && phys < kHostMemSize && size > 0) {
                const size_t safeSize = std::min<size_t>(size, kHostMemSize - phys);
                if (!allowDraws || depth != 0 || !tryReplayWholeDl(phys, safeSize, widescreen)) {
                    replayStream(hostp(0x80000000u | phys), safeSize, allowDraws, widescreen, depth + 1);
                }
            }
            i += 9;
            break;
        }
        case CMD_LOAD_BP: {
            if (i + 5 > n) return;
            replayBp(be32(p + i + 1), allowDraws);
            i += 5;
            break;
        }
        case CMD_HUD_PROMPT: {
            if (i + 9 > n) return;
            if (allowDraws && s_curPrep) {
                u64 atom = 0;
                std::memcpy(&atom, p + i + 1, 8);
                s_curPrep->hudPromptAtom = atom;
            }
            i += 9;
            break;
        }
        case CMD_CHUNK_OBJ: {
            if (i + 52 > n) return;
            s_osc.flags = p[i + 1];
            std::memcpy(s_osc.g, p + i + 4, 48);
            s_osc.pending = true;
            i += 52;
            break;
        }
        case CMD_CHUNK_REF: {
            if (i + 12 > n) return;
            const bool obj = s_osc.pending;
            s_osc.pending = false;
            if (allowDraws) {
                if (obj) {
                    OscSaved sv;
                    const int r = oscApply(sv);
                    // -1 cannot happen once Core 1 saw the unsafe flag set by the earlier 0xFE frames;
                    // skipping is better than drawing object-space vertices with the wrong matrix.
                    if (r >= 0) replayChunkRef(p + i, widescreen);
                    oscRestore(sv);
                    if (r != 0) {
                        u16 slot = 0u;
                        std::memcpy(&slot, p + i + 2, 2);
                        oscMarkUnsafe(slot);
                    }
                    g_oscCore2Ref.fetch_add(1u, std::memory_order_relaxed);
                } else {
                    replayChunkRef(p + i, widescreen);
                }
            }
            i += 12;
            break;
        }
        case CMD_CHUNK_STRIPS: {
            if (i + 24 > n) return;
            const u32 mode = p[i + 1];
            const size_t uStride = (mode >= 3u) ? 16u : 24u;
            u32 stripBytes = 0u;
            u16 nUniq = 0u;
            std::memcpy(&stripBytes, p + i + 4, 4);
            std::memcpy(&nUniq, p + i + 12, 2);
            const size_t vtxBytes = size_t(nUniq) * uStride;
            const size_t len = 24u + vtxBytes + size_t(stripBytes);
            if (i + len > n) return;
            const bool obj = s_osc.pending;
            s_osc.pending = false;
            // Populate static Chunk mesh cache even on skipped frames so subsequent CMD_CHUNK_REF hits 100%!
            populateChunkMeshCache(p + i, p + i + 24, p + i + 24 + vtxBytes, stripBytes);
            if (allowDraws) {
                u16 slot = 0u;
                u32 tag = 0u;
                std::memcpy(&slot, p + i + 16, 2);
                std::memcpy(&tag, p + i + 20, 4);
                OscSaved sv;
                bool viewFallback = false;
                if (obj) {
                    g_oscCore2Full.fetch_add(1u, std::memory_order_relaxed);
                    if (oscApply(sv) != 0) {
                        oscRestore(sv);
                        oscMarkUnsafe(slot);
                        viewFallback = true;
                    } else if (sv.tm) {
                        g_oscCore2TexAdj.fetch_add(1u, std::memory_order_relaxed);
                    }
                }
                if (viewFallback) {
                    replayChunkStrips(p + i, oscViewSpaceVerts(p + i + 24, nUniq, mode <= 2u),
                                      p + i + 24 + vtxBytes, stripBytes, widescreen);
                } else if (tag != 0u && slot < kChunkMeshCacheCap && s_chunkMeshCache[slot].tag == tag &&
                           !s_chunkMeshCache[slot].cache.verts.empty()) {
                    static const u8 kDummy[4]{};
                    drawPrimitive(kDummy, u32(s_chunkMeshCache[slot].cache.verts.size()), 0x90u, 0u,
                                  widescreen, true, nullptr, true, &s_chunkMeshCache[slot].cache);
                } else {
                    replayChunkStrips(p + i, p + i + 24, p + i + 24 + vtxBytes, stripBytes, widescreen);
                }
                oscRestore(sv);
            }
            i += len;
            break;
        }
        default:
            if (op >= 0x80u && op < 0xC0u) {
                if (i + 3 > n) return;
                const u32 fmt = op & 7u;
                const u32 prim = op & 0xF8u;
                const u32 count = be16(p + i + 1);
                const u32 vsize = getVtxLayout(fmt).vsize;
                const size_t len = 3u + size_t(count) * size_t(vsize);
                if (i + len > n) return;
                for (size_t k = 224u; k < len + 192u && k < 1024u; k += 32u) __builtin_prefetch(p + i + k);
                const bool multiStripHint = (depth == 0) && (prim == 0x98u) && (i + len < n && p[i + len] == op);
                if (allowDraws && vsize > 0u) drawPrimitive(p + i + 3, count, prim, fmt, widescreen, depth > 0, nullptr, multiStripHint);
                i += len;
            } else {
                return;
            }
            break;
        }
    }
}

}  // namespace

bool g_vitaTexFlushInvalidate = true;  // Wave 66: config.ini tex_flush_invalidate

// Wave 66: DCFlushRange / DCStoreRange from the game (Core 1 or the Core 0 audio interrupt). Only ranges
// that touch memory holding a cached texture are queued (lock-free; Core 2 drains them).
void vitaGxNoteCpuWrite(u32 addr, u32 len) {
    if (!g_vitaTexFlushInvalidate || len == 0u) return;
    const u32 lo = addr & 0x01FFFFFFu;
    const u64 end = u64(lo) + u64(len);
    const u32 hi = end > u64(kHostMemSize) ? kHostMemSize : u32(end);
    if (lo >= hi) return;
    bool hot = false;
    for (u32 p = lo >> kTexPageShift, last = (hi - 1u) >> kTexPageShift; p <= last; p++) {
        if (s_texPageHot[p].load(std::memory_order_relaxed) != 0u) {
            hot = true;
            break;
        }
    }
    if (!hot) return;
    const u64 v = (u64(lo) << 32) | u64(hi);
    const u32 start = s_texDirtyNext.fetch_add(1u, std::memory_order_relaxed);
    for (u32 k = 0; k < kTexDirtySlots; k++) {
        std::atomic<u64>& slot = s_texDirty[(start + k) & (kTexDirtySlots - 1u)];
        u64 expect = 0u;
        if (slot.compare_exchange_strong(expect, v, std::memory_order_release, std::memory_order_relaxed)) {
            s_texDirtyQueued.fetch_add(1u, std::memory_order_relaxed);
            s_texDirtyPending.store(1u, std::memory_order_release);
            return;
        }
    }
    s_texDirtyLost.fetch_add(1u, std::memory_order_relaxed);  // 256 ranges waiting: Core 2 is not drawing
    s_texDirtyPending.store(1u, std::memory_order_release);
}

// ============================================================================
//  Public rt:: GX Bridge Entry Points (Core 1 Guest Thread -> Zero-Copy Raw FIFO)
// ============================================================================

static u64 s_guestGxWrites = 0;

inline void pullGxFastPtr() {
    if (g_gxFastCur) {
        s_guestGxWrites += u64(g_gxFastCur - s_fifoCur);
        s_fifoCur = g_gxFastCur;
    }
}

// Wave 52: monotonic count of GX FIFO bytes written by Core 1 (fast pointer included), used by the
// object display culling guard to detect draws that do not go through a recorded model draw.
u64 vitaGxBytesWritten() {
    u64 n = s_guestGxWrites;
    if (g_gxFastCur) n += u64(g_gxFastCur - s_fifoCur);
    return n;
}

// Wave 86b: eventD.rel's own moviePlaying flag (bss + 0x338, set in m80_01001E34 before frame 1 and
// cleared in m80_01001FA8 at movie stop), so 3D alignment never oscillates during initial buffering.
// Wave 91: only the boot intro (op360jp / op360us), whose video is the background of its 3D. The name
// is the one m80_01001E34 copies at +0x80. The other small videos are screens or smoke inside a 3D
// scene (0015: e015mva), which keeps its true proportions.
inline bool isMovieStretchActiveCore1() {
    if (!g_relLinked[80].load(std::memory_order_relaxed) || !g_mem || !g_relBasePtr) return false;
    const u32 bss = g_relBase[80][6];
    if (bss < 0x80000000u || bss >= 0x817FC000u) return false;
    if (rd32(bss + 0x3B8u) != 0x6F703336u || rd8(bss + 0x3BCu) != 0x30u) return false;  // "op36" "0"
    if (rd32(bss + 0x338u) != 0u) return true;
    const u32 latest = s_movieLatest.load(std::memory_order_relaxed);
    return (latest != 0u && g_vitaGxFrames.load(std::memory_order_relaxed) - s_movieLatestFrame <= 30u);
}

// Wave 52: horizontal widening of the 3D view over the game's 4:3 clip planes (the projection's
// p0 is scaled by the same ratio in buildPipelineStateBase when widescreen is on).
float vitaGxWideCullFactor() {
    if (!s_widescreen.load(std::memory_order_relaxed) || s_fbH <= 0) return 1.0f;
    // Wave 86: match the 1:1 stretched 3D projection during full-screen Sofdec movies.
    if (isMovieStretchActiveCore1()) return 1.0f;
    const float f = (float(s_fbW) / float(s_fbH)) / (4.f / 3.f);
    return f > 1.0f ? f : 1.0f;
}

inline void refreshGxFastPtrs() {
    if (s_redirected || !s_fifoBase) {
        g_gxFastCur = nullptr;
        g_gxFastEnd = nullptr;
        return;
    }
    g_gxFastCur = s_fifoCur;
    // Wave 22: PE BP writes (0x45..0x48) already bypass g_gxFastCur -> gxWrite(), and GXFlush /
    // gxEndFrame call scanRawFifo(). Removing the 16 KB scan throttle eliminates ~40+ mid-frame
    // scans/frame on Core 1 during heavy strip emission.
    g_gxFastEnd = (s_fifoEnd > s_fifoBase + 8u) ? (s_fifoEnd - 8u) : s_fifoBase;
}

void gxWrite(u32 v, int size) {
    pullGxFastPtr();
    s_guestGxWrites += u32(size);
    if (s_redirected) [[unlikely]] {
        u32 wp = rd32(0xCC003014) & 0x03FFFFFFu;
        for (int i = size - 1; i >= 0; i--) {
            *(g_mem + (wp++ & 0x01FFFFFFu)) = u8(v >> (8 * i));
        }
        const u32 end = rd32(0xCC003010) & 0x03FFFFFFu;
        if (wp >= end && end) wp |= 0x04000000u;
        wr32(0xCC003014, wp);
        refreshGxFastPtrs();
        return;
    }

    if (!s_fifoBase || s_fifoCur + size > s_fifoEnd) [[unlikely]] initOrGrowFifo(size_t(size));
    u8* dst = s_fifoCur;
    if (size == 4) {
        const u32 be = __builtin_bswap32(v);
        std::memcpy(dst, &be, 4);
    } else if (size == 2) {
        const u16 be = __builtin_bswap16(u16(v));
        std::memcpy(dst, &be, 2);
    } else if (size == 1) {
        dst[0] = u8(v);
    } else {
        for (int i = size - 1; i >= 0; i--) *dst++ = u8(v >> (8 * i));
    }
    s_fifoCur += size;

    // Wave 24: handle PE finish/token BP writes directly in O(1) without scanning the entire
    // frame's FIFO on Core 1 (which took 4.3 % in City Escape heavy and 8.4 % in eventD).
    if (size == 4 && s_fifoCur >= s_fifoBase + 5u && s_fifoCur[-5] == CMD_LOAD_BP) {
        const u32 reg = v >> 24;
        if (reg == 0x45u && (v & 0xFFFFFCu) == 0u) {
            raiseInterrupt(IRQ_PE_FINISH, [] { mmioSet16(0x100A, mmioGet16(0x100A) | 0x8u); });
        } else if (reg == 0x47u) {
            mmioSet16(0x100E, v & 0xFFFFu);
        } else if (reg == 0x48u) {
            mmioSet16(0x100E, v & 0xFFFFu);
            raiseInterrupt(IRQ_PE_TOKEN, [] { mmioSet16(0x100A, mmioGet16(0x100A) | 0x4u); });
        }
    }
    refreshGxFastPtrs();
}

u8* gxReserveFast(size_t need) {
    pullGxFastPtr();
    if (s_redirected) [[unlikely]] return nullptr;
    if (!s_fifoBase || s_fifoCur + need + 16u > s_fifoEnd) [[unlikely]] initOrGrowFifo(need + 16u);
    g_gxFastCur = s_fifoCur;
    g_gxFastEnd = (s_fifoEnd > s_fifoBase + 8u) ? (s_fifoEnd - 8u) : s_fifoBase;
    return (g_gxFastCur + need <= g_gxFastEnd) ? g_gxFastCur : nullptr;
}

void vitaGxEmitHudPrompt(u64 atom) {
    u8* dst = g_gxFastCur;
    if (!dst || dst + 9u > g_gxFastEnd) [[unlikely]] {
        dst = gxReserveFast(9u);
    }
    if (dst) [[likely]] {
        dst[0] = CMD_HUD_PROMPT;
        std::memcpy(dst + 1, &atom, 8);
        g_gxFastCur = dst + 9u;
    }
}

u64 vitaGxRenderedHudPrompt() {
    return s_renderedHudPromptAtom.load(std::memory_order_relaxed);
}

void gxWriteRawBytes(const u8* src, size_t n) {
    pullGxFastPtr();
    s_guestGxWrites += u64(n);
    if (s_redirected) [[unlikely]] {
        u32 wp = rd32(0xCC003014) & 0x03FFFFFFu;
        const u32 off = wp & 0x01FFFFFFu;
        if (off + n <= 0x02000000u) [[likely]] {
            std::memcpy(g_mem + off, src, n);
            wp += u32(n);
        } else {
            for (size_t i = 0; i < n; i++) *(g_mem + (wp++ & 0x01FFFFFFu)) = src[i];
        }
        const u32 end = rd32(0xCC003010) & 0x03FFFFFFu;
        if (wp >= end && end) wp |= 0x04000000u;
        wr32(0xCC003014, wp);
        refreshGxFastPtrs();
        return;
    }
    if (!s_fifoBase || s_fifoCur + n > s_fifoEnd) [[unlikely]] initOrGrowFifo(n);
    std::memcpy(s_fifoCur, src, n);
    s_fifoCur += n;
    refreshGxFastPtrs();
}

void gxFlushScan() {
    pullGxFastPtr();
    if (s_fifoBase && s_fifoCur > s_fifoBase + s_scanPos) scanRawFifo();
    refreshGxFastPtrs();
}

void gxNoteCpRegister(u32 off, u32 value) {
    pullGxFastPtr();
    if (off == 0x20u) s_gpFifoBase = (s_gpFifoBase & 0xFFFF0000u) | (value & 0xFFFFu);
    else if (off == 0x22u) s_gpFifoBase = (s_gpFifoBase & 0xFFFFu) | ((value & 0x3FFu) << 16);
    s_redirected = (s_gpFifoBase != 0 && (s_piFifoBase & 0x03FFFFFFu) != s_gpFifoBase);
    refreshGxFastPtrs();
}

void gxNotePiBase(u32 value) {
    pullGxFastPtr();
    s_piFifoBase = value;
    s_redirected = (s_gpFifoBase != 0 && (s_piFifoBase & 0x03FFFFFFu) != s_gpFifoBase);
    refreshGxFastPtrs();
}

// Wave 62 (movie_snapshot), called by the sa2bYuvToRgba8Tiles HLE on Core 1 (vita_hle_fast.cpp).
bool g_vitaMovieSnapshot = true;
u16* vitaMovieSnapBegin(u32 phys, u32 w, u32 h, u32& gen) {
    if (!g_vitaMovieSnapshot || w * h > kMovieMaxPixels || w == 0u || h == 0u) {
        s_movieLatest.store(0, std::memory_order_relaxed);
        return nullptr;
    }
    gen = s_movieNextGen++;
    if (s_movieNextGen == 0u) s_movieNextGen = 1u;
    MovieSnapSlot& sl = s_movieSnap[gen % kMovieSlots];
    sl.gen.store(0, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    if (!sl.px) {
        sl.px = static_cast<u16*>(std::malloc(kMovieMaxPixels * sizeof(u16)));
        if (!sl.px) {
            s_movieLatest.store(0, std::memory_order_relaxed);
            return nullptr;
        }
    }
    sl.phys = phys;
    sl.w = w;
    sl.h = h;
    return sl.px;
}
void vitaMovieSnapEnd(u32 gen) {
    s_movieSnap[gen % kMovieSlots].gen.store(gen, std::memory_order_release);
    s_movieLatest.store(gen, std::memory_order_relaxed);
    s_movieLatestFrame = g_vitaGxFrames.load(std::memory_order_relaxed);
}
void vitaMovieSnapInvalidate() { s_movieLatest.store(0, std::memory_order_relaxed); }

void gxEndFrame() {
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
    s_frameEndUs = t0;
    const bool drawFrame = !s_streamStateOnly;
    s_streamStateOnly = false;
    if (!drawFrame) g_vitaDisplaySkips.fetch_add(1, std::memory_order_relaxed);
    g_frameFirstBeginUs = 0;
    pullGxFastPtr();
    gameFixesFrame();
    g_vitaGxWrites.store(s_guestGxWrites, std::memory_order_relaxed);
    g_vitaGxFrames.fetch_add(1, std::memory_order_relaxed);

    const size_t used = s_fifoBase ? size_t(s_fifoCur - s_fifoBase) : 0u;

    FifoBuf nextBuf;
    {
        std::lock_guard<std::mutex> lk(s_handoffMu);
        if (!s_fifoPool.empty()) {
            nextBuf = std::move(s_fifoPool.back());
            s_fifoPool.pop_back();
            nextBuf.clear();
        }
    }

    const size_t nextAlloc = std::max(kRawFifoReserve, nextBuf.capacity());
    nextBuf.resize(nextAlloc);
    s_rawFifo.resize(used);

    {
        std::lock_guard<std::mutex> lk(s_handoffMu);
        s_frameQueue.push_back(std::move(s_rawFifo));
        s_frameQueueDraw.push_back(drawFrame);
        // Wave 62: a video copy younger than ~0.5 s goes with the frame (videos run at 30 fps).
        const u32 latest = s_movieLatest.load(std::memory_order_relaxed);
        const u64 curF = g_vitaGxFrames.load(std::memory_order_relaxed);
        const u32 mq = (latest && curF - s_movieLatestFrame <= 30u) ? latest : 0u;
        const bool ms = isMovieStretchActiveCore1();
        s_frameQueueMovie.push_back(mq);
        s_frameQueueMovieStretch.push_back(ms);
        if (g_relLinked[80].load(std::memory_order_relaxed)) {
            static int s_w86C1N = 0;
            static int s_w86C1Prev = -1;
            const u32 bss = g_relBasePtr ? g_relBase[80][6] : 0u;
            const u32 f338 = (g_mem && bss >= 0x80000000u && bss < 0x817FC000u) ? rd32(bss + 0x338u) : 0xDEADu;
            const int st = (int(ms) << 2) | (int(f338 != 0u) << 1) | int(mq != 0u);
            if (s_w86C1N < 40 && st != s_w86C1Prev) {
                s_w86C1N++;
                s_w86C1Prev = st;
                log("[w86-c1] f=%llu draw=%d ms=%d bss=%08X f338=%u latest=%u mq=%u df=%llu\n",
                    (unsigned long long)curF, int(drawFrame), int(ms), bss, f338, latest, mq,
                    (unsigned long long)(curF - s_movieLatestFrame));
            }
        }
        if (drawFrame) s_presentQueued++;
        // State-only frames are interleaved with drawn ones under logic 60 Hz: allow twice as many.
        const size_t maxQueued = (s_gpuFrameskip ? 2u : 6u) *
                                 (s_logic60.load(std::memory_order_relaxed) ? (1u + s_maxSkip.load(std::memory_order_relaxed)) : 1u);
        while (s_frameQueue.size() > maxQueued) {
            if (s_fifoPool.size() < kMaxPooledFifos && s_frameQueue.front().capacity() <= (1u << 20)) {
                s_frameQueue.front().clear();
                s_fifoPool.push_back(std::move(s_frameQueue.front()));
            }
            if (s_frameQueueDraw.front() && s_presentQueued) s_presentQueued--;
            g_vitaQueueDrops.fetch_add(1u, std::memory_order_relaxed);
            s_frameQueue.pop_front();
            s_frameQueueDraw.pop_front();
            s_frameQueueMovie.pop_front();
            s_frameQueueMovieStretch.pop_front();
        }
    }
    // Core 2 only wakes for a frame it will present; state-only frames ride along with the next one.
    if (drawFrame) s_rawCv.notify_one();

    s_rawFifo.swap(nextBuf);
    s_fifoBase = s_rawFifo.data();
    s_fifoCur = s_fifoBase;
    s_fifoEnd = s_fifoBase + s_rawFifo.size();
    s_scanPos = 0;
    s_needScan = 0;
    refreshGxFastPtrs();
    g_profGxCapUs.fetch_add(sceKernelGetProcessTimeWide() - t0, std::memory_order_relaxed);
}

u64 gxFrames() {
    return g_vitaGxFrames.load(std::memory_order_relaxed);
}

double gxNow() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - s_bootClock).count();
}

void gxTaskEnter(u32, u32) {}
void gxTaskLeave() {}

bool gxProject(const float*, float&, float&) {
    return false;
}

// Wave 79: end-of-frame finisher (streaming opaque bucketing already ran inside flushBatch()).
void coalesceOpaqueDraws() {
    if (!s_curPrep) return;
    s_copyJobs.join();  // Wave 91: the frame leaves Core 2 with all its vertices
    flushOpaqueEpoch();
    s_prevDrawInfo = {};
    s_lastRawDraws.store(u32(s_curPrep->rawDrawCount), std::memory_order_relaxed);
    s_lastFinalDraws.store(u32(s_curPrep->drawCount), std::memory_order_relaxed);
    s_opaqueRawDrawsTotal.fetch_add(s_curPrep->rawDrawCount, std::memory_order_relaxed);
    s_opaqueMergedDrawsTotal.fetch_add(s_curPrep->drawCount, std::memory_order_relaxed);
}

// ============================================================================
//  Core 2 GX Prep Thread & Public PS Vita vitaGL Renderer API (Core 0)
// ============================================================================

// Wave 91: Core 0, before the thread that draws (68: a job it interrupted would hold Core 2 until the
// whole frame is drawn) and after the sound (64).
SceUID s_copySema = -1;
int copyHelperThread(SceSize, void*) {
    while (sceKernelWaitSema(s_copySema, 1, nullptr) >= 0) s_copyJobs.help();
    return 0;
}
void startCopyHelper() {
    s_copyJobs.run = runCopyJob;
    s_copyJobs.wake = [] { sceKernelSignalSema(s_copySema, 1); };
    s_copyJobs.relax = [](u32 turn) {  // a job takes microseconds; sleep only if Core 0 is held by the sound
        if (turn < 20000u) __asm__ volatile("yield");
        else sceKernelDelayThread(50);
    };
    if (g_vitaDrawHelper && s_copySema < 0) {
        s_copySema = sceKernelCreateSema("sa2b_copy", 0, 0, 1024, nullptr);
        const SceUID th = s_copySema < 0 ? -1
                                         : sceKernelCreateThread("sa2b_copy", copyHelperThread, 66, 0x4000, 0, 0x10000, nullptr);
        s_copyJobs.on = th >= 0 && sceKernelStartThread(th, 0, nullptr) >= 0;
    }
    log("[vita-gx] draw_helper: Core 0 copies cached vertices for Core 2: %s\n", s_copyJobs.on ? "on" : "off");
}

void gxPrepThread() {
    sceKernelChangeThreadCpuAffinityMask(0, 0x40000);  // Core 2
    sceKernelChangeThreadPriority(0, 72);

    for (;;) {
        std::vector<FifoBuf> frames;
        {
            std::unique_lock<std::mutex> lk(s_handoffMu);
            c2set(C2_IDLE);
            s_rawCv.wait(lk, [] { return s_prepStop || s_presentQueued > 0; });
            c2set(C2_PARSE);
            if (s_prepStop && s_presentQueued == 0) break;
            // Take everything up to and including the last frame to present; trailing state-only
            // frames wait for the next drawn one. All taken frames but the last replay as state.
            size_t take = s_frameQueue.size();
            while (take > 0 && !s_frameQueueDraw[take - 1]) take--;
            frames.reserve(take);
            for (size_t k = 0; k < take; k++) {
                frames.push_back(std::move(s_frameQueue.front()));
                s_frameQueue.pop_front();
                s_frameQueueDraw.pop_front();
                s_prepMovieGen = s_frameQueueMovie.front();  // the last taken (drawn) frame's wins
                s_frameQueueMovie.pop_front();
                s_prepMovieStretch = s_frameQueueMovieStretch.front();
                s_frameQueueMovieStretch.pop_front();
            }
            s_presentQueued = 0;
            s_prepBusy.store(true, std::memory_order_relaxed);  // set under the lock, with the queue emptied
        }

        const SceUInt64 t0 = sceKernelGetProcessTimeWide();
        const bool ws = s_widescreen.load(std::memory_order_relaxed);

        std::unique_ptr<PreparedFrame> prep;
        {
            std::lock_guard<std::mutex> lk(s_prepOutMu);
            if (!s_prepPool.empty()) {
                prep = std::move(s_prepPool.back());
                s_prepPool.pop_back();
            }
        }
        if (!prep) {
            prep = std::make_unique<PreparedFrame>();
            prep->cmds.reserve(1024);
            prep->verts.reserve(32768);
            prep->indices.reserve(65536);
            prep->texData.reserve(128u << 10);
        }
        prep->reset();
        s_curPrep = prep.get();
        s_batchStartVert = 0;
        s_batchVertCount = 0;
        s_batchFirstIdx = 0;
        s_batchIdxCount = 0;
        s_batchIndexed = false;
        s_batchStateGen = 0;
        s_batchStateNonMtxGen = 0;
        s_batchStateDlKind = 0;
        s_prevDrawInfo = {};
        s_prevWholeDl = nullptr;
        s_fsc.kind = 0;
        s_dlFsc.kind = 0;
        s_ren.drawStateGen++;
        s_ren.nonMtxGen++;
        s_ren.pendingClear = false;
        std::memset(s_ren.texMapValid, 0, sizeof(s_ren.texMapValid));

        u64 stateBytes = 0;
        for (size_t fi = 0; fi + 1 < frames.size(); fi++) {
            replayStream(frames[fi].data(), frames[fi].size(), false, ws, 0);
            stateBytes += frames[fi].size();
        }
        const SceUInt64 tState = sceKernelGetProcessTimeWide();
        g_profPrepStateUs.fetch_add(tState - t0, std::memory_order_relaxed);
        g_profPrepStateBytes.fetch_add(stateBytes, std::memory_order_relaxed);
        g_profPrepDrawBytes.fetch_add(frames.back().size(), std::memory_order_relaxed);
        g_profPrepRuns.fetch_add(1, std::memory_order_relaxed);
        g_profPrepFrames.fetch_add(frames.size(), std::memory_order_relaxed);

        drainPendingFullTextures();
        executeClear(true);
        const FifoBuf& last = frames.back();
        replayStream(last.data(), last.size(), true, ws, 0);
        flushBatch();
        coalesceOpaqueDraws();
        s_curPrep = nullptr;
        s_prepBusy.store(false, std::memory_order_release);

        g_profPrepUs.fetch_add(sceKernelGetProcessTimeWide() - t0, std::memory_order_relaxed);

        {
            std::lock_guard<std::mutex> lk(s_handoffMu);
            for (auto& f : frames) {
                if (s_fifoPool.size() >= kMaxPooledFifos) break;
                if (f.capacity() <= (1u << 20)) {
                    f.clear();
                    s_fifoPool.push_back(std::move(f));
                }
            }
        }

        {
            std::unique_lock<std::mutex> lk(s_prepOutMu);
            // Hold at most one finished frame: the next one is prepared from every game frame that
            // arrived meanwhile, so what reaches the screen is never more than a frame stale.
            c2set(C2_IDLE);
            s_prepOutCv.wait(lk, [] { return s_prepStop || s_prepReady.empty(); });
            if (s_prepStop) break;
            s_prepReady.push_back(std::move(prep));
        }
        s_prepOutCv.notify_one();
    }
}

void vitaGxSampleCore2() {
    s_core2PhaseHits[g_core2Phase.load(std::memory_order_relaxed) % C2_COUNT].fetch_add(1, std::memory_order_relaxed);
}

std::string vitaGxTakeCore2Top() {
    static const char* const kNames[C2_COUNT] = {"idle", "parse", "bp", "fast-strip", "setup", "tex", "dl-cache", "verts", "flush",
                                                 "v-gpuLit", "v-constHw", "v-constEye", "v-fastLit", "v-vtxClr", "v-generic",
                                                 "dl-miss", "dl-sw", "dl-gen"};
    u32 hits[C2_COUNT];
    u64 total = 0;
    for (int i = 0; i < C2_COUNT; i++) {
        hits[i] = s_core2PhaseHits[i].exchange(0, std::memory_order_relaxed);
        total += hits[i];
    }
    if (!total) return "(no samples)";
    std::string out;
    char buf[48];
    for (int i = 0; i < C2_COUNT; i++) {
        if (i >= C2_V_GPULIT && hits[i] == 0u) continue;
        std::snprintf(buf, sizeof(buf), "%s%s=%.0f%%", i ? " " : "", kNames[i], 100.0 * double(hits[i]) / double(total));
        out += buf;
    }
    if (s_copyJobs.on) {  // Wave 91
        const u32 jobs = s_copyJobs.total.exchange(0u, std::memory_order_relaxed);
        const u32 helped = s_copyJobs.helped.exchange(0u, std::memory_order_relaxed);
        std::snprintf(buf, sizeof(buf), " | copies %u, Core 0 %.0f%%", jobs, jobs ? 100.0 * helped / jobs : 0.0);
        out += buf;
    }
    return out;
}

std::string vitaGxTakeVtxPaths(double divRuns) {
    static const char* const kNames[VP_COUNT] = {"fsc", "dl", "gpuLit", "constHw", "constEye", "fastLit", "vtxClr", "generic"};
    std::string out;
    char buf[40];
    for (int i = 0; i < VP_COUNT; i++) {
        const u64 n = g_vitaVtxPath[i].exchange(0, std::memory_order_relaxed);
        std::snprintf(buf, sizeof(buf), "%s%s=%.0f", i ? " " : "", kNames[i], double(n) / divRuns);
        out += buf;
    }
    static const char* const kWhy[GW_COUNT] = {"pmIdx", "tgSrc", "texMtx", "tmIdx", "dual", "proj", "vclrLit", "litA", "noRas",
                                               "litNoFast", "swMv", "noTex"};
    out += " | generic why:";
    for (int i = 0; i < GW_COUNT; i++) {
        const u64 n = g_vitaGenWhy[i].exchange(0, std::memory_order_relaxed);
        std::snprintf(buf, sizeof(buf), " %s=%.0f", kWhy[i], double(n) / divRuns);
        out += buf;
    }
    // Wave 16/26: what the display-list cache did with its vertices.
    static const char* const kDl[DH_COUNT] = {"gpuLit", "gpuLitNew", "constHw", "fastHw", "vclrHw", "constSw", "fastSw", "vclr", "generic", "miss"};
    out += " | dl:";
    for (int i = 0; i < DH_COUNT; i++) {
        const u64 n = g_vitaDlPath[i].exchange(0, std::memory_order_relaxed);
        std::snprintf(buf, sizeof(buf), " %s=%.0f", kDl[i], double(n) / divRuns);
        out += buf;
    }
    return out;
}

bool vitaGxInit(int fbWidth, int fbHeight, bool fastLighting, bool tex16Bit,
                bool useCgShaders, bool gpuFrameskip) {
    if (s_glReady) return true;

    s_fbW = fbWidth;
    s_fbH = fbHeight;
    s_fastLighting = fastLighting;
    s_tex16Bit = tex16Bit;
    s_useCgShaders = useCgShaders;
    s_gpuFrameskip = gpuFrameskip;

    vglSetupRuntimeShaderCompiler(SHARK_OPT_FAST, 1, 0, 1);
    vglSetCircularPoolSize(8 * 1024 * 1024);
    vglUseTripleBuffering(GL_TRUE);
    vglUseExtraMem(GL_TRUE);
    vglWaitVblankStart(GL_TRUE);
    // Wave 85b: Suppress the default vitaGL 3D boot logo & commit hash (clean black screen until app renders).
    auto splashNoop = +[](const vglSplashDetails*) -> GLboolean { return GL_TRUE; };
    vglSetCustomSplashscreenHashColor(0.f, 0.f, 0.f, 0.f);
    vglSetupCustomSplashscreen(splashNoop, splashNoop, splashNoop, GL_TRUE);

    const GLboolean initRes = vglInitExtended(0, s_fbW, s_fbH, 24 * 1024 * 1024, SCE_GXM_MULTISAMPLE_NONE);
    s_dispQLogged.store(false, std::memory_order_relaxed);
    for (auto& c : s_dispQCore) c.store(0u, std::memory_order_relaxed);
    vglSetDisplayCallback(vitaGxDisplayCallback);
    log("[vita-gx] vglInitExtended(%dx%d, fastLit=%d, tex16=%d, cg=%d, skip=%d) returned %d\n",
        s_fbW, s_fbH, int(s_fastLighting), int(s_tex16Bit), int(s_useCgShaders), int(s_gpuFrameskip), int(initRes));

    glViewport(0, 0, s_fbW, s_fbH);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClearDepthf(1.f);
    glDepthRangef(0.f, 1.f);

    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LEQUAL);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glFrontFace(GL_CW);
    glCullFace(GL_BACK);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);

    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glMatrixMode(GL_TEXTURE);
    glLoadIdentity();
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();

    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_TEXTURE_COORD_ARRAY);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);

    if (s_useCgShaders && !initCgShaders()) {
        log("[vita-gx] Falling back to legacy fixed-function pipeline\n");
    }

    std::memset(s_glTexSlots, 0, sizeof(s_glTexSlots));
    std::memset(s_slotEntry, 0, sizeof(s_slotEntry));
    s_pendingFullTex.clear();
    resetOpaqueEpochState();
    s_epochBuckets.reserve(128);
    s_epochSlices.reserve(2048);
    s_epochStates.reserve(16);
    s_epochStageIdx.reserve(65536);
    s_freeTexSlots.clear();
    s_freeTexSlots.reserve(kMaxTexCacheEntries);
    for (u16 s = u16(kMaxTexCacheEntries); s >= 1; s--) {
        s_freeTexSlots.push_back(s);
    }

    s_ren.reset();
    s_drawVerts.reserve(4096);
    s_decodeBuf.reserve(512u * 512u);
    s_glStateValid = false;
    s_prepStop = false;
    s_glReady = true;
    startCopyHelper();  // Wave 91
    s_prepThread = std::thread(gxPrepThread);

    log("[vita-gx] vitaGL + Core 2 GX prep initialized (%dx%d, cgReady=%d)\n", s_fbW, s_fbH, int(s_cgReady));
    return true;
}

void vitaGxSetFastStateReuse(bool on) {
    s_fastStateReuse = on;
}

void vitaGxSetLogic60(bool on) {
    s_logic60.store(on, std::memory_order_relaxed);
}

bool vitaGxLogic60() {
    return s_logic60.load(std::memory_order_relaxed);
}

void vitaGxSetMaxSkip(u32 n) {
    s_maxSkip.store(std::clamp<u32>(n, 1u, 3u), std::memory_order_relaxed);
}

u32 vitaGxMaxSkip() {
    return s_maxSkip.load(std::memory_order_relaxed);
}

u32 vitaGxPresentBacklog() {
    std::lock_guard<std::mutex> lk(s_handoffMu);
    return u32(s_presentQueued);
}

void vitaGxMarkStreamStateOnly() {
    s_streamStateOnly = true;
}

// Wave 92 (Core 1, OSUnlink, before the game reuses the module's memory). The game hands a frame over at
// the START of the next display pass. The last frame of a level was so handed over only after the menu had
// been loaded over its models: Core 2 read display lists from overwritten memory and spent up to 5.4 s on
// 500 000 senseless vertices, with the Pause menu still on screen under the music of Stage Select. Hand it
// over now and let Core 2 finish reading; what is left until the next display pass holds no draws.
void vitaGxFinishPendingFrame() {
    if (!s_glReady || !s_prepThread.joinable()) return;
    pullGxFastPtr();
    if (s_redirected) return;
    const bool pendingDraws = !s_streamStateOnly && s_fifoBase && s_fifoCur > s_fifoBase;
    if (pendingDraws) {
        gxEndFrame();
        s_streamStateOnly = true;
    }
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
    constexpr u32 kMaxWaitUs = 250000u;
    bool done = false;
    u32 us = 0;
    for (;;) {
        {
            std::lock_guard<std::mutex> lk(s_handoffMu);
            done = s_presentQueued == 0u && !s_prepBusy.load(std::memory_order_acquire);
        }
        us = u32(sceKernelGetProcessTimeWide() - t0);
        if (done || us >= kMaxWaitUs) break;
        sceKernelDelayThread(500);
    }
    log("[vita-gx] module unlink: last frame %s, waited %u us for Core 2%s\n", pendingDraws ? "handed over" : "already out",
        us, done ? "" : " (GAVE UP)");
}

// Wave 69/78: memory left + opaque draw merge + texture upload split + sceGxm display thread cores.
std::string vitaGxMemSummary() {
    const struct mallinfo mi = mallinfo();
    char buf[768];
    std::snprintf(buf, sizeof(buf),
                  "heap used %u KB, free in heap %u KB | vitaGL free: ram %u KB, vram %u KB, phycont %u KB, budget %u KB | "
                  "failed growths %u | textures made with mipmaps: %u game, %u tiling, %u without | "
                  "draws sent before a texture change: %u | "
                  "opaque draws: %u->%u (tot %llu->%llu, splits tex=%llu smp=%llu st=%llu lit=%llu bar=%llu) | "
                  "tex work: %u (%u spread) C2 %.1f+%.1fms C0 %.1f+%.1fms | "
                  "disp-q C0=%u C1=%u C2=%u C3=%u",
                  unsigned(mi.uordblks >> 10), unsigned(mi.fordblks >> 10), unsigned(vglMemFree(VGL_MEM_RAM) >> 10),
                  unsigned(vglMemFree(VGL_MEM_VRAM) >> 10), unsigned(vglMemFree(VGL_MEM_PHYCONT) >> 10),
                  unsigned(vglMemFree(VGL_MEM_BUDGET) >> 10), unsigned(g_vitaPodVecOom.load(std::memory_order_relaxed)),
                  unsigned(s_mipTexGame.load(std::memory_order_relaxed)),
                  unsigned(s_mipTexTiling.load(std::memory_order_relaxed)),
                  unsigned(s_mipTexNone.load(std::memory_order_relaxed)),
                  unsigned(s_texOrderFlushes.load(std::memory_order_relaxed)),
                  unsigned(s_lastRawDraws.load(std::memory_order_relaxed)),
                  unsigned(s_lastFinalDraws.load(std::memory_order_relaxed)),
                  (unsigned long long)s_opaqueRawDrawsTotal.load(std::memory_order_relaxed),
                  (unsigned long long)s_opaqueMergedDrawsTotal.load(std::memory_order_relaxed),
                  (unsigned long long)s_splitTex.load(std::memory_order_relaxed),
                  (unsigned long long)s_splitSampler.load(std::memory_order_relaxed),
                  (unsigned long long)s_splitState.load(std::memory_order_relaxed),
                  (unsigned long long)s_splitLit.load(std::memory_order_relaxed),
                  (unsigned long long)s_splitBlend.load(std::memory_order_relaxed),
                  unsigned(s_texStatFull.load(std::memory_order_relaxed)),
                  unsigned(s_texStatSpread.load(std::memory_order_relaxed)),
                  double(s_texStatC2DecUs.load(std::memory_order_relaxed)) / 1000.0,
                  double(s_texStatC2PackUs.load(std::memory_order_relaxed)) / 1000.0,
                  double(s_texStatC0ImgUs.load(std::memory_order_relaxed)) / 1000.0,
                  double(s_texStatC0MipUs.load(std::memory_order_relaxed)) / 1000.0,
                  unsigned(s_dispQCore[0].load(std::memory_order_relaxed)),
                  unsigned(s_dispQCore[1].load(std::memory_order_relaxed)),
                  unsigned(s_dispQCore[2].load(std::memory_order_relaxed)),
                  unsigned(s_dispQCore[3].load(std::memory_order_relaxed)));
    return buf;
}

// Wave 97: one drawn frame in 30, how many times over the see-through draws cover the screen, and
// with which textures. Core 0 only.
struct FillStat {
    u32 slot = 0, tris = 0, additive = 0;
    float share = 0.f;
};
struct FillWin {
    u32 frames = 0, draws = 0;
    float sum = 0.f, worst = -1.f;
    FillStat top[4]{};
};
FillWin s_fillWin;

void fillEstimate(const PreparedFrame& f) {
    static FillStat st[64];
    u32 n = 0, draws = 0;
    float total = 0.f;
    for (const FrameCmd& cmd : f.cmds) {
        if (cmd.type != FrameCmd::Draw || !cmd.state.blendEnable) continue;
        const bool strip = cmd.mode == GL_TRIANGLE_STRIP;
        if (!strip && cmd.mode != GL_TRIANGLES) continue;
        const u32 cnt = cmd.indexCount ? cmd.indexCount : cmd.vertCount;
        if (cnt < 3u) continue;
        float mvp[16];
        if (cmd.state.hasMv) mulMat4ColMajor(cmd.state.proj, cmd.state.mv, mvp);
        else std::memcpy(mvp, cmd.state.proj, sizeof(mvp));
        const float vp = float(cmd.state.vpW) * float(cmd.state.vpH) / float(s_fbW * s_fbH);
        float share = 0.f;
        u32 tris = 0;
        for (u32 i = 0; i + 2u < cnt; i += strip ? 1u : 3u) {
            float t[3][3];
            for (u32 k = 0; k < 3u; k++) {
                const size_t vi = size_t(cmd.firstVert) + (cmd.indexCount ? f.indices.data()[cmd.firstIndex + i + k] : i + k);
                if (vi >= f.verts.size()) return;
                const BatchVertex& v = f.verts.data()[vi];
                t[k][0] = mvp[0] * v.x + mvp[4] * v.y + mvp[8] * v.z + mvp[12];
                t[k][1] = mvp[1] * v.x + mvp[5] * v.y + mvp[9] * v.z + mvp[13];
                t[k][2] = mvp[3] * v.x + mvp[7] * v.y + mvp[11] * v.z + mvp[15];
            }
            share += triScreenShare(t);
            tris++;
        }
        share *= vp;
        total += share;
        draws++;
        const u32 slot = cmd.state.textured ? u32(cmd.state.texId) : 0u;
        const u32 add = cmd.state.blendDst == GL_ONE;
        u32 k = 0;
        while (k < n && (st[k].slot != slot || st[k].additive != add)) k++;
        if (k == 64u) continue;
        if (k == n) st[n++] = {slot, 0u, add, 0.f};
        st[k].tris += tris;
        st[k].share += share;
    }
    FillWin& w = s_fillWin;
    w.frames++;
    w.draws += draws;
    w.sum += total;
    if (total <= w.worst) return;
    w.worst = total;
    std::sort(st, st + n, [](const FillStat& a, const FillStat& b) { return a.share > b.share; });
    for (u32 k = 0; k < 4u; k++) w.top[k] = k < n ? st[k] : FillStat{};
}

// Called on Core 0 with the other lines of the window.
std::string vitaGxTakeFill() {
    const FillWin w = s_fillWin;
    s_fillWin = FillWin{};
    if (!w.frames) return {};
    char buf[320];
    int n = std::snprintf(buf, sizeof(buf), "see-through draws cover the screen %.1f times (worst %.1f), %.0f draws, %u frames looked at | worst:",
                          double(w.sum) / w.frames, double(w.worst), double(w.draws) / w.frames, w.frames);
    for (const FillStat& t : w.top)
        if (t.tris && n < int(sizeof(buf)) - 1)
            n += std::snprintf(buf + n, sizeof(buf) - size_t(n), " tex%u%s x%.1f (%u tris)", t.slot, t.additive ? "+" : "", double(t.share), t.tris);
    return buf;
}

bool vitaGxRenderFrame(bool widescreen) {
    if (!s_glReady) return false;
    s_widescreen.store(widescreen, std::memory_order_relaxed);

    std::unique_ptr<PreparedFrame> prep;
    {
        std::lock_guard<std::mutex> lk(s_prepOutMu);
        if (s_prepReady.empty()) return false;
        prep = std::move(s_prepReady.front());
        s_prepReady.pop_front();
    }
    s_prepOutCv.notify_one();

    // Wave 69: a frame whose vertex/index buffers could not grow (heap full) is incomplete: drop it
    // and give the memory back, the screen keeps the previous frame.
    if (prep->verts.failed || prep->indices.failed) [[unlikely]] {
        static u32 s_oomLogs = 0;
        if (s_oomLogs < 20u) {
            s_oomLogs++;
            const struct mallinfo mi = mallinfo();
            log("[vita-gx] frame dropped: too many vertices or no memory (verts %u/%u%s, indices %u/%u%s) | "
                "heap used %u KB, free in heap %u KB | vitaGL free: ram %u KB, vram %u KB\n",
                unsigned(prep->verts.size()), unsigned(prep->verts.capacity()), prep->verts.failed ? " FAILED" : "",
                unsigned(prep->indices.size()), unsigned(prep->indices.capacity()),
                prep->indices.failed ? " FAILED" : "", unsigned(mi.uordblks >> 10), unsigned(mi.fordblks >> 10),
                unsigned(vglMemFree(VGL_MEM_RAM) >> 10), unsigned(vglMemFree(VGL_MEM_VRAM) >> 10));
        }
        prep->verts.shrinkFree();
        prep->indices.shrinkFree();
        std::vector<u8>().swap(prep->texData);
        std::lock_guard<std::mutex> lk(s_prepOutMu);
        if (s_prepPool.size() < 2u) s_prepPool.push_back(std::move(prep));
        return false;
    }

    {
        static u32 s_fillTick = 0;
        if (++s_fillTick % 30u == 0u) fillEstimate(*prep);  // before the texture slots become GL names
    }

    const bool useCg = s_cgReady;
    if (useCg) {
        const u32 ring = s_ringIdx;
        s_ringIdx = (s_ringIdx + 1u) % kRingCount;
        glBindBuffer(GL_ARRAY_BUFFER, s_ringVbo[ring]);
        if (!prep->verts.empty()) {
            const size_t vBytes = prep->verts.size() * sizeof(BatchVertex);
            if (vBytes > s_ringVboCap[ring]) {
                const size_t newCap = (vBytes + 65535u) & ~size_t(65535u);
                glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(newCap), nullptr, GL_DYNAMIC_DRAW);
                s_ringVboCap[ring] = newCap;
            }
            glBufferSubData(GL_ARRAY_BUFFER, 0, GLsizeiptr(vBytes), prep->verts.data());
        }
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, s_ringIbo[ring]);
        if (!prep->indices.empty()) {
            const size_t iBytes = prep->indices.size() * sizeof(u16);
            if (iBytes > s_ringIboCap[ring]) {
                const size_t newCap = (iBytes + 32767u) & ~size_t(32767u);
                glBufferData(GL_ELEMENT_ARRAY_BUFFER, GLsizeiptr(newCap), nullptr, GL_DYNAMIC_DRAW);
                s_ringIboCap[ring] = newCap;
            }
            glBufferSubData(GL_ELEMENT_ARRAY_BUFFER, 0, GLsizeiptr(iBytes), prep->indices.data());
        }
        glEnableVertexAttribArray(0);
        glEnableVertexAttribArray(1);
        glEnableVertexAttribArray(2);
        s_boundProg = -1;
        s_boundAttrProg = -1;
        s_boundVboOffset = ~0u;
        s_boundLitAttr = false;
    } else {
        glUseProgram(0);
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
        glMatrixMode(GL_MODELVIEW);
        glLoadIdentity();
        glMatrixMode(GL_TEXTURE);
        glLoadIdentity();
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
    }
    s_glStateValid = false;
    u64 c0ImgUs = 0, c0MipUs = 0;

    for (FrameCmd& cmd : prep->cmds) {
        switch (cmd.type) {
        case FrameCmd::Clear:
            glDisable(GL_SCISSOR_TEST);
            glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
            glDepthMask(GL_TRUE);
            glClearColor(cmd.clearR, cmd.clearG, cmd.clearB, cmd.clearA);
            glClearDepthf(cmd.clearZ);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            s_glStateValid = false;
            break;
        case FrameCmd::DeleteTex:
            if (cmd.slot <= kMaxTexCacheEntries && s_glTexSlots[cmd.slot]) {
                glDeleteTextures(1, &s_glTexSlots[cmd.slot]);
                s_glTexSlots[cmd.slot] = 0;
            }
            break;
        case FrameCmd::UpdateTex:
            if (cmd.slot <= kMaxTexCacheEntries && s_glTexSlots[cmd.slot]) {
                glBindTexture(GL_TEXTURE_2D, s_glTexSlots[cmd.slot]);
                glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, GLsizei(cmd.w), GLsizei(cmd.h),
                                cmd.glFmt, cmd.glType, prep->texData.data() + cmd.dataOffset);
                s_glStateValid = false;
            }
            break;
        case FrameCmd::UploadTex:
            if (cmd.slot <= kMaxTexCacheEntries) {
                const u64 tUp0 = gxTimeUs();
                if (s_glTexSlots[cmd.slot]) {
                    glDeleteTextures(1, &s_glTexSlots[cmd.slot]);
                    s_glTexSlots[cmd.slot] = 0;
                }
                GLuint texId = 0;
                glGenTextures(1, &texId);
                if (texId) {
                    glBindTexture(GL_TEXTURE_2D, texId);
                    glTexImage2D(GL_TEXTURE_2D, 0, cmd.glInternalFmt, GLsizei(cmd.w), GLsizei(cmd.h), 0,
                                 cmd.glFmt, cmd.glType, prep->texData.data() + cmd.dataOffset);
                    const u64 tUp1 = gxTimeUs();
                    c0ImgUs += tUp1 - tUp0;
                    // Wave 70: vitaGL builds the chain with GPU downscale transfers (no wait).
                    if (cmd.genMips) {
                        glGenerateMipmap(GL_TEXTURE_2D);
                        c0MipUs += gxTimeUs() - tUp1;
                    }
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, cmd.wrapS);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, cmd.wrapT);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, cmd.minF);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, cmd.magF);
                    s_glStateValid = false;
                } else {
                    c0ImgUs += gxTimeUs() - tUp0;
                }
                s_glTexSlots[cmd.slot] = texId;
            }
            break;
        case FrameCmd::SamplerTex: {
            const GLuint texId = (cmd.slot <= kMaxTexCacheEntries) ? s_glTexSlots[cmd.slot] : 0;
            if (texId) {
                glBindTexture(GL_TEXTURE_2D, texId);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, cmd.wrapS);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, cmd.wrapT);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, cmd.minF);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, cmd.magF);
                s_glStateValid = false;
            }
            break;
        }
        case FrameCmd::Draw: {
            if (cmd.state.textured) {
                const u32 slot = u32(cmd.state.texId);
                const GLuint texId = (slot <= kMaxTexCacheEntries) ? s_glTexSlots[slot] : 0;
                cmd.state.texId = texId;
                if (!texId) cmd.state.textured = false;
            }
            if (useCg) {
                applyCgState(cmd.state);
                const u32 vboBaseVert = (cmd.indexCount > 0u) ? cmd.firstVert : 0u;
                if (s_boundAttrProg != s_boundProg || s_boundVboOffset != vboBaseVert || s_boundLitAttr != cmd.state.gpuLit) {
                    const uintptr_t base = uintptr_t(vboBaseVert) * sizeof(BatchVertex);
                    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(BatchVertex),
                                          reinterpret_cast<const void*>(base + offsetof(BatchVertex, x)));
                    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(BatchVertex),
                                          reinterpret_cast<const void*>(base + offsetof(BatchVertex, u)));
                    glVertexAttribPointer(2, 4, cmd.state.gpuLit ? GL_BYTE : GL_UNSIGNED_BYTE, GL_TRUE, sizeof(BatchVertex),
                                          reinterpret_cast<const void*>(base + offsetof(BatchVertex, r)));
                    s_boundAttrProg = s_boundProg;
                    s_boundVboOffset = vboBaseVert;
                    s_boundLitAttr = cmd.state.gpuLit;
                }
                if (cmd.indexCount > 0u) {
                    glDrawElements(cmd.mode, GLsizei(cmd.indexCount), GL_UNSIGNED_SHORT,
                                   reinterpret_cast<const void*>(uintptr_t(cmd.firstIndex) * sizeof(u16)));
                } else {
                    glDrawArrays(cmd.mode, GLint(cmd.firstVert), GLsizei(cmd.vertCount));
                }
            } else {
                applyGlState(cmd.state);
                const BatchVertex* v = prep->verts.data() + cmd.firstVert;
                glVertexPointer(3, GL_FLOAT, sizeof(BatchVertex), &v->x);
                glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(BatchVertex), &v->r);
                if (cmd.state.textured) {
                    glTexCoordPointer(2, GL_FLOAT, sizeof(BatchVertex), &v->u);
                }
                if (cmd.indexCount > 0u) {
                    glDrawElements(cmd.mode, GLsizei(cmd.indexCount), GL_UNSIGNED_SHORT, prep->indices.data() + cmd.firstIndex);
                } else {
                    glDrawArrays(cmd.mode, 0, GLsizei(cmd.vertCount));
                }
            }
            break;
        }
        }
    }

    if (useCg) {
        glBindBuffer(GL_ARRAY_BUFFER, 0);
        glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    }
    s_renderedHudPromptAtom.store(prep->hudPromptAtom, std::memory_order_relaxed);

    if (prep->texC2DecodeUs | prep->texC2PackUs | c0ImgUs | c0MipUs) {
        s_texStatC2DecUs.fetch_add(prep->texC2DecodeUs, std::memory_order_relaxed);
        s_texStatC2PackUs.fetch_add(prep->texC2PackUs, std::memory_order_relaxed);
        s_texStatC0ImgUs.fetch_add(c0ImgUs, std::memory_order_relaxed);
        s_texStatC0MipUs.fetch_add(c0MipUs, std::memory_order_relaxed);
        const u64 totTexUs = prep->texC2DecodeUs + prep->texC2PackUs + c0ImgUs + c0MipUs;
        if (prep->texNewProxy > 0u || prep->texDeferredFull > 0u || totTexUs >= 4000u) {
            static u32 s_burstLogs = 0;
            if (s_burstLogs < 64u) {
                s_burstLogs++;
                log("[tex-burst] new=%u proxy=%u drained=%u mips=%u bytes=%uKB | C2 dec=%.2fms pack=%.2fms | C0 img=%.2fms mip=%.2fms\n",
                    prep->texNewFull, prep->texNewProxy, prep->texDeferredFull, prep->texMips,
                    unsigned(prep->texUploadBytes >> 10),
                    double(prep->texC2DecodeUs) / 1000.0, double(prep->texC2PackUs) / 1000.0,
                    double(c0ImgUs) / 1000.0, double(c0MipUs) / 1000.0);
            }
        }
    }

    g_vitaDrawCalls.store(prep->drawCount, std::memory_order_relaxed);
    g_vitaVerts.store(prep->vertCount, std::memory_order_relaxed);
    g_vitaDlHits.store(prep->dlHits, std::memory_order_relaxed);
    g_vitaDlMisses.store(prep->dlMisses, std::memory_order_relaxed);
    // Release multi-MB texture upload spikes immediately so Newlib heap stays roomy for stage loads.
    if (prep->texData.capacity() > (512u << 10)) {
        std::vector<u8>().swap(prep->texData);
    }
    if (prep->verts.capacity() > 65536u) {
        prep->verts.shrinkFree();
    }
    if (prep->indices.capacity() > 131072u) {
        prep->indices.shrinkFree();
    }
    {
        std::lock_guard<std::mutex> lk(s_prepOutMu);
        if (s_prepPool.size() < 2u) s_prepPool.push_back(std::move(prep));
    }
    return true;
}

void vitaGxShutdown() {
    if (!s_glReady) return;
    {
        std::lock_guard<std::mutex> lk1(s_handoffMu);
        std::lock_guard<std::mutex> lk2(s_prepOutMu);
        s_prepStop = true;
    }
    s_rawCv.notify_all();
    s_prepOutCv.notify_all();
    if (s_prepThread.joinable()) s_prepThread.join();

    if (s_cgReady) {
        glUseProgram(0);
        glDeleteBuffers(GLsizei(kRingCount), s_ringVbo);
        glDeleteBuffers(GLsizei(kRingCount), s_ringIbo);
        for (auto& cp : s_cgProgs) {
            if (cp.prog) glDeleteProgram(cp.prog);
            cp = {};
        }
        s_cgReady = false;
    }

    for (size_t i = 0; i <= kMaxTexCacheEntries; i++) {
        if (s_glTexSlots[i]) {
            glDeleteTextures(1, &s_glTexSlots[i]);
            s_glTexSlots[i] = 0;
        }
    }
    s_texLru.clear();
    s_texMap.clear();
    std::memset(s_slotEntry, 0, sizeof(s_slotEntry));
    s_pendingFullTex.clear();
    resetOpaqueEpochState();
    s_epochStageIdx.shrinkFree();
    std::memset(s_texPageCount, 0, sizeof(s_texPageCount));
    for (auto& h : s_texPageHot) h.store(0u, std::memory_order_relaxed);
    s_prepReady.clear();
    s_prepPool.clear();
    s_copyJobs.join();
    for (auto& set : s_dlCache) {
        set[0] = DlCacheEntry{};
        set[1] = DlCacheEntry{};
    }
    s_texCacheBytes = 0;
    s_videoTexSlot = 0;
    s_videoTexW = 0;
    s_videoTexH = 0;
    s_videoTexPhys = 0;
    s_videoTexInit = false;
    for (u32 k = 0; k < 2u; k++) {
        s_movieGlSlot[k] = 0;
        s_movieGlW[k] = s_movieGlH[k] = 0;
        s_movieGlGen[k] = s_movieGlPhys[k] = 0;
    }
    g_vitaTexCount.store(0, std::memory_order_relaxed);
    glFinish();
    s_glReady = false;
}

}  // namespace rt
