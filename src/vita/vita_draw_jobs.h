#pragma once
// Wave 91: Core 2 hands the copies of cached vertices (display lists, Chunk meshes) to Core 0.
// One producer (the Core 2 draw thread), one helper. Where a vertex goes is decided by the producer
// before the job is handed over, so the order the jobs run in cannot change the result. The producer
// takes jobs itself when the ring is full or at join(): a busy Core 0 only costs its help.
// Nothing here depends on the Vita (tools/vita/tests/test_w91.cpp runs it on two Mac threads).
#include <atomic>
#include <cstdint>

#include "vita/vita_lit_bake.h"

namespace rt {

template <class V>
struct CopyJobs {
    static constexpr uint32_t kJobs = 64u;   // power of two
    static constexpr uint32_t kWakeAt = 12u; // a wake-up is a system call: group them
    struct Job {
        V* dst;
        const V* src;
        uint32_t count;
        bool transform;
        bool lit;       // Wave 96: transform and light (vita_lit_bake.h)
        float mv[16];
        LitBake bake;
    };
    Job jobs[kJobs];
    std::atomic<uint32_t> busy[kJobs] = {};  // handed over and not finished
    std::atomic<uint32_t> published{0}, claimed{0};
    std::atomic<uint32_t> asleep{1};         // the helper waits for wake()
    std::atomic<uint32_t> total{0}, helped{0};
    void (*run)(const Job&) = nullptr;
    void (*wake)() = nullptr;
    void (*relax)(uint32_t turn) = nullptr;
    bool on = false;

    bool runOne() {
        uint32_t c = claimed.load(std::memory_order_relaxed);
        do {
            if (int32_t(published.load(std::memory_order_acquire) - c) <= 0) return false;
        } while (!claimed.compare_exchange_weak(c, c + 1u, std::memory_order_acq_rel, std::memory_order_relaxed));
        run(jobs[c % kJobs]);
        busy[c % kJobs].store(0u, std::memory_order_release);
        return true;
    }

    // ---- Producer ----
    void waitSlot(std::atomic<uint32_t>& b) {
        for (uint32_t turn = 0; b.load(std::memory_order_acquire); turn++)
            if (!runOne()) relax(turn);
    }
    void push(V* dst, const V* src, uint32_t count, const float* mv, const LitBake* bake = nullptr) {
        const uint32_t p = published.load(std::memory_order_relaxed);
        waitSlot(busy[p % kJobs]);
        Job& j = jobs[p % kJobs];
        j.dst = dst;
        j.src = src;
        j.count = count;
        j.transform = mv != nullptr;
        if (mv)
            for (int i = 0; i < 16; i++) j.mv[i] = mv[i];
        j.lit = bake != nullptr;
        if (bake) j.bake = *bake;
        busy[p % kJobs].store(1u, std::memory_order_relaxed);
        published.store(p + 1u, std::memory_order_release);
        total.store(total.load(std::memory_order_relaxed) + 1u, std::memory_order_relaxed);
        if (p + 1u - claimed.load(std::memory_order_relaxed) >= kWakeAt && asleep.load(std::memory_order_relaxed) &&
            asleep.exchange(0u, std::memory_order_acq_rel))
            wake();
    }
    // Every job handed over is finished: the vertices can be read, their buffer moved, the cached
    // source rewritten.
    void join() {
        while (runOne()) {}
        for (auto& b : busy) waitSlot(b);
    }
    bool idle() const {
        for (const auto& b : busy)
            if (b.load(std::memory_order_relaxed)) return false;
        return true;
    }

    // ---- Helper, after each wake-up ----
    void help() {
        uint32_t n = 0;
        while (runOne()) n++;
        // A job published after the last look and before this store waits for the next wake-up or for
        // the producer: never lost, join() takes it.
        asleep.store(1u, std::memory_order_release);
        if (n) helped.fetch_add(n, std::memory_order_relaxed);
    }
};

}  // namespace rt
