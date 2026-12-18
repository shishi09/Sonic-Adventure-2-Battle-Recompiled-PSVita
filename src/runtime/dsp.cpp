// The audio DSP's side of the mailbox, implemented natively (the DSP itself is never emulated).
// The SDK's DSP task code and the AX library run recompiled and talk to these registers:
//   0xCC005000/02  CPU->DSP mail (hi/lo; writing lo sends it), bit 15 of hi = "mail not taken yet"
//   0xCC005004/06  DSP->CPU mail (bit 15 of hi = valid; reading lo takes it)
//   0xCC00500A     DSP control: RES 0x1, AIDINT 0x8, ARINT 0x20, DSPINT 0x80 (interrupt bits W1C)
// First the boot ROM protocol (0x8071FEED, then the 0x80F3xxxx upload parameters), then the AX
// microcode protocol: DSP_INIT after boot, command lists (0xBABE0000|size + address) answered with
// DSP_YIELD, RESUME answered with DSP_RESUME. Command lists are mixed in src/runtime/ax.cpp
// (silent until then).
#include "runtime/runtime.h"
#include "runtime/sched.h"

#include <deque>
#include <mutex>
#if defined(__vita__)
#include <atomic>
#include <condition_variable>
#include <chrono>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <pthread.h>
#endif

namespace rt {

u32 mmioGet16(u32 off);
void mmioSet16(u32 off, u32 v);
void axCommandList(u32 addr, u32 size);  // src/runtime/ax.cpp

namespace {
enum : u32 {
    DSP_INIT = 0xDCD10000,
    DSP_RESUME = 0xDCD10001,
    DSP_YIELD = 0xDCD10002,
    DSP_DONE = 0xDCD10003,
    MAIL_RESUME = 0xCDD10000,
    MAIL_NEW_UCODE = 0xCDD10001,
    MAIL_RESET = 0xCDD10002,
    MAIL_CONTINUE = 0xCDD10003,
};
enum : u32 { IRQ_DSP_DSP = 7, DSPCR_DSPINT = 0x80 };

std::recursive_mutex s_lock;  // interrupt handlers may read the mailbox while it is held
std::deque<u32> s_toCpu;
enum class Mode { Rom, Ucode } s_mode = Mode::Rom;
u32 s_romParam = 0;
#if defined(__vita__)
std::atomic<u32> s_cpuHi{0};  // high half of the mail being sent
#else
u32 s_cpuHi = 0;  // high half of the mail being sent
#endif
u32 s_cmdlistSize = 0;
bool s_nextIsCmdlist = false;
bool s_greeted = false;  // boot ROM sent 0x8071FEED since the last reset

void raiseDspInterrupt() {
    raiseInterrupt(IRQ_DSP_DSP, [] { mmioSet16(0x500A, mmioGet16(0x500A) | DSPCR_DSPINT); });
}

void push(u32 mail, bool interrupt) {
    s_toCpu.push_back(mail);
    if (interrupt) raiseDspInterrupt();
}

#if defined(__vita__)
// On PS Vita, offload AX DSP mixing (command lists) onto Core 0 so Core 1 never stalls waiting on audio synthesis.
std::mutex s_axMu;
std::condition_variable s_axCv;
std::deque<std::pair<u32, u32>> s_axQueue;
bool s_axBusy = false;
bool s_axStarted = false;
std::atomic<u64> s_mixCount{0}, s_mixUsSum{0};
std::atomic<u32> s_mixUsMax{0};
std::atomic<u32> s_mixQueued{0}, s_mixDone{0};  // Wave 62b: command lists sent / mixed

void* dspWorkerThread(void*) {
    sceKernelChangeThreadCpuAffinityMask(0, 0x10000);  // Core 0
    sceKernelChangeThreadPriority(0, 67);
    for (;;) {
        u32 addr = 0, size = 0;
        {
            std::unique_lock<std::mutex> lk(s_axMu);
            s_axCv.wait(lk, [] { return !s_axQueue.empty(); });
            addr = s_axQueue.front().first;
            size = s_axQueue.front().second;
            s_axQueue.pop_front();
            s_axBusy = true;
        }
        const u64 t0 = sceKernelGetProcessTimeWide();
        axCommandList(addr, size);
        const u32 us = u32(sceKernelGetProcessTimeWide() - t0);
        s_mixCount.fetch_add(1, std::memory_order_relaxed);
        s_mixUsSum.fetch_add(us, std::memory_order_relaxed);
        if (us > s_mixUsMax.load(std::memory_order_relaxed)) s_mixUsMax.store(us, std::memory_order_relaxed);
        // Wave 62b: the AI thread polls this counter (dspWaitMixed). The condition variable below is
        // left exactly as in Wave 61: a timed wait on it from the AI thread (62) lost the worker's
        // wake-up for good after its first timeout (pthread on Vita), and the sound stopped.
        s_mixDone.fetch_add(1, std::memory_order_release);
        {
            std::lock_guard<std::recursive_mutex> g(s_lock);
            push(DSP_YIELD, true);
        }
        {
            std::lock_guard<std::mutex> lk(s_axMu);
            s_axBusy = false;
        }
        s_axCv.notify_all();
    }
    return nullptr;
}

void enqueueAxJob(u32 addr, u32 size) {
    std::lock_guard<std::mutex> lk(s_axMu);
    if (!s_axStarted) {
        s_axStarted = true;
        pthread_t pt;
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, 256 * 1024);
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        pthread_create(&pt, &attr, dspWorkerThread, nullptr);
        pthread_attr_destroy(&attr);
    }
    s_axQueue.emplace_back(addr, size);
    s_mixQueued.fetch_add(1, std::memory_order_release);
    s_axCv.notify_one();
}

void waitDspIdle() {
    std::unique_lock<std::mutex> lk(s_axMu);
    s_axCv.wait(lk, [] { return s_axQueue.empty() && !s_axBusy; });
}
#endif
}  // namespace

#if defined(__vita__)
// Wave 62 (audio_dsp_sync): the AX frame callback sends the DSP the command list that mixes buffer
// B and, in the same interrupt, points the AI DMA at B. On the console the AI only starts B at the
// next 5 ms boundary, long after the DSP is done. The AI thread here sends the block right after
// the swap, while the Core 0 worker may still be mixing it: depending on who wins, the Vita got the
// new mix or the one from 10 ms before, and every switch between the two was a click. Returns the
// microseconds waited (0 = mix already done), or -1 if it was still running after maxUs.
int dspWaitMixed(u32 maxUs) {
    // Wave 62b: polls two counters with short sleeps (no condition variable, see the worker). The
    // sleeps also leave Core 0 to the worker, which has a lower priority than the AI thread.
    const u32 target = s_mixQueued.load(std::memory_order_acquire);
    if (s32(s_mixDone.load(std::memory_order_acquire) - target) >= 0) return 0;
    const u64 t0 = sceKernelGetProcessTimeWide();
    for (;;) {
        sceKernelDelayThread(50);
        const u64 waited = sceKernelGetProcessTimeWide() - t0;
        if (s32(s_mixDone.load(std::memory_order_acquire) - target) >= 0) return waited > 0 ? int(waited) : 1;
        if (waited >= maxUs) return -1;
    }
}
bool dspMixInFlight() {
    return s_mixDone.load(std::memory_order_acquire) != s_mixQueued.load(std::memory_order_acquire);
}
void dspTakeMixStats(u64& count, u64& usSum, u32& usMax) {
    count = s_mixCount.exchange(0, std::memory_order_relaxed);
    usSum = s_mixUsSum.exchange(0, std::memory_order_relaxed);
    usMax = s_mixUsMax.exchange(0, std::memory_order_relaxed);
}
#endif

namespace {

void romMail(u32 mail) {
    if (!s_romParam) {
        if ((mail & 0xFFFF0000) == 0x80F30000) s_romParam = mail;
        return;
    }
    const u32 param = s_romParam;
    s_romParam = 0;
    if (param == 0x80F3D001) {  // start PC: the microcode now runs
        s_mode = Mode::Ucode;
        log("[dsp] microcode started (entry %04X)\n", mail & 0xFFFF);
        push(DSP_INIT, true);
    }
}

void ucodeMail(u32 mail) {
    if (s_nextIsCmdlist) {
        s_nextIsCmdlist = false;
#if defined(__vita__)
        enqueueAxJob(mail, s_cmdlistSize);
#else
        axCommandList(mail, s_cmdlistSize);
        push(DSP_YIELD, true);
#endif
        return;
    }
    if ((mail & 0xFFFF0000) == 0xBABE0000) {
        s_cmdlistSize = mail & 0xFFFF;
        s_nextIsCmdlist = true;
    } else if (mail == MAIL_RESUME) {
        push(DSP_RESUME, true);
    } else if (mail == MAIL_RESET || mail == MAIL_NEW_UCODE) {
        s_mode = Mode::Rom;
        s_greeted = false;
    } else if (mail != MAIL_CONTINUE) {
        log("[dsp] unknown mail %08X\n", mail);
    }
}
}  // namespace

// Register access from mmio.cpp for 0xCC005000-0xCC00500B.
u32 dspRead16(u32 off) {
    std::lock_guard g(s_lock);
    switch (off) {
    case 0x5000: return mmioGet16(0x5000) & 0x7FFF;  // the mail is always taken at once
    case 0x5004:
        // The boot ROM greets whoever waits for it first after a reset (__OSInitAudioSystem, which
        // would have seen it on the console, is not run).
        if (s_toCpu.empty() && s_mode == Mode::Rom && !s_greeted) {
            s_greeted = true;
            s_toCpu.push_back(0x8071FEED);
        }
        return s_toCpu.empty() ? 0 : (0x8000 | (s_toCpu.front() >> 16));
    case 0x5006: {
        if (s_toCpu.empty()) return 0;
        const u32 lo = s_toCpu.front() & 0xFFFF;
        s_toCpu.pop_front();
        return lo;
    }
    case 0x500A: return mmioGet16(0x500A) & ~0x0801u;  // reset and boot-init done
    default: return mmioGet16(off);
    }
}

void dspWrite16(u32 off, u32 v) {
#if defined(__vita__)
    if (off == 0x500Au && (v & 1u)) {
        waitDspIdle();
    } else if (off == 0x5002u) {
        const u32 peekMail = (s_cpuHi.load(std::memory_order_relaxed) << 16) | (v & 0xFFFFu);
        if (peekMail == MAIL_RESET || peekMail == MAIL_NEW_UCODE) waitDspIdle();
    }
#endif
    std::lock_guard g(s_lock);
    switch (off) {
    case 0x5000:
#if defined(__vita__)
        s_cpuHi.store(v & 0xFFFF, std::memory_order_relaxed);
#else
        s_cpuHi = v & 0xFFFF;
#endif
        mmioSet16(0x5000, v | 0x8000);
        return;
    case 0x5002: {
#if defined(__vita__)
        const u32 hi = s_cpuHi.load(std::memory_order_relaxed);
#else
        const u32 hi = s_cpuHi;
#endif
        const u32 mail = hi << 16 | (v & 0xFFFF);
        mmioSet16(0x5002, v);
        mmioSet16(0x5000, hi & 0x7FFF);
        if (s_mode == Mode::Rom) romMail(mail);
        else ucodeMail(mail);
        return;
    }
    case 0x500A: {
        const u32 old = mmioGet16(0x500A);
        u32 nv = (old & 0x00A8 & ~v) | (v & ~0x00A8u);  // interrupt bits are write-1-to-clear
        if (v & 1) {                                    // reset: the boot ROM greets the CPU
            s_toCpu.clear();
            s_mode = Mode::Rom;
            s_romParam = 0;
            s_greeted = false;
            nv &= ~1u;
        }
        mmioSet16(0x500A, nv);
        return;
    }
    default: mmioSet16(off, v); return;
    }
}

}  // namespace rt
