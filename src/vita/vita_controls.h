#pragma once
// Modern Controls & QoL Pack for PS Vita SA2B Recompiled.
// Platform-independent header so both PS Vita (vita_stubs.cpp) and Mac unit tests execute
// the exact same mapping, Full Split dispatch, Right-Stick camera, and analog stick math.
//
// Core invariant:
//   Menus, Title, Pause, Results, Stage Select, Cutscenes, Chao UI menus (ControllerEnabled == 0),
//   and Kart stages (70..72) ALWAYS stay 100% classic GameCube (Cross = A Confirm, Circle = B Cancel,
//   L/R = L/R, R-stick = C-stick).
//   Full Split & Right-Stick Camera activate during active 3D stage gameplay AND Chao World walking (90).

#include "vita/vita_config.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>

namespace rt {

// PS Vita SceCtrlButtons bit values (verified via static_assert in vita_stubs.cpp).
inline constexpr uint32_t kVitaSelect   = 0x00000001u;
inline constexpr uint32_t kVitaStart    = 0x00000008u;
inline constexpr uint32_t kVitaUp       = 0x00000010u;
inline constexpr uint32_t kVitaRight    = 0x00000020u;
inline constexpr uint32_t kVitaDown     = 0x00000040u;
inline constexpr uint32_t kVitaLeft     = 0x00000080u;
inline constexpr uint32_t kVitaL        = 0x00000100u;
inline constexpr uint32_t kVitaR        = 0x00000200u;
inline constexpr uint32_t kVitaTriangle = 0x00001000u;
inline constexpr uint32_t kVitaCircle   = 0x00002000u;
inline constexpr uint32_t kVitaCross    = 0x00004000u;
inline constexpr uint32_t kVitaSquare   = 0x00008000u;

// GameCube PADStatus button bit values (big-endian u16).
inline constexpr uint16_t kGcLeft  = 0x0001u;
inline constexpr uint16_t kGcRight = 0x0002u;
inline constexpr uint16_t kGcDown  = 0x0004u;
inline constexpr uint16_t kGcUp    = 0x0008u;
inline constexpr uint16_t kGcZ     = 0x0010u;
inline constexpr uint16_t kGcR     = 0x0020u;
inline constexpr uint16_t kGcL     = 0x0040u;
inline constexpr uint16_t kGcA     = 0x0100u;
inline constexpr uint16_t kGcB     = 0x0200u;
inline constexpr uint16_t kGcX     = 0x0400u;
inline constexpr uint16_t kGcY     = 0x0800u;
inline constexpr uint16_t kGcStart = 0x1000u;

// SA2B US (GSNE8P) verified RAM addresses for active stage, player state & Action Window HUD quad.
inline constexpr uint32_t kAddrGameState         = 0x803AD818u;  // u32: 0x10 = active gameplay, 0x11 = paused
inline constexpr uint32_t kAddrCurrentLevel      = 0x803AD820u;  // s16: 90 = Chao World, 70..72 = Kart
inline constexpr uint32_t kAddrControllerEnabled = 0x801CC1A7u;  // u8[2]: 1 = player free, 0 = Chao menu/cutscene/goal
inline constexpr uint32_t kAddrMainCharObj1      = 0x801E7768u;  // u32[2]: EntityData1*
inline constexpr uint32_t kAddrMainCharObj2      = 0x801E7728u;  // u32[2]: CharObj2Base*
// Action Window red B-button quad written every frame by f_80010510 (base 0x8017BE10):
inline constexpr uint32_t kAddrActBtnX0     = 0x8017C230u;  // f32 BE: quad left X in 640x480
inline constexpr uint32_t kAddrActBtnY0     = 0x8017C234u;  // f32 BE: quad top Y in 640x480
inline constexpr uint32_t kAddrActBtnX1     = 0x8017C260u;  // f32 BE: quad right X in 640x480
inline constexpr uint32_t kAddrActBtnY1     = 0x8017C27Cu;  // f32 BE: quad bottom Y in 640x480
inline constexpr uint32_t kAddrActBtnColor  = 0x8017C244u;  // u32 BE: ARGB (top byte = fade alpha 0..255)
// Sonic/Shadow Spin Dash hold timer inside SonicCharObj2 (= MainCharObj2[0]):
// Stock GameCube triggers Spin Dash when timer > 0x18 (24 frames = 0.40s).
// Fast mode (1) bumps timer to 0x18 at kFastSpinDashFrames (7f = ~0.12s);
// Turbo mode (2) bumps timer to 0x18 at kTurboSpinDashFrames (4f = ~0.06s),
// keeping quick-tap Somersault (timer > 2 on release) intact!
inline constexpr uint32_t kOffSonicSpinDashTimer = 0x368u;  // s16 BE
inline constexpr int16_t  kTurboSpinDashFrames   = 4;
inline constexpr int16_t  kFastSpinDashFrames    = 7;
inline constexpr int16_t  kStockSpinDashFrames   = 0x18;
// otherprintD.rel (module 92) boot logo hold timer at bss + 0x0C (max threshold 0x12C = 300f = 5.0s)
inline constexpr uint32_t kModOtherprintId       = 92u;
inline constexpr uint32_t kOffBootLogoTimer      = 0x0Cu;
inline constexpr uint32_t kBootLogoSkipThreshold = 0x12Cu;
// advertiseD.rel (module 91) Stage Select exec (m91_0100EE7C) & unlocked array (bss + 0xD3FC, 33 u32s)
inline constexpr uint32_t kModAdvertiseId        = 91u;
inline constexpr uint32_t kOffStageSelectExec    = 0x00EE7Cu;
inline constexpr uint32_t kOffStageSelectUnlock  = 0xD3FCu;
inline constexpr uint32_t kStageSelectCount      = 33u;
// Character upgrades (verified from GSNE8P SetPhysicsParamsAndGiveUpgrades f_8004F838 & f_800B56E8):
inline constexpr uint32_t kOffCharUpgrades       = 0x24u;        // u32 BE bitmask inside CharObj2Base
inline constexpr uint32_t kOffMechHp             = 0x48u;        // f32 BE Mech HP inside CharObj2Base (10.0 + 2.0 armor)
inline constexpr uint32_t kAddrEventFlags        = 0x801E50B4u;  // u8[0x1D] save-backed upgrade flags (read-only!)

// Exact per-character upgrade bitmask from GSNE8P f_8004F838 (all 28 upgrades across all 6 heroes).
inline constexpr uint32_t vitaAllUpgradesMask(uint8_t charId) {
    switch (charId) {
        case 0u: return 0x0000003Fu;  // Sonic: Light Shoes, Ancient Light, Magic Gloves, Flame Ring, Bounce, Mystic Melody
        case 1u: return 0x000F0000u;  // Shadow: Air Shoes, Ancient Light, Flame Ring, Mystic Melody
        case 4u: return 0x00007C00u;  // Knuckles: Shovel Claw, Sunglasses, Hammer Gloves, Air Necklace, Mystic Melody
        case 5u: return 0x1E000000u;  // Rouge: Pick Nails, Treasure Scope, Iron Boots, Mystic Melody
        case 6u: return 0x000003C0u;  // Mech Tails: Booster, Bazooka, Laser Blaster, Mystic Melody
        case 7u: return 0x01F00000u;  // Mech Eggman: Jet Engine, Large Cannon, Laser Blaster, Protective Armor, Mystic Melody
        default: return 0u;
    }
}

struct VitaControlsConfig {
    int controlPreset = 1;      // 0 = Classic GC, 1 = Modern Full Split
    int rightStickCam = 1;      // 0 = OFF, 1 = Normal, 2 = Invert X
    int lButtonRole = 1;        // 0 = Recenter Cam, 1 = Bounce / Dive, 2 = Cam Left
    int stickDeadzonePct = 10;  // 5..25
    bool diagonalBoost = true;
    bool controlHints = true;
    int fastSpinDash = 1;       // 0 = Stock (0.40s), 1 = Fast (0.12s), 2 = Turbo (0.06s)
    bool skipBootLogos = true;
    bool muteOmochao = false;
    bool unlockAllStages = false;
    bool unlockAllUpgrades = false;
};

struct VitaControlsLive {
    std::atomic<int> controlPreset{1};
    std::atomic<int> rightStickCam{1};
    std::atomic<int> lButtonRole{1};
    std::atomic<int> stickDeadzonePct{10};
    std::atomic<bool> diagonalBoost{true};
    std::atomic<bool> controlHints{true};
    std::atomic<int> fastSpinDash{1};
    std::atomic<bool> skipBootLogos{true};
    std::atomic<bool> muteOmochao{false};
    std::atomic<bool> unlockAllStages{false};
    std::atomic<bool> unlockAllUpgrades{false};

    void apply(const VitaConfig& cfg) {
        controlPreset.store(std::clamp(cfg.controlPreset, 0, 1), std::memory_order_relaxed);
        rightStickCam.store(std::clamp(cfg.rightStickCam, 0, 2), std::memory_order_relaxed);
        lButtonRole.store(std::clamp(cfg.lButtonRole, 0, 2), std::memory_order_relaxed);
        stickDeadzonePct.store(std::clamp(cfg.stickDeadzonePct, 5, 25), std::memory_order_relaxed);
        diagonalBoost.store(cfg.diagonalBoost, std::memory_order_relaxed);
        controlHints.store(cfg.controlHints, std::memory_order_relaxed);
        fastSpinDash.store(std::clamp(cfg.fastSpinDash, 0, 2), std::memory_order_relaxed);
        skipBootLogos.store(cfg.skipBootLogos, std::memory_order_relaxed);
        muteOmochao.store(cfg.muteOmochao, std::memory_order_relaxed);
        unlockAllStages.store(cfg.unlockAllStages, std::memory_order_relaxed);
        unlockAllUpgrades.store(cfg.unlockAllUpgrades, std::memory_order_relaxed);
    }

    VitaControlsConfig snapshot() const {
        VitaControlsConfig c;
        c.controlPreset = controlPreset.load(std::memory_order_relaxed);
        c.rightStickCam = rightStickCam.load(std::memory_order_relaxed);
        c.lButtonRole = lButtonRole.load(std::memory_order_relaxed);
        c.stickDeadzonePct = stickDeadzonePct.load(std::memory_order_relaxed);
        c.diagonalBoost = diagonalBoost.load(std::memory_order_relaxed);
        c.controlHints = controlHints.load(std::memory_order_relaxed);
        c.fastSpinDash = fastSpinDash.load(std::memory_order_relaxed);
        c.skipBootLogos = skipBootLogos.load(std::memory_order_relaxed);
        c.muteOmochao = muteOmochao.load(std::memory_order_relaxed);
        c.unlockAllStages = unlockAllStages.load(std::memory_order_relaxed);
        c.unlockAllUpgrades = unlockAllUpgrades.load(std::memory_order_relaxed);
        return c;
    }
};

inline VitaControlsLive g_vitaControlsLive;

// Lock-free cross-thread snapshot of the active stage, Pause state, and native HUD B-button replacement.
// Written on Core 1 (padSnapshot) and read on Core 0 (vitaOverlayUpdate / vitaOverlayRender).
inline std::atomic<uint64_t> g_vitaPromptAtom{0};

// Wave 84: Strict Action Window gate communicated from Core 1 padSnapshot to the CheckActionWindow hooks.
// Wave 92: five of them (0x80078D94 Sonic/Shadow, 0x800A3B54 Tails on foot, 0x80095334 Knux/Rouge,
// 0x800AD6E0 Eggman on foot, 0x800D491C Mech); Sonic/Shadow had been missed, so Circle still light dashed.
// Packed as: bits 0..1 = VitaActionGateMode, bits 8..15 = allowed action ID (when kActGateOnlyId).
enum VitaActionGateMode : uint8_t {
    kActGateAllowAll = 0,  // Classic GC / menus: untouched SA2B Action Window
    kActGateSuppress = 1,  // Suppress ALL Action Window items so Roll/SpinDash/Bounce/Punch/Laser never get hijacked
    kActGateOnlyId   = 2,  // Allow ONLY actionGateId (if present in windowItems); otherwise return 0
};
inline std::atomic<uint32_t> g_vitaActionGate{0};

inline uint32_t packVitaActionGate(uint8_t mode, uint8_t id) {
    return uint32_t(mode & 3u) | (uint32_t(id) << 8);
}
inline VitaActionGateMode unpackVitaActionGateMode(uint32_t v) {
    return VitaActionGateMode(v & 3u);
}
inline uint8_t unpackVitaActionGateId(uint32_t v) {
    return uint8_t((v >> 8) & 0xFFu);
}

// Wave 92: whether this pad read replaces the gate. In modern split every B press comes with its gate; a later read
// without B (button already released) must not reopen the window before the game has used that press.
inline bool vitaActionGateUpdates(bool inActiveStage, int controlPreset, uint16_t gcButtons) {
    return !inActiveStage || controlPreset != 1 || (gcButtons & kGcB) != 0u;
}

// Pure Action Window filter matching all SA2B CheckActionWindow functions:
// Given the live window items [0..count-1] and our gate, returns true to let SA2B run
// (with outSelectId written to obj2+0x0D if non-zero), or false to immediately return 0.
inline bool filterActionWindowDispatch(uint32_t gatePacked, const uint8_t* windowItems, uint8_t windowCount,
                                       uint8_t& outSelectId) {
    outSelectId = 0u;
    const VitaActionGateMode mode = unpackVitaActionGateMode(gatePacked);
    if (mode == kActGateAllowAll) return true;
    if (mode == kActGateSuppress) return false;
    const uint8_t wantId = unpackVitaActionGateId(gatePacked);
    if (wantId == 0u) return false;
    const uint8_t n = std::min<uint8_t>(windowCount, 8u);
    for (uint8_t i = 0; i < n; ++i) {
        if (windowItems[i] == wantId) {
            outSelectId = wantId;
            return true;
        }
    }
    return false;
}

enum VitaHudBtn : uint8_t {
    kHudBtnNone = 0,
    kHudBtnR    = 1,  // R shoulder (Light Dash / Dig / Lock-On)
    kHudBtnSq   = 2,  // Square (World Interact)
    kHudBtnTri  = 3,  // Triangle (Mystic Melody / Magic Gloves / Sunglasses / Special)
    kHudBtnO    = 4,  // Circle (Somersault / Spin Dash / Punch / Mech Punch)
};

struct VitaPromptSnapshot {
    bool inActiveStage = false;
    bool isPaused = false;
    uint8_t charId = 0;    // 0=Sonic,1=Shadow,2=TailsFoot,3=EggFoot,4=Knux,5=Rouge,6=TailsMech,7=EggMech
    uint8_t hudBtn = 0;    // VitaHudBtn replacing SA2B's red B icon in top-right Action Window
    uint8_t hudAlpha = 0;  // SA2B's live fade alpha (0..255)
    uint16_t hudX0 = 592;  // SA2B 640x480 quad left X
    uint16_t hudY0 = 40;   // SA2B 640x480 quad top Y
    uint8_t hudW = 32;     // SA2B 640x480 quad width
    uint8_t hudH = 32;     // SA2B 640x480 quad height
};

// Map SA2B CharID -> 0: Sonic/Shadow, 1: Knuckles/Rouge, 2: Tails/Eggman Mech, 3: Tails/Eggman Foot
inline int vitaCharFamily(uint8_t charId) {
    if (charId == 0u || charId == 1u) return 0;
    if (charId == 4u || charId == 5u) return 1;
    if (charId == 6u || charId == 7u) return 2;
    return 3;
}

struct VitaGameContext {
    bool inActiveStage = false;
    bool inChaoWorld = false;  // Wave 84: level == 90 (Chao Garden / Lobby / Kindergarten / Stadium)
    bool isPaused = false;     // GameState == 0x11 (in-stage Pause screen)
    uint8_t charId = 0;        // 0=Sonic,1=Shadow,2=TailsFoot,3=EggFoot,4=Knux,5=Rouge,6=TailsMech,7=EggMech
    uint8_t action = 0;        // EntityData1 + 0x00
    uint16_t status = 0;       // EntityData1 + 0x04 (bits 0..1 = grounded/on-obj, bit 9 = LS charge, bit 12 = holding)
    uint8_t windowCount = 0;   // CharObj2Base + 0x0C (clamped 0..8)
    uint8_t windowSelected = 0; // CharObj2Base + 0x0D
    uint8_t windowItems[8]{};  // CharObj2Base + 0x04..0x0B
    uint16_t hudBtnX0 = 592;   // Live 640x480 Action Window B-icon quad from f_80010510
    uint16_t hudBtnY0 = 40;
    uint8_t hudBtnW = 32;
    uint8_t hudBtnH = 32;
    uint8_t hudBtnAlpha = 255;
};

struct VitaControlsState {
    uint8_t recenterFrames = 0;  // remaining game frames for L-tap camera recenter (L+R pulse)
};

struct VitaPadOut {
    uint16_t gcButtons = 0;
    int8_t stickX = 0;
    int8_t stickY = 0;
    int8_t subX = 0;
    int8_t subY = 0;
    uint8_t trigL = 0;
    uint8_t trigR = 0;
    bool wantSelectWindow = false;
    uint8_t selectWindowId = 0;
    uint8_t actionGateMode = kActGateAllowAll;  // Wave 84: strict per-button Action Window filter
    uint8_t actionGateId = 0;
};

inline bool isStageEligibleForControls(uint32_t gameState, int16_t level, uint32_t obj1, uint32_t obj2,
                                       uint8_t controllerEnabled = 1u) {
    if (gameState != 0x10u) return false;
    // Automatically revert to 100% classic GC whenever a Chao menu, Kindergarten, Black Market,
    // Exit dialog, Transporter, Race, Cutscene, or Goal Pose disables player movement.
    if (controllerEnabled == 0u) return false;
    if (obj1 < 0x80000000u || obj1 >= 0x81800000u) return false;
    if (obj2 < 0x80000000u || obj2 >= 0x81800000u) return false;
    // Keep Kart Racing stages (70=Route 101, 71=Route 280, 72=2P Kart) pure classic GC.
    // Wave 84: Chao World (90) is now enabled for Modern Full Split & Right-Stick Camera!
    if (level == 70 || level == 71 || level == 72) return false;
    return true;
}

inline uint16_t vitaBtnsToGcClassic(uint32_t btns) {
    uint16_t b = 0;
    if (btns & kVitaLeft)     b |= kGcLeft;
    if (btns & kVitaRight)    b |= kGcRight;
    if (btns & kVitaDown)     b |= kGcDown;
    if (btns & kVitaUp)       b |= kGcUp;
    if (btns & kVitaSelect)   b |= kGcZ;
    if (btns & kVitaR)        b |= kGcR;
    if (btns & kVitaL)        b |= kGcL;
    if (btns & kVitaCross)    b |= kGcA;
    if (btns & kVitaCircle)   b |= kGcB;
    if (btns & kVitaSquare)   b |= kGcX;
    if (btns & kVitaTriangle) b |= kGcY;
    if (btns & kVitaStart)    b |= kGcStart;
    return b;
}

inline void processLeftStick(uint8_t rawLx, uint8_t rawLy, int deadzonePct, bool diagonalBoost,
                             int8_t& outX, int8_t& outY) {
    const float dx = float(int(rawLx) - 128);
    const float dy = -float(int(rawLy) - 128);  // GameCube Y+ is UP
    const float r = std::sqrt(dx * dx + dy * dy);
    const int dzPct = std::clamp(deadzonePct, 5, 25);
    const float dz = 127.0f * (float(dzPct) * 0.01f);
    if (r <= dz || r < 1e-4f) {
        outX = 0;
        outY = 0;
        return;
    }
    // Smooth radial rescale from [dz, 127] -> [0, 127] so movement ramps smoothly from zero.
    const float rescaledR = std::min(127.0f, (r - dz) * (127.0f / (127.0f - dz)));
    const float boost = diagonalBoost ? 1.14f : 1.0f;
    const float scale = (rescaledR / r) * boost;
    const float fx = std::clamp(dx * scale, -127.0f, 127.0f);
    const float fy = std::clamp(dy * scale, -127.0f, 127.0f);
    outX = int8_t(std::lround(fx));
    outY = int8_t(std::lround(fy));
}

inline int8_t processRawAxis(uint8_t v, bool invert, int deadzone = 10) {
    int d = int(v) - 128;
    if (d > -deadzone && d < deadzone) d = 0;
    if (invert) d = -d;
    return int8_t(std::clamp(d, -127, 127));
}

namespace ctrl_detail {

inline bool isWorldInteract(uint8_t id) {
    // Pick Up, Put Down, Throw, Pet, Give, Plant, Shake, Grab, Pull, Talk, Switch, Chao Box, Whistle, Hint Monitor, Doors.
    return id == 0x0Au || (id >= 0x13u && id <= 0x32u);
}

inline bool isChaoInteract(uint8_t id) {
    // In Chao World (level 90), every non-zero, non-attack, non-special window prompt (Pet, Pick Up,
    // Drop, Throw, Whistle, Give Fruit, Plant, Shake Tree, Talk, Enter Door, Exit...) maps to Square.
    return id != 0u && id != 0x3Cu && id != 0x47u && id != 0x52u && id != 0x53u;
}

// Wave 92: 0x3B is the ring dash. 0x3C (Light Attack, fired by letting go of a full Spin Dash) stays on Circle.
inline bool isSonicLightDash(uint8_t id) {
    return id == 0x3Bu;
}

inline bool isSonicSpecial(uint8_t id) {
    // Mystic Melody (0x53), Magic Gloves (0x4A), 2P Specials (0x54..0x56)
    return id == 0x53u || id == 0x4Au || (id >= 0x54u && id <= 0x56u);
}

inline bool isKnuxDig(uint8_t id) {
    // Ground/Wall/Air Dig (0x3D, 0x40, 0x41, 0x44) and Drill/Swim Dive (0x4E)
    return id == 0x3Du || id == 0x40u || id == 0x41u || id == 0x44u || id == 0x4Eu;
}

inline bool isKnuxAttack(uint8_t id) {
    // Punch / Spiral Upper / Hammer Attack
    return id == 0x47u || id == 0x4Au || id == 0x4Du;
}

inline bool isKnuxSpecial(uint8_t id) {
    // Sunglasses (0x52), Mystic Melody (0x53), 2P Specials (0x54..0x57)
    return id == 0x52u || id == 0x53u || (id >= 0x54u && id <= 0x57u);
}

inline bool isMechPunch(uint8_t id) {
    return id == 0x3Du || id == 0x3Eu;
}

inline bool isMechSpecial(uint8_t id) {
    // Mystic Melody (0x53) / Mech specials (0x3F..0x41)
    return id == 0x53u || (id >= 0x3Fu && id <= 0x41u);
}

template <typename Pred>
inline uint8_t findWindowItem(const VitaGameContext& ctx, Pred pred) {
    const uint8_t n = std::min<uint8_t>(ctx.windowCount, 8u);
    // Respect the player's currently cycled Action Window selection (Triangle / Y) if it matches this role.
    if (ctx.windowSelected != 0u && pred(ctx.windowSelected)) {
        for (uint8_t i = 0; i < n; ++i) {
            if (ctx.windowItems[i] == ctx.windowSelected) return ctx.windowSelected;
        }
    }
    for (uint8_t i = 0; i < n; ++i) {
        if (pred(ctx.windowItems[i])) return ctx.windowItems[i];
    }
    return 0;
}

inline void selectOnlyAction(VitaPadOut& out, uint8_t actionId) {
    out.gcButtons |= kGcB;
    if (actionId != 0) {
        out.wantSelectWindow = true;
        out.selectWindowId = actionId;
        out.actionGateMode = kActGateOnlyId;
        out.actionGateId = actionId;
    }
}

inline void suppressActionWindow(VitaPadOut& out) {
    out.gcButtons |= kGcB;
    // Never overwrite an explicit targeted action already requested by a higher-priority button this frame.
    if (out.actionGateMode != kActGateOnlyId) {
        out.actionGateMode = kActGateSuppress;
        out.actionGateId = 0;
    }
}

}  // namespace ctrl_detail

// Compute the GameCube controller output for one poll.
// - effBtns: effective Vita buttons (live | activePress) & ~activeRelease
// - newGameFrame: true once per game frame (advances L-recenter pulse timer)
// - lPressedEdge: true when physical L was newly pressed this game frame
inline VitaPadOut evaluateVitaControls(uint32_t effBtns, uint8_t rawLx, uint8_t rawLy,
                                       uint8_t rawRx, uint8_t rawRy,
                                       bool newGameFrame, bool lPressedEdge,
                                       const VitaControlsConfig& cfg,
                                       const VitaGameContext& ctx,
                                       VitaControlsState& state) {
    VitaPadOut out{};

    // Left stick ALWAYS benefits from smooth radial deadzone + optional diagonal boost.
    processLeftStick(rawLx, rawLy, cfg.stickDeadzonePct, cfg.diagonalBoost, out.stickX, out.stickY);

    // Menus, Pause, Cutscenes, Chao World, Kart Racing -> 100% pure Classic GameCube!
    if (!ctx.inActiveStage) {
        state.recenterFrames = 0;
        out.gcButtons = vitaBtnsToGcClassic(effBtns);
        out.subX = processRawAxis(rawRx, false, 10);
        out.subY = processRawAxis(rawRy, true, 10);
        out.trigL = (effBtns & kVitaL) ? 255u : 0u;
        out.trigR = (effBtns & kVitaR) ? 255u : 0u;
        return out;
    }

    // ---- Active 3D Stage Gameplay ----
    // 1. Common buttons (D-Pad, Start, Select->Z, Cross->A Jump/Homing/Glide/Hover)
    if (effBtns & kVitaLeft)   out.gcButtons |= kGcLeft;
    if (effBtns & kVitaRight)  out.gcButtons |= kGcRight;
    if (effBtns & kVitaDown)   out.gcButtons |= kGcDown;
    if (effBtns & kVitaUp)     out.gcButtons |= kGcUp;
    if (effBtns & kVitaSelect) out.gcButtons |= kGcZ;
    if (effBtns & kVitaStart)  out.gcButtons |= kGcStart;
    if (effBtns & kVitaCross)  out.gcButtons |= kGcA;

    const bool modernSplit = (cfg.controlPreset == 1);

    if (!modernSplit) {
        // Classic GC face + shoulder layout (with optional Right-Stick Cam overlaid below).
        if (effBtns & kVitaCircle)   out.gcButtons |= kGcB;
        if (effBtns & kVitaSquare)   out.gcButtons |= kGcX;
        if (effBtns & kVitaTriangle) out.gcButtons |= kGcY;
        if (effBtns & kVitaL) { out.gcButtons |= kGcL; out.trigL = 255u; }
        if (effBtns & kVitaR) { out.gcButtons |= kGcR; out.trigR = 255u; }
        state.recenterFrames = 0;
    } else {
        // ---- Modern Full Split (ALL Character Families) ----
        const bool grounded = (ctx.status & 0x0003u) != 0u;
        const bool holdingObj = (ctx.status & 0x1000u) != 0u;
        const bool btnR = (effBtns & kVitaR) != 0u;
        const bool btnO = (effBtns & kVitaCircle) != 0u;
        const bool btnSq = (effBtns & kVitaSquare) != 0u;
        const bool btnTri = (effBtns & kVitaTriangle) != 0u;
        const bool btnL = (effBtns & kVitaL) != 0u;

        // L Button Role: 0 = Recenter Cam (3-frame L+R pulse), 1 = Bounce/Dive, 2 = Cam Left
        if (cfg.lButtonRole == 0) {
            if (newGameFrame && state.recenterFrames > 0) {
                state.recenterFrames--;
            }
            if (lPressedEdge) {
                state.recenterFrames = 4;  // ~133 ms @ 30 FPS / ~67 ms @ 60 FPS
            }
            if (state.recenterFrames > 0) {
                out.gcButtons |= (kGcL | kGcR);
                out.trigL = 255u;
                out.trigR = 255u;
            }
        } else {
            state.recenterFrames = 0;
            if (cfg.lButtonRole == 2 && btnL) {
                out.gcButtons |= kGcL;
                out.trigL = 255u;
            }
        }

        const bool lIsAirSpecial = (cfg.lButtonRole == 1);
        auto findInteract = [&]() -> uint8_t {
            return ctx.inChaoWorld ? ctrl_detail::findWindowItem(ctx, ctrl_detail::isChaoInteract)
                                   : ctrl_detail::findWindowItem(ctx, ctrl_detail::isWorldInteract);
        };

        if (ctx.charId == 0u || ctx.charId == 1u) {
            // === SONIC / SHADOW (incl. Amy / Metal Sonic / Super / Chao World) ===
            const uint8_t lightDashId = ctx.inChaoWorld ? 0u : ctrl_detail::findWindowItem(ctx, ctrl_detail::isSonicLightDash);
            const uint8_t interactId  = findInteract();
            const uint8_t specialId   = ctrl_detail::findWindowItem(ctx, ctrl_detail::isSonicSpecial);
            const bool onRailOrGroundMove =
                grounded ||
                ctx.action == 0x57u ||                                  // Spin Dash charge
                (ctx.action >= 0x3Du && ctx.action <= 0x44u) ||         // Somersault combo
                (ctx.action >= 0x4Cu && ctx.action <= 0x51u) ||         // Rail grind / crouch
                (ctx.status & 0x0200u) != 0u;                           // Light Speed Attack charge

            // Priority order: dedicated targeted actions first so specific buttons always win cleanly.
            if (btnR) {
                // Dedicated Light Speed Dash: ONLY fires when rings are actually in range!
                if (lightDashId != 0) {
                    ctrl_detail::selectOnlyAction(out, lightDashId);
                }
            }
            if (btnTri) {
                // Dedicated Mystic Melody / Magic Gloves / 2P Special, fallback Y (cycle HUD)
                if (specialId != 0) {
                    ctrl_detail::selectOnlyAction(out, specialId);
                } else {
                    out.gcButtons |= kGcY;
                }
            }
            if (btnSq) {
                // Dedicated World/Chao Interact on ground; Mid-Air Bounce when L isn't Bounce (never hijacked!)
                if (interactId != 0) {
                    ctrl_detail::selectOnlyAction(out, interactId);
                } else if (holdingObj) {
                    ctrl_detail::suppressActionWindow(out);
                } else if (!grounded && !lIsAirSpecial) {
                    ctrl_detail::suppressActionWindow(out);
                }
            }
            if (lIsAirSpecial && btnL) {
                // Dedicated Mid-Air Bounce on L (never hijacked by rings or switches!)
                if (!grounded && !holdingObj) {
                    ctrl_detail::suppressActionWindow(out);
                }
            }
            if (btnO) {
                // Dedicated Somersault / Spin Dash / Rail Grind Crouch (never hijacked by Light Dash/Interact/Special,
                // never bounces in mid-air, and never accidentally throws a held object/Chao!)
                if (onRailOrGroundMove && !holdingObj) {
                    ctrl_detail::suppressActionWindow(out);
                }
            }
        } else if (ctx.charId == 4u || ctx.charId == 5u) {
            // === KNUCKLES / ROUGE (Stages & Chao World) ===
            const uint8_t digId      = ctx.inChaoWorld ? 0u : ctrl_detail::findWindowItem(ctx, ctrl_detail::isKnuxDig);
            const uint8_t attackId   = ctrl_detail::findWindowItem(ctx, ctrl_detail::isKnuxAttack);
            const uint8_t interactId = findInteract();
            const uint8_t specialId  = ctrl_detail::findWindowItem(ctx, ctrl_detail::isKnuxSpecial);

            if (btnR) {
                // Dedicated Dig (ground/wall) & Drill/Swim Dive (air/water) - never hijacked by hints/boxes!
                if (digId != 0) {
                    ctrl_detail::selectOnlyAction(out, digId);
                } else if (!grounded && !holdingObj && !ctx.inChaoWorld) {
                    ctrl_detail::suppressActionWindow(out);
                }
            }
            if (btnTri) {
                // Dedicated 1-button Sunglasses / Mystic Melody / 2P Special, fallback Y
                if (specialId != 0) {
                    ctrl_detail::selectOnlyAction(out, specialId);
                } else {
                    out.gcButtons |= kGcY;
                }
            }
            if (btnSq) {
                // Dedicated World/Chao Interact (Pick Up / Pet / Drop / Switch / Hint / Chao Box)
                if (interactId != 0) {
                    ctrl_detail::selectOnlyAction(out, interactId);
                } else if (holdingObj) {
                    ctrl_detail::suppressActionWindow(out);
                }
            }
            if (lIsAirSpecial && btnL) {
                // Dedicated Drill Dive / Dig on L
                if (digId != 0) {
                    ctrl_detail::selectOnlyAction(out, digId);
                } else if (!grounded && !holdingObj && !ctx.inChaoWorld) {
                    ctrl_detail::suppressActionWindow(out);
                }
            }
            const bool inPunchCombo = (ctx.action >= 0x47u && ctx.action <= 0x4Du);
            if (btnO) {
                // Dedicated Punch / Kick Combo / Spiral Upper (grounded or mid-combo ONLY):
                // NEVER Drill Dives in mid-air, digs a wall, reads a hint, toggles Sunglasses, or drops a held Chao!
                if (!holdingObj) {
                    if (attackId != 0) {
                        ctrl_detail::selectOnlyAction(out, attackId);
                    } else if (grounded || inPunchCombo) {
                        ctrl_detail::suppressActionWindow(out);
                    }
                }
            }
        } else if (ctx.charId == 6u || ctx.charId == 7u) {
            // === TAILS / EGGMAN MECH ===
            const uint8_t punchId    = ctrl_detail::findWindowItem(ctx, ctrl_detail::isMechPunch);
            const uint8_t interactId = findInteract();
            const uint8_t specialId  = ctrl_detail::findWindowItem(ctx, ctrl_detail::isMechSpecial);

            if (btnR) {
                // Dedicated Lock-On Laser (hold & release) / Vulcan Cannon (tap):
                // Wave 84: strictly suppresses Action Window so aiming near a box/switch NEVER grabs it!
                if (!holdingObj) {
                    ctrl_detail::suppressActionWindow(out);
                }
            }
            if (btnTri) {
                // Dedicated Mystic Melody / 2P Special, fallback Y
                if (specialId != 0) {
                    ctrl_detail::selectOnlyAction(out, specialId);
                } else {
                    out.gcButtons |= kGcY;
                }
            }
            if (btnSq) {
                // Dedicated World Interact (zero accidental cannon fire near switches/boxes!)
                if (interactId != 0) {
                    ctrl_detail::selectOnlyAction(out, interactId);
                } else if (holdingObj) {
                    ctrl_detail::suppressActionWindow(out);
                }
            }
            if (lIsAirSpecial && btnL) {
                // Dedicated Mech Punch on L
                if (punchId != 0) {
                    ctrl_detail::selectOnlyAction(out, punchId);
                }
            }
            if (btnO) {
                // Dedicated Mech Punch (when in window) or secondary cannon fire (never grabs boxes/switches!)
                if (!holdingObj) {
                    if (punchId != 0) {
                        ctrl_detail::selectOnlyAction(out, punchId);
                    } else {
                        ctrl_detail::suppressActionWindow(out);
                    }
                }
            }
        } else {
            // === TAILS / EGGMAN ON FOOT (CharID 2 / 3 - Chao World & 2P) ===
            const uint8_t interactId = findInteract();
            const uint8_t tailAtkId  = ctrl_detail::findWindowItem(ctx, [](uint8_t id) { return id == 0x3Cu; });
            const uint8_t melodyId   = ctrl_detail::findWindowItem(ctx, [](uint8_t id) { return id == 0x53u; });

            if (btnSq) {
                // Dedicated World/Chao Interact (Pet / Pick Up / Drop / Throw / Whistle / Doors)
                if (interactId != 0) {
                    ctrl_detail::selectOnlyAction(out, interactId);
                } else if (holdingObj) {
                    ctrl_detail::suppressActionWindow(out);
                }
            }
            if (btnTri) {
                if (melodyId != 0) {
                    ctrl_detail::selectOnlyAction(out, melodyId);
                } else {
                    out.gcButtons |= kGcY;
                }
            }
            if (btnR || btnO) {
                // Dedicated Tail Swipe / Foot Attack (never grabs/throws a Chao by mistake!)
                if (!holdingObj) {
                    if (tailAtkId != 0) {
                        ctrl_detail::selectOnlyAction(out, tailAtkId);
                    } else if (grounded) {
                        ctrl_detail::suppressActionWindow(out);
                    }
                }
            }
        }
    }

    // ---- Right-Stick Camera (active stages only; works in both Modern Split and Classic GC!) ----
    if (cfg.rightStickCam != 0) {
        const int rx = int(rawRx) - 128;
        constexpr int kCamDeadzone = 34;  // ~27% to prevent drift on worn Vita right sticks
        // Don't fight an active L-recenter pulse (which holds L+R together).
        if (state.recenterFrames == 0 && (rx <= -kCamDeadzone || rx >= kCamDeadzone)) {
            bool camRight = (rx > 0);
            if (cfg.rightStickCam == 2) camRight = !camRight;  // Invert X
            const int mag = std::min(127, std::abs(rx) - kCamDeadzone);
            const uint8_t trigVal = uint8_t(std::clamp(140 + (mag * 115) / (127 - kCamDeadzone), 140, 255));
            if (camRight) {
                out.gcButtons |= kGcR;
                out.trigR = std::max(out.trigR, trigVal);
            } else {
                out.gcButtons |= kGcL;
                out.trigL = std::max(out.trigL, trigVal);
            }
        }
        // Keep C-stick neutral while right stick drives L/R camera.
        out.subX = 0;
        out.subY = 0;
    } else {
        out.subX = processRawAxis(rawRx, false, 10);
        out.subY = processRawAxis(rawRy, true, 10);
    }

    return out;
}

// Compute which PlayStation button corresponds to the action currently shown in SA2B's top-right Action Window.
// Mirrors SA2B's f_8000FCDC selection & visibility rules so the replacement icon matches the shown text 1:1.
inline uint8_t resolveHudShownButton(const VitaGameContext& ctx, const VitaControlsConfig& cfg) {
    if (!ctx.inActiveStage || cfg.controlPreset != 1 || ctx.windowCount == 0u) return kHudBtnNone;
    const uint8_t n = std::min<uint8_t>(ctx.windowCount, 8u);
    uint8_t shown = 0u;
    for (uint8_t i = 0; i < n; ++i) {
        if (ctx.windowItems[i] == ctx.windowSelected) {
            shown = ctx.windowSelected;
            break;
        }
    }
    if (shown == 0u) shown = ctx.windowItems[0];
    if (shown == 0u) return kHudBtnNone;
    // Match SA2B f_8000FCDC hidden-window filters (Knux/Rouge 0x47 punch, Foot 0x3C tail attack)
    if ((ctx.charId == 4u || ctx.charId == 5u) && shown == 0x47u) return kHudBtnNone;
    if ((ctx.charId == 2u || ctx.charId == 3u) && shown == 0x3Cu) return kHudBtnNone;

    if (ctx.inChaoWorld) {
        if (ctrl_detail::isChaoInteract(shown)) return kHudBtnSq;
        if (shown == 0x52u || shown == 0x53u)   return kHudBtnTri;
        return kHudBtnO;
    }

    if (ctx.charId == 0u || ctx.charId == 1u) {
        if (ctrl_detail::isSonicLightDash(shown)) return kHudBtnR;
        if (ctrl_detail::isWorldInteract(shown))  return kHudBtnSq;
        if (ctrl_detail::isSonicSpecial(shown))   return kHudBtnTri;
        return kHudBtnO;
    }
    if (ctx.charId == 4u || ctx.charId == 5u) {
        if (ctrl_detail::isKnuxDig(shown))       return kHudBtnR;
        if (ctrl_detail::isWorldInteract(shown)) return kHudBtnSq;
        if (ctrl_detail::isKnuxSpecial(shown))   return kHudBtnTri;
        return kHudBtnO;
    }
    if (ctx.charId == 6u || ctx.charId == 7u) {
        if (ctrl_detail::isWorldInteract(shown)) return kHudBtnSq;
        if (ctrl_detail::isMechPunch(shown))     return kHudBtnO;
        if (ctrl_detail::isMechSpecial(shown))   return kHudBtnTri;
        return kHudBtnR;
    }
    if (ctrl_detail::isWorldInteract(shown)) return kHudBtnSq;
    if (shown == 0x53u) return kHudBtnTri;
    return kHudBtnO;
}

// Wave 84: Per-frame synced HUD button resolution (called right when f_80010510 draws the B quad).
// Preserves the last shown PS button during the closing fade animation after windowCount drops to 0.
inline uint8_t resolveSyncedHudButton(const VitaGameContext& ctx, const VitaControlsConfig& cfg,
                                      uint8_t& lastShownBtn) {
    if (!ctx.inActiveStage || cfg.controlPreset != 1) {
        lastShownBtn = kHudBtnNone;
        return kHudBtnNone;
    }
    const uint8_t live = resolveHudShownButton(ctx, cfg);
    if (live != kHudBtnNone) {
        lastShownBtn = live;
        return live;
    }
    if (ctx.hudBtnAlpha >= 8u && lastShownBtn != kHudBtnNone) {
        return lastShownBtn;
    }
    lastShownBtn = kHudBtnNone;
    return kHudBtnNone;
}

inline uint64_t packVitaPromptAtomWithBtn(const VitaGameContext& ctx, uint8_t hudBtn) {
    if (!ctx.inActiveStage && !ctx.isPaused) return 0ull;
    const uint16_t x0 = uint16_t(std::clamp<int>(ctx.hudBtnX0, 0, 1023));
    const uint16_t y0 = uint16_t(std::clamp<int>(ctx.hudBtnY0, 0, 511));
    const uint8_t  w  = uint8_t(std::clamp<int>(ctx.hudBtnW, 0, 127));
    const uint8_t  h  = uint8_t(std::clamp<int>(ctx.hudBtnH, 0, 127));
    uint64_t atom = 0ull;
    if (ctx.inActiveStage) atom |= 1ull;
    if (ctx.isPaused)      atom |= (1ull << 1);
    atom |= (uint64_t(ctx.charId & 0x0Fu) << 2);
    atom |= (uint64_t(hudBtn & 0x07u) << 6);
    atom |= (uint64_t(ctx.hudBtnAlpha) << 9);
    atom |= (uint64_t(x0) << 17);
    atom |= (uint64_t(y0) << 27);
    atom |= (uint64_t(w) << 36);
    atom |= (uint64_t(h) << 43);
    return atom;
}

inline uint64_t packVitaPromptAtom(const VitaGameContext& ctx, const VitaControlsConfig& cfg) {
    return packVitaPromptAtomWithBtn(ctx, resolveHudShownButton(ctx, cfg));
}

inline VitaPromptSnapshot unpackVitaPromptAtom(uint64_t atom) {
    VitaPromptSnapshot s{};
    s.inActiveStage = (atom & 1ull) != 0ull;
    s.isPaused      = ((atom >> 1) & 1ull) != 0ull;
    s.charId        = uint8_t((atom >> 2) & 0x0Fu);
    s.hudBtn        = uint8_t((atom >> 6) & 0x07u);
    s.hudAlpha      = uint8_t((atom >> 9) & 0xFFu);
    s.hudX0         = uint16_t((atom >> 17) & 0x3FFu);
    s.hudY0         = uint16_t((atom >> 27) & 0x1FFu);
    s.hudW          = uint8_t((atom >> 36) & 0x7Fu);
    s.hudH          = uint8_t((atom >> 43) & 0x7Fu);
    return s;
}

// Pure helper for Fast Spin Dash timer acceleration (tested directly on Mac).
// fastSpinDashMode: 0 = Stock (24f / 0.40s), 1 = Fast (7f / 0.12s), 2 = Turbo (4f / 0.06s).
inline bool shouldBoostSpinDashTimer(bool inActiveStage, uint8_t charId, int fastSpinDashMode,
                                     uint16_t gcButtons, int16_t curTimer, int16_t& newTimer) {
    if (!inActiveStage || fastSpinDashMode <= 0) return false;
    if (charId != 0u && charId != 1u) return false;  // Sonic / Shadow family only
    if ((gcButtons & (kGcB | kGcX)) == 0u) return false;
    const int16_t threshold = (fastSpinDashMode >= 2) ? kTurboSpinDashFrames : kFastSpinDashFrames;
    if (curTimer >= threshold && curTimer < kStockSpinDashFrames) {
        newTimer = kStockSpinDashFrames;
        return true;
    }
    return false;
}

// Pure helper for Skip Boot Logos (otherprintD.rel module 92 logo hold timer at bss + 0x0C).
inline bool shouldSkipBootLogoTimer(bool skipBootLogos, bool rel92Linked, uint32_t rel92Bss, uint32_t curTimer) {
    if (!skipBootLogos || !rel92Linked) return false;
    if (rel92Bss < 0x80000000u || rel92Bss > 0x817FFF00u) return false;
    return curTimer < kBootLogoSkipThreshold;
}

// Pure helper for non-destructive Stage Select Unlock All (advertiseD.rel module 91 BSS + 0xD3FC, 33 u32s).
inline bool canWriteStageSelectUnlocks(bool unlockAllStages, bool rel91Linked, uint32_t rel91Bss) {
    if (!unlockAllStages || !rel91Linked) return false;
    if (rel91Bss < 0x80000000u || rel91Bss > 0x817E0000u) return false;
    return true;
}

// Double-buffered per-game-frame digital button latch.
// Freezes effective digital buttons across multiple 60 Hz VI polls of the same game frame so a press
// arriving on VI #2 of a slow frame NEVER leaks early AND then double-triggers as a phantom second press
// on the next game frame (which previously cancelled Rouge/Knuckles jumps into instant mid-air glide!).
struct VitaFrameLatch {
    uint32_t prevLiveBtns = 0u;
    uint32_t queuedPress = 0u;
    uint32_t queuedRelease = 0u;
    uint32_t activePress = 0u;
    uint32_t activeRelease = 0u;
    uint32_t frameEffBtns = 0u;
    uint64_t deliveredFrame = ~0ull;

    void reset() {
        prevLiveBtns = 0u;
        queuedPress = 0u;
        queuedRelease = 0u;
        activePress = 0u;
        activeRelease = 0u;
        frameEffBtns = 0u;
    }

    // Call once per VI poll. Returns true when a new game frame started and outputs the frozen effBtns.
    bool poll(uint32_t liveBtns, uint32_t anyPressed, uint32_t anyReleased, uint32_t latchMask,
              uint64_t curFrame, uint32_t& outEffBtns, uint32_t& outActivePress) {
        const uint32_t quickRetap    = (prevLiveBtns & anyReleased & liveBtns) & latchMask;
        const uint32_t newlyPressed  = ((anyPressed  & ~prevLiveBtns) | quickRetap) & latchMask;
        const uint32_t newlyReleased = (anyReleased &  prevLiveBtns & ~quickRetap) & latchMask;
        prevLiveBtns = liveBtns;

        if (newlyPressed) {
            queuedPress |= newlyPressed;
            queuedRelease &= ~newlyPressed;
        }
        if (newlyReleased) {
            // Preserve a brief tap's press edge if press + release occur in the same frame.
            queuedRelease |= (newlyReleased & ~queuedPress);
        }

        const bool newGameFrame = (curFrame != deliveredFrame);
        if (newGameFrame) {
            deliveredFrame = curFrame;
            activePress = queuedPress;
            activeRelease = queuedRelease;
            queuedPress = 0u;
            queuedRelease = 0u;
            frameEffBtns = (liveBtns | activePress) & ~activeRelease;
        }
        outEffBtns = frameEffBtns;
        outActivePress = activePress;
        return newGameFrame;
    }
};

}  // namespace rt
