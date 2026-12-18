// PS Vita timing, SceCtrl GameCube pad mapping, and disabled PC-only stubs.
// Real GX -> vitaGL lives in src/vita/vita_gx.cpp; real SceAudio lives in src/vita/vita_audio.cpp.
#include "runtime/interp.h"
#include "runtime/runtime.h"
#include "vita/vita_config.h"
#include "vita/vita_controls.h"
#include "vita/vita_event_fix.h"
#include "vita/vita_event_test.h"
#include "vita/vita_gx.h"

#include <psp2/ctrl.h>
#include <psp2/kernel/threadmgr.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace rt {

extern std::atomic<bool> g_relLinked[256];  // src/runtime/dispatch.cpp

// Guarantee Vita button bit constants in vita_controls.h match VitaSDK headers exactly.
static_assert(kVitaSelect   == SCE_CTRL_SELECT,   "kVitaSelect mismatch");
static_assert(kVitaStart    == SCE_CTRL_START,    "kVitaStart mismatch");
static_assert(kVitaUp       == SCE_CTRL_UP,       "kVitaUp mismatch");
static_assert(kVitaRight    == SCE_CTRL_RIGHT,    "kVitaRight mismatch");
static_assert(kVitaDown     == SCE_CTRL_DOWN,     "kVitaDown mismatch");
static_assert(kVitaLeft     == SCE_CTRL_LEFT,     "kVitaLeft mismatch");
static_assert(kVitaL        == SCE_CTRL_LTRIGGER, "kVitaL mismatch");
static_assert(kVitaR        == SCE_CTRL_RTRIGGER, "kVitaR mismatch");
static_assert(kVitaTriangle == SCE_CTRL_TRIANGLE, "kVitaTriangle mismatch");
static_assert(kVitaCircle   == SCE_CTRL_CIRCLE,   "kVitaCircle mismatch");
static_assert(kVitaCross    == SCE_CTRL_CROSS,    "kVitaCross mismatch");
static_assert(kVitaSquare   == SCE_CTRL_SQUARE,   "kVitaSquare mismatch");

// ---- Timing ----
void hostTimingInit() {}
void hostThreadTimeCritical() {}
void sleepUntil(std::chrono::steady_clock::time_point t, bool) {
    const auto now = std::chrono::steady_clock::now();
    if (t <= now) return;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(t - now).count();
    if (us > 0) sceKernelDelayThread(SceUInt(us));
}

// ---- Real PS Vita SceCtrl -> GameCube PAD snapshot ----
// GC PADStatus (12 bytes): [0..1] BE buttons, [2] stickX, [3] stickY, [4] subX, [5] subY,
// [6] trigL, [7] trigR, [8] A, [9] B, [10] err (0 = connected, -1 = disconnected), [11] pad
//
// SA2B's 60 Hz VI post-retrace callback (f_80022F5C -> f_80119A04) copies prev=0x80357F60 to
// 0x80357F30, calls PADRead(0x80357F60), and overwrites pressed = cur & ~prev and released = prev & ~cur.
// When the game runs at 24-30 FPS, 2-3 VI interrupts fire per game frame, so VI #2 wipes out any
// button press/release recorded on VI #1 before Sonic's physics tick ever reads it!
// We track pending press/release edges per game frame (g_vitaGxFrames) and expose them so PADRead
// keeps SA2B's prev buffer consistent until the first VI poll of the next game frame delivers them.
u16 g_vitaPadPendingPressMask = 0;
u16 g_vitaPadPendingReleaseMask = 0;
u64 g_vitaPadLastPolledFrame = ~0ull;
std::atomic<bool> g_vitaResumePending{false};
extern std::atomic<bool> g_vitaInputBlocked;
extern std::atomic<bool> g_vitaOverlayPauseReq;

static VitaGameContext readVitaGameContext(u32& outObj2Addr) {
    VitaGameContext ctx{};
    outObj2Addr = 0;
    if (!g_mem) return ctx;
    const u32 gameState = rd32(kAddrGameState);
    const s16 level = s16(rd16(kAddrCurrentLevel));
    const u8 ctrlEn = rd8(kAddrControllerEnabled);
    const u32 obj1 = rd32(kAddrMainCharObj1);
    const u32 obj2 = rd32(kAddrMainCharObj2);
    if (gameState == 0x11u && obj1 >= 0x80000000u && obj1 < 0x81800000u &&
        obj2 >= 0x80000000u && obj2 < 0x81800000u) {
        ctx.isPaused = true;
        ctx.charId = rd8(obj2 + 0x01u);
        return ctx;
    }
    if (!isStageEligibleForControls(gameState, level, obj1, obj2, ctrlEn)) {
        return ctx;
    }
    ctx.inActiveStage = true;
    ctx.inChaoWorld = (level == 90);
    ctx.action = rd8(obj1 + 0x00u);
    ctx.status = rd16(obj1 + 0x04u);
    ctx.charId = rd8(obj2 + 0x01u);
    const s8 rawCount = s8(rd8(obj2 + 0x0Cu));
    const u8 count = (rawCount > 0) ? u8(rawCount > 8 ? 8 : rawCount) : 0u;
    ctx.windowCount = count;
    ctx.windowSelected = rd8(obj2 + 0x0Du);
    for (u8 i = 0; i < count; ++i) {
        ctx.windowItems[i] = rd8(obj2 + 0x04u + i);
    }
    // Wave 84: live HUD B-icon replacement is now captured and frame-synced directly inside
    // sa2bDrawPolygon2DStrip (0x8011E5E0 -> CMD_HUD_PROMPT -> Core 0), so no kQuadMark polling needed!
    ctx.hudBtnAlpha = 0u;
    outObj2Addr = obj2;
    return ctx;
}

// Read-only computation of a character's real save-owned upgrade bitmask from 0x801E50B4
// (matches GSNE8P SetPhysicsParamsAndGiveUpgrades f_8004F838 verbatim).
static u32 readSaveOwnedUpgradesMask(u8 charId) {
    u32 mask = 0u;
    switch (charId) {
        case 0u:  // Sonic
            for (u32 i = 0; i < 6u; ++i)
                if (rd8(kAddrEventFlags + i) != 0u) mask |= (1u << i);
            break;
        case 1u:  // Shadow
            for (u32 i = 0; i < 4u; ++i)
                if (rd8(kAddrEventFlags + 0x10u + i) != 0u) mask |= (0x10000u << i);
            break;
        case 4u:  // Knuckles
            for (u32 i = 0; i < 5u; ++i)
                if (rd8(kAddrEventFlags + 0x0Au + i) != 0u) mask |= (0x400u << i);
            break;
        case 5u:  // Rouge
            for (u32 i = 0; i < 4u; ++i)
                if (rd8(kAddrEventFlags + 0x19u + i) != 0u) mask |= (0x2000000u << i);
            break;
        case 6u:  // Mech Tails
            for (u32 i = 0; i < 4u; ++i)
                if (rd8(kAddrEventFlags + 0x06u + i) != 0u) mask |= (0x40u << i);
            break;
        case 7u:  // Mech Eggman
            for (u32 i = 0; i < 5u; ++i)
                if (rd8(kAddrEventFlags + 0x14u + i) != 0u) mask |= (0x100000u << i);
            break;
        default:
            break;
    }
    return mask;
}

// Save-safe, live-toggleable All Character Upgrades: writes ONLY to live stage CharObj2Base::Upgrades
// (obj2 + 0x24) and never touches the Memory Card save flags at 0x801E50B4.
static void applyVitaAllUpgrades(bool enable) {
    if (!g_mem) return;
    struct SlotState {
        u32 obj2 = 0u;
        u8 charId = 0xFFu;
        u32 addedMask = 0u;
        bool armorHpAdded = false;
    };
    static SlotState s_slots[2]{};

    const u32 gameState = rd32(kAddrGameState);
    const s16 level = s16(rd16(kAddrCurrentLevel));
    if ((gameState != 0x10u && gameState != 0x11u) || level == 70 || level == 71 || level == 72) {
        s_slots[0] = {};
        s_slots[1] = {};
        return;
    }

    auto rdF32 = [](u32 addr) -> float {
        const u32 bits = rd32(addr);
        float f = 0.f;
        std::memcpy(&f, &bits, sizeof(f));
        return f;
    };
    auto wrF32 = [](u32 addr, float f) {
        u32 bits = 0u;
        std::memcpy(&bits, &f, sizeof(bits));
        wr32(addr, bits);
    };

    for (u32 p = 0; p < 2u; ++p) {
        SlotState& st = s_slots[p];
        const u32 obj2 = rd32(kAddrMainCharObj2 + p * 4u);
        if (obj2 < 0x80000000u || obj2 >= 0x817FF000u) {
            st = {};
            continue;
        }
        const u8 charId = rd8(obj2 + 0x01u);
        if (obj2 != st.obj2 || charId != st.charId) {
            st = {obj2, charId, 0u, false};
        }
        const u32 fullMask = vitaAllUpgradesMask(charId);
        if (fullMask == 0u) continue;

        const u32 cur = rd32(obj2 + kOffCharUpgrades);
        if (enable) {
            const u32 missing = fullMask & ~cur;
            if (missing != 0u) {
                wr32(obj2 + kOffCharUpgrades, cur | missing);
                st.addedMask |= missing;
                // Mech Eggman Protective Armor (0x00800000) adds +2.0 HP on top of 10.0 base HP.
                if (charId == 7u && (missing & 0x00800000u) != 0u && !st.armorHpAdded) {
                    const float hp = rdF32(obj2 + kOffMechHp);
                    if (hp > 0.f && hp <= 10.01f) {
                        wrF32(obj2 + kOffMechHp, hp + 2.0f);
                        st.armorHpAdded = true;
                    }
                }
            }
        } else if (st.addedMask != 0u) {
            // Restore only bits we added that aren't genuinely owned in the save file.
            const u32 owned = readSaveOwnedUpgradesMask(charId);
            const u32 clearBits = st.addedMask & ~owned;
            if (clearBits != 0u) {
                wr32(obj2 + kOffCharUpgrades, cur & ~clearBits);
            }
            if (st.armorHpAdded && charId == 7u && (owned & 0x00800000u) == 0u) {
                const float hp = rdF32(obj2 + kOffMechHp);
                if (hp > 10.0f) {
                    wrF32(obj2 + kOffMechHp, std::min(10.0f, std::max(1.0f, hp - 2.0f)));
                }
            }
            st.addedMask = 0u;
            st.armorHpAdded = false;
        }
    }
}

void vitaDisplayResetSkipPattern();  // src/vita/vita_hle_fast.cpp
u64 viRetraces();                    // src/runtime/hle_hw.cpp

// ---- Wave 61: controller record / replay for A/B speed tests (config.ini input_replay) ----
// Speed comparisons between builds used different routes. With input_replay = 1 the controller is
// recorded from the next stage start, once per game logic step; with 2 that recording is played
// back from the same point. While active, the pad is read exactly once per logic step (hook on the
// game's per-step input update 800226E0) instead of in the 60 Hz VI interrupt, whose count per step
// depends on timing; the game's rand() state is set to the recorded one, max_skip is forced to 1
// (strict draw/skip alternation) and the pad state latches are reset. Each step also stores rand()
// and player 1's position, so a replay reports how long it stayed identical to the recording.
namespace {
struct ReplayStep {  // 36 bytes, host order
    u32 btns, anyPressed, anyReleased;
    u8 lx, ly, rx, ry;
    u8 flags;  // bit 0 controller read, bit 1 overlay blocked the input
    u8 pad[3];
    u32 rng;     // game rand() state at the start of the step
    u32 pos[3];  // player 1 position (float bits) at the start of the step
};
static_assert(sizeof(ReplayStep) == 36, "ReplayStep layout");
struct ReplayHeader {
    char magic[8];  // "SA2BRPL1"
    u32 version, steps, level, charId, rng, reserved[11];
};
static_assert(sizeof(ReplayHeader) == 72, "ReplayHeader layout");
constexpr const char* kReplayPath = "ux0:data/sa2b/replay.bin";
constexpr u32 kReplayMaxSteps = 20u * 60u * 60u;  // 20 minutes of 60 Hz steps (~2.6 MB)
enum ReplayState { RP_IDLE, RP_ACTIVE, RP_DONE };

std::mutex s_rpMu;  // s_rpSteps while recording (the clean exit writes it from the main thread)
int s_rpMode = 0;  // 0 off, 1 record, 2 replay
ReplayState s_rpState = RP_IDLE;
VitaConfig* s_rpCfg = nullptr;
std::vector<ReplayStep> s_rpSteps;
ReplayHeader s_rpHdr{};
u32 s_rpIndex = 0;
bool s_rpStepPoll = false;  // inside the per-step pad read
u64 s_rpLastStepVi = 0;
u32 s_rpOldMaxSkip = 2;
u32 s_rpPosDiff = ~0u, s_rpRngDiff = ~0u;  // replay: first step that differs from the recording
bool s_rpSkipStage = false;  // this stage was refused (title demo, other level): wait until it ends
u32 s_rpInStageEnd = 0;      // recording: steps up to the last one in the stage (state 0x10/0x11, player)
float s_rpPosDiffDist = 0.f, s_rpMaxDist = 0.f;

float rpF32(u32 bits) {
    float f;
    std::memcpy(&f, &bits, 4);
    return f;
}

void rpWriteFile() {
    s_rpHdr.steps = u32(s_rpSteps.size());
    if (std::FILE* f = std::fopen(kReplayPath, "wb")) {
        std::fwrite(&s_rpHdr, sizeof(s_rpHdr), 1, f);
        if (!s_rpSteps.empty()) std::fwrite(s_rpSteps.data(), sizeof(ReplayStep), s_rpSteps.size(), f);
        std::fclose(f);
        log("[replay] recorded %u steps (%.1f s of game time) to %s; input_replay set to 2 (replay)\n",
            s_rpHdr.steps, double(s_rpHdr.steps) / 59.94, kReplayPath);
        if (s_rpCfg) {
            s_rpCfg->inputReplay = 2;
            saveVitaConfig(*s_rpCfg);
        }
    } else {
        log("[replay] cannot write %s\n", kReplayPath);
    }
}

void rpLoadFile() {
    s_rpSteps.clear();
    std::FILE* f = std::fopen(kReplayPath, "rb");
    if (!f) {
        log("[replay] no %s: nothing to replay (set input_replay = 1 to record)\n", kReplayPath);
        s_rpState = RP_DONE;
        return;
    }
    if (std::fread(&s_rpHdr, sizeof(s_rpHdr), 1, f) != 1 || std::memcmp(s_rpHdr.magic, "SA2BRPL1", 8) != 0 ||
        s_rpHdr.steps > kReplayMaxSteps) {
        log("[replay] %s: not a replay file\n", kReplayPath);
        std::fclose(f);
        s_rpState = RP_DONE;
        return;
    }
    s_rpSteps.resize(s_rpHdr.steps);
    const size_t got = s_rpHdr.steps ? std::fread(s_rpSteps.data(), sizeof(ReplayStep), s_rpHdr.steps, f) : 0;
    std::fclose(f);
    s_rpSteps.resize(got);
    log("[replay] loaded %u steps (%.1f s) for level %u, character %u\n", unsigned(got), double(got) / 59.94,
        s_rpHdr.level, s_rpHdr.charId);
}

// Steps of a recording where the player used the controller (a button, or a stick off center).
// The title-screen demo starts a stage on its own: a recording of it has almost none.
u32 rpInputSteps() {
    u32 n = 0;
    auto off = [](u8 v) { return v < 128u - 40u || v > 128u + 40u; };
    for (const ReplayStep& st : s_rpSteps)
        if (st.btns || off(st.lx) || off(st.ly) || off(st.rx) || off(st.ry)) n++;
    return n;
}

void rpFinish(const char* why) {
    std::lock_guard<std::mutex> lk(s_rpMu);
    if (s_rpState != RP_ACTIVE) return;
    s_rpState = RP_DONE;
    vitaGxSetMaxSkip(s_rpOldMaxSkip);
    g_vitaResumePending.store(true, std::memory_order_release);  // live pad state starts clean
    if (s_rpMode == 1 && rpInputSteps() < 120u) {  // < 2 s of input: the demo, not a run
        log("[replay] recording dropped (%s after %u steps, %u with controller input: title demo?); "
            "waiting for the next stage\n",
            why, unsigned(s_rpSteps.size()), rpInputSteps());
        s_rpSteps.clear();
        s_rpState = RP_IDLE;
        s_rpSkipStage = true;
        return;
    }
    if (s_rpMode == 1) {
        log("[replay] recording ends (%s)\n", why);
        rpWriteFile();
    } else {
        log("[replay] replay ends (%s) after %u of %u steps | position identical until step %s, rand() until %s, "
            "largest position gap %.1f\n",
            why, s_rpIndex, unsigned(s_rpSteps.size()),
            s_rpPosDiff == ~0u ? "the end" : std::to_string(s_rpPosDiff).c_str(),
            s_rpRngDiff == ~0u ? "the end" : std::to_string(s_rpRngDiff).c_str(), double(s_rpMaxDist));
    }
}
}  // namespace

void vitaReplayInit(VitaConfig* cfg) {
    s_rpCfg = cfg;
    s_rpMode = cfg ? std::clamp(cfg->inputReplay, 0, 2) : 0;
    if (s_rpMode == 2) rpLoadFile();
    else if (s_rpMode == 1) s_rpSteps.reserve(60u * 60u * 3u);
}
void vitaReplayFlushAtExit() { rpFinish("game exit"); }

// 800226E0: the game's per-step input update (it points each player at its pad structure, which
// the VI interrupt fills through 80119A04). Called once per logic step in every game mode.
HLE(sa2bLogicStepPads) {
    vitaEventFixStep();   // Wave 88 (returns at once outside a cutscene)
    vitaEventTestStep();  // Wave 87 (returns at once unless a cutscene test runs)
    if (s_rpMode != 0 && s_rpState != RP_DONE) {
        const u32 obj1 = rd32(kAddrMainCharObj1);
        const bool objOk = obj1 >= 0x80000000u && obj1 < 0x817FFFF0u;
        const u32 rngAddr = c.r[13] - 0x7C20u;  // MSL rand() state (srand 8010DC80 / rand 8010DC88)
        if (s_rpSkipStage && (rd32(kAddrGameState) != 0x10u || !objOk)) s_rpSkipStage = false;  // stage over
        if (s_rpState == RP_IDLE && !s_rpSkipStage && rd32(kAddrGameState) == 0x10u && objOk) {
            const s16 level = s16(rd16(kAddrCurrentLevel));
            const u32 obj2 = rd32(kAddrMainCharObj2);
            const u32 ch = (obj2 >= 0x80000000u && obj2 < 0x817FFFF0u) ? rd8(obj2 + 0x01u) : 0xFFu;
            bool ok = true;
            if (s_rpMode == 1) {
                std::memset(&s_rpHdr, 0, sizeof(s_rpHdr));
                std::memcpy(s_rpHdr.magic, "SA2BRPL1", 8);
                s_rpHdr.version = 1;
                s_rpHdr.level = u32(u16(level));
                s_rpHdr.charId = ch;
                s_rpHdr.rng = rd32(rngAddr);
                s_rpSteps.clear();
                s_rpInStageEnd = 0;
            } else if (s_rpHdr.level != u32(u16(level)) || s_rpHdr.charId != ch) {
                log("[replay] stage %d character %u, but the recording is level %u character %u: "
                    "not this one, waiting for the next stage\n",
                    int(level), ch, s_rpHdr.level, s_rpHdr.charId);
                s_rpSkipStage = true;  // stays RP_IDLE: the title demo comes before the player's stage
                ok = false;
            } else {
                wr32(rngAddr, s_rpHdr.rng);
            }
            if (ok) {
                s_rpState = RP_ACTIVE;
                s_rpIndex = 0;
                s_rpOldMaxSkip = vitaGxMaxSkip();
                vitaGxSetMaxSkip(1u);
                vitaDisplayResetSkipPattern();
                g_vitaResumePending.store(true, std::memory_order_release);  // pad latches start clean
                log("[replay] %s starts: level %d, character %u, rand %08X (max_skip forced to 1)\n",
                    s_rpMode == 1 ? "recording" : "replay", int(level), ch, s_rpHdr.rng);
            }
        }
        if (s_rpState == RP_ACTIVE && s_rpMode == 1) {
            // Out of the stage (menus after the run, or after the title demo): stop after 5 s and
            // keep the recording only up to the last step in the stage.
            const u32 gs = rd32(kAddrGameState);
            const bool inStage = (gs == 0x10u || gs == 0x11u) && objOk;
            const bool sameLevel = u32(u16(rd16(kAddrCurrentLevel))) == s_rpHdr.level;
            if (inStage && sameLevel) {
                s_rpInStageEnd = u32(s_rpSteps.size()) + 1u;  // this step is pushed below
            } else if (!sameLevel || s_rpSteps.size() >= s_rpInStageEnd + 300u) {
                {
                    std::lock_guard<std::mutex> lk(s_rpMu);
                    if (s_rpSteps.size() > s_rpInStageEnd) s_rpSteps.resize(s_rpInStageEnd);
                }
                rpFinish("left the stage");
            }
        }
        if (s_rpState == RP_ACTIVE) {
            if (s_rpMode == 1 && s_rpSteps.size() >= kReplayMaxSteps) rpFinish("20 minute limit");
            else if (s_rpMode == 2 && s_rpIndex >= s_rpSteps.size()) rpFinish("end of the recording");
        }
        if (s_rpState == RP_ACTIVE) {
            ReplayStep st{};
            st.rng = rd32(rngAddr);
            if (objOk) {
                st.pos[0] = rd32(obj1 + 0x14u);
                st.pos[1] = rd32(obj1 + 0x18u);
                st.pos[2] = rd32(obj1 + 0x1Cu);
            }
            if (s_rpMode == 2) {
                const ReplayStep& r = s_rpSteps[s_rpIndex];
                if (s_rpRngDiff == ~0u && st.rng != r.rng) s_rpRngDiff = s_rpIndex;
                if (st.pos[0] != r.pos[0] || st.pos[1] != r.pos[1] || st.pos[2] != r.pos[2]) {
                    const float dx = rpF32(st.pos[0]) - rpF32(r.pos[0]);
                    const float dy = rpF32(st.pos[1]) - rpF32(r.pos[1]);
                    const float dz = rpF32(st.pos[2]) - rpF32(r.pos[2]);
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (s_rpPosDiff == ~0u) s_rpPosDiff = s_rpIndex, s_rpPosDiffDist = d;
                    if (d == d && d > s_rpMaxDist) s_rpMaxDist = d;
                }
                if (s_rpIndex % 1800u == 0u && s_rpIndex) {
                    log("[replay] step %u/%u | position identical so far: %s, rand(): %s, largest gap %.1f\n", s_rpIndex,
                        unsigned(s_rpSteps.size()), s_rpPosDiff == ~0u ? "yes" : "no", s_rpRngDiff == ~0u ? "yes" : "no",
                        double(s_rpMaxDist));
                }
            } else {
                std::lock_guard<std::mutex> lk(s_rpMu);
                if (s_rpState != RP_ACTIVE) {
                    callOriginal(c, "sa2bLogicStepPads");
                    return;
                }
                s_rpSteps.push_back(st);  // input filled in by padSnapshot below
            }
            s_rpLastStepVi = viRetraces();
            s_rpStepPoll = true;
            static GuestFn s_padUpdate = nullptr;
            if (!s_padUpdate) s_padUpdate = originalOf("sa2bPadViUpdate");
            {
                // (step entry: 800226E0 takes no arguments, so the volatile registers are free)
                const u32 savedProf = g_profCurFn, savedLr = c.lr;
                s_padUpdate(c);
                c.lr = savedLr;
                g_profCurFn = savedProf;
            }
            s_rpStepPoll = false;
            s_rpIndex++;
        }
    }
    static GuestFn s_orig = nullptr;
    if (!s_orig) s_orig = originalOf("sa2bLogicStepPads");
    const u32 savedProf = g_profCurFn;
    s_orig(c);
    g_profCurFn = savedProf;
}

// 80119A04: the VI interrupt's pad read (PADRead into 0x80357F60, then each port's structure at
// 0x80357E60). While a recording/replay runs, the logic step hook above does it instead. (Back to
// the VI path if the game stops calling the step hook for half a second.)
HLE(sa2bPadViUpdate) {
    if (s_rpState == RP_ACTIVE && !s_rpStepPoll && viRetraces() - s_rpLastStepVi < 30u) return;
    static GuestFn s_orig = nullptr;
    if (!s_orig) s_orig = originalOf("sa2bPadViUpdate");
    const u32 savedProf = g_profCurFn;
    s_orig(c);
    g_profCurFn = savedProf;
}

void padSnapshot(u8 out[4][12]) {
    std::memset(out, 0, 4 * 12);
    for (int i = 1; i < 4; i++) out[i][10] = u8(-1);  // players 2-4 disconnected

    static bool s_ctrlInit = false;
    static u32 s_lastCtrlTs = 0;
    static VitaFrameLatch s_latch{};
    static u16 s_prevFrameGc = 0;
    static u16 s_framePressGc = 0;
    static u16 s_frameReleaseGc = 0;
    static VitaControlsState s_ctrlState{};

    // Wave 61: the raw input of this read (live, or the recorded one), stored when recording.
    const bool rpActive = s_rpState == RP_ACTIVE && s_rpStepPoll;
    ReplayStep* const rpRec = (rpActive && s_rpMode == 1 && !s_rpSteps.empty()) ? &s_rpSteps.back() : nullptr;
    const ReplayStep* const rpPlay = (rpActive && s_rpMode == 2 && s_rpIndex < s_rpSteps.size()) ? &s_rpSteps[s_rpIndex] : nullptr;

    SceCtrlData buf[64]{};
    const int n = rpPlay ? ((rpPlay->flags & 1u) ? 1 : 0) : sceCtrlPeekBufferPositive(0, buf, 64);
    if (rpRec) rpRec->flags = n > 0 ? 1u : 0u;
    if (n <= 0) {
        g_vitaPadPendingPressMask = 0;
        g_vitaPadPendingReleaseMask = 0;
        return;
    }

    // When the in-game Settings Overlay Menu is open (or right after Vita sleep/resume),
    // suppress/reset latched edges so menu navigation or power-button sleep never leaks into SA2B.
    if (g_vitaResumePending.exchange(false, std::memory_order_acq_rel)) {
        s_ctrlInit = false;
        s_latch.reset();
        s_prevFrameGc = 0u;
        s_framePressGc = 0u;
        s_frameReleaseGc = 0u;
        s_ctrlState = {};
        g_vitaActionGate.store(0u, std::memory_order_relaxed);
        g_vitaPadPendingPressMask = 0u;
        g_vitaPadPendingReleaseMask = 0u;
    }
    // Apply live All Character Upgrades toggle even while the overlay is open or game is paused
    // so toggling it in SELECT+L takes effect immediately without touching the save file.
    applyVitaAllUpgrades(g_vitaControlsLive.unlockAllUpgrades.load(std::memory_order_relaxed));

    static u8 s_autoPauseFrames = 0;
    static u64 s_autoPauseLastGx = 0;

    const bool blocked = rpPlay ? (rpPlay->flags & 2u) != 0 : g_vitaInputBlocked.load(std::memory_order_relaxed);
    if (rpRec && blocked) rpRec->flags |= 2u;
    if (blocked) {
        s_latch.reset();
        s_prevFrameGc = 0u;
        s_framePressGc = 0u;
        s_frameReleaseGc = 0u;
        s_ctrlState = {};
        g_vitaActionGate.store(0u, std::memory_order_relaxed);
        g_vitaPadPendingPressMask = 0u;
        g_vitaPadPendingReleaseMask = 0u;
        out[0][10] = 0;  // keep controller 1 connected with neutral sticks / no buttons

        // Wave 82: auto-pause active stage gameplay when the Vita settings menu opens.
        // Injects a short START pulse only when GameState == 0x10 (active stage, not already paused,
        // not in menus/cutscenes/replays), and stops as soon as SA2B enters Pause (GameState != 0x10).
        if (!rpPlay && !rpRec && g_mem) {
            if (g_vitaOverlayPauseReq.exchange(false, std::memory_order_acq_rel)) {
                const u32 gs = rd32(kAddrGameState);
                const u32 obj1 = rd32(kAddrMainCharObj1);
                const u32 obj2 = rd32(kAddrMainCharObj2);
                const bool inActiveStage = (gs == 0x10u) &&
                                           obj1 >= 0x80000000u && obj1 < 0x81800000u &&
                                           obj2 >= 0x80000000u && obj2 < 0x81800000u;
                if (inActiveStage) {
                    s_autoPauseFrames = 2u;
                    s_autoPauseLastGx = g_vitaGxFrames.load(std::memory_order_relaxed);
                }
            }
            if (s_autoPauseFrames > 0u) {
                if (rd32(kAddrGameState) != 0x10u) {
                    s_autoPauseFrames = 0u;
                } else {
                    out[0][0] = u8(kGcStart >> 8);
                    out[0][1] = u8(kGcStart & 0xFFu);
                    g_vitaPadPendingPressMask = kGcStart;
                    const u64 curGx = g_vitaGxFrames.load(std::memory_order_relaxed);
                    if (curGx != s_autoPauseLastGx) {
                        s_autoPauseLastGx = curGx;
                        --s_autoPauseFrames;
                    }
                }
            }
        }
        return;
    }
    s_autoPauseFrames = 0u;
    g_vitaOverlayPauseReq.store(false, std::memory_order_relaxed);

    int newestIdx = 0;
    for (int i = 1; i < n; i++) {
        if (s32(buf[i].timeStamp - buf[newestIdx].timeStamp) > 0) {
            newestIdx = i;
        }
    }
    SceCtrlData ctrl = buf[newestIdx];
    u32 liveBtns = ctrl.buttons;

    // Scan every hardware sample since the last poll so even ultra-brief 1-frame taps/releases are caught.
    u32 anyPressed = liveBtns;
    u32 anyReleased = ~liveBtns;
    if (rpPlay) {
        liveBtns = rpPlay->btns;
        anyPressed = rpPlay->anyPressed;
        anyReleased = rpPlay->anyReleased;
        ctrl.lx = rpPlay->lx, ctrl.ly = rpPlay->ly, ctrl.rx = rpPlay->rx, ctrl.ry = rpPlay->ry;
        s_ctrlInit = false;  // live reads after the replay start from scratch
    } else {
        if (s_ctrlInit) {
            for (int i = 0; i < n; i++) {
                if (s32(buf[i].timeStamp - s_lastCtrlTs) > 0) {
                    anyPressed |= buf[i].buttons;
                    anyReleased |= ~buf[i].buttons;
                }
            }
        } else {
            s_ctrlInit = true;
        }
        s_lastCtrlTs = ctrl.timeStamp;
    }
    if (rpRec) {
        rpRec->btns = liveBtns, rpRec->anyPressed = anyPressed, rpRec->anyReleased = anyReleased;
        rpRec->lx = ctrl.lx, rpRec->ly = ctrl.ly, rpRec->rx = ctrl.rx, rpRec->ry = ctrl.ry;
    }

    constexpr u32 kLatchMask =
        SCE_CTRL_LEFT | SCE_CTRL_RIGHT | SCE_CTRL_DOWN | SCE_CTRL_UP |
        SCE_CTRL_SELECT | SCE_CTRL_RTRIGGER | SCE_CTRL_LTRIGGER |
        SCE_CTRL_CROSS | SCE_CTRL_CIRCLE | SCE_CTRL_SQUARE | SCE_CTRL_TRIANGLE |
        SCE_CTRL_START;

    // Double-buffered per-game-frame digital button latch: holds effBtns constant across all
    // 60 Hz VI polls of the same game frame so slow frames never double-trigger jump/action edges!
    const u64 curFrame = g_vitaGxFrames.load(std::memory_order_relaxed);
    g_vitaPadLastPolledFrame = curFrame;
    u32 effBtns = 0u;
    u32 activePress = 0u;
    const bool newGameFrame = s_latch.poll(liveBtns, anyPressed, anyReleased, kLatchMask,
                                           curFrame, effBtns, activePress);

    const VitaControlsConfig ctrlCfg = g_vitaControlsLive.snapshot();
    u32 obj2Addr = 0;
    const VitaGameContext gameCtx = readVitaGameContext(obj2Addr);
    g_vitaPromptAtom.store(packVitaPromptAtom(gameCtx, ctrlCfg), std::memory_order_relaxed);
    const bool lPressedEdge = newGameFrame && ((activePress & SCE_CTRL_LTRIGGER) != 0u);

    const VitaPadOut pad = evaluateVitaControls(
        effBtns, ctrl.lx, ctrl.ly, ctrl.rx, ctrl.ry,
        newGameFrame, lPressedEdge, ctrlCfg, gameCtx, s_ctrlState);

    if (vitaActionGateUpdates(gameCtx.inActiveStage, ctrlCfg.controlPreset, pad.gcButtons)) {
        g_vitaActionGate.store(packVitaActionGate(pad.actionGateMode, pad.actionGateId), std::memory_order_relaxed);
    }

    if (pad.wantSelectWindow && obj2Addr != 0 && g_mem) {
        wr8(obj2Addr + 0x0Du, pad.selectWindowId);
    }

    // Fast Spin Dash (Sonic/Shadow): accelerate hold timer from 24f (0.40s) to 7f (Fast) or 4f (Turbo)
    // while keeping quick-tap Somersault intact.
    if (obj2Addr != 0 && g_mem && ctrlCfg.fastSpinDash > 0 && gameCtx.inActiveStage) {
        const s16 curTimer = s16(rd16(obj2Addr + kOffSonicSpinDashTimer));
        int16_t nextTimer = curTimer;
        if (shouldBoostSpinDashTimer(gameCtx.inActiveStage, gameCtx.charId, ctrlCfg.fastSpinDash,
                                     pad.gcButtons, curTimer, nextTimer)) {
            wr16(obj2Addr + kOffSonicSpinDashTimer, u16(nextTimer));
        }
    }

    // Skip Boot Logos: the SEGA / Sonic Team / Dolby / CRI logos play at normal speed; a START press
    // while otherprintD.rel (module 92) is linked fast-forwards its 5s/2s hold timers until the module
    // unlinks, so the remaining logos fade straight through to the Title Screen.
    {
        static bool s_logoSkipRequested = false;
        const bool logosLinked = g_relLinked[kModOtherprintId].load(std::memory_order_relaxed);
        if (!logosLinked) {
            s_logoSkipRequested = false;
        } else if (g_mem && ctrlCfg.skipBootLogos) {
            if ((anyPressed & SCE_CTRL_START) != 0u) s_logoSkipRequested = true;
            const u32 bss = g_relBase[kModOtherprintId][6];
            if (s_logoSkipRequested && bss >= 0x80000000u && bss <= 0x817FFF00u) {
                const u32 timerAddr = bss + kOffBootLogoTimer;
                if (shouldSkipBootLogoTimer(true, true, bss, rd32(timerAddr))) {
                    wr32(timerAddr, kBootLogoSkipThreshold);
                }
            }
        }
    }

    if (newGameFrame) {
        u16 pressGc = u16(pad.gcButtons & ~s_prevFrameGc);
        if (activePress != 0u) {
            // Also catch rapid double-taps of an already-held button within a single 30 FPS frame.
            VitaControlsState probeState = s_ctrlState;
            const VitaPadOut withoutPress = evaluateVitaControls(
                effBtns & ~activePress, ctrl.lx, ctrl.ly, ctrl.rx, ctrl.ry,
                false, false, ctrlCfg, gameCtx, probeState);
            pressGc |= u16(pad.gcButtons & ~withoutPress.gcButtons);
        }
        s_framePressGc = pressGc;
        s_frameReleaseGc = u16(~pad.gcButtons & s_prevFrameGc);
        s_prevFrameGc = pad.gcButtons;
    }

    g_vitaPadPendingPressMask = s_framePressGc;
    g_vitaPadPendingReleaseMask = s_frameReleaseGc;

    out[0][0] = u8(pad.gcButtons >> 8);
    out[0][1] = u8(pad.gcButtons & 0xFF);
    out[0][2] = u8(pad.stickX);
    out[0][3] = u8(pad.stickY);
    out[0][4] = u8(pad.subX);
    out[0][5] = u8(pad.subY);
    out[0][6] = pad.trigL;
    out[0][7] = pad.trigR;
    out[0][10] = 0;  // connected
}

// ---- Disabled PC-only subsystems (coop, mods, interpreter overrides, fixes, profiler) ----
namespace coop {
void padFilter(u8[4][12]) {}
bool typing() { return false; }
}  // namespace coop

std::atomic<float> g_wideExtra{0.f};
void (*g_relLinkHook)(u32, bool) = nullptr;

static GuestFn s_origStageSelectExec = nullptr;

// Non-destructive Stage Select Unlock All hook wrapping advertiseD.rel's per-frame StageMapExec
// (m91_0100EE7C). Temporarily marks the 33 stage rank bytes in 0x801F2340 as >= 1 ONLY during the
// ~20 us execution of m91_0100EE7C (which rebuilds the 33-stage unlock array & scrolls the map),
// then immediately restores every byte verbatim so the real Save File is 100% untouched!
static void vitaStageSelectExecHook(Ctx& c) {
    if (!s_origStageSelectExec) return;
    const bool unlock = g_mem && g_vitaControlsLive.unlockAllStages.load(std::memory_order_relaxed);
    const u32 data5 = g_relBase[kModAdvertiseId][5];
    if (!unlock || data5 < 0x80000000u || data5 > 0x817F0000u) {
        s_origStageSelectExec(c);
        return;
    }
    u32 addrs[kStageSelectCount];
    u8 origVals[kStageSelectCount];
    u32 count = 0;
    const u32 tbl = data5 + 0x6E64u;  // StageSelectLevels[33]: {s32 level, s32 charId, s32 col, s32 row}
    for (u32 i = 0; i < kStageSelectCount; ++i) {
        const s32 lv = s32(rd32(tbl + i * 16u));
        const s32 ch = s32(rd32(tbl + i * 16u + 4u));
        u32 addr = 0;
        if (lv == 0x5Au) {
            addr = 0x801F2340u + 0x3224u + 0x5u;
        } else if (lv == 0x46) {
            addr = 0x801F2340u + ((ch == 5) ? 0x2EECu : 0x2E28u);
        } else if (lv >= 0 && lv < 70) {
            addr = 0x801F2340u + 0x38u + u32(lv) * 0xC4u;
        }
        if (addr != 0u) {
            const u8 v = rd8(addr);
            if (v == 0u) {
                addrs[count] = addr;
                origVals[count] = v;
                wr8(addr, 1u);
                ++count;
            }
        }
    }
    s_origStageSelectExec(c);
    for (u32 i = 0; i < count; ++i) {
        wr8(addrs[i], origVals[i]);
    }
}

void gameFixesInit() {}
void gameFixesLinked(u32 id) {
    if (id == kModAdvertiseId) {
        const u32 ea = g_relBase[kModAdvertiseId][1] + kOffStageSelectExec;
        if (GuestFn orig = dispatchLookup(ea)) {
            if (orig != &vitaStageSelectExecHook) {
                s_origStageSelectExec = orig;
            }
            dispatchRegister(ea, &vitaStageSelectExecHook);
        }
    }
}
void gameFixesUnlinked(u32) {}
void gameFixesFrame() {}
void modsInit() {}
std::string modFile(const std::string&) { return {}; }
void modReplaceFile(const std::string&, const std::string&) {}
void interpInit() {}
void runOverride(Ctx&, u32) {}

namespace {
// Wave 84b: Shared native-speed Action Window gate for the 5 SA2B CheckActionWindow HLE hooks (Wave 92:
// Sonic/Shadow 0x80078D94, Tails 0x800A3B54, Knuckles/Rouge 0x80095334, Eggman 0x800AD6E0, Mech 0x800D491C).
// Intercepts ONLY P1 when ActionButtonPressed[0] != 0 so Knuckles auto-dig on Drill Dive landing
// (ActionButtonPressed == 0), P2, Classic GC, Kart, and menus stay 100% untouched.
inline void runVitaActionWindowGate(Ctx& c, GuestFn origFn) {
    const u32 obj2 = c.r[5];
    if (g_mem && obj2 >= 0x80000000u && obj2 < 0x81800000u) {
        const u8 pno = u8(rd8(obj2 + 0x0u));
        if (pno == 0u && rd8(c.r[13] + 0xFFFF85C4u) != 0u) {
            const u32 gate = g_vitaActionGate.load(std::memory_order_relaxed);
            if (unpackVitaActionGateMode(gate) != kActGateAllowAll) {
                const s8 rawCount = s8(u8(rd8(obj2 + 0xCu)));
                const u8 count = (rawCount > 0) ? u8(rawCount > 8 ? 8 : rawCount) : 0u;
                u8 items[8]{};
                for (u8 i = 0; i < count; ++i) items[i] = u8(rd8(obj2 + 0x4u + i));
                u8 selId = 0u;
                if (!filterActionWindowDispatch(gate, items, count, selId)) {
                    c.r[3] = 0u;
                    return;
                }
                if (selId != 0u) {
                    wr8(obj2 + 0xDu, selId);
                }
            }
        }
    }
    origFn(c);
}
}  // namespace

HLE(sa2bSonicCheckActionWindow) {
    static const GuestFn s_orig = originalOf("sa2bSonicCheckActionWindow");
    runVitaActionWindowGate(c, s_orig);
}

HLE(sa2bTailsCheckActionWindow) {
    static const GuestFn s_orig = originalOf("sa2bTailsCheckActionWindow");
    runVitaActionWindowGate(c, s_orig);
}

HLE(sa2bKnuxCheckActionWindow) {
    static const GuestFn s_orig = originalOf("sa2bKnuxCheckActionWindow");
    runVitaActionWindowGate(c, s_orig);
}

HLE(sa2bFootCheckActionWindow) {
    static const GuestFn s_orig = originalOf("sa2bFootCheckActionWindow");
    runVitaActionWindowGate(c, s_orig);
}

HLE(sa2bMechCheckActionWindow) {
    static const GuestFn s_orig = originalOf("sa2bMechCheckActionWindow");
    runVitaActionWindowGate(c, s_orig);
}

void profileRegisterThread() {}

}  // namespace rt
