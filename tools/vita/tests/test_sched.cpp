// Wave 76 self-test on the Mac: the guest scheduler (src/runtime/sched.cpp, its Vita code path) under
// the game's loading pattern, one guest thread per file read (801234CC), while VI / AI / disc
// interrupts come from host threads. std::condition_variable is replaced by a model of the Vita's:
// the first wait takes 5 semaphores from a limited stock, and a wait that gets none returns an error
// at once with the mutex still held (pthread_cond_wait, disassembled 2026-12-13).
// usage: test_sched <reads> <semaphore stock>; exit 0 = all done, 2 = frozen, 1 = wrong result
#include <pthread.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <csetjmp>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

using SceUInt64 = unsigned long long;
static inline SceUInt64 sceKernelGetProcessTimeWide() {
    return SceUInt64(std::chrono::duration_cast<std::chrono::microseconds>(
                         std::chrono::steady_clock::now().time_since_epoch()).count());
}
static inline int sceKernelChangeThreadCpuAffinityMask(int, int) { return 0; }
static inline int sceKernelChangeThreadPriority(int, int) { return 0; }
static inline int sceKernelDelayThread(unsigned us) { usleep(us); return 0; }

static std::atomic<int> g_stock{0}, g_refused{0}, g_hostThreads{0};
struct TestCv {
    pthread_cond_t c = PTHREAD_COND_INITIALIZER;
    std::atomic<bool> init{false};
    ~TestCv() {
        if (init) g_stock += 5;
    }
    bool prepare() {
        if (init) return true;
        if (g_stock.fetch_sub(5) < 5) {
            g_stock += 5;
            g_refused++;
            return false;
        }
        init = true;
        return true;
    }
    int raw(pthread_mutex_t* m) { return prepare() ? pthread_cond_wait(&c, m) : 28; }
    void notify_one() { if (init) pthread_cond_signal(&c); }
    void notify_all() { if (init) pthread_cond_broadcast(&c); }
    template <class P> void wait(std::unique_lock<std::mutex>& lk, P p) {
        while (!p()) (void)raw(lk.mutex()->native_handle());  // libstdc++ ignores the error
    }
    void wait(std::unique_lock<std::mutex>& lk) { (void)raw(lk.mutex()->native_handle()); }
    template <class D> void wait_for(std::unique_lock<std::mutex>& lk, D) { lk.unlock(); usleep(500); lk.lock(); }
    TestCv* native_handle() { return this; }
};
static int testCondWait(TestCv* cv, pthread_mutex_t* m) { return cv->raw(m); }
static int testCreate(pthread_t* t, const pthread_attr_t* a, void* (*f)(void*), void* p) {
    g_hostThreads++;
    return pthread_create(t, a, f, p);
}
namespace rt { unsigned g_profCurFn = 0; }
namespace std { using TestCvStd = ::TestCv; }
#define condition_variable TestCvStd
#define pthread_cond_wait testCondWait
#define pthread_create testCreate
#include "sched_under_test.cpp"
#undef condition_variable
#undef pthread_cond_wait
#undef pthread_create

namespace rt {
u8* g_mem = nullptr;
static volatile u32 s_irqPendingStore = 0;
volatile u32* g_irqPendingPtr = &s_irqPendingStore;
std::atomic<u64> g_profIrqUs{0}, g_profIrqSrcUs[8]{}, g_profIrqSrcN[8]{};
volatile u32 g_profInIrq = 0;
void vitaPerfGuestThreadStart() {}
void profileRegisterThread() {}
static std::mutex s_logMu;
void log(const char* f, ...) {
    std::lock_guard lk(s_logMu);
    static int n = 0;
    if (++n > 12) return;
    va_list ap;
    va_start(ap, f);
    std::vprintf(f, ap);
    va_end(ap);
}
[[noreturn]] void fatal(const char* f, ...) {
    va_list ap;
    va_start(ap, f);
    std::vprintf(f, ap);
    std::printf("\n");
    std::_Exit(1);
}
u32 hleAlloc(u32 size, u32) { static u32 a = kHleRegion; const u32 r = a; a += size; return r; }
u64 timebase() { return sceKernelGetProcessTimeWide() * 81 / 2; }
void service_irq(Ctx& c) { sched::serviceInterrupts(c); }
u32 mmio_rd(u32, int) { return 0; }
void mmio_wr(u32, u32, int) {}

static void check(bool ok, const char* what, u32 a = 0, u32 b = 0) {
    if (ok) return;
    std::printf("WRONG: %s (%08X %08X)\n", what, a, b);
    std::_Exit(1);
}

// ---- the "game" ----
enum : u32 { F_READER = 1, F_VSYNC, F_VI, F_AI, F_SLEEPER, F_DVD, F_LOW };
constexpr u32 T_MAIN = 0x80010000, T_READER = 0x80020000, T_VS = 0x80030000, T_X = 0x80040000, T_LOW = 0x80050000;
constexpr u32 Q_VS = 0x80060000, Q_X = 0x80060010, STK = 0x80100000;
static std::atomic<u32> s_dvdWanted{0}, s_dvdDone{0}, s_vi{0}, s_ran{0}, s_vsRuns{0}, s_slept{0}, s_woke{0};
static u32 s_dvdSeen = 0;  // written by the disc interrupt, read by the reader (guest side)

void Ctx::call(u32 f) {
    switch (f) {
    case F_READER: {
        for (int i = 14; i < 32; i++) check(r[i] == 0, "a new guest thread starts with a clean context", i, r[i]);
        check(msr == 0x8000u, "a new guest thread starts with interrupts on", msr);
        check(rd32(sched::kCurrentThread) == T_READER, "current thread", rd32(sched::kCurrentThread));
        const u32 id = r[3];
        for (int i = 14; i < 32; i++) r[i] = 0xDEAD0000u + i;
        s_dvdWanted = id;
        while (*const_cast<volatile u32*>(&s_dvdSeen) != id) poll();  // 8012338C: polls the drive
        s_ran++;
        if (id & 1u) sched::exitThread(id * 3u);
        r[3] = id * 3u;
        return;
    }
    case F_VSYNC:
        for (;;) { sched::sleepOn(Q_VS); s_vsRuns++; for (int i = 0; i < 50; i++) poll(); }
    case F_LOW: for (;;) poll();
    case F_SLEEPER: s_slept++; sched::sleepOn(Q_X); s_woke++; return;
    case F_VI: s_vi++; sched::wakeup(Q_VS); return;
    case F_AI: return;
    case F_DVD: s_dvdSeen = s_dvdWanted; return;
    }
    check(false, "unknown function", f);
}
static void start(u32 g, u32 fn, u32 arg, u32 stack, s32 prio, u32 attr = 0) {
    sched::create(g, fn, arg, stack, 0x2000, prio, attr);
    sched::resume(g);
}
}  // namespace rt

int main(int argc, char** argv) {
    using namespace rt;
    const u32 reads = argc > 1 ? u32(std::atoi(argv[1])) : 2000u;
    g_stock = argc > 2 ? std::atoi(argv[2]) : 2000;
    g_mem = static_cast<u8*>(std::calloc(1, 64u << 20));
    wr32(kInterruptTable + 4 * 24, F_VI);
    wr32(kInterruptTable + 4 * 5, F_AI);
    wr32(kInterruptTable + 4 * 2, F_DVD);
    sched::aiConcInit(1);
    std::atomic<bool> up{false}, done{false};
    std::atomic<u32> at{0}, posted{0};
    std::thread([&] {
        static Ctx c;
        wr32(T_MAIN + sched::T_PRIORITY, 16);
        sched::adoptBootThread(T_MAIN, c);
        c.msr = 0x8000;
        start(T_VS, F_VSYNC, 0, STK, 12);
        start(T_LOW, F_LOW, 0, STK + 0x4000, 31);
        up = true;
        for (u32 i = 1; i <= reads; i++) {
            at = i;
            start(T_READER, F_READER, i, STK + 0x8000, 30 - int(i % 3u));
            u32 v = 0;
            check(sched::join(T_READER, &v) && v == i * 3u, "value of the finished thread", v, i * 3u);
            if (i % 7 == 0) {  // a stage display pass: the AI handler may run on the AI thread
                sched::aiConcDisplayBegin();
                for (int k = 0; k < 2000; k++) c.poll();
                sched::aiConcDisplayEnd();
            }
            if (i % 5 == 0) {  // a sleeping thread cancelled, then one replaced without being cancelled
                const u32 w = s_woke;
                start(T_X, F_SLEEPER, 0, STK + 0xC000, 10);
                sched::cancel(T_X);
                wr32(Q_X, 0), wr32(Q_X + 4, 0);
                start(T_X, F_SLEEPER, 0, STK + 0xC000, 10);
                wr32(Q_X, 0), wr32(Q_X + 4, 0);
                sched::create(T_X, F_SLEEPER, 0, STK + 0xC000, 0x2000, 10, 1);  // never started
                start(T_X, F_SLEEPER, 0, STK + 0xC000, 10, 1);
                sched::wakeup(Q_X);
                check(s_woke == w + 1u, "only the live sleeper wakes", s_woke, w + 1u);
            }
        }
        done = true;
        for (;;) c.poll();
    }).detach();
    while (!up) usleep(100);
    std::thread([&] { for (;;) { usleep(300); raiseInterrupt(24); posted++; } }).detach();
    std::thread([&] { for (;;) { usleep(170); if (!sched::aiConcTryRun(5, nullptr)) raiseInterrupt(5); } }).detach();
    std::thread([&] { for (u32 last = 0;;) { usleep(400); if (s_dvdWanted != last) { last = s_dvdWanted; raiseInterrupt(2); } } }).detach();
    u32 lastPosted = 0, lastAt = 0;
    for (int still = 0; !done;) {
        usleep(100000);
        still = (posted == lastPosted || at == lastAt) ? still + 1 : 0;
        if (still >= 20) {
            std::printf("FROZEN at read %u: VI thread %s, pend=%u irq=%u, semaphores left %d, refused %d\n", at.load(),
                        posted == lastPosted ? "blocked" : "alive", unsigned(g_irqPending), unsigned(g_profInIrq),
                        g_stock.load(), g_refused.load());
            std::fflush(stdout);
            std::_Exit(2);
        }
        lastPosted = posted, lastAt = at;
    }
    check(s_ran == reads, "every reader ran once", s_ran, reads);
    check(s_vsRuns > 0, "the VI thread ran");
    std::printf("done: %u reads, %u sleepers started, host threads made %d, semaphores left %d, refused %d\n", reads,
                s_slept.load(), g_hostThreads.load(), g_stock.load(), g_refused.load());
    std::fflush(stdout);
    std::_Exit(0);
}
