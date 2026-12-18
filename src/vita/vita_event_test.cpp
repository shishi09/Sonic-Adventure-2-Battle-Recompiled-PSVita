// Wave 87: cutscene test mode, Vita side (see vita_event_test.h).
#include "vita/vita_event_test.h"

#include "runtime/interp.h"
#include "runtime/runtime.h"
#include "vita/vita_config.h"
#include "vita/vita_mpeg_fast.h"
#include "vita/vita_overlay.h"

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <vector>

namespace rt {

extern std::atomic<bool> g_relLinked[256];  // src/runtime/dispatch.cpp

namespace {
constexpr u32 kModEvent = 80;
constexpr const char* kReportPath = "ux0:data/sa2b/event_test.txt";  // kept across launches

struct GuestMem {
    u8 rd8(u32 a) const { return rt::rd8(a); }
    u32 rd32(u32 a) const { return rt::rd32(a); }
    void wr8(u32 a, u8 v) const { rt::wr8(a, v); }
    void wr32(u32 a, u32 v) const { rt::wr32(a, v); }
} s_guest;

std::atomic<int> s_mode{0}, s_cfgId{15};

// Core 1
EventTestPlayer s_player;
u32 s_seq = 0;

// Core 1 -> Core 0: change counter << 13 | run active 12 | skipped 11 | playing 10 | event number 0-9.
std::atomic<u32> s_token{0};

void publish() {
    const u32 id = s_player.current >= 0 ? u32(s_player.current) & 0x3FFu : 0x3FFu;
    s_token.store((++s_seq << 13) | (s_player.active ? 0x1000u : 0u) | (s_player.skipped ? 0x800u : 0u) |
                      (s_player.playing ? 0x400u : 0u) | id,
                  std::memory_order_release);
}

void onRelLink(u32 module, bool linked) {  // Core 1, inside OSLink / OSUnlink
    if (module != kModEvent) return;
    const int mode = s_mode.load(std::memory_order_relaxed);
    if (linked) {
        if (s_player.onLink(s_guest, mode, s_cfgId.load(std::memory_order_relaxed))) {
            log("[event] test mode %d: event %04d instead of the intro\n", mode, s_player.current);
            publish();
        }
    } else if (s_player.active) {
        s_player.onUnlink(s_guest, mode);
        publish();
    }
}

// Core 0
EventTestStats s_stats;
std::vector<EventTestStats> s_results;
bool s_counting = false;
MpegTotals s_mpegStart;  // Wave 89: video totals when the event began
u32 s_lastToken = 0, s_windowToken = 0;
int s_toastId = -1;
bool s_toastPlayed = true;  // false: that event is loading, nothing of it was shown yet

void report(const char* line) {
    log("[event] %s", line);
    if (std::FILE* f = std::fopen(kReportPath, "a")) {
        std::fputs(line, f);
        std::fclose(f);
    }
}

void closeEvent(const char* how) {
    if (!s_counting) return;
    s_counting = false;
    const EventTestStats& s = s_stats;
    if (s.frames < 2) return;
    const float w = s.windows ? float(s.windows) : 1.f;
    char b[400];
    std::snprintf(b, sizeof(b),
                  "%04d %-7s %5.1f s | avg %.1f fps, lowest %.1f at %u:%02u, %u/%u slices under 29 | late frames %u, "
                  "longest %.0f ms at %u:%02u | core2 %.1f ms (max %.1f), core1 %.0f%% (max %.0f%%), core0 max %.1f ms, "
                  "gpu max %.1f ms, draw data max %.0f KB (%u windows)\n",
                  s.id, how, s.seconds(), s.avgFps(), double(s.minFps), s.minAtS / 60u, s.minAtS % 60u, s.lowSlices,
                  s.slices, s.lateFrames, double(s.longestUs) / 1000.0, s.longestAtS / 60u, s.longestAtS % 60u,
                  double(s.prepSum / w), double(s.prepMax), double(s.c1Sum / w), double(s.c1Max), double(s.renMax),
                  double(s.gpuMax), double(s.kbMax), s.windows);
    report(b);
    // Wave 89: "fps" above counts screens; in a video the same picture can be shown several times.
    const MpegTotals v = vitaMpegTotals() - s_mpegStart;
    if (v.shown) {
        auto ms = [](u32 us, u32 n) { return n ? double(us) / 1000.0 / double(n) : 0.0; };
        std::snprintf(b, sizeof(b),
                      "     video: %.1f real pictures/s (%u shown, %u late gaps) | decoded I %u x %.1f ms, P %u x %.1f ms, "
                      "B %u x %.1f ms, colours %.1f ms | Core 2 did %.0f%% of the pixels\n",
                      double(v.shown) / s.seconds(), v.shown, v.lateGaps, v.pictures[1], ms(v.decodeUs[1], v.pictures[1]),
                      v.pictures[2], ms(v.decodeUs[2], v.pictures[2]), v.pictures[3], ms(v.decodeUs[3], v.pictures[3]),
                      ms(v.convertUs, v.shown), v.jobs ? 100.0 * double(v.helped) / double(v.jobs) : 0.0);
        report(b);
    }
    s_results.push_back(s);
}

void summary() {
    if (s_results.size() > 1) {
        std::vector<const EventTestStats*> slow;
        for (const EventTestStats& s : s_results)
            if (s.lowSlices) slow.push_back(&s);
        std::sort(slow.begin(), slow.end(), [](const EventTestStats* a, const EventTestStats* b) {
            return u64(a->lowSlices) * b->slices > u64(b->lowSlices) * a->slices;
        });
        char b[160];
        std::snprintf(b, sizeof(b), "summary: %u events, %u with a slow part (worst first)\n", unsigned(s_results.size()),
                      unsigned(slow.size()));
        report(b);
        for (const EventTestStats* s : slow) {
            std::snprintf(b, sizeof(b), "  %04d: slow %.0f%% of the time, avg %.1f fps, lowest %.1f\n", s->id,
                          100.0 * double(s->lowSlices) / double(s->slices), s->avgFps(), double(s->minFps));
            report(b);
        }
    }
    s_results.clear();
}
}  // namespace

void vitaEventTestApply(const VitaConfig& cfg) {
    s_mode.store(cfg.eventTest, std::memory_order_relaxed);
    s_cfgId.store(cfg.eventTestId, std::memory_order_relaxed);
}

void vitaEventTestInit(const VitaConfig& cfg) {
    vitaEventTestApply(cfg);
    g_relLinkHook = onRelLink;
    log("[vita] event_test=%d event_test_id=%04d\n", cfg.eventTest, cfg.eventTestId);
    if (cfg.eventTest) {
        char b[160];
        std::snprintf(b, sizeof(b), "--- launch: mode %d from %04d, %dx%d, %d MHz asked\n", cfg.eventTest,
                      cfg.eventTestId, cfg.renderWidth, cfg.renderHeight, cfg.cpuClockMhz);
        report(b);
    }
}

void vitaEventTestStep() {
    if (!s_player.active || !g_relLinked[kModEvent].load(std::memory_order_relaxed)) return;
    const u32 bss = g_relBase[kModEvent][6];
    if (bss < 0x80000000u || bss > 0x817F0000u) return;
    const int before = s_player.played;
    if (s_player.step(s_guest, bss, s_mode.load(std::memory_order_relaxed), s_cfgId.load(std::memory_order_relaxed)))
        publish();
    if (s_player.played != before) log("[event] loading %04d (number %d of this run)\n", s_player.current, s_player.played);
}

void vitaEventTestFrame(uint64_t swapUs) {
    const u32 token = s_token.load(std::memory_order_acquire);
    if (token != s_lastToken) {
        s_lastToken = token;
        const int id = int(token & 0x3FFu);
        closeEvent((token & 0x800u) ? "skipped" : "end");
        // The game drops a cutscene it has no memory for (0100406C returns -2): say so in the report.
        if (!s_toastPlayed && (!(token & 0x1000u) || id != s_toastId)) {
            char b[96];
            std::snprintf(b, sizeof(b), "%04d NOT PLAYED (the game could not load it)\n", s_toastId);
            report(b);
            s_toastPlayed = true;
        }
        if (!(token & 0x1000u)) {
            summary();
            s_toastId = -1;
        } else {
            if (id != s_toastId) {
                s_toastId = id;
                s_toastPlayed = false;
                vitaOverlayEventToast(id);
            }
            if (token & 0x400u) {
                s_toastPlayed = true;
                s_stats.begin(id, swapUs);
                s_mpegStart = vitaMpegTotals();
                s_counting = true;
            }
        }
        return;
    }
    if (s_counting) s_stats.frame(swapUs);
}

void vitaEventTestWindow(float prepMs, float core1Pct, float renMs, float gpuMs, float drawKb) {
    // Only windows that began and ended inside the same event (no loading, no other scene).
    if (s_counting && s_windowToken == s_lastToken) s_stats.window(prepMs, core1Pct, renMs, gpuMs, drawKb);
    s_windowToken = s_lastToken;
}

void vitaEventTestFlushAtExit() {
    closeEvent("quit");
    summary();
}

}  // namespace rt
