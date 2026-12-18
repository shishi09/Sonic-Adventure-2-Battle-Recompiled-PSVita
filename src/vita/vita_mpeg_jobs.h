#pragma once
// Wave 90: hands the macroblock jobs of vita_mpeg_slice.h to a second core. One producer (the thread
// that reads the bitstream) and one helper. The producer never waits for a helper that has not
// started: it takes the jobs itself, so a busy second core costs nothing but its help.
// Nothing here depends on the Vita (tools/vita/tests/test_w90.cpp runs it on two Mac threads).
#include "vita/vita_mpeg_slice.h"

#include <atomic>

namespace rt::mpegslice {

struct Queue {
    static constexpr u32 kJobs = 12u;
    Job jobs[kJobs];
    std::atomic<u32> busy[kJobs] = {};  // handed over and not finished
    std::atomic<u32> published{0}, claimed{0}, helped{0};
    // One more piece of work for either side (half of the colours).
    void (*extraFn)(void*) = nullptr;
    void* extraArg = nullptr;
    std::atomic<u32> extra{0};  // 1 waiting, 2 running, 0 done
    void (*wake)() = nullptr;
    void (*relax)(u32 turn) = nullptr;

    bool runOne() {
        u32 c = claimed.load(std::memory_order_relaxed);
        do {
            if (s32(published.load(std::memory_order_acquire) - c) <= 0) return false;
        } while (!claimed.compare_exchange_weak(c, c + 1u, std::memory_order_acq_rel, std::memory_order_relaxed));
        reconstruct(jobs[c % kJobs]);
        busy[c % kJobs].store(0u, std::memory_order_release);
        return true;
    }
    bool runExtra() {
        u32 one = 1u;
        if (!extra.compare_exchange_strong(one, 2u, std::memory_order_acq_rel)) return false;
        extraFn(extraArg);
        extra.store(0u, std::memory_order_release);
        return true;
    }
    // Helper, after each wake-up. Wake-ups for work the producer took meanwhile find nothing.
    void help() {
        if (runExtra()) return;
        if (runOne()) helped.fetch_add(1u, std::memory_order_relaxed);
    }
    void waitFor(std::atomic<u32>& flag) {
        for (u32 turn = 0; flag.load(std::memory_order_acquire); turn++)
            if (!runOne()) relax(turn);
    }
    void split(void (*fn)(void*), void* arg) {
        extraFn = fn, extraArg = arg;
        extra.store(1u, std::memory_order_release);
        wake();
    }
    void joinSplit() {
        if (!runExtra())
            for (u32 turn = 0; extra.load(std::memory_order_acquire); turn++) relax(turn);
    }
};

// Sink of parse(). `poll` runs between two jobs on the producer's side.
template <class Poll>
struct QueueSink {
    Queue& q;
    const bool shared;  // false: everything on this core
    Poll poll;
    u32 jobs = 0;

    Job* slot() { return &q.jobs[q.published.load(std::memory_order_relaxed) % Queue::kJobs]; }
    Job* begin() { return slot(); }
    Job* next(Job* full) {
        jobs++;
        if (!shared) {
            reconstruct(*full);
            poll();
            return full;
        }
        hand(full);
        poll();
        q.waitFor(q.busy[u32(slot() - q.jobs)]);
        return slot();
    }
    void last(Job* full) {
        if (full->mbs) {
            jobs++;
            if (!shared) reconstruct(*full);
            else hand(full);
        }
        if (!shared) return;
        while (q.runOne()) {}
        for (auto& b : q.busy) q.waitFor(b);
    }

private:
    void hand(Job* full) {
        q.busy[u32(full - q.jobs)].store(1u, std::memory_order_relaxed);
        q.published.fetch_add(1u, std::memory_order_release);
        q.wake();
    }
};

}  // namespace rt::mpegslice
