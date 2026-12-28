// CPU helpers the generated code calls out of line: quantized paired-single loads/stores, SPRs,
// MSR, traps, time base, string loads; plus logging, fatal errors and call tracing.
#include "runtime/runtime.h"
#include "runtime/sched.h"

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <atomic>
#include <mutex>
#include <string>
#include <vector>
#if defined(__vita__)
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#endif

namespace rt {

// ---- logging ----
// Lock order: s_logIoLock (stdout / file writes) before s_logLock (state, pending text).
static std::mutex s_logLock;
static std::mutex s_logIoLock;
static std::FILE* s_logFile = nullptr;  // logToFile: a copy of everything logged, each line timed
static std::string s_logPath;
static std::atomic<bool> s_logReopen{false};
// Wave 59 async mode (logSetAsync): log() only appends the timed text to s_pending, in memory. A
// writer thread (Core 0 on Vita) writes it to stdout and the file 5 times a second, so
// the caller (Core 1 game code, the Core 0 render loop) never waits for the memory card, nor for
// another core's write holding the lock. Cost: the last ~200 ms of log can be lost in a crash.
static std::atomic<bool> s_logAsync{false};
static std::string s_pending;          // guarded by s_logLock
static u64 s_logDropped = 0;           // bytes not kept because s_pending was full (s_logLock)
static constexpr size_t kLogPendingMax = 1u << 20;
static bool s_lineStart = true;        // s_logLock

void logToFile(const char* path) {
    std::lock_guard io(s_logIoLock);
    std::lock_guard g(s_logLock);
    if (s_logFile) {
        std::fclose(s_logFile);
        s_logFile = nullptr;
    }
    s_logPath = path ? path : "";
    s_logReopen.store(false, std::memory_order_release);
    if (!s_logPath.empty()) s_logFile = std::fopen(s_logPath.c_str(), "w");
}

void logNotifySuspend() {
    s_logReopen.store(true, std::memory_order_release);
    if (s_logIoLock.try_lock()) {
        if (s_logFile && !s_logPath.empty()) {
            std::fflush(s_logFile);
            std::fclose(s_logFile);
            s_logFile = nullptr;
        }
        s_logIoLock.unlock();
    }
}

void logNotifyResume() {
    s_logReopen.store(true, std::memory_order_release);
}
#if defined(__vita__)
void vitaScreenLog(const char* text);
[[noreturn]] void vitaFatalHold(const char* msg);
#endif

namespace {
double logClock() {
    static const auto s_start = std::chrono::steady_clock::now();
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - s_start).count();
}
// Appends buf to out, with the "MM:SS.mmm " stamp at the start of each line. Holds s_logLock.
void appendTimed(std::string& out, const char* buf, double t) {
    char stamp[24];
    const int sl = std::snprintf(stamp, sizeof stamp, "%02d:%06.3f ", int(t / 60), std::fmod(t, 60.0));
    for (const char* p = buf; *p;) {
        if (s_lineStart) out.append(stamp, size_t(sl));
        const char* nl = std::strchr(p, '\n');
        const size_t n = nl ? size_t(nl - p + 1) : std::strlen(p);
        out.append(p, n);
        s_lineStart = nl != nullptr;
        p += n;
    }
}
// Writes to s_logFile, reopening in append mode if invalidated across suspend/resume.
// Caller holds s_logIoLock. Never sleeps so logging never stalls gameplay.
void writeLogFile(const char* data, size_t len) {
    if (s_logReopen.load(std::memory_order_acquire) &&
        s_logReopen.exchange(false, std::memory_order_acq_rel) && s_logFile) {
        std::fclose(s_logFile);
        s_logFile = nullptr;
    }
    if (!s_logFile && !s_logPath.empty()) {
        s_logFile = std::fopen(s_logPath.c_str(), "a");
    }
    if (!s_logFile) return;
    if (std::fwrite(data, 1, len, s_logFile) == len && std::fflush(s_logFile) == 0 && !std::ferror(s_logFile)) {
        return;
    }
    std::fclose(s_logFile);
    s_logFile = nullptr;
    if (!s_logPath.empty()) {
        s_logFile = std::fopen(s_logPath.c_str(), "a");
        if (s_logFile) {
            std::fwrite(data, 1, len, s_logFile);
            std::fflush(s_logFile);
        }
    }
}

// Writes the pending async text out. Holds s_logIoLock (not s_logLock).
void logWritePending(std::string& chunk) {
    {
        std::lock_guard g(s_logLock);
        chunk.swap(s_pending);
        if (s_logDropped) {
            char b[96];
            std::snprintf(b, sizeof b, "[log] %llu bytes dropped (writer behind)\n", (unsigned long long)s_logDropped);
            s_logDropped = 0;
            appendTimed(chunk, b, logClock());
        }
    }
    if (chunk.empty()) return;
    std::fwrite(chunk.data(), 1, chunk.size(), stdout);
    std::fflush(stdout);
    writeLogFile(chunk.data(), chunk.size());
    chunk.clear();
}
std::string s_writerChunk;  // the writer thread's buffer, reused (s_logIoLock)
#if defined(__vita__)
// A pthread (like the guest thread) so newlib stdio is set up for it; then moved to Core 0 at the
// render thread's priority (68). A lower priority would let the render thread preempt it while it
// holds s_logLock for its swap (a few us), and a Core 1 log() would then wait for whole render
// slices. Its own CPU time is tiny: it sleeps 200 ms, swaps, and blocks in the card writes.
void* logWriterThread(void*) {
    sceKernelChangeThreadCpuAffinityMask(0, 0x10000);  // Core 0
    sceKernelChangeThreadPriority(0, 68);
    for (;;) {
        sceKernelDelayThread(200 * 1000);
        std::lock_guard io(s_logIoLock);
        logWritePending(s_writerChunk);
    }
    return nullptr;
}
#endif
}  // namespace

void logFlush() {
    if (!s_logAsync.load(std::memory_order_acquire)) return;
    std::lock_guard io(s_logIoLock);
    logWritePending(s_writerChunk);
}

void logSetAsync(bool on) {
    if (!on || s_logAsync.load(std::memory_order_acquire)) return;
#if defined(__vita__)
    {
        std::lock_guard g(s_logLock);
        s_pending.reserve(128 * 1024);
    }
    pthread_t th;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 64 * 1024);
    const int rc = pthread_create(&th, &attr, logWriterThread, nullptr);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        log("[log] async writer thread failed (%d), log stays synchronous\n", rc);
        return;
    }
    pthread_detach(th);
    s_logAsync.store(true, std::memory_order_release);
#endif
}

void vlog(const char* fmt, va_list ap) {
    va_list copy;
    va_copy(copy, ap);
    char buf[2048];
    std::vsnprintf(buf, sizeof buf, fmt, ap);
#if defined(__vita__)
    vitaScreenLog(buf);
#endif
    if (s_logAsync.load(std::memory_order_acquire)) {
        const double t = logClock();
        std::lock_guard g(s_logLock);
        if (s_pending.size() < kLogPendingMax) appendTimed(s_pending, buf, t);
        else s_logDropped += std::strlen(buf);
        va_end(copy);
        return;
    }
    std::lock_guard io(s_logIoLock);
    std::lock_guard g(s_logLock);
    std::vfprintf(stdout, fmt, copy);
    va_end(copy);
    std::fflush(stdout);
    if (s_logFile || !s_logPath.empty()) {
        std::string& out = s_writerChunk;
        appendTimed(out, buf, logClock());
        writeLogFile(out.data(), out.size());
        out.clear();  // empty again: the async writer swaps this buffer with s_pending
    }
}
void log(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vlog(fmt, ap);
    va_end(ap);
}

// ---- tracing: last functions entered, per host thread. Rings are registered so the watchdog can
// show what every thread is doing. ----
namespace {
struct Ring {
    u32 a[64];
    u32 pos;
    u64 calls;
};
std::mutex s_ringsLock;
std::vector<Ring*> s_rings;
thread_local Ring* t_ring = nullptr;
Ring* myRing() {
    if (!t_ring) {
        t_ring = new Ring{};
        std::lock_guard g(s_ringsLock);
        s_rings.push_back(t_ring);
    }
    return t_ring;
}
void dumpRing(const Ring* r, u32 n) {
    for (u32 i = 64 - n; i < 64; i++) {
        const u32 a = r->a[(r->pos + i) & 63];
        if (!a) continue;
        const char* nm = guestName(a);
        std::fprintf(stdout, "    %08X %s\n", a, nm ? nm : "");
    }
}
}  // namespace
std::atomic<int> g_traceBurst{0};  // print this many upcoming function entries (any thread)
void trace_enter(u32 addr, Ctx& c) {
    Ring* r = myRing();
    r->a[r->pos++ & 63] = addr;
    r->calls++;
    if (g_traceBurst.load(std::memory_order_relaxed) > 0 && g_traceBurst.fetch_sub(1) > 0) {
        const char* n = guestName(addr);
        log("[trace] %08X %s (lr %08X r3 %08X)\n", addr, n ? n : "", c.lr, c.r[3]);
    }
}
static void dumpTrace() {
    std::fprintf(stdout, "recent guest functions on this thread (oldest first):\n");
    if (t_ring) dumpRing(t_ring, 64);
}
void dumpAllThreads() {
    std::lock_guard g(s_ringsLock);
    std::fprintf(stdout, "[watch] %u host threads ran guest code\n", unsigned(s_rings.size()));
    for (size_t i = 0; i < s_rings.size(); i++) {
        std::fprintf(stdout, "  thread %u: %llu calls, last:\n", unsigned(i), (unsigned long long)s_rings[i]->calls);
        dumpRing(s_rings[i], 12);
    }
    std::fflush(stdout);
}

[[noreturn]] void fatal(const char* fmt, ...) {
    char fbuf[1024];
    logFlush();  // async mode: what was logged before the fatal error goes first
    {
        std::lock_guard io(s_logIoLock);
        std::lock_guard g(s_logLock);
        va_list ap;
        va_start(ap, fmt);
        std::vsnprintf(fbuf, sizeof fbuf, fmt, ap);
        va_end(ap);
        std::fprintf(stdout, "\nFATAL: %s\n", fbuf);
        if (s_logFile) {
            std::fprintf(s_logFile, "FATAL: %s\n", fbuf);
            std::fflush(s_logFile);
        }
        if (g_traceOn) dumpTrace();
        std::fflush(stdout);
    }
#if defined(__vita__)
    vitaFatalHold(fbuf);
#endif
    std::_Exit(1);
}

// ---- time base ----
#if defined(__vita__)
static const u64 s_vitaTb0 = sceKernelGetProcessTimeWide();
u64 timebase() {
    const u64 us = sceKernelGetProcessTimeWide() - s_vitaTb0;
    return (us * 81ull) >> 1;  // 40.5 MHz = 40.5 ticks/us; overflows after >7000 years
}
#else
static const auto s_t0 = std::chrono::steady_clock::now();
u64 timebase() {
    const u64 ns = u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - s_t0).count());
    // Whole seconds and the rest apart: ns * 40.5 MHz overflows 64 bits after 455 s, and the guest's
    // clock then jumped back to 0 - 7 min 35 s into every session the sound sequencer (an interrupt
    // handler) saw a huge elapsed time and never caught up: the game froze with its last audio
    // buffer looping (the "freeze with a loud beep").
    return ns / 1000000000ull * kTimebaseHz + ns % 1000000000ull * kTimebaseHz / 1000000000ull;
}
#endif
u32 Ctx::timebaseLo() { return u32(timebase()); }
u32 Ctx::timebaseHi() { return u32(timebase() >> 32); }

double hostFma(double a, double b, double c) { return std::fma(a, b, c); }

// ---- paired-single quantization (GQR: load type 16-18, load scale 24-29, store type 0-2,
// store scale 8-13; types 0 float, 4 u8, 5 u16, 6 s8, 7 s16; scale is 6-bit signed) ----
namespace {
constexpr float makePow2(int exp) {
    float v = 1.0f;
    if (exp > 0) {
        for (int i = 0; i < exp; i++) v *= 2.0f;
    } else if (exp < 0) {
        for (int i = 0; i < -exp; i++) v *= 0.5f;
    }
    return v;
}
struct GqrScaleLut {
    float dequant[64];
    float quant[64];
    constexpr GqrScaleLut() : dequant{}, quant{} {
        for (int i = 0; i < 64; i++) {
            const int s = (i & 0x20) ? (i - 64) : i;
            dequant[i] = makePow2(-s);
            quant[i] = makePow2(s);
        }
    }
};
constexpr GqrScaleLut kGqrLut{};

inline float dequantFast(const u8* m, u32 ea, u32 type, u32 scaleIdx, u32& size) {
    const float sc = kGqrLut.dequant[scaleIdx & 0x3Fu];
    switch (type) {
    case 4: size = 1; return float(rd8_m(m, ea)) * sc;
    case 5: size = 2; return float(rd16_m(m, ea)) * sc;
    case 6: size = 1; return float(s8(rd8_m(m, ea))) * sc;
    case 7: size = 2; return float(s16(rd16_m(m, ea))) * sc;
    default: size = 4; return rdf32f_m(m, ea);
    }
}
inline void quantFast(u8* m, u32 ea, u32 type, u32 scaleIdx, float v, u32& size) {
    const float scaled = v * kGqrLut.quant[scaleIdx & 0x3Fu];
    auto clampF = [](float x, float lo, float hi) { return x < lo ? lo : (x > hi ? hi : x); };
    switch (type) {
    case 4: size = 1; wr8_m(m, ea, u32(s32(clampF(scaled, 0.f, 255.f)))); return;
    case 5: size = 2; wr16_m(m, ea, u32(s32(clampF(scaled, 0.f, 65535.f)))); return;
    case 6: size = 1; wr8_m(m, ea, u32(s32(clampF(scaled, -128.f, 127.f)))); return;
    case 7: size = 2; wr16_m(m, ea, u32(s32(clampF(scaled, -32768.f, 32767.f)))); return;
    default: size = 4; wrf32f_m(m, ea, v); return;
    }
}
}  // namespace

void Ctx::psqLoad(int d, u32 ea, bool w, int i) {
    u8* const m = g_mem;
    const u32 g = gqr[i];
    const u32 type = (g >> 16) & 7u;
    if (type == 0u) [[likely]] {
        f[d] = double(rdf32f_m(m, ea));
        ps1[d] = w ? 1.0f : rdf32f_m(m, ea + 4);
        return;
    }
    const u32 scaleIdx = (g >> 24) & 0x3Fu;
    u32 size;
    f[d] = double(dequantFast(m, ea, type, scaleIdx, size));
    ps1[d] = w ? 1.0f : dequantFast(m, ea + size, type, scaleIdx, size);
}

void Ctx::psqStore(int s, u32 ea, bool w, int i) {
    u8* const m = g_mem;
    const u32 g = gqr[i];
    const u32 type = g & 7u;
    if (type == 0u) [[likely]] {
        wrf32f_m(m, ea, float(f[s]));
        if (!w) wrf32f_m(m, ea + 4, float(ps1[s]));
        return;
    }
    const u32 scaleIdx = (g >> 8) & 0x3Fu;
    u32 size;
    quantFast(m, ea, type, scaleIdx, float(f[s]), size);
    if (!w) quantFast(m, ea + size, type, scaleIdx, float(ps1[s]), size);
}

// ---- special registers ----
void Ctx::mtspr(u32 n, u32 v) {
    spr[n & 1023] = v;
    // Locked-cache DMA: DMA_U (922) = memory address | length high, DMA_L (923) = cache address |
    // load bit (16) | length low (bits 2-3) | trigger (2). Done at once; LCQueueWait sees it idle.
    if (n == 923 && (v & 2)) {
        const u32 u = spr[922];
        u32 blocks = ((u & 0x1F) << 2) | ((v >> 2) & 3);
        if (!blocks) blocks = 128;
        const u32 mem = u & ~31u, lc = v & ~31u, len = blocks * 32;
        if (v & 0x10) __builtin_memcpy(hostp(lc), hostp(mem), len);
        else __builtin_memcpy(hostp(mem), hostp(lc), len);
        spr[923] = v & ~2u;
    }
}
u32 Ctx::mfspr(u32 n) {
    switch (n) {
    case 22: return u32(-1);           // DEC: never expires (alarms are host timers)
    case 287: return 0x00083214;       // PVR: Gekko
    default: return spr[n & 1023];
    }
}
void Ctx::mtmsr(u32 v) {
    const bool wasOff = !(msr & 0x8000);
    msr = v;
    sched::aiConcEe();  // Wave 61
    if (wasOff && (msr & 0x8000)) poll();
}

void Ctx::syscall() {}  // sc: PPCSync in the SDK; nothing to synchronise natively
void Ctx::trap(u32 pc) { fatal("trap at %08X (lr=%08X)", pc, lr); }
void Ctx::unimplemented(u32 pc, u32 insn) { fatal("unimplemented instruction %08X at %08X (lr=%08X)", insn, pc, lr); }

void Ctx::lswi(int d, u32 ea, u32 n) {
    // Four bytes per register from rD on, big-endian; the last register is zero-padded.
    for (u32 i = 0; i < n; i++) {
        const u32 reg = (d + i / 4) & 31;
        if (i % 4 == 0) r[reg] = 0;
        r[reg] |= rd8(ea + i) << (24 - 8 * (i % 4));
    }
}
void Ctx::stswi(int s, u32 ea, u32 n) {
    for (u32 i = 0; i < n; i++) wr8(ea + i, (r[(s + i / 4) & 31] >> (24 - 8 * (i % 4))) & 0xFF);
}

// ---- interrupt safe points ----
void service_irq(Ctx& c) { sched::serviceInterrupts(c); }

}  // namespace rt
