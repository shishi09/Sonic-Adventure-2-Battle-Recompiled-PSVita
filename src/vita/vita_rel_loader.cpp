// PS Vita static main.dol bridge + dynamic .suprx REL module loader (LRU cache).
#include "runtime/modules.h"
#include "runtime/runtime.h"
#include "runtime/sched.h"
#include "runtime/vita_abi.h"
#include "vita/vita_controls.h"
#include "vita/vita_gx.h"

#undef kDolFuncs
#undef kDolFuncCount
#undef kDolNames
#undef kDolNameCount
#undef kHookTable
#undef kHookCount
#undef g_hooks
#undef kRelHookTable
#undef kRelHookCount
#undef g_relHooks
#undef kRelModules
#undef kRelModuleCount
#undef kFnSlotCount
#undef g_fnOverride
#undef g_patchPoints
#undef kPatchPointAddrs
#undef kPatchPointCount
#undef g_irqPending
#undef g_traceOn
#undef g_relBase
#undef g_profCurFn

#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace rt {

// Statically linked from build/gen_vita/dol_table.cpp and rel_index.cpp
extern std::atomic<u64> g_relLinkFrame[256];  // src/runtime/dispatch.cpp
extern const FuncEntry kDolFuncs[];
extern const u32 kDolFuncCount;
extern const GuestFn kDolFnPtrs[];
extern const NameEntry kDolNames[];
extern const u32 kDolNameCount;
extern const HookEntry kHookTable[];
extern const u32 kHookCount;
extern HleFn g_hooks[];
extern const RelHookEntry kRelHookTable[];
extern const u32 kRelHookCount;
extern RelHookFn g_relHooks[];
extern const RelModuleCode kRelModules[];
extern const u32 kRelModuleCount;
extern const u32 kFnSlotCount;
extern u8 g_fnOverride[];
extern PatchFn g_patchPoints[];
extern const u32 kPatchPointAddrs[];
extern const u32 kPatchPointCount;

// Globals referenced directly by main.dol (compiled with -DSA2B_GAME_DLL)
volatile u32 g_irqPending = 0;
bool g_traceOn = false;
u32 g_relBase[256][32];
// Wave 61: own cache line. The AI handler on Core 0 writes it too (every translated function
// does); a neighbour Core 1 reads would then miss each time.
alignas(64) u32 g_profCurFn = 0;
alignas(64) u8 g_profCurFnPad[64] = {};

namespace {
GameModule s_staticGame{};
VitaHostApi s_hostApi{};
std::vector<GuestFn> s_dolFnPtrs;
GuestFn s_origOmochaoHintFn = nullptr;

// Intercept SA2B's Omochao stage-hint dispatcher (f_800E00E8, dolFuncs[2066]).
// Verified: 100% exclusively called by Omochao across stage & boss RELs (zero cutscenes,
// zero Sonic/Shadow/hero voices, zero menus, zero Chao World).
void vitaOmochaoHintHook(Ctx& c) {
    if (g_vitaControlsLive.muteOmochao.load(std::memory_order_relaxed)) {
        // Clear optional out-pointer ObjectMaster** (r7) so Omochao immediately sees
        // the hint as finished and returns cleanly to idle without getting stuck.
        const u32 outPtr = c.r[7];
        if ((outPtr & 3u) == 0u && outPtr >= 0x80000000u && outPtr <= 0x817FFFFCu && g_mem) {
            wr32(outPtr, 0u);
        }
        return;
    }
    if (s_origOmochaoHintFn) s_origOmochaoHintFn(c);
}

struct LoadedSuprx {
    u32 id = 0;
    SceUID uid = -1;
    const RelModuleCode* code = nullptr;
    bool linked = false;
    u64 lastUse = 0;
    std::string file;
};

constexpr size_t kMaxLoadedSuprx = 16;
std::mutex s_relMu;
std::vector<LoadedSuprx> s_loaded;
u64 s_useTick = 0;

void buildHostApi() {
    s_hostApi.abi = kVitaRelAbi;
    s_hostApi.mem = g_mem;
    s_hostApi.irqPending = &g_irqPending;
    s_hostApi.traceOn = &g_traceOn;
    s_hostApi.relBase = g_relBase;
    s_hostApi.profCurFn = &g_profCurFn;
    s_dolFnPtrs.assign(kDolFnPtrs, kDolFnPtrs + kDolFuncCount);
    for (u32 i = 0; i < kDolFuncCount; ++i) {
        if (kDolFuncs[i].addr == 0x800E00E8u) {
            s_origOmochaoHintFn = s_dolFnPtrs[i];
            s_dolFnPtrs[i] = &vitaOmochaoHintHook;
            break;
        }
    }
    s_hostApi.dolFuncs = s_dolFnPtrs.data();
    s_hostApi.dolFuncCount = kDolFuncCount;

    s_hostApi.mmio_rd = &mmio_rd;
    s_hostApi.mmio_wr = &mmio_wr;
    s_hostApi.service_irq = &service_irq;
    s_hostApi.trace_enter = &trace_enter;
    s_hostApi.hostFma = &hostFma;

    s_hostApi.psqLoad = [](Ctx& c, int d, u32 ea, bool w, int i) { c.psqLoad(d, ea, w, i); };
    s_hostApi.psqStore = [](Ctx& c, int s, u32 ea, bool w, int i) { c.psqStore(s, ea, w, i); };
    s_hostApi.call = [](Ctx& c, u32 addr) { c.call(addr); };
    s_hostApi.unimplemented = [](Ctx& c, u32 pc, u32 insn) { c.unimplemented(pc, insn); };
    s_hostApi.syscall = [](Ctx& c) { c.syscall(); };
    s_hostApi.trap = [](Ctx& c, u32 pc) { c.trap(pc); };
    s_hostApi.timebaseLo = [](Ctx& c) { return c.timebaseLo(); };
    s_hostApi.timebaseHi = [](Ctx& c) { return c.timebaseHi(); };
    s_hostApi.mtspr = [](Ctx& c, u32 n, u32 v) { c.mtspr(n, v); };
    s_hostApi.mfspr = [](Ctx& c, u32 n) { return c.mfspr(n); };
    s_hostApi.mtmsr = [](Ctx& c, u32 v) { c.mtmsr(v); };
    s_hostApi.lswi = [](Ctx& c, int d, u32 ea, u32 n) { c.lswi(d, ea, n); };
    s_hostApi.stswi = [](Ctx& c, int s, u32 ea, u32 n) { c.stswi(s, ea, n); };
    s_hostApi.relHooks = g_relHooks;
    s_hostApi.relHookCount = kRelHookCount;
}

std::string suprxPathFor(const char* relFile) {
    std::string name(relFile);
    const size_t dot = name.find('.');
    if (dot != std::string::npos) name.resize(dot);
#if defined(SA2B_PLAY_BUILD)
    return "ux0:data/sa2b/modules_play/rel_" + name + ".suprx";  // Wave 64: play build modules
#else
    return "ux0:data/sa2b/modules/rel_" + name + ".suprx";
#endif
}

void evictIfNeeded() {
    while (s_loaded.size() >= kMaxLoadedSuprx) {
        size_t victim = s_loaded.size();
        for (size_t i = 0; i < s_loaded.size(); i++) {
            if (s_loaded[i].linked) continue;
            if (victim == s_loaded.size() || s_loaded[i].lastUse < s_loaded[victim].lastUse) victim = i;
        }
        if (victim == s_loaded.size()) break;  // all currently linked
        auto& v = s_loaded[victim];
        if (v.code) {
            for (u32 i = 0; i < v.code->count; i++) {
                const u32 a = v.code->funcs[i].addr;
                const u32 base = g_relBase[v.id][a >> 24];
                const u32 ea = base + (a & 0xFFFFFF);
                if (base && dispatchLookup(ea) == v.code->funcs[i].fn) dispatchUnregister(ea);
            }
        }
        if (v.uid >= 0) {
            int res = 0;
            sceKernelStopUnloadModule(v.uid, 0, nullptr, 0, nullptr, &res);
        }
        log("[vita-rel] unloaded module %u (%s)\n", v.id, v.file.c_str());
        s_loaded.erase(s_loaded.begin() + victim);
    }
}
}  // namespace

// Wave 95: how many of the game's code modules are not on the memory card, checked once in main()
// before the game starts, so a missing copy step shows a clear screen instead of a stop later.
int vitaMissingModules(int* total) {
    int missing = 0;
    for (u32 i = 0; i < kRelModuleCount; i++) {
        SceIoStat st{};
        const std::string path = suprxPathFor(kRelModules[i].file);
        if (sceIoGetstat(path.c_str(), &st) < 0) {
            if (missing < 3) log("[vita-rel] missing %s\n", path.c_str());
            missing++;
        }
    }
    if (total) *total = int(kRelModuleCount);
    return missing;
}

const GameModule* g_game = nullptr;
volatile u32* g_irqPendingPtr = &g_irqPending;
bool* g_traceOnPtr = &g_traceOn;
u32 (*g_relBasePtr)[32] = g_relBase;
u32* g_profCurFnPtr = &g_profCurFn;
volatile u32 g_profInIrq = 0;

namespace {
struct ProfBucket {
    u32 tag = 0;
    u32 hits = 0;
    u32 irqHits = 0;
};
constexpr size_t kProfTableSize = 1024;
ProfBucket s_profTable[kProfTableSize]{};
std::atomic_flag s_profLock = ATOMIC_FLAG_INIT;
u64 s_profSamples = 0;
std::mutex s_irqTopMu;
std::string s_lastIrqTop = "(no samples)";

// Wave 47: inclusive profile. The translated code keeps the PowerPC stack frames in guest memory
// (back chain at 0(r1), the caller's return address at 4(back chain)), so the sampler walks the
// running thread's guest stack and charges each sample once to every DOL function on it. HLEs make
// no frame: their callees show up under the HLE's caller. Zero cost on Core 1.
struct InclBucket {
    u32 fn = 0;
    u32 hits = 0;
};
constexpr size_t kInclTableSize = 2048;
InclBucket s_inclTable[kInclTableSize]{};
u64 s_inclSamples = 0;

// Start of the DOL function whose code holds `addr` (0 if none).
u32 inclDolFuncOf(u32 addr) {
    u32 lo = 0, hi = kDolFuncCount;
    while (lo < hi) {  // first entry with entry.addr > addr
        const u32 mid = (lo + hi) >> 1;
        if (kDolFuncs[mid].addr <= addr) lo = mid + 1;
        else hi = mid;
    }
    for (u32 k = 0; k < 4u && lo > 0u; k++, lo--) {
        const FuncEntry& e = kDolFuncs[lo - 1u];
        if (addr >= e.body && addr < e.end) return e.body;
    }
    return 0u;
}

inline u32 inclRd32(u32 a) {
    u32 v;
    std::memcpy(&v, g_mem + (a & 0x01FFFFFFu), 4);
    return __builtin_bswap32(v);
}

void inclAdd(u32 fn) {
    u32 idx = (fn * 0x9E3779B1u) & u32(kInclTableSize - 1);
    for (u32 probe = 0; probe < 32; probe++) {
        InclBucket& b = s_inclTable[(idx + probe) & u32(kInclTableSize - 1)];
        if (b.fn == fn || b.fn == 0) {
            b.fn = fn;
            b.hits++;
            return;
        }
    }
}

// Called with s_profLock held.
void inclSample(u32 tag) {
    u32 seen[48];
    u32 n = 0;
    auto addUnique = [&](u32 fn) {
        if (fn == 0u) return;
        for (u32 i = 0; i < n; i++)
            if (seen[i] == fn) return;
        if (n < 48u) seen[n++] = fn;
    };
    if (tag & 0x80000000u) addUnique(inclDolFuncOf(tag));
    const Ctx* const ctx = rt::sched::runningCtxRacy();
    if (ctx != nullptr && g_mem != nullptr) {
        // Wave 48: the owner of the top frame is only known from the last return address: a
        // frameless leaf or HLE stores none (Wave 47 missed 8011CCF8 under the strip emitters).
        const u32 lr0 = ctx->lr;
        if (lr0 >= 0x80003000u && lr0 < 0x80400000u) addUnique(inclDolFuncOf(lr0));
        u32 sp = ctx->r[1];
        for (u32 depth = 0; depth < 48u; depth++) {
            if (sp < 0x80000000u || sp > 0x817FFFF0u || (sp & 3u) != 0u) break;
            const u32 back = inclRd32(sp);
            if (back <= sp || back - sp > 0x8000u || back > 0x817FFFF0u) break;
            const u32 lr = inclRd32(back + 4u);
            if (lr >= 0x80003000u && lr < 0x80400000u) addUnique(inclDolFuncOf(lr));
            sp = back;
        }
    }
    for (u32 i = 0; i < n; i++) inclAdd(seen[i]);
    s_inclSamples++;
}
}  // namespace

// Wave 48: native phase tags (not guest addresses) set inside some HLEs.
const char* profPhaseName(u32 tag) {
    switch (tag) {
    case 0x80000101u: return "chunkState";
    case 0x80000102u: return "chunkMeta";
    case 0x80000103u: return "chunkObjHash";
    case 0x80000104u: return "chunkObjEmit";
    case 0x80000105u: return "chunkView";
    case 0x80000106u: return "chunkRaw";
    case 0x80000107u: return "skinLazyRun";
    default: return nullptr;
    }
}

namespace {
// Wave 61 safety probe: Core 1 samples taken while the AI lock is free (Core 1 drawing, no handler
// in flight) that land in the audio SDK or the game's sound driver. Nonzero = the display pass
// calls sound code, which then races with the handler on Core 0 (set ai_core0 = 0).
// Wave 62: the range starts at AIRegisterDMACallback (800F56E4; below it is the PAD library), the
// lock is read before and after the tag, and the offending tags are kept for the log line.
std::atomic<u64> s_aiWinSamples{0}, s_aiWinAudio{0};
constexpr u32 kAiHitTags = 6;
u32 s_aiHitTag[kAiHitTags] = {};
u32 s_aiHitCnt[kAiHitTags] = {};
inline bool isAudioCode(u32 tag) {
    return (tag >= 0x800F56E4u && tag < 0x800FE800u) || (tag >= 0x8013B000u && tag < 0x80142000u);
}
void noteAiHit(u32 tag) {
    for (u32 i = 0; i < kAiHitTags; i++) {
        if (s_aiHitTag[i] == tag || s_aiHitTag[i] == 0u) {
            s_aiHitTag[i] = tag;
            s_aiHitCnt[i]++;
            return;
        }
    }
}
}  // namespace
void vitaProfTakeAiWindow(u64& samples, u64& audio, std::string& tags) {
    samples = s_aiWinSamples.exchange(0, std::memory_order_relaxed);
    audio = s_aiWinAudio.exchange(0, std::memory_order_relaxed);
    tags.clear();
    for (u32 i = 0; i < kAiHitTags && s_aiHitTag[i]; i++) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%s%08X x%u", tags.empty() ? " (" : ", ", s_aiHitTag[i], s_aiHitCnt[i]);
        tags += buf;
        s_aiHitTag[i] = 0;
        s_aiHitCnt[i] = 0;
    }
    if (!tags.empty()) tags += ")";
}

void vitaProfSample() {
    // Wave 62: while the AI handler runs on Core 0 (lock 2) the shared g_profCurFn holds its tags
    // as well as Core 1's: drop those samples instead of charging AX functions to Core 1.
    const u32 aiLock = rt::sched::g_aiConcOn ? rt::sched::aiConcLockState() : 1u;
    if (aiLock == 2u) return;
    // Wave 14: while every guest thread is blocked the last tag stayed put (the main loop showed
    // 10-29 % "self" time that was really waiting). Count that as guest idle (tag 1).
    const u32 tag = rt::sched::guestCpuIdle() ? 1u : g_profCurFn;
    if (!tag) return;
    if (aiLock == 0u && rt::sched::aiConcLockState() == 0u) {
        s_aiWinSamples.fetch_add(1, std::memory_order_relaxed);
        if (isAudioCode(tag)) {
            s_aiWinAudio.fetch_add(1, std::memory_order_relaxed);
            noteAiHit(tag);
        }
    }
    const u32 inIrq = g_profInIrq;
    if (s_profLock.test_and_set(std::memory_order_acquire)) return;
    u32 idx = (tag * 0x9E3779B1u) & u32(kProfTableSize - 1);
    for (u32 probe = 0; probe < 16; probe++) {
        ProfBucket& b = s_profTable[(idx + probe) & u32(kProfTableSize - 1)];
        if (b.tag == tag || b.tag == 0) {
            b.tag = tag;
            b.hits++;
            b.irqHits += (inIrq != 0);
            break;
        }
    }
    s_profSamples++;
#if !defined(SA2B_PLAY_BUILD)  // Wave 64: no saved LR words to walk in the play build
    if (!inIrq && tag != 1u) inclSample(tag);
#endif
    s_profLock.clear(std::memory_order_release);
}

std::string vitaProfTakeTop10() {
    std::vector<ProfBucket> copy;
    u64 total = 0;
    while (s_profLock.test_and_set(std::memory_order_acquire)) {}
    total = s_profSamples;
    copy.reserve(128);
    for (ProfBucket& b : s_profTable) {
        if (b.tag && b.hits) {
            copy.push_back(b);
            b = {};
        }
    }
    s_profSamples = 0;
    s_profLock.clear(std::memory_order_release);

    if (copy.empty() || total == 0) return "(no samples)";
    std::sort(copy.begin(), copy.end(), [](const ProfBucket& a, const ProfBucket& b) {
        return a.hits > b.hits;
    });
    const size_t lim = std::min<size_t>(32, copy.size());  // Wave 49: 20 -> 32 (flat profiles)
    std::string out;
    char buf[96];
    for (size_t i = 0; i < lim; i++) {
        const ProfBucket& b = copy[i];
        const double pct = 100.0 * double(b.hits) / double(total);
        const double irqPct = 100.0 * double(b.irqHits) / double(total);
        if (i) out += " | ";
        if (b.tag == 1u) {
            std::snprintf(buf, sizeof(buf), "guest-idle:%.1f%%", pct);
        } else if (b.tag & 0x80000000u) {
            const char* nm = profPhaseName(b.tag);
            if (!nm) nm = guestName(b.tag);
            if (nm) std::snprintf(buf, sizeof(buf), "%08X(%s):%.1f%%", b.tag, nm, pct);
            else std::snprintf(buf, sizeof(buf), "%08X:%.1f%%", b.tag, pct);
        } else {
            const u32 id = b.tag >> 24;
            const u32 off = b.tag & 0x00FFFFFFu;
            const char* mod = nullptr;
            for (u32 m = 0; m < kRelModuleCount; m++) {
                if (kRelModules[m].id == id) { mod = kRelModules[m].file; break; }
            }
            char shortMod[24] = "rel";
            if (mod) {
                std::strncpy(shortMod, mod, sizeof(shortMod) - 1);
                if (char* dot = std::strchr(shortMod, '.')) *dot = '\0';
            }
            std::snprintf(buf, sizeof(buf), "%s:%06X:%.1f%%", shortMod, off, pct);
        }
        out += buf;
        if (b.irqHits) {
            char ibuf[24];
            std::snprintf(ibuf, sizeof(ibuf), "(irq%.1f%%)", irqPct);
            out += ibuf;
        }
    }

    // Interrupt-handler view of the same window: which guest functions the samples taken while an
    // interrupt handler ran were in (Wave 8: find what the 200/s AI DMA handler spends its time on).
    u64 irqTotal = 0;
    for (const ProfBucket& b : copy) irqTotal += b.irqHits;
    std::sort(copy.begin(), copy.end(), [](const ProfBucket& a, const ProfBucket& b) {
        return a.irqHits > b.irqHits;
    });
    char hdr[64];
    std::snprintf(hdr, sizeof(hdr), "in-irq=%.1f%% of %llu samples:", 100.0 * double(irqTotal) / double(total),
                  (unsigned long long)total);
    std::string irqOut = hdr;
    for (size_t i = 0; i < copy.size() && i < 10 && copy[i].irqHits; i++) {
        const ProfBucket& b = copy[i];
        const char* nm = (b.tag & 0x80000000u) ? guestName(b.tag) : nullptr;
        if (nm) std::snprintf(buf, sizeof(buf), " %08X(%s):%.1f%%", b.tag, nm, 100.0 * double(b.irqHits) / double(total));
        else std::snprintf(buf, sizeof(buf), " %08X:%.1f%%", b.tag, 100.0 * double(b.irqHits) / double(total));
        irqOut += buf;
    }
    {
        std::lock_guard<std::mutex> lk(s_irqTopMu);
        s_lastIrqTop = std::move(irqOut);
    }
    return out;
}

// Wave 47: "[incl]" line: the 40 DOL functions with the most samples on the stack, in % of the
// guest-busy samples outside interrupts. Resets the table.
std::string vitaProfTakeIncl() {
    std::vector<InclBucket> copy;
    u64 total = 0;
    while (s_profLock.test_and_set(std::memory_order_acquire)) {}
    total = s_inclSamples;
    for (InclBucket& b : s_inclTable) {
        if (b.fn && b.hits) {
            copy.push_back(b);
            b = {};
        }
    }
    s_inclSamples = 0;
    s_profLock.clear(std::memory_order_release);
    if (copy.empty() || total == 0) return "(no samples)";
    std::sort(copy.begin(), copy.end(), [](const InclBucket& a, const InclBucket& b) { return a.hits > b.hits; });
    std::string out;
    char buf[96];
    std::snprintf(buf, sizeof(buf), "%llu samples:", (unsigned long long)total);
    out = buf;
    for (size_t i = 0; i < copy.size() && i < 40; i++) {
        const InclBucket& b = copy[i];
        const char* nm = guestName(b.fn);
        const double pct = 100.0 * double(b.hits) / double(total);
        if (nm) std::snprintf(buf, sizeof(buf), " %08X(%s):%.1f%%", b.fn, nm, pct);
        else std::snprintf(buf, sizeof(buf), " %08X:%.1f%%", b.fn, pct);
        out += buf;
    }
    return out;
}

std::string vitaProfLastIrqTop() {
    std::lock_guard<std::mutex> lk(s_irqTopMu);
    return s_lastIrqTop;
}

// Dedicated Core 1 sampler. The only sampler used to run in the AI DMA thread right before it
// raised the AI interrupt, so it was phase-locked to that interrupt and never saw its handler.
// ~1 kHz on a prime period, Core 0, so it drifts against every periodic event.
void vitaProfStartSampler() {
    static std::atomic<bool> s_started{false};
    bool expected = false;
    if (!s_started.compare_exchange_strong(expected, true)) return;
    const SceUID th = sceKernelCreateThread("sa2b_prof", [](SceSize, void*) -> int {
        for (;;) {
            sceKernelDelayThread(997);
            vitaProfSample();
            vitaGxSampleCore2();
        }
        return 0;
    }, 64, 0x4000, 0, 0x10000 /* Core 0 */, nullptr);
    if (th >= 0) sceKernelStartThread(th, 0, nullptr);
}

bool loadGameModule(bool) {
    s_staticGame.abi = kGameAbi;
    s_staticGame.dolFuncs = kDolFuncs;
    s_staticGame.dolFuncCount = kDolFuncCount;
    s_staticGame.dolNames = kDolNames;
    s_staticGame.dolNameCount = kDolNameCount;
    s_staticGame.hookTable = kHookTable;
    s_staticGame.hookCount = kHookCount;
    s_staticGame.hooks = g_hooks;
    s_staticGame.relHookTable = kRelHookTable;
    s_staticGame.relHookCount = kRelHookCount;
    s_staticGame.relHooks = g_relHooks;
    s_staticGame.relModules = kRelModules;
    s_staticGame.relModuleCount = kRelModuleCount;
    s_staticGame.fnSlotCount = kFnSlotCount;
    s_staticGame.fnOverride = g_fnOverride;
    s_staticGame.patchPoints = g_patchPoints;
    s_staticGame.patchPointAddrs = kPatchPointAddrs;
    s_staticGame.patchPointCount = kPatchPointCount;
    s_staticGame.mem = &g_mem;
    s_staticGame.irqPending = &g_irqPending;
    s_staticGame.traceOn = &g_traceOn;
    s_staticGame.relBase = g_relBase;
    g_game = &s_staticGame;
    return true;
}

void gameModuleMemory() {
    buildHostApi();
}

const RelModuleCode* vitaLoadRelModule(u32 id) {
    std::lock_guard<std::mutex> lk(s_relMu);
    for (auto& e : s_loaded) {
        if (e.id == id) {
            e.linked = true;
            e.lastUse = ++s_useTick;
            return e.code;
        }
    }
    const char* relFile = nullptr;
    for (u32 i = 0; i < kRelModuleCount; i++) {
        if (kRelModules[i].id == id) {
            relFile = kRelModules[i].file;
            break;
        }
    }
    if (!relFile) {
        log("[vita-rel] unknown REL module id %u\n", id);
        return nullptr;
    }
    evictIfNeeded();
    const std::string path = suprxPathFor(relFile);
    const RelModuleCode* modCode = nullptr;
    VitaRelBootArgs boot{&s_hostApi, &modCode};
    int status = 0;
    SceUID uid = -1;
    constexpr int kMaxLoadAttempts = 60;
    for (int attempt = 0; attempt < kMaxLoadAttempts; ++attempt) {
        modCode = nullptr;
        status = 0;
        uid = sceKernelLoadStartModule(path.c_str(), sizeof(boot), &boot, 0, nullptr, &status);
        if (uid >= 0 && modCode) {
            if (attempt > 0) {
                log("[vita-rel] loaded %s after %d retry attempt(s)\n", path.c_str(), attempt);
            }
            break;
        }
        if (uid >= 0) {
            int stopRes = 0;
            sceKernelStopUnloadModule(uid, 0, nullptr, 0, nullptr, &stopRes);
            uid = -1;
        }
        if (attempt + 1 < kMaxLoadAttempts) sceKernelDelayThread(50 * 1000);
    }
    if (uid < 0 || !modCode) {
        log("[vita-rel] FAILED to load %s (uid=0x%08X status=%d)\n", path.c_str(), u32(uid), status);
        return nullptr;
    }
    log("[vita-rel] loaded %s (uid=0x%08X, %u funcs)\n", path.c_str(), u32(uid), modCode->count);
    s_loaded.push_back(LoadedSuprx{id, uid, modCode, true, ++s_useTick, relFile});
    return modCode;
}

void vitaMarkRelUnlinked(u32 id) {
    std::lock_guard<std::mutex> lk(s_relMu);
    for (auto& e : s_loaded) {
        if (e.id == id) {
            e.linked = false;
            e.lastUse = ++s_useTick;
            break;
        }
    }
}

std::string vitaLoadedModulesSummary() {
    std::lock_guard<std::mutex> lk(s_relMu);
    if (s_loaded.empty()) return "(none)";
    std::string out;
    for (size_t i = 0; i < s_loaded.size(); i++) {
        if (i) out += ", ";
        out += s_loaded[i].file;
        if (!s_loaded[i].linked) out += "*";
    }
    return out;
}

// Wave 50: names a guest code address for logs: main.dol name, "module:offset" for REL text
// (offset from the module's section-1 base, as the profiler prints it), else the raw address.
void vitaFormatGuestFn(u32 addr, char* buf, size_t n) {
    if (const char* nm = guestName(addr)) {
        std::snprintf(buf, n, "%08X(%s)", addr, nm);
        return;
    }
    // Modules reuse the same arena (advertiseD and stg18D both sit at 811FFF48), so on equal or
    // overlapping candidates the most recently linked module wins.
    u32 bestId = 0xFFFFFFFFu, bestBase = 0u;
    u64 bestFrame = 0u;
    for (u32 m = 0; m < kRelModuleCount; m++) {
        const u32 id = kRelModules[m].id;
        if (id >= 256u) continue;
        const u32 base = g_relBase[id][1];
        const u32 next = g_relBase[id][2];
        const u32 textLen = (next > base && next - base < 0x400000u) ? next - base : 0x400000u;
        const u64 frame = g_relLinkFrame[id].load(std::memory_order_relaxed);
        if (base && base <= addr && addr - base < textLen &&
            (frame > bestFrame || (frame == bestFrame && base > bestBase))) {
            bestBase = base;
            bestFrame = frame;
            bestId = m;
        }
    }
    if (bestId != 0xFFFFFFFFu) {
        char shortMod[24] = "rel";
        std::strncpy(shortMod, kRelModules[bestId].file, sizeof(shortMod) - 1);
        shortMod[sizeof(shortMod) - 1] = '\0';
        if (char* dot = std::strchr(shortMod, '.')) *dot = '\0';
        std::snprintf(buf, n, "%s:%06X", shortMod, addr - bestBase);
        return;
    }
    std::snprintf(buf, n, "%08X", addr);
}

}  // namespace rt
