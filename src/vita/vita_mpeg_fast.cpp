// Waves 89-90: native decoding of the game's videos. Slices: vita_mpeg_slice.h, shared with Core 2 by
// vita_mpeg_jobs.h; vita_mpeg_mb.h is the Wave 89 path, kept for anything the slice decoder refuses.
#include "vita/vita_mpeg_fast.h"

#include "runtime/interp.h"
#include "runtime/modules.h"
#include "runtime/runtime.h"
#include "vita/vita_mpeg_jobs.h"

#include <atomic>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>

namespace rt {
namespace {

std::atomic<u32> s_pictures[4], s_decodeUs[4], s_shown, s_convertUs, s_lateGaps;
void add(std::atomic<u32>& a, u32 v) { a.store(a.load(std::memory_order_relaxed) + v, std::memory_order_relaxed); }

// The decoder sets GQR3-5 itself before each picture; anything else goes through the game's code.
template <u32 Addr>
struct Hook {
    static inline GuestFn s_orig = nullptr;
    static void run(Ctx& c) {
        if (!mpegmb::quantizersOk(c.gqr)) [[unlikely]] {
            s_orig(c);
            return;
        }
        const u32 caller = g_profCurFn;
        g_profCurFn = Addr;
        u8* const m = g_mem;
        const u32 ctx = c.r[3];
        if constexpr (Addr == 0x80150298u) mpegmb::both(m, ctx);
        if constexpr (Addr == 0x80150424u) mpegmb::one(m, ctx, ctx + mpegmb::kRefA, ctx + mpegmb::kMvFwd);
        if constexpr (Addr == 0x80150370u) mpegmb::one(m, ctx, ctx + mpegmb::kRefB, ctx + mpegmb::kMvBwd);
        if constexpr (Addr == 0x801509E4u) mpegmb::intra(m, ctx);
        g_profCurFn = caller;
        c.poll();
    }
};

// Wave 90. Core 2 is idle in a full-screen video; in a small one (boot intro) it draws a 3D scene too,
// so those stay on Core 1.
int s_cores = 0;
SceUID s_sema = -1;
mpegslice::Queue s_queue;
std::atomic<u32> s_jobs;
u64 s_inUseSince = 0;  // Core 1 only: start of the slice being decoded, 0 = none

int helperThread(SceSize, void*) {
    while (sceKernelWaitSema(s_sema, 1, nullptr) >= 0) s_queue.help();
    return 0;
}
bool startHelper() {
    s_queue.wake = [] { sceKernelSignalSema(s_sema, 1); };
    s_queue.relax = [](u32 turn) {  // a job is well under 1 ms; sleep only if Core 2 is held by something else
        if (turn < 20000u) __asm__ volatile("yield");
        else sceKernelDelayThread(50);
    };
    s_sema = sceKernelCreateSema("sa2b_video", 0, 0, 1024, nullptr);
    if (s_sema < 0) return false;
    // Core 2, before the draw thread (72): a started job must end quickly, Core 1 may be waiting for it.
    const SceUID th = sceKernelCreateThread("sa2b_video", helperThread, 70, 0x4000, 0, 0x40000, nullptr);
    return th >= 0 && sceKernelStartThread(th, 0, nullptr) >= 0;
}

// Slice decoders, one function per picture type: the time of the whole decoding is spent under them.
template <u32 Addr, u32 Type>
struct Slice {
    static inline GuestFn s_orig = nullptr;
    static bool native(Ctx& c, u64 now) {
        if (!s_cores) return false;
        // poll() can switch to another game thread: a second decoder meanwhile takes the old path.
        // After a second, the first one is gone for good (its thread was ended).
        if (s_inUseSince && now - s_inUseSince < 1000000u) return false;
        const u32 ctx = c.r[3];
        const bool ok = mpegslice::supported(g_mem, ctx, c.gqr, c.r[2], Type);
        static bool s_told = false;
        if (!s_told) {
            s_told = true;
            log("[mpeg] picture type %u: %s, %u macroblocks, cores %d\n", Type, ok ? "native slices" : "NOT native",
                rd32(ctx + 0x2A0u) + 1u, s_cores);
        }
        if (!ok) return false;
        struct InUse { ~InUse() { s_inUseSince = 0; } } inUse;
        s_inUseSince = now;
        auto poll = [&c] { c.poll(); };
        mpegslice::QueueSink<decltype(poll)> sink{s_queue, s_cores > 1 && rd32(ctx + 0x2A0u) >= 999u, poll};
        mpegslice::parse<Type>(g_mem, ctx, c.r[13], c.r[4], c.r[5], c.r[6], sink);
        add(s_jobs, sink.jobs);
        return true;
    }
    static void run(Ctx& c) {
        const bool first = rd32(c.r[3] + mpegmb::kMbAddr) == 0xFFFFFFFFu;  // slice of the first macroblock row
        const u64 t0 = sceKernelGetProcessTimeWide();
        const u32 caller = g_profCurFn;
        g_profCurFn = Addr;
        if (!native(c, t0)) s_orig(c);
        g_profCurFn = caller;
        add(s_decodeUs[Type], u32(sceKernelGetProcessTimeWide() - t0));
        if (first) add(s_pictures[Type], 1u);
    }
};

template <class H>
int install(u32 addr) {
    H::s_orig = dispatchLookup(addr);
    if (!H::s_orig) return 0;
    dispatchRegister(addr, &H::run);
    return 1;
}
}  // namespace

void vitaMpegInstall(int cores) {
    s_cores = cores;
    if (cores > 1 && !startHelper()) s_cores = 1;
    const int n = install<Hook<0x80150298u>>(0x80150298u) + install<Hook<0x80150424u>>(0x80150424u) +
                  install<Hook<0x80150370u>>(0x80150370u) + install<Hook<0x801509E4u>>(0x801509E4u) +
                  install<Slice<0x80149054u, 1>>(0x80149054u) + install<Slice<0x80148C58u, 2>>(0x80148C58u) +
                  install<Slice<0x80148638u, 3>>(0x80148638u);
    log("[mpeg] native decoding: %d/7 functions in place, %d core(s)\n", n, s_cores);
}

bool vitaMpegSplit(void (*fn)(void*), void* first, void* second) {
    if (s_cores < 2 || s_queue.extra.load(std::memory_order_acquire)) return false;
    s_queue.split(fn, second);
    fn(first);
    s_queue.joinSplit();
    return true;
}

void vitaMpegConverted(uint64_t startUs, uint64_t endUs) {
    static u64 s_last = 0;
    const u64 gap = startUs - s_last;
    s_last = startUs;
    if (gap > 50000u && gap < 2000000u) add(s_lateGaps, 1u);  // longer: another video
    add(s_convertUs, u32(endUs - startUs));
    add(s_shown, 1u);
}

MpegTotals vitaMpegTotals() {
    MpegTotals t;
    for (int i = 0; i < 4; i++) {
        t.pictures[i] = s_pictures[i].load(std::memory_order_relaxed);
        t.decodeUs[i] = s_decodeUs[i].load(std::memory_order_relaxed);
    }
    t.jobs = s_jobs.load(std::memory_order_relaxed);
    t.helped = s_queue.helped.load(std::memory_order_relaxed);
    t.shown = s_shown.load(std::memory_order_relaxed);
    t.convertUs = s_convertUs.load(std::memory_order_relaxed);
    t.lateGaps = s_lateGaps.load(std::memory_order_relaxed);
    return t;
}

}  // namespace rt
