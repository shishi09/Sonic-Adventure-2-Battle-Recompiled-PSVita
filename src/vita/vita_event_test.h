#pragma once
// Wave 87: cutscene test mode (config.ini event_test / event_test_id, SELECT + L/R menu, VIDEO tab).
// The boot intro is replaced by any cutscene, or by all the 3D ones in a row, and each one gets a
// speed report. Off by default. Nothing here depends on the Vita: tools/vita/tests/test_w87.cpp.
#include <cstdint>

namespace rt {

// ---- The game side (eventD.rel, module 80) ----
// eventD plays the list of 4 event numbers at kEvList (-1 = end). Its index (bss + 0x13A0) goes up by one
// when an event starts loading; when the event is over, the game reads the next entry. At the end of the
// list, the FIRST entry decides what follows: 360 (the boot intro) goes to the title screen without the
// "save your game?" step of the story cutscenes.
inline constexpr uint32_t kEvList = 0x801F5958u;
inline constexpr uint32_t kEvSeen = 0x801E4E50u;      // times each event was watched (part of the save data)
inline constexpr uint32_t kEvSeenCount = 612u;        // up to the story number at 801E50B4
inline constexpr uint32_t kEvBssState = 0x0D94u;      // player state: 3 = the event plays, 4 = it is closed
inline constexpr uint32_t kEvBssEnded = 0x1398u;      // 1 = it reached its end (0 in state 4: skipped)
inline constexpr uint32_t kEvBssIndex = 0x13A0u;
inline constexpr int kEvIntro = 360, kEvIntroVoice = 361;  // the game turns 360 into 361 by itself

// The cutscenes on the disc that the game's own "SELECT EVENT" screen lists (docs/debug_event_select.png;
// its 0499 is left out, the disc has no such file). The first kEventCount3d are 3D, the others are videos.
inline constexpr int kEventIds[] = {
    0, 2, 3, 4, 5, 6, 11, 14, 15, 16, 17, 19, 21, 22, 24, 25, 26, 27, 28,
    100, 101, 102, 103, 105, 106, 107, 109, 111, 112, 113, 116, 118, 119, 120, 122, 123, 124, 126, 127, 128,
    129, 130, 131, 200, 201, 203, 204, 205, 206, 207, 208, 210, 211, 350, 360, 361,
    409, 411, 420, 428, 429, 430, 524, 532, 602, 609};
inline constexpr int kEventCount = int(sizeof(kEventIds) / sizeof(kEventIds[0]));
inline constexpr int kEventCount3d = 56;

inline int eventTestIndex(int id) {  // position in the table, -1 = not a cutscene of the disc
    for (int i = 0; i < kEventCount; i++)
        if (kEventIds[i] == id) return i;
    return -1;
}
inline int eventTestStep(int id, int dir) {  // menu: previous / next number, wraps around
    const int i = eventTestIndex(id);
    if (i < 0) return kEventIds[0];
    return kEventIds[(i + (dir < 0 ? kEventCount - 1 : 1)) % kEventCount];
}
inline int eventTestAfter(int id) {  // mode 2: the next 3D cutscene, -1 = that was the last one
    int i = eventTestIndex(id);
    if (i < 0 || i >= kEventCount3d) return -1;
    if (++i < kEventCount3d && kEventIds[i] == kEvIntro) i++;  // same scene as 361
    return i < kEventCount3d ? kEventIds[i] : -1;
}

// Keeps the game's list fed. All calls on the game thread. Mem: rd8/wr8/rd32/wr32 on guest addresses.
// Entry 0 stays 360 (see above) and the index is held at 1, so entry 1 is always "the next one".
struct EventTestPlayer {
    bool active = false;
    int chainDoneId = -1;    // mode 2 went through from this number: the next intro is the real one
    int current = -1;        // event loading or playing
    int played = 0;          // events started in this run
    int cfgAtStart = -1;     // menu number when the current event started
    bool playing = false, skipped = false;
    uint8_t seen[kEvSeenCount] = {};

    // eventD was just linked. mode: 1 = one event, 2 = from this one to the last 3D one.
    template <class Mem>
    bool onLink(Mem& m, int mode, int id) {
        active = false;
        const int first = int(m.rd32(kEvList));
        if (mode != 2) chainDoneId = -1;
        if (mode <= 0 || chainDoneId == id || eventTestIndex(id) < 0) return false;
        if (first != kEvIntro && first != kEvIntroVoice) return false;  // a story cutscene: hands off
        for (uint32_t i = 0; i < kEvSeenCount; i++) seen[i] = m.rd8(kEvSeen + i);
        m.wr32(kEvList, uint32_t(id));
        for (uint32_t i = 1; i < 4; i++) m.wr32(kEvList + i * 4, 0xFFFFFFFFu);
        active = true;
        current = id, cfgAtStart = id, played = 0;
        playing = skipped = false;
        return true;
    }
    int next(int mode, int cfgId) const {
        if (mode <= 0) return -1;
        if (cfgId != cfgAtStart && eventTestIndex(cfgId) >= 0) return cfgId;  // number changed in the menu
        return mode == 2 ? eventTestAfter(current) : -1;
    }
    // Once per game step while eventD is linked. Returns true when current / playing / skipped changed.
    template <class Mem>
    bool step(Mem& m, uint32_t bss, int mode, int cfgId) {
        if (!active) return false;
        const uint32_t index = m.rd32(bss + kEvBssIndex);
        const uint32_t state = m.rd32(bss + kEvBssState);
        bool changed = false;
        if (index == (played == 0 ? 1u : 2u)) {  // the game took an entry: that event starts loading
            current = int(m.rd32(kEvList + (index - 1u) * 4u));
            played++;
            cfgAtStart = cfgId;
            playing = skipped = false;
            changed = true;
            m.wr32(kEvList, uint32_t(kEvIntro));
            m.wr32(bss + kEvBssIndex, 1u);
        }
        if (played == 0) return changed;
        // State 5 (then index 0): the game goes back one entry to play the current event again.
        m.wr32(kEvList, uint32_t(state == 5u || index == 0u ? current : kEvIntro));
        m.wr32(kEvList + 4u, uint32_t(next(mode, cfgId)));
        // The videos (400 and up) have no state 3: they count from their start to the next one.
        const bool nowPlaying = current >= 400 || state == 3u;
        if (nowPlaying != playing) {
            playing = nowPlaying;
            skipped = !playing && state == 4u && m.rd32(bss + kEvBssEnded) == 0u;
            changed = true;
        }
        return changed;
    }
    // eventD was unlinked: the "watched" counters go back to what they were.
    template <class Mem>
    void onUnlink(Mem& m, int mode) {
        if (!active) return;
        for (uint32_t i = 0; i < kEvSeenCount; i++) m.wr8(kEvSeen + i, seen[i]);
        if (mode == 2) chainDoneId = cfgAtStart;
        active = playing = false;
        current = -1;
    }
};

// ---- Speed of one event (Core 0, at each displayed frame) ----
struct EventTestStats {
    static constexpr uint64_t kSliceUs = 2000000u;  // the lowest fps is measured over slices of 2 s
    int id = -1;
    uint64_t startUs = 0, lastUs = 0, sliceUs = 0;
    uint32_t frames = 0, sliceFrames = 0, slices = 0, lowSlices = 0;  // low: under 29 fps
    uint32_t lateFrames = 0;                                          // shown for 3 vblanks or more
    uint32_t longestUs = 0, longestAtS = 0;
    float minFps = 0.f;
    uint32_t minAtS = 0;
    // From the [prof] windows that fall entirely inside the event.
    uint32_t windows = 0;
    float prepSum = 0.f, prepMax = 0.f, c1Sum = 0.f, c1Max = 0.f, renMax = 0.f, gpuMax = 0.f, kbMax = 0.f;

    void begin(int eventId, uint64_t us) {
        *this = EventTestStats{};
        id = eventId;
        startUs = lastUs = sliceUs = us;
    }
    void frame(uint64_t us) {
        const uint32_t dt = uint32_t(us - lastUs);
        lastUs = us;
        frames++, sliceFrames++;
        if (dt > 41700u) lateFrames++;  // 2.5 vblanks
        if (dt > longestUs) longestUs = dt, longestAtS = uint32_t((us - startUs) / 1000000u);
        if (us - sliceUs >= kSliceUs) {
            const float fps = float(double(sliceFrames) * 1e6 / double(us - sliceUs));
            slices++;
            if (fps < 29.f) lowSlices++;
            if (slices == 1 || fps < minFps) minFps = fps, minAtS = uint32_t((sliceUs - startUs) / 1000000u);
            sliceUs = us, sliceFrames = 0;
        }
    }
    void window(float prepMs, float core1Pct, float renMs, float gpuMs, float drawKb) {
        windows++;
        prepSum += prepMs, c1Sum += core1Pct;
        if (prepMs > prepMax) prepMax = prepMs;
        if (core1Pct > c1Max) c1Max = core1Pct;
        if (renMs > renMax) renMax = renMs;
        if (gpuMs > gpuMax) gpuMax = gpuMs;
        if (drawKb > kbMax) kbMax = drawKb;
    }
    double seconds() const { return double(lastUs - startUs) * 1e-6; }
    double avgFps() const { return lastUs > startUs ? double(frames) / seconds() : 0.0; }
};

// ---- Vita side (vita_event_test.cpp) ----
struct VitaConfig;
void vitaEventTestInit(const VitaConfig& cfg);    // before the game starts
void vitaEventTestApply(const VitaConfig& cfg);   // menu change
void vitaEventTestStep();                         // game thread, once per game step
void vitaEventTestFrame(uint64_t swapUs);         // Core 0, after each displayed frame
void vitaEventTestWindow(float prepMs, float core1Pct, float renMs, float gpuMs, float drawKb);  // Core 0
void vitaEventTestFlushAtExit();                  // Core 0, the game quits during a cutscene

}  // namespace rt
