#include "runtime/sched.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <string>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <unordered_map>
#include <vector>
#if defined(__vita__)
#include <atomic>
#include <csetjmp>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#endif

namespace rt {
#if defined(__vita__)
extern std::atomic<u64> g_profIrqUs;
extern volatile u32 g_profInIrq;
extern std::atomic<u64> g_profIrqSrcUs[8];
extern std::atomic<u64> g_profIrqSrcN[8];
void vitaPerfGuestThreadStart();  // Wave 72 (src/vita/vita_perf.cpp)
#endif
}  // namespace rt

namespace rt::sched {

struct Thread {
    u32 guest = 0;
    Ctx* ctx = nullptr;
    std::unique_ptr<Ctx> own;
    std::condition_variable cv;
    bool started = false;  // has a host thread (kept, with cv, for the next guest thread: park())
    bool cancelled = false;
    u32 entry = 0;
    u64 seq = 0;  // FIFO order among equal priorities
#if defined(__vita__)
    bool hasExitJmp = false;
    std::jmp_buf exitJmp{};
#endif
};

namespace {
std::mutex g_m;
Thread* g_running = nullptr;                // owner of the guest CPU; nullptr = idle
#if defined(__vita__)
u64 s_idleUs = 0;          // Wave 17: guest CPU idle time (no thread, no interrupt), guarded by g_m
SceUInt64 s_idleT0 = 0;
#endif
std::unordered_map<u32, Thread*> g_threads;  // by guest OSThread address
// Wave 76: finished Threads, waiting to be used again by create(). The game's blocking file read
// (801234CC) makes a guest thread per file. Each used to get a new Thread that was never freed, and on
// the Vita its cv holds 5 kernel semaphores once waited on. Two sessions froze in a load after
// ~390 files, most likely because the kernel had no semaphore left (see waitCv).
std::vector<Thread*> g_parked;
u32 g_created = 0, g_hosts = 0;  // guest threads made so far; host threads behind them
int g_schedDisable = 0;
u64 g_seq = 0;
Thread g_irq;  // pseudo thread that owns the CPU while interrupts run on an idle CPU
Ctx g_irqCtx;
u32 g_irqStackTop = 0;
std::deque<std::pair<std::function<void(Ctx&)>, u8>> g_irqq;  // handler, profiler source tag
thread_local Thread* t_self = nullptr;
thread_local bool t_inIrq = false;

// ---- Wave 61: AI interrupt on Core 0 during the display pass (see sched.h) ----
// s_aiLock: 0 free (Core 1 is in the display pass with EE set: the AI thread may run the handler),
// 1 held by the Core 1 side (everything else), 2 held by the AI thread running the handler.
// Only the Core 1 side moves 1 -> 0 and 0 -> 1; only the AI thread moves 0 -> 2 and 2 -> 0.
std::atomic<u32> s_aiLock{1};
int s_aiMode = 0;
std::atomic<bool> s_aiInDisp{false};  // written by Core 1, read by the AI thread
Thread* s_aiDispThread = nullptr;     // Core 1 side only (guest threads run one at a time)
bool s_aiReleased = false;            // Core 1 side only: it set s_aiLock to 0
std::atomic<u64> s_aiC0Us{0}, s_aiC0N{0}, s_aiFbBusy{0}, s_aiFbQueue{0}, s_aiFbOut{0};
std::atomic<u64> s_aiC1WaitUs{0}, s_aiC1WaitN{0}, s_aiC1Acq{0}, s_aiC0SpinUs{0}, s_aiPreempt{0};
// Wave 65 (ai_defer_ms): deferral of the handlers raised between two display passes.
int s_aiDeferMs = 0;
std::atomic<u64> s_aiPassUs{0};  // last begin or end of a stage display pass (Core 1)
std::atomic<u64> s_aiDeferN{0}, s_aiDeferUs{0}, s_aiDeferMaxUs{0};
std::atomic<u64> s_aiNoDeferIdle{0}, s_aiNoDeferPass{0}, s_aiNoDeferLate{0};

#if defined(__vita__)
inline u64 aiNowUs() { return sceKernelGetProcessTimeWide(); }
#else
inline u64 aiNowUs() {
    return u64(std::chrono::duration_cast<std::chrono::microseconds>(
                   std::chrono::steady_clock::now().time_since_epoch()).count());
}
#endif

// Core 1 side takes the lock back; waits while the AI thread finishes a handler.
void aiC1Acquire() {
    s_aiReleased = false;
    s_aiC1Acq.fetch_add(1, std::memory_order_relaxed);
    u32 exp = 0;
    if (s_aiLock.compare_exchange_strong(exp, 1u, std::memory_order_acquire)) return;
    const u64 t0 = aiNowUs();
    for (;;) {
        while (s_aiLock.load(std::memory_order_relaxed) != 0u) {
        }
        exp = 0;
        if (s_aiLock.compare_exchange_weak(exp, 1u, std::memory_order_acquire)) break;
    }
    s_aiC1WaitUs.fetch_add(aiNowUs() - t0, std::memory_order_relaxed);
    s_aiC1WaitN.fetch_add(1, std::memory_order_relaxed);
}
void aiC1Release() {
    s_aiReleased = true;
    s_aiLock.store(0u, std::memory_order_release);
}
// Core 1 may let the handler run now: the display thread is running its stage display pass with
// external interrupts enabled, and is not itself inside an interrupt handler.
bool aiC1Safe() {
    Thread* const self = t_self;
    return s_aiMode != 0 && s_aiInDisp.load(std::memory_order_relaxed) && self != nullptr && self == s_aiDispThread &&
           !t_inIrq && g_running == self && self->ctx != nullptr && (self->ctx->msr & 0x8000u) != 0u;
}
void aiC1Update() {
    if (s_aiMode == 0 || t_inIrq || t_self == nullptr || t_self != s_aiDispThread) return;
    const bool safe = aiC1Safe();
    if (safe && !s_aiReleased) aiC1Release();
    else if (!safe && s_aiReleased) aiC1Acquire();
}
// Every scheduler entry point: the display thread takes the lock back before the scheduler can
// switch threads or run interrupts, and gives it up again on the way out if still safe. Declared
// before the scheduler mutex so that it is never waited for with g_m held (the handler takes g_m).
struct AiGuard {
    bool re = false;
    AiGuard() {
        if (s_aiReleased && !t_inIrq && t_self != nullptr && t_self == s_aiDispThread) {
            aiC1Acquire();
            re = true;
        }
    }
    ~AiGuard() {
        if (re) aiC1Update();
    }
    AiGuard(const AiGuard&) = delete;
    AiGuard& operator=(const AiGuard&) = delete;
};

u16 stateOf(u32 g) { return u16(rd16(g + T_STATE)); }
void setState(u32 g, u16 s) { wr16(g + T_STATE, s); }
s32 suspendOf(u32 g) { return s32(rd32(g + T_SUSPEND)); }
s32 prioOf(const Thread* t) { return s32(rd32(t->guest + T_PRIORITY)); }
bool runnable(const Thread* t) {
    if (t->cancelled) return false;
    const u16 s = stateOf(t->guest);
    return (s == S_READY || s == S_RUNNING) && suspendOf(t->guest) <= 0;
}

// Highest-priority runnable thread (FIFO among equals). With `yielding`, the current thread only
// keeps the CPU when nothing of equal or higher priority is ready.
Thread* best(Thread* cur, bool yielding) {
    Thread* b = nullptr;
    for (auto& [g, t] : g_threads) {
        if (!runnable(t) || (yielding && t == cur)) continue;
        if (!b || prioOf(t) < prioOf(b) || (prioOf(t) == prioOf(b) && t->seq < b->seq)) b = t;
    }
    if (yielding && cur && runnable(cur) && (!b || prioOf(cur) < prioOf(b))) b = cur;
    return b;
}

void threadMain(Thread* t);

// Under g_m: `t` runs no guest code any more and nothing refers to it; create() can use it again.
void park(Thread* t) {
    if (auto it = g_threads.find(t->guest); it != g_threads.end() && it->second == t) g_threads.erase(it);
    if (s_aiDispThread == t) {  // (the display thread never ends; a reused Thread must not pass for it)
        s_aiDispThread = nullptr;
        s_aiInDisp.store(false, std::memory_order_relaxed);
    }
    t->guest = 0;
    t->cancelled = false;
    g_parked.push_back(t);
}

// Under g_m: guest thread `t` must not run again. Its host thread unwinds (waitTurn) and parks it.
void retire(Thread* t) {
    if (!t->started) {
        park(t);
        return;
    }
    t->cancelled = true;
    t->cv.notify_one();
}

void giveCpu(Thread* next) {
    g_running = next;
    if (!next) return;
    setState(next->guest, S_RUNNING);
    wr32(kCurrentThread, next->guest);
    wr32(kCurrentContext, phys(next->guest));
    if (!next->started) {
        next->started = true;
        g_hosts++;
#if defined(__vita__)
        pthread_t pt;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 512 * 1024);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        const int rc = pthread_create(&pt, &attr, [](void* arg) -> void* {
            threadMain(static_cast<Thread*>(arg));
            return nullptr;
        }, next);
        pthread_attr_destroy(&attr);
        if (rc != 0) fatal("no host thread for guest thread %08X (error %d, %u running)", next->guest, rc, g_hosts - 1);
#else
        std::thread(threadMain, next).detach();
#endif
    } else {
        next->cv.notify_one();
    }
}

void waitCv(std::unique_lock<std::mutex>& lk, Thread* self) {
    const auto ready = [&] { return g_running == self || self->cancelled; };
#if defined(__vita__)
    // Wave 76: when the kernel has no semaphore left for a new cv, pthread_cond_wait returns an error
    // at once WITHOUT releasing the mutex, and std::condition_variable::wait ignores it: the loop
    // then spun forever holding g_m, and every thread that posts an interrupt stopped with it. Let
    // the mutex go and poll instead: the game goes on, and the log says so.
    while (!ready()) {
        const int rc = pthread_cond_wait(self->cv.native_handle(), lk.mutex()->native_handle());
        if (rc == 0) continue;
        static u32 s_failed = 0;
        if (s_failed++ % 10000u == 0u) {
            log("[sched] condition variable unusable (error %d, %u times): guest thread %08X polls; %u guest threads "
                "made, %u host threads\n", rc, s_failed, self->guest, g_created, g_hosts);
        }
        lk.unlock();
        sceKernelDelayThread(500);
        lk.lock();
    }
#else
    self->cv.wait(lk, ready);
#endif
}

// Waits until `self` owns the CPU again. A cancelled thread unwinds instead.
void waitTurn(std::unique_lock<std::mutex>& lk, Thread* self) {
#if defined(__vita__)
    // Wave 18: the thread that ran meanwhile left its own profiler tag; give ours back, or the
    // rest of this function is charged to it (the intro showed 48 % "OSSleepThread" with the CPU busy).
    const u32 profTagSaved = g_profCurFn;
#endif
    waitCv(lk, self);
#if defined(__vita__)
    g_profCurFn = profTagSaved;
#endif
    if (self->cancelled && g_running != self) {
        lk.unlock();
#if defined(__vita__)
        if (self->hasExitJmp) std::longjmp(self->exitJmp, 1);
#endif
        throw ThreadExit{};
    }
}

// Runs queued interrupts; the caller has made g_running something only it uses.
void serveQueue(std::unique_lock<std::mutex>& lk) {
#if defined(__vita__)
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
#endif
    while (!g_irqq.empty()) {
        auto fn = std::move(g_irqq.front().first);
        const u8 cat = g_irqq.front().second & 7u;
        g_irqq.pop_front();
        lk.unlock();
        const bool was = t_inIrq;
        t_inIrq = true;
        g_irqCtx.r[1] = g_irqStackTop - 0x100;
        g_irqCtx.msr = 0;  // handlers run with external interrupts off
#if defined(__vita__)
        g_profInIrq = 1;
        const u32 profTagSaved = g_profCurFn;  // Wave 12: the interrupted function gets its tag back
        const SceUInt64 f0 = sceKernelGetProcessTimeWide();
#endif
        fn(g_irqCtx);
#if defined(__vita__)
        g_profCurFn = profTagSaved;
        g_profIrqSrcUs[cat].fetch_add(sceKernelGetProcessTimeWide() - f0, std::memory_order_relaxed);
        g_profIrqSrcN[cat].fetch_add(1, std::memory_order_relaxed);
        g_profInIrq = 0;
#else
        (void)cat;
#endif
        t_inIrq = was;
        lk.lock();
    }
    g_irqPending = 0;
#if defined(__vita__)
    g_profIrqUs.fetch_add(sceKernelGetProcessTimeWide() - t0, std::memory_order_relaxed);
#endif
}

// The current owner gives up the CPU: hand it to the best thread, or serve interrupts while idle.
void reschedule(std::unique_lock<std::mutex>& lk) {
    for (;;) {
        if (Thread* next = best(nullptr, false)) {
            giveCpu(next);
            return;
        }
        if (g_irqq.empty()) {
            g_running = nullptr;
#if defined(__vita__)
            s_idleT0 = sceKernelGetProcessTimeWide();
#endif
            return;
        }
        g_running = &g_irq;
        serveQueue(lk);
    }
}

// After something became ready: switch if a higher-priority thread can run now.
void maybePreempt(std::unique_lock<std::mutex>& lk) {
    Thread* self = t_self;
    if (t_inIrq || g_schedDisable || !self || g_running != self) return;
    Thread* b = best(self, false);
    if (b && b != self && prioOf(b) < prioOf(self)) {
        setState(self->guest, S_READY);
        self->seq = ++g_seq;
        giveCpu(b);
        waitTurn(lk, self);
    }
}

// Runs the guest thread `t` stands for, from its first turn to its exit. On the Vita the exit is a
// longjmp to threadMain, elsewhere an exception.
[[gnu::noinline]] void runGuest(Thread* t) {
    try {
        {
            std::unique_lock lk(g_m);
            waitTurn(lk, t);
        }
        Ctx& c = *t->ctx;
        c.call(t->entry);
        exitThread(c.r[3]);
    } catch (const ThreadExit&) {
    }
}

void threadMain(Thread* t) {
#if defined(__vita__)
    sceKernelChangeThreadCpuAffinityMask(0, 0x20000);  // Core 1
    sceKernelChangeThreadPriority(0, 68);
    vitaPerfGuestThreadStart();  // Wave 72: flush-to-zero is a per-thread setting
#endif
    profileRegisterThread();
    t_self = t;
    for (;;) {  // Wave 76: one guest thread after another
#if defined(__vita__)
        t->hasExitJmp = true;
        if (setjmp(t->exitJmp) == 0) runGuest(t);
#else
        runGuest(t);
#endif
        std::unique_lock lk(g_m);
        park(t);
    }
}

void queueAppend(u32 queue, u32 g) {
    const u32 tail = rd32(queue + 4);
    wr32(g + T_LINK, 0);
    wr32(g + T_LINK + 4, tail);
    if (tail) wr32(tail + T_LINK, g);
    else wr32(queue, g);
    wr32(queue + 4, g);
}

void wakeupLocked(u32 queue) {
    for (u32 g = rd32(queue); g;) {
        const u32 next = rd32(g + T_LINK);
        wr32(g + T_LINK, 0);
        wr32(g + T_LINK + 4, 0);
        wr32(g + T_QUEUE, 0);
        if (stateOf(g) == S_WAITING) setState(g, S_READY);
        if (auto it = g_threads.find(g); it != g_threads.end()) it->second->seq = ++g_seq;
        g = next;
    }
    wr32(queue, 0);
    wr32(queue + 4, 0);
}
}  // namespace

Thread* current() { return t_self; }
bool inInterrupt() { return t_inIrq; }
Ctx* currentCtx() { return t_inIrq ? &g_irqCtx : (t_self ? t_self->ctx : nullptr); }

void adoptBootThread(u32 guest, Ctx& ctx) {
    profileRegisterThread();
    std::unique_lock lk(g_m);
    auto* t = new Thread;
    t->guest = guest;
    t->ctx = &ctx;
    t->started = true;
    t->seq = ++g_seq;
    g_threads[guest] = t;
    t_self = t;
    g_running = t;
    ctx.thread = t;
    setState(guest, S_RUNNING);
    wr32(kCurrentThread, guest);
    // Interrupt context: own stack, same small-data bases as the game.
    g_irqStackTop = hleAlloc(0x10000, 32) + 0x10000;
    g_irqCtx.r[2] = ctx.r[2];
    g_irqCtx.r[13] = ctx.r[13];
    g_irqCtx.thread = &g_irq;
    log("[sched] boot thread %08X (priority %d)\n", guest, prioOf(t));
}

bool create(u32 g, u32 entry, u32 arg, u32 stackTop, u32 stackSize, s32 prio, u32 attr) {
    if (prio < 0 || prio > 31) return false;
    std::unique_lock lk(g_m);
    std::memset(hostp(g), 0, T_STACKEND + 4);
    setState(g, S_READY);
    wr16(g + T_ATTR, attr & 1);
    wr32(g + T_SUSPEND, 1);
    wr32(g + T_PRIORITY, u32(prio));
    wr32(g + T_BASE, u32(prio));
    wr32(g + T_STACKBASE, stackTop);
    wr32(g + T_STACKEND, stackTop - stackSize);
    wr32(stackTop - stackSize, 0xDEADBABE);
    const u32 sp = ((stackTop & ~7u) - 8);
    wr32(sp, 0);
    wr32(sp + 4, 0);
    wr32(g + 4, sp);  // context.gpr[1]
    wr32(g + 12, arg);
    if (auto it = g_threads.find(g); it != g_threads.end()) retire(it->second);  // reused OSThread
    Thread* t;
    if (!g_parked.empty()) {  // Wave 76: a finished one, with its host thread and its cv
        t = g_parked.back();
        g_parked.pop_back();
        new (t->own.get()) Ctx();  // (trivially destructible)
    } else {
        t = new Thread;
        t->own = std::make_unique<Ctx>();
    }
    if (++g_created % 100u == 0u)
        log("[sched] %u guest threads made, %u host threads (%u free)\n", g_created, g_hosts, unsigned(g_parked.size()));
    t->guest = g;
    t->ctx = t->own.get();
    t->ctx->r[1] = sp;
    t->ctx->r[2] = g_irqCtx.r[2];
    t->ctx->r[3] = arg;
    t->ctx->r[13] = g_irqCtx.r[13];
    t->ctx->thread = t;
    t->entry = entry;
    t->seq = ++g_seq;
    g_threads[g] = t;
    return true;
}

s32 resume(u32 g) {
    AiGuard aiGuard;  // Wave 61
    std::unique_lock lk(g_m);
    const s32 s = suspendOf(g);
    if (s > 0) {
        wr32(g + T_SUSPEND, u32(s - 1));
        if (auto it = g_threads.find(g); it != g_threads.end() && s - 1 == 0) it->second->seq = ++g_seq;
        maybePreempt(lk);
    }
    return s;
}

s32 suspend(u32 g) {
    AiGuard aiGuard;  // Wave 61
    std::unique_lock lk(g_m);
    const s32 s = suspendOf(g);
    wr32(g + T_SUSPEND, u32(s + 1));
    Thread* self = t_self;
    if (self && self->guest == g && !t_inIrq) {
        setState(g, S_READY);
        reschedule(lk);
        waitTurn(lk, self);
    }
    return s;
}

#if defined(__vita__)
// Wave 17: where guest threads sleep, and how long. The intro spends half of Core 1 in
// OSSleepThread: these name the caller (LR) and its caller (saved LR one frame up). Guarded by g_m.
namespace {
constexpr u32 kSleepSites = 8;
struct SleepSite { u32 lr, lr2, queue, prio; u64 us, n; };
SleepSite s_sleepSites[kSleepSites]{};

void sleepSiteAdd(u32 lr, u32 lr2, u32 queue, u32 prio, u64 us) {
    for (u32 i = 0; i < kSleepSites; i++) {
        SleepSite& e = s_sleepSites[i];
        if (e.n == 0u || (e.lr == lr && e.lr2 == lr2) || i == kSleepSites - 1u) {
            if (e.n == 0u) { e.lr = lr; e.lr2 = lr2; }
            e.queue = queue; e.prio = prio;
            e.us += us; e.n++;
            return;
        }
    }
}
}  // namespace

std::string takeSleepSites(double sec) {
    std::unique_lock lk(g_m);
    if (g_running == nullptr && s_idleT0) {
        const SceUInt64 now = sceKernelGetProcessTimeWide();
        s_idleUs += now - s_idleT0;
        s_idleT0 = now;
    }
    SleepSite v[kSleepSites];
    std::memcpy(v, s_sleepSites, sizeof(v));
    std::memset(s_sleepSites, 0, sizeof(s_sleepSites));
    const u64 idle = s_idleUs;
    s_idleUs = 0;
    lk.unlock();
    std::sort(v, v + kSleepSites, [](const SleepSite& a, const SleepSite& b) { return a.us > b.us; });
    const double k = (sec > 0.0) ? 1.0 / sec : 0.0;
    char buf[512];
    int n = std::snprintf(buf, sizeof(buf), "cpu idle=%.0f ms/s | sleeps:", double(idle) / 1000.0 * k);
    for (u32 i = 0; i < 5u && v[i].n && n < int(sizeof(buf)) - 80; i++) {
        n += std::snprintf(buf + n, sizeof(buf) - size_t(n), " %08X<%08X(q%08X p%u)=%.0fms/%.0f", v[i].lr, v[i].lr2,
                           v[i].queue, v[i].prio, double(v[i].us) / 1000.0 * k, double(v[i].n) * k);
    }
    return std::string(buf);
}
#endif

void sleepOn(u32 queue) {
    AiGuard aiGuard;  // Wave 61
    std::unique_lock lk(g_m);
    Thread* self = t_self;
    if (!self || t_inIrq) fatal("OSSleepThread outside a thread (queue %08X)", queue);
#if defined(__vita__)
    const u32 lr = self->ctx ? self->ctx->lr : 0u;
    u32 lr2 = 0;
    if (self->ctx) {
        const u32 sp = self->ctx->r[1];
        if (sp >= 0x80000000u && sp < 0x81800000u) {
            const u32 back = rd32(sp);
            if (back >= 0x80000000u && back < 0x81800000u) lr2 = rd32(back + 4u);
        }
    }
    const SceUInt64 t0 = sceKernelGetProcessTimeWide();
#endif
    setState(self->guest, S_WAITING);
    wr32(self->guest + T_QUEUE, queue);
    queueAppend(queue, self->guest);
    reschedule(lk);
    waitTurn(lk, self);
#if defined(__vita__)
    sleepSiteAdd(lr, lr2, queue, prioOf(self), sceKernelGetProcessTimeWide() - t0);
#endif
}

void wakeup(u32 queue) {
    AiGuard aiGuard;  // Wave 61
    std::unique_lock lk(g_m);
    wakeupLocked(queue);
    maybePreempt(lk);
}

void yield() {
    AiGuard aiGuard;  // Wave 61
    std::unique_lock lk(g_m);
    Thread* self = t_self;
    if (!self || t_inIrq) return;
    Thread* b = best(self, true);
    if (b && b != self) {
        setState(self->guest, S_READY);
        self->seq = ++g_seq;
        giveCpu(b);
        waitTurn(lk, self);
    }
}

void exitThread(u32 val) {
    if (s_aiReleased && !t_inIrq && t_self == s_aiDispThread) aiC1Acquire();  // Wave 61 (no RAII: longjmp)
    std::unique_lock lk(g_m);
    Thread* self = t_self;
    const u32 g = self->guest;
    wr32(g + T_VAL, val);
    setState(g, (rd16(g + T_ATTR) & 1) ? 0 : S_MORIBUND);
    wakeupLocked(g + T_JOIN);
    self->cancelled = true;
    reschedule(lk);
    lk.unlock();
#if defined(__vita__)
    if (self->hasExitJmp) std::longjmp(self->exitJmp, 1);
#endif
    throw ThreadExit{};
}

void cancel(u32 g) {
    AiGuard aiGuard;  // Wave 61
    std::unique_lock lk(g_m);
    if (t_self && t_self->guest == g) {
        lk.unlock();
        exitThread(0);
    }
    auto it = g_threads.find(g);
    setState(g, (rd16(g + T_ATTR) & 1) ? 0 : S_MORIBUND);
    wakeupLocked(g + T_JOIN);
    if (it != g_threads.end()) retire(it->second);
    maybePreempt(lk);
}

bool join(u32 g, u32* val) {
    AiGuard aiGuard;  // Wave 61
    for (;;) {
        {
            std::unique_lock lk(g_m);
            if (stateOf(g) == S_MORIBUND || stateOf(g) == 0) {
                if (val) *val = rd32(g + T_VAL);
                setState(g, 0);
                return true;
            }
        }
        sleepOn(g + T_JOIN);
    }
}

void setPriority(u32 g, s32 prio) {
    AiGuard aiGuard;  // Wave 61
    std::unique_lock lk(g_m);
    wr32(g + T_PRIORITY, u32(prio));
    wr32(g + T_BASE, u32(prio));
    maybePreempt(lk);
}

void disableScheduler() {
    AiGuard aiGuard;  // Wave 61
    std::unique_lock lk(g_m);
    g_schedDisable++;
}

void enableScheduler() {
    AiGuard aiGuard;  // Wave 61
    std::unique_lock lk(g_m);
    if (g_schedDisable > 0 && --g_schedDisable == 0) maybePreempt(lk);
}

// ---- interrupts ----
void postIrq(std::function<void(Ctx&)> fn, u8 cat) {
    std::unique_lock lk(g_m);
    g_irqq.emplace_back(std::move(fn), cat);
    g_irqPending = 1;
    if (g_running == nullptr) {
#if defined(__vita__)
        if (s_idleT0) {
            s_idleUs += sceKernelGetProcessTimeWide() - s_idleT0;
            s_idleT0 = 0;
        }
#endif
        g_running = &g_irq;
        serveQueue(lk);
        reschedule(lk);
    }
}

void serviceInterrupts(Ctx& c) {
    if (!(c.msr & 0x8000) || t_inIrq) return;
    AiGuard aiGuard;  // Wave 61: no Core 1 handler while the AI thread runs one
    std::unique_lock lk(g_m);
    Thread* self = t_self;
    if (!self || g_running != self || g_irqq.empty()) {
        if (g_irqq.empty()) g_irqPending = 0;
        return;
    }
    g_running = &g_irq;
    serveQueue(lk);
    g_running = self;
    if (!g_schedDisable) {
        Thread* b = best(self, false);
        if (b && b != self && prioOf(b) < prioOf(self)) {
            setState(self->guest, S_READY);
            self->seq = ++g_seq;
            giveCpu(b);
            waitTurn(lk, self);
        }
    }
}

void withCpuReleased(const std::function<void()>& fn) {
    AiGuard aiGuard;  // Wave 61
    Thread* self = t_self;
    if (!self || t_inIrq) {
        fn();
        return;
    }
    {
        std::unique_lock lk(g_m);
        setState(self->guest, S_WAITING);
        reschedule(lk);
    }
    fn();
    std::unique_lock lk(g_m);
    setState(self->guest, S_READY);
    self->seq = ++g_seq;
    if (g_running == nullptr) {
        reschedule(lk);
    } else {
        // Ask the running thread to look at the run queue at its next safe point.
        g_irqq.emplace_back([](Ctx&) {}, u8(7));
        g_irqPending = 1;
    }
    waitTurn(lk, self);
}

// ---- Wave 61: AI interrupt on Core 0 during the display pass ----
bool g_aiConcOn = false;

void aiConcInit(int mode, int deferMs) {
    s_aiMode = mode > 0 ? 1 : 0;
    g_aiConcOn = s_aiMode != 0;
    s_aiDeferMs = s_aiMode ? std::clamp(deferMs, 0, 30) : 0;
}

void aiConcDisplayBegin() {
    if (s_aiMode == 0 || t_inIrq || t_self == nullptr) return;
    if (s_aiReleased) aiC1Acquire();  // (a pass left open: cannot happen, but stay consistent)
    s_aiDispThread = t_self;
    s_aiPassUs.store(aiNowUs(), std::memory_order_relaxed);
    s_aiInDisp.store(true, std::memory_order_relaxed);
    aiC1Update();
}

void aiConcDisplayEnd() {
    if (s_aiMode == 0 || t_inIrq || t_self == nullptr || t_self != s_aiDispThread) return;
    s_aiInDisp.store(false, std::memory_order_relaxed);
    s_aiPassUs.store(aiNowUs(), std::memory_order_relaxed);
    if (s_aiReleased) aiC1Acquire();
    s_aiDispThread = nullptr;
}

void aiConcUpdateSlow() { aiC1Update(); }

bool aiConcAudioWindowRacy() { return s_aiLock.load(std::memory_order_relaxed) == 0u; }
u32 aiConcLockState() { return s_aiLock.load(std::memory_order_acquire); }

// Wave 65 (ai_defer_ms): between two display passes Core 1 runs ~12 ms of logic (two steps) in
// the heavy stage views, and the 2-3 AI interrupts raised meanwhile used to go to Core 1 (≈0.42 ms
// each, ≈1.1 ms per drawn frame). Wait here for the next pass instead, then run the handler on
// Core 0 as above. It is as if the game had kept interrupts off a little longer. Sound is not cut:
// the host ring keeps a 64 ms cushion and the AI thread's grid catches up during the pass. No
// wait when Core 1 is idle (the handler costs it nothing, and the game may be waiting for it),
// when no stage pass ran in the last 40 ms (menus, loads), or past ai_defer_ms.
static bool aiDeferToPass() {
    if (s_aiDeferMs <= 0 || s_aiInDisp.load(std::memory_order_relaxed)) return true;
    const u64 t0 = aiNowUs(), limit = u64(s_aiDeferMs) * 1000u;
    for (;;) {
        if (s_aiInDisp.load(std::memory_order_relaxed)) break;
        const u64 now = aiNowUs();
        Thread* const r = *static_cast<Thread* volatile*>(&g_running);  // racy read: a hint only
        std::atomic<u64>* why = nullptr;
        if (r == nullptr || r == &g_irq) why = &s_aiNoDeferIdle;
        else if (now - s_aiPassUs.load(std::memory_order_relaxed) > 40000u) why = &s_aiNoDeferPass;
        else if (now - t0 > limit) why = &s_aiNoDeferLate;
        if (why) {
            why->fetch_add(1, std::memory_order_relaxed);
            return false;
        }
#if defined(__vita__)
        sceKernelDelayThread(200);  // (sleep: the DSP mix worker shares Core 0 at a lower priority)
#else
        std::this_thread::sleep_for(std::chrono::microseconds(200));
#endif
    }
    const u64 w = aiNowUs() - t0;
    if (w > 0u) {
        s_aiDeferN.fetch_add(1, std::memory_order_relaxed);
        s_aiDeferUs.fetch_add(w, std::memory_order_relaxed);
        u64 m = s_aiDeferMaxUs.load(std::memory_order_relaxed);
        while (w > m && !s_aiDeferMaxUs.compare_exchange_weak(m, w, std::memory_order_relaxed)) {
        }
    }
    return true;
}

bool aiConcTryRun(u32 id, void (*before)()) {
    if (s_aiMode == 0 || g_irqStackTop == 0u) return false;
    if (!aiDeferToPass()) {
        s_aiFbOut.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    // Core 1 may hold the lock for a short interrupts-off section inside the pass: wait a little
    // (a fallback costs Core 1 the whole handler), never past the end of the pass.
    const u64 t0 = aiNowUs();
    u32 exp = 0;
    while (!s_aiLock.compare_exchange_weak(exp, 2u, std::memory_order_acquire)) {
        exp = 0;
        const u64 waited = aiNowUs() - t0;
        if (!s_aiInDisp.load(std::memory_order_relaxed) || waited > 250u) {
            s_aiC0SpinUs.fetch_add(waited, std::memory_order_relaxed);
            (s_aiInDisp.load(std::memory_order_relaxed) ? s_aiFbBusy : s_aiFbOut).fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    const u64 t1 = aiNowUs();
    s_aiC0SpinUs.fetch_add(t1 - t0, std::memory_order_relaxed);
    {
        // Interrupts already queued for Core 1 (raised before this one) must run first.
        std::unique_lock lk(g_m);
        if (!g_irqq.empty()) {
            lk.unlock();
            s_aiLock.store(0u, std::memory_order_release);
            s_aiFbQueue.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
    }
    // The interrupt context and stack are Core 1's: free, since Core 1 runs no handler while the
    // lock is ours, and the handler finds the state (GQRs...) the previous handlers left, as before.
    t_inIrq = true;
    g_irqCtx.r[1] = g_irqStackTop - 0x100;
    g_irqCtx.msr = 0;  // handlers run with external interrupts off
#if defined(__vita__)
    // The translated handler writes the (shared) profiler tag at every call: put Core 1's back
    // after, so the sampler does not charge Core 1 with the handler's last function.
    const u32 profTagSaved = g_profCurFn;
#endif
    if (before) before();
    const u32 h = rd32(kInterruptTable + 4 * id);
    if (h) {
        g_irqCtx.r[3] = id;
        g_irqCtx.r[4] = phys(rd32(kCurrentThread));
        g_irqCtx.call(h);
    }
#if defined(__vita__)
    g_profCurFn = profTagSaved;
#endif
    t_inIrq = false;
    s_aiLock.store(0u, std::memory_order_release);
    s_aiC0Us.fetch_add(aiNowUs() - t1, std::memory_order_relaxed);
    s_aiC0N.fetch_add(1, std::memory_order_relaxed);
    // The handler may have made a thread ready that outranks the one drawing: on the console it
    // would run as soon as the interrupt returns. Ask Core 1 to look at its next safe point.
    bool preempt = false;
    {
        std::unique_lock lk(g_m);
        Thread* const cur = g_running;
        if (cur != nullptr && cur != &g_irq) {
            Thread* const b = best(cur, false);
            preempt = b != nullptr && b != cur && prioOf(b) < prioOf(cur);
        }
    }
    if (preempt) {
        s_aiPreempt.fetch_add(1, std::memory_order_relaxed);
        postIrq([](Ctx&) {}, u8(7));
    }
    return true;
}

std::string aiConcTakeStats(double sec) {
    const double k = sec > 0.0 ? 1.0 / sec : 0.0;
    const u64 c0Us = s_aiC0Us.exchange(0), c0N = s_aiC0N.exchange(0);
    const u64 fbBusy = s_aiFbBusy.exchange(0), fbQueue = s_aiFbQueue.exchange(0), fbOut = s_aiFbOut.exchange(0);
    const u64 wUs = s_aiC1WaitUs.exchange(0), wN = s_aiC1WaitN.exchange(0), acq = s_aiC1Acq.exchange(0);
    const u64 spinUs = s_aiC0SpinUs.exchange(0), pre = s_aiPreempt.exchange(0);
    const u64 dN = s_aiDeferN.exchange(0), dUs = s_aiDeferUs.exchange(0), dMax = s_aiDeferMaxUs.exchange(0);
    const u64 ndIdle = s_aiNoDeferIdle.exchange(0), ndPass = s_aiNoDeferPass.exchange(0), ndLate = s_aiNoDeferLate.exchange(0);
    char buf[640];
    std::snprintf(buf, sizeof(buf),
                  "on Core 0: %.0f/s, %.1f ms/s (%.0f us each) | to Core 1: %.0f/s outside the pass, %.0f/s lock busy, "
                  "%.0f/s queue | Core 1: %.0f takes/s, waited %.0f/s for %.2f ms/s | Core 0 spin %.2f ms/s | preempt %.0f/s",
                  double(c0N) * k, double(c0Us) / 1000.0 * k, c0N ? double(c0Us) / double(c0N) : 0.0,
                  double(fbOut) * k, double(fbBusy) * k, double(fbQueue) * k, double(acq) * k, double(wN) * k,
                  double(wUs) / 1000.0 * k, double(spinUs) / 1000.0 * k, double(pre) * k);
    if (s_aiDeferMs > 0) {
        const size_t n = std::strlen(buf);
        std::snprintf(buf + n, sizeof(buf) - n,
                      " | deferred to the pass: %.0f/s (%.2f ms avg, %.1f max) | not deferred: %.0f/s Core 1 idle, "
                      "%.0f/s no pass, %.0f/s past %d ms",
                      double(dN) * k, dN ? double(dUs) / double(dN) / 1000.0 : 0.0, double(dMax) / 1000.0,
                      double(ndIdle) * k, double(ndPass) * k, double(ndLate) * k, s_aiDeferMs);
    }
    return std::string(buf);
}

// ---- alarms: a host timer thread posts each due alarm as an interrupt ----
namespace {
struct AlarmEntry {
    u32 alarm, handler;
    u64 period;
};
std::mutex g_am;
std::condition_variable g_acv;
std::multimap<u64, AlarmEntry> g_alarms;  // key: time base tick
bool g_timerStarted = false;

void timerMain() {
#if defined(__vita__)
    // Pin OSAlarm timer thread to Core 0 above vitaGL render so Core 2 GX prep saturation
    // never delays audio/game alarms.
    sceKernelChangeThreadCpuAffinityMask(0, 0x10000);  // Core 0
    sceKernelChangeThreadPriority(0, 66);
#endif
    profileRegisterThread();
    std::unique_lock lk(g_am);
    for (;;) {
        if (g_alarms.empty()) {
            g_acv.wait(lk);
            continue;
        }
        const u64 now = timebase();
        auto it = g_alarms.begin();
        if (it->first > now) {
            // (at most a second at a time: ticks * 1e9 overflowed for alarms over 455 s away)
            const u64 ticks = std::min<u64>(it->first - now, kTimebaseHz);
            const u64 waitNs = ticks * 1000000000ull / kTimebaseHz;
            g_acv.wait_for(lk, std::chrono::nanoseconds(waitNs));
            continue;
        }
        const AlarmEntry e = it->second;
        const u64 when = it->first;
        g_alarms.erase(it);
        if (e.period) {
            u64 next = when + e.period;
            if (next <= now) next += ((now - next) / e.period + 1) * e.period;
            g_alarms.emplace(next, e);
        }
        lk.unlock();
        postIrq([e](Ctx& c) {
            if (!e.period) wr32(e.alarm, 0);  // one-shot: handler cleared like OSAlarm does
            c.r[3] = e.alarm;
            c.r[4] = phys(rd32(kCurrentThread));
            c.call(e.handler);
        }, 5);
        lk.lock();
    }
}
}  // namespace

void setAlarm(u32 alarm, u64 when, u64 period, u32 handler) {
    std::unique_lock lk(g_am);
    for (auto it = g_alarms.begin(); it != g_alarms.end();)
        it = it->second.alarm == alarm ? g_alarms.erase(it) : std::next(it);
    wr32(alarm, handler);
    wr32(alarm + 8, u32(when >> 32));
    wr32(alarm + 12, u32(when));
    g_alarms.emplace(when, AlarmEntry{alarm, handler, period});
    if (!g_timerStarted) {
        g_timerStarted = true;
#if defined(__vita__)
        pthread_t pt;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 256 * 1024);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_create(&pt, &attr, [](void*) -> void* { timerMain(); return nullptr; }, nullptr);
        pthread_attr_destroy(&attr);
#else
        std::thread(timerMain).detach();
#endif
    }
    g_acv.notify_one();
}

void cancelAlarm(u32 alarm) {
    std::unique_lock lk(g_am);
    for (auto it = g_alarms.begin(); it != g_alarms.end();)
        it = it->second.alarm == alarm ? g_alarms.erase(it) : std::next(it);
    wr32(alarm, 0);
}

}  // namespace rt::sched

namespace rt::sched {
// Wave 14: racy read for the profiler: no guest thread owns the CPU (all blocked, no interrupt).
bool guestCpuIdle() { return g_running == nullptr; }
const Ctx* runningCtxRacy() {
    const Thread* const t = g_running;
    return (t != nullptr && t != &g_irq) ? t->ctx : nullptr;
}
void debugDump() {
    std::unique_lock lk(g_m);
    log("[sched] running %08X, %u interrupts queued, pending flag %u, scheduler-disable %d\n",
        g_running ? g_running->guest : 0u, unsigned(g_irqq.size()), g_irqPending, g_schedDisable);
    for (auto& [g, t] : g_threads)
        log("  thread %08X state %u suspend %d prio %d msr.EE %u started %d cancelled %d\n", g, stateOf(g), suspendOf(g),
            prioOf(t), (t->ctx->msr >> 15) & 1, t->started, t->cancelled);
}
}  // namespace rt::sched

namespace rt {
void raiseInterrupt(u32 id, void (*before)()) {
    // Profiler source: 24 VI, 5 AI, 7 DSP, 6 ARAM, 18/19 PE; anything else (EXI...) is "other".
    const u8 cat = id == 24u ? 0 : id == 5u ? 1 : id == 7u ? 2 : id == 6u ? 3 : (id == 18u || id == 19u) ? 4 : 7;
    sched::postIrq([id, before](Ctx& c) {
        if (before) before();
        const u32 h = rd32(kInterruptTable + 4 * id);
        if (!h) return;
        c.r[3] = id;
        c.r[4] = phys(rd32(sched::kCurrentThread));
        c.call(h);
    }, cat);
}
}  // namespace rt
