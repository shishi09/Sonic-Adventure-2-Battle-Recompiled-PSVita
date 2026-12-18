#pragma once
// Guest threads (OSThread) and interrupts.
//
// Every guest thread runs on its own host thread, but only one executes guest code at a time: the
// scheduler hands the CPU to the highest-priority ready thread, like the console's OS. Switches
// happen when a thread blocks, when it makes a higher-priority thread ready, or after interrupts.
// Interrupts are queued by host threads (VI retrace, alarms, DVD completion...) and run on a
// dedicated interrupt context at the running thread's next safe point (loop back-edge, SDK call)
// with MSR[EE] set, or by the poster itself while the CPU is idle.
//
// The guest-visible OSThread fields (state, suspend, priority, queue links, __OSCurrentThread at
// 0x800000E4) are kept up to date so the game's own mutex/message code runs natively on top.
#include "runtime/runtime.h"

#include <functional>
#include <string>

namespace rt::sched {

// OSThread layout (Dolphin SDK, 2001).
enum : u32 {
    T_CONTEXT = 0x000,
    T_STATE = 0x2C8,   // u16
    T_ATTR = 0x2CA,    // u16
    T_SUSPEND = 0x2CC,
    T_PRIORITY = 0x2D0,
    T_BASE = 0x2D4,
    T_VAL = 0x2D8,
    T_QUEUE = 0x2DC,
    T_LINK = 0x2E0,    // next, prev
    T_JOIN = 0x2E8,    // OSThreadQueue head, tail
    T_MUTEX = 0x2F0,
    T_MUTEXQ = 0x2F4,
    T_ACTIVE = 0x2FC,
    T_STACKBASE = 0x304,
    T_STACKEND = 0x308,
};
enum : u16 { S_READY = 1, S_RUNNING = 2, S_WAITING = 4, S_MORIBUND = 8 };
constexpr u32 kCurrentThread = 0x800000E4;
constexpr u32 kCurrentContext = 0x800000D4;

struct Thread;
struct ThreadExit {};

// The calling host thread (running __start) becomes the guest thread at `guest`.
void adoptBootThread(u32 guest, Ctx& ctx);
Thread* current();
bool inInterrupt();
bool guestCpuIdle();  // no guest thread owns the CPU (profiler, racy)
const Ctx* runningCtxRacy();  // Wave 47: context of the guest thread owning the CPU, if any (profiler, racy)
Ctx* currentCtx();  // guest context of the calling host thread (debugging)

// OS thread API (guest addresses).
bool create(u32 guest, u32 entry, u32 arg, u32 stackTop, u32 stackSize, s32 prio, u32 attr);
s32 resume(u32 guest);
s32 suspend(u32 guest);
void sleepOn(u32 queue);
void wakeup(u32 queue);
void yield();
[[noreturn]] void exitThread(u32 val);
void cancel(u32 guest);
bool join(u32 guest, u32* val);
void setPriority(u32 guest, s32 prio);
void disableScheduler();
void enableScheduler();

// Interrupts.
// `cat` tags the source for the Vita profiler: 0 VI, 1 AI, 2 DSP, 3 ARAM, 4 PE, 5 alarm, 6 DVD, 7 other.
void postIrq(std::function<void(Ctx&)> fn, u8 cat = 7);
void serviceInterrupts(Ctx& c);
// Runs `fn` with the guest CPU released (for long host waits); interrupts and other threads go on.
void withCpuReleased(const std::function<void()>& fn);

// Alarms (OSAlarm at `alarm`): fire `handler(alarm, context)` at `when` (time base ticks), then
// every `period` ticks when nonzero.
void setAlarm(u32 alarm, u64 when, u64 period, u32 handler);
void cancelAlarm(u32 alarm);

void debugDump();  // scheduler state for the watchdog

// Wave 61 (config.ini ai_core0): the AI (audio DMA) interrupt runs on Core 0, in the AI thread,
// while Core 1 draws the stage with interrupts enabled. On the GameCube an interrupt can fire
// between any two instructions of the display pass, so the game already copes with the handler
// running "inside" it; what it never sees is the handler running while it has interrupts disabled,
// while another guest thread runs, or while its logic runs. A lock keeps exactly that: Core 1 holds
// it everywhere except in the display pass of the thread that started it with MSR[EE] set; it
// takes it back (waiting for a handler in flight) on OSDisableInterrupts / mtmsr, on any scheduler
// call, before serving its own interrupts, and at the end of the pass. Off: the old path, exactly.
extern bool g_aiConcOn;
// Wave 65: deferMs > 0 = an AI interrupt raised while Core 1 runs logic between two stage display
// passes waits (on Core 0) up to deferMs for the next pass instead of being handed to Core 1.
void aiConcInit(int mode, int deferMs = 0);  // boot, before the game starts
void aiConcDisplayBegin();             // Core 1, stage display pass (sa2bDisplayFrame hooks)
void aiConcDisplayEnd();
void aiConcUpdateSlow();               // Core 1, after MSR[EE] changed
inline void aiConcEe() {
    if (g_aiConcOn) aiConcUpdateSlow();
}
// AI thread: runs interrupt `id` here when the lock is free; false = the caller posts it to Core 1.
bool aiConcTryRun(u32 id, void (*before)());
bool aiConcAudioWindowRacy();          // profiler: Core 1 released the lock, no handler in flight
u32 aiConcLockState();                 // Wave 62 profiler: 0 free (Core 1 drawing), 1 Core 1 side, 2 handler on Core 0
std::string aiConcTakeStats(double sec);
#if defined(__vita__)
// Wave 17: "cpu idle=X ms/s | sleeps: LR<LR2(q.. p..)=ms/count ..." over the last `sec` seconds; resets.
std::string takeSleepSites(double sec);
#endif

}  // namespace rt::sched
