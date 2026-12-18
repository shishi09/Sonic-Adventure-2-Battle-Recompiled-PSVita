// Wave 87 self-test: EventTestPlayer (src/vita/vita_event_test.h) against the game's own translated
// eventD code. Only the functions it calls are stubs (loading, drawing, sound): they return 0, except
// the "has the event ended?" test, which the scenario answers.
#include "draw_test_host.h"
#include "vita/vita_event_test.h"

namespace rt {
static constexpr u32 kSec1 = 0x80BC1088u;  // where the game loads eventD (same addresses as on the Vita)
static u32 s_bss, s_endAfter = 5, s_steps3 = 0;
static u32 s_fileOk = 64;
static int s_saveScreen = 0, s_scriptNext = 0;
static u32 bssRd(u32 o) { return rd32_m(g_mem, s_bss + o); }
static void stub(Ctx& c) {
    const u32 at = c.lr - kSec1;
    if (at == 0x4080u || at == 0x4F54u) return;  // register save / restore helpers
    c.r[3] = at > 0x4970u && at < 0x4E20u ? s_fileOk : 0u;  // file buffers and sizes (0 = no memory left)
    if (at == 0x9588u && ++s_steps3 >= s_endAfter) c.r[3] = 1, s_steps3 = 0;  // end of the timeline
    if (at == 0x96BCu) wr32_m(g_mem, s_bss + 0x1398u, 0);                      // end of the closing fade
    if (at == 0x97E0u) s_saveScreen++;                                        // state 7: "save your game?"
    if (at == 0x9760u || at == 0x9768u || at == 0x9840u) s_scriptNext++;
}
static void m80_0100406C(Ctx& __restrict c);
static void m80_01009018(Ctx& __restrict c);
#define call(x) lr = (x), std::abort()  // (only a wrong switch value gets there)
#include "event.inc"
#undef call
}  // namespace rt
using namespace rt;

struct Mem {
    u8 rd8(u32 a) { return rt::rd8_m(g_mem, a); }
    u32 rd32(u32 a) { return rd32_m(g_mem, a); }
    void wr8(u32 a, u8 v) { wr8_m(g_mem, a, v); }
    void wr32(u32 a, u32 v) { wr32_m(g_mem, a, v); }
} mem;

static std::vector<u8> s_rel;
static u32 relBe(size_t o) { return loadBe32(s_rel.data() + o); }
static void loadRel() {
    const u32 nsec = relBe(0x0C), so = relBe(0x10);
    static const u32 bases[7] = {0, kSec1, 0x80BD2F88u, 0x80BD2F8Cu, 0x80BD2F90u, 0x80BD33E0u, 0x80BEB560u};
    for (u32 s = 1; s < 7 && s < nsec; s++) {
        const u32 off = relBe(so + s * 8) & ~1u, size = relBe(so + s * 8 + 4);
        g_relBase[80][s] = bases[s];
        for (u32 i = 0; i < size; i++) wr8_m(g_mem, bases[s] + i, off ? s_rel[off + i] : 0);
    }
    s_bss = bases[6];
    for (u32 k = 0; k < relBe(0x2C) / 8; k++) {  // only 32-bit address words matter here
        const u32 mod = relBe(relBe(0x28) + k * 8);
        u32 o = relBe(relBe(0x28) + k * 8 + 4), sec = 0, pos = 0;
        for (;; o += 8) {
            const u32 d = loadBe16(&s_rel[o]), t = s_rel[o + 2], s = s_rel[o + 3], a = relBe(o + 4);
            if (t == 203) break;
            if (t == 202) { sec = s, pos = 0; continue; }
            pos += d;
            if (t == 1 && sec > 1) wr32_m(g_mem, bases[sec] + pos, mod == 80 ? bases[s] + a : a);
        }
    }
}

static int s_fail = 0;
static void check(bool ok, const char* what) {
    std::printf("%-78s %s\n", what, ok ? "OK" : "FAIL");
    if (!ok) s_fail++;
}

struct Run {
    std::vector<int> started, loaded;
    std::vector<bool> skipped;
    bool finished = false, seenRestored = false;
    int steps = 0;
};
// One boot: the intro list is set, eventD links, the game loop runs until the player leaves eventD.
static Run play(EventTestPlayer& p, int mode, int id, const std::vector<std::pair<int, int>>& script = {},
                u32 firstEntry = 360, int retryAt = -1) {
    // script: (event, action): 1 = press START, >= 1000 = menu number changed to action - 1000, then START
    Run r;
    std::memset(g_mem, 0, 0x01800000);
    loadRel();
    s_saveScreen = s_scriptNext = 0, s_steps3 = 0;
    for (u32 i = 0; i < kEvSeenCount; i++) wr8_m(g_mem, kEvSeen + i, u8(i * 7));
    wr8_m(g_mem, 0x801E50D4u, 5);          // story 5: the boot
    wr32_m(g_mem, 0x801E55D8u, 0x80A00000u);  // pad of player 1
    wr32_m(g_mem, kEvList, firstEntry);
    for (u32 i = 1; i < 4; i++) wr32_m(g_mem, kEvList + i * 4, ~0u);
    const bool on = p.onLink(mem, mode, id);
    Ctx c{};
    int cfgId = id;
    bool retried = false;
    for (r.steps = 0; r.steps < 200000; r.steps++) {
        wr32_m(g_mem, 0x80A00010u, 0);
        if (on) {
            const int before = p.played;
            p.step(mem, s_bss, mode, cfgId);
            if (p.played != before) r.started.push_back(p.current);
            if (p.playing) {
                for (auto& [ev, act] : script)
                    if (ev == p.current) {
                        if (act >= 1000) cfgId = act - 1000;
                        wr32_m(g_mem, 0x80A00010u, 8);  // START
                        wr8_m(g_mem, 0x801CC16Au, 1);
                    }
                if (p.current == retryAt && !retried) {  // the game's own "play it again" path
                    retried = true;
                    wr32_m(g_mem, 0x801CC254u, 1);
                }
            }
        }
        c = Ctx{};
        c.r[1] = 0x80AF0000u;
        c.r[13] = 0x801B8000u;
        const u32 stBefore = bssRd(kEvBssState);
        m80_01009018(c);
        const int ev = s32(bssRd(0x14B4u));
        if (stBefore == 0 && ev >= 0 && (ev >= 400 || bssRd(kEvBssState) == 1u)) r.loaded.push_back(ev);
        if (std::getenv("W87_TRACE")) std::printf("   st %u->%u idx %u D74 %d ev %d list %d %d r3 %d\n", stBefore, bssRd(0xD94), bssRd(0x13A0), bssRd(0xD74), ev, s32(rd32_m(g_mem, kEvList)), s32(rd32_m(g_mem, kEvList + 4)), s32(c.r[3]));
        if (bssRd(kEvBssState) == 7u) s_saveScreen++;
        if (c.r[3] == 1u || s_saveScreen) { r.finished = true; break; }
    }
    if (on) p.onUnlink(mem, mode);
    r.seenRestored = true;
    for (u32 i = 0; i < kEvSeenCount; i++) r.seenRestored &= rd8_m(g_mem, kEvSeen + i) == u8(i * 7);
    return r;
}

int main() {
    g_mem = static_cast<u8*>(std::calloc(1, 0x02800000));
    if (std::FILE* f = std::fopen("orig/rel/eventD.rel", "rb")) {
        s_rel.resize(1 << 20);
        s_rel.resize(std::fread(s_rel.data(), 1, s_rel.size(), f));
        std::fclose(f);
    } else return std::printf("orig/rel/eventD.rel missing\n"), 1;

    check(kEventCount == 66 && eventTestIndex(361) == kEventCount3d - 1, "66 cutscenes, 361 is the last 3D one");
    check(eventTestStep(0, -1) == 609 && eventTestStep(609, 1) == 0 && eventTestStep(28, 1) == 100, "menu wraps around");

    { EventTestPlayer p;
      Run r = play(p, 0, 25);
      check(r.finished && r.loaded == std::vector<int>{360} && s_saveScreen == 0, "off: the normal intro, then the title"); }
    { EventTestPlayer p;
      Run r = play(p, 1, 25);
      check(r.finished && r.loaded == std::vector<int>{25}, "one: 0025 plays instead of the intro, then it ends");
      check(s_saveScreen == 0 && s_scriptNext == 1, "one: same way out as the intro (no save question)");
      check(r.seenRestored, "one: 'watched' counters restored");
      r = play(p, 1, 25);
      check(r.loaded == std::vector<int>{25}, "one: works again at the next intro"); }
    { EventTestPlayer p;
      Run r = play(p, 1, 28);
      check(r.loaded == std::vector<int>{28} && s_saveScreen == 0 && s_scriptNext == 1, "one: 0028 (special ending in the game) leaves normally"); }
    { EventTestPlayer p;
      Run r = play(p, 2, 0);
      std::vector<int> want;
      for (int i = 0; i < kEventCount3d; i++) if (kEventIds[i] != 360) want.push_back(kEventIds[i]);
      std::printf("   chain: %zu events started, %zu loaded, %d steps\n", r.started.size(), r.loaded.size(), r.steps);
      check(r.finished && r.loaded == want && r.started == want, "all: the 55 different 3D cutscenes, in order, once each");
      check(s_saveScreen == 0 && s_scriptNext == 1 && r.seenRestored, "all: title screen at the end, counters restored");
      r = play(p, 2, 0);
      check(r.loaded == std::vector<int>{360}, "all: the next intro is the real one"); }
    { EventTestPlayer p;
      s_fileOk = 0;
      Run r = play(p, 2, 205);
      s_fileOk = 64;
      check(r.finished && r.started.size() == 8 && s_saveScreen == 0, "all: no memory left for a cutscene: passed over, no lock-up"); }
    { EventTestPlayer p;
      Run r = play(p, 2, 350, {{350, 1}});
      check(r.loaded == (std::vector<int>{350, 361}), "all: START goes to the next cutscene"); }
    { EventTestPlayer p;
      Run r = play(p, 1, 15, {{15, 1025}});
      check(r.loaded == (std::vector<int>{15, 25}), "one: number changed in the menu + START plays that one"); }
    { EventTestPlayer p;
      Run r = play(p, 1, 409);
      check(r.finished && r.loaded == std::vector<int>{409}, "one: a video event"); }
    { EventTestPlayer p;
      Run r = play(p, 1, 25, {}, 15);
      check(r.loaded == std::vector<int>{15} && !p.active, "a story cutscene is never replaced"); }
    { EventTestPlayer p;
      Run r = play(p, 1, 25, {}, 360, 25);
      std::printf("   retry: loaded"); for (int e : r.loaded) std::printf(" %d", e); std::printf("\n");
      check(r.finished && r.loaded == (std::vector<int>{25, 25}), "the game's own 'play again' path keeps the same cutscene"); }

    { EventTestStats s;
      s.begin(15, 1000);
      u64 t = 1000;
      for (int i = 0; i < 300; i++) s.frame(t += 33367);
      for (int i = 0; i < 100; i++) s.frame(t += (i & 1) ? 33367 : 50050);
      for (int i = 0; i < 300; i++) s.frame(t += 33367);
      std::printf("   stats: avg %.2f lowest %.2f at %u s, %u/%u low, late %u\n", s.avgFps(), s.minFps, s.minAtS, s.lowSlices, s.slices, s.lateFrames);
      check(s.lateFrames == 50 && s.minFps > 23.f && s.minFps < 25.f && s.minAtS >= 10 && s.minAtS <= 14 && s.lowSlices >= 2 && s.lowSlices <= 3,
            "speed report: a 4 s dip to 24 fps is found at the right time"); }
    std::printf(s_fail ? "W87: %d FAILED\n" : "W87 ALL OK\n", s_fail);
    return s_fail != 0;
}
