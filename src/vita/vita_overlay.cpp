// Sleek in-game PS Vita Settings Overlay Menu & Performance HUD for Sonic Adventure 2: Battle.
// Renders in a single batched vitaGL pass (2 draw calls: solid/gradient quads + crisp bitmap font)
// in virtual 960x544 16:9 coordinates so layout scales cleanly across 480x272..960x544.
#include "vita/vita_overlay.h"

#include "runtime/runtime.h"
#include "vita/vita_controls.h"
#include "vita/vita_event_test.h"
#include "vita/vita_gx.h"
#include "vita/vita_menu_sfx.h"

#include <vitaGL.h>
#include <psp2/kernel/processmgr.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/power.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

namespace rt {

// External live runtime controls exposed by vita_hle_fast.cpp, vita_audio.cpp, hle_dvd.cpp, vita_gx.cpp
extern bool g_vitaAudioReverb;
extern float g_vitaDrawDistScale;
extern int g_vitaMipmaps;
void setFastDiscConfig(bool on);
void audioSetVolume(bool enabled, float volume);
void vitaMixSetLevels(int musicPct, int voicePct, int sfxPct, int duckDb);  // Wave 67 (vita_hle_fast.cpp)
bool vitaSetCpuClock(int cfgMhz);  // Wave 68 (vita_oc.cpp)
void vitaMenuSfxPlay(MenuSfx id, int volumePct);  // Wave 98 (vita_audio.cpp)

std::atomic<bool> g_vitaInputBlocked{false};
std::atomic<bool> g_vitaOverlayPauseReq{false};

namespace {

// ---- Crisp 8x8 bitmap font: printable ASCII 0x20..0x7E (0..94) + French accents (95..112) ----
// Clean geometric sans-serif style with strong legibility on PS Vita OLED/LCD screens.
static constexpr int kGlyphCount = 113;
static const u8 kFont8x8[kGlyphCount][8] = {
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00}, // ' ' (32)
    {0x18,0x3C,0x3C,0x18,0x18,0x00,0x18,0x00}, // '!' (33)
    {0x66,0x66,0x24,0x00,0x00,0x00,0x00,0x00}, // '"' (34)
    {0x6C,0x6C,0xFE,0x6C,0xFE,0x6C,0x6C,0x00}, // '#' (35)
    {0x18,0x3E,0x60,0x3C,0x06,0x7C,0x18,0x00}, // '$' (36)
    {0x00,0xC6,0xCC,0x18,0x30,0x66,0xC6,0x00}, // '%' (37)
    {0x38,0x6C,0x38,0x76,0xDC,0xCC,0x76,0x00}, // '&' (38)
    {0x18,0x18,0x30,0x00,0x00,0x00,0x00,0x00}, // '\'' (39)
    {0x0C,0x18,0x30,0x30,0x30,0x18,0x0C,0x00}, // '(' (40)
    {0x30,0x18,0x0C,0x0C,0x0C,0x18,0x30,0x00}, // ')' (41)
    {0x00,0x66,0x3C,0xFF,0x3C,0x66,0x00,0x00}, // '*' (42)
    {0x00,0x18,0x18,0x7E,0x18,0x18,0x00,0x00}, // '+' (43)
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x30}, // ',' (44)
    {0x00,0x00,0x00,0x7E,0x00,0x00,0x00,0x00}, // '-' (45)
    {0x00,0x00,0x00,0x00,0x00,0x18,0x18,0x00}, // '.' (46)
    {0x06,0x0C,0x18,0x30,0x60,0xC0,0x80,0x00}, // '/' (47)
    {0x7C,0xC6,0xCE,0xD6,0xE6,0xC6,0x7C,0x00}, // '0' (48)
    {0x18,0x38,0x18,0x18,0x18,0x18,0x7E,0x00}, // '1' (49)
    {0x7C,0xC6,0x06,0x1C,0x30,0x60,0xFE,0x00}, // '2' (50)
    {0x7C,0xC6,0x06,0x3C,0x06,0xC6,0x7C,0x00}, // '3' (51)
    {0x1C,0x3C,0x6C,0xCC,0xFE,0x0C,0x0C,0x00}, // '4' (52)
    {0xFE,0xC0,0xFC,0x06,0x06,0xC6,0x7C,0x00}, // '5' (53)
    {0x3C,0x60,0xC0,0xFC,0xC6,0xC6,0x7C,0x00}, // '6' (54)
    {0xFE,0xC6,0x0C,0x18,0x30,0x30,0x30,0x00}, // '7' (55)
    {0x7C,0xC6,0xC6,0x7C,0xC6,0xC6,0x7C,0x00}, // '8' (56)
    {0x7C,0xC6,0xC6,0x7E,0x06,0x0C,0x78,0x00}, // '9' (57)
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x00}, // ':' (58)
    {0x00,0x18,0x18,0x00,0x00,0x18,0x18,0x30}, // ';' (59)
    {0x0C,0x18,0x30,0x60,0x30,0x18,0x0C,0x00}, // '<' (60)
    {0x00,0x00,0x7E,0x00,0x7E,0x00,0x00,0x00}, // '=' (61)
    {0x60,0x30,0x18,0x0C,0x18,0x30,0x60,0x00}, // '>' (62)
    {0x7C,0xC6,0x0C,0x18,0x18,0x00,0x18,0x00}, // '?' (63)
    {0x7C,0xC6,0xDE,0xDE,0xDC,0xC0,0x7C,0x00}, // '@' (64)
    {0x38,0x6C,0xC6,0xC6,0xFE,0xC6,0xC6,0x00}, // 'A' (65)
    {0xFC,0xC6,0xC6,0xFC,0xC6,0xC6,0xFC,0x00}, // 'B' (66)
    {0x7C,0xC6,0xC0,0xC0,0xC0,0xC6,0x7C,0x00}, // 'C' (67)
    {0xF8,0xCC,0xC6,0xC6,0xC6,0xCC,0xF8,0x00}, // 'D' (68)
    {0xFE,0xC0,0xC0,0xF8,0xC0,0xC0,0xFE,0x00}, // 'E' (69)
    {0xFE,0xC0,0xC0,0xF8,0xC0,0xC0,0xC0,0x00}, // 'F' (70)
    {0x7C,0xC6,0xC0,0xCE,0xC6,0xC6,0x7E,0x00}, // 'G' (71)
    {0xC6,0xC6,0xC6,0xFE,0xC6,0xC6,0xC6,0x00}, // 'H' (72)
    {0x7E,0x18,0x18,0x18,0x18,0x18,0x7E,0x00}, // 'I' (73)
    {0x1E,0x06,0x06,0x06,0xC6,0xC6,0x7C,0x00}, // 'J' (74)
    {0xC6,0xCC,0xD8,0xF0,0xD8,0xCC,0xC6,0x00}, // 'K' (75)
    {0xC0,0xC0,0xC0,0xC0,0xC0,0xC0,0xFE,0x00}, // 'L' (76)
    {0xC6,0xEE,0xFE,0xD6,0xC6,0xC6,0xC6,0x00}, // 'M' (77)
    {0xC6,0xE6,0xF6,0xDE,0xCE,0xC6,0xC6,0x00}, // 'N' (78)
    {0x7C,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, // 'O' (79)
    {0xFC,0xC6,0xC6,0xFC,0xC0,0xC0,0xC0,0x00}, // 'P' (80)
    {0x7C,0xC6,0xC6,0xC6,0xD6,0xCC,0x76,0x00}, // 'Q' (81)
    {0xFC,0xC6,0xC6,0xFC,0xD8,0xCC,0xC6,0x00}, // 'R' (82)
    {0x7C,0xC6,0xC0,0x7C,0x06,0xC6,0x7C,0x00}, // 'S' (83)
    {0xFE,0x18,0x18,0x18,0x18,0x18,0x18,0x00}, // 'T' (84)
    {0xC6,0xC6,0xC6,0xC6,0xC6,0xC6,0x7C,0x00}, // 'U' (85)
    {0xC6,0xC6,0xC6,0xC6,0x6C,0x38,0x10,0x00}, // 'V' (86)
    {0xC6,0xC6,0xC6,0xD6,0xFE,0xEE,0xC6,0x00}, // 'W' (87)
    {0xC6,0x6C,0x38,0x38,0x6C,0xC6,0xC6,0x00}, // 'X' (88)
    {0xC6,0xC6,0x6C,0x38,0x18,0x18,0x18,0x00}, // 'Y' (89)
    {0xFE,0x06,0x0C,0x18,0x30,0x60,0xFE,0x00}, // 'Z' (90)
    {0x3C,0x30,0x30,0x30,0x30,0x30,0x3C,0x00}, // '[' (91)
    {0xC0,0x60,0x30,0x18,0x0C,0x06,0x02,0x00}, // '\\' (92)
    {0x3C,0x0C,0x0C,0x0C,0x0C,0x0C,0x3C,0x00}, // ']' (93)
    {0x10,0x38,0x6C,0xC6,0x00,0x00,0x00,0x00}, // '^' (94)
    {0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xFF}, // '_' (95)
    {0x30,0x18,0x0C,0x00,0x00,0x00,0x00,0x00}, // '`' (96)
    {0x00,0x00,0x78,0x0C,0x7C,0xCC,0x76,0x00}, // 'a' (97)
    {0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xFC,0x00}, // 'b' (98)
    {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x00}, // 'c' (99)
    {0x06,0x06,0x7E,0xC6,0xC6,0xC6,0x7E,0x00}, // 'd' (100)
    {0x00,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, // 'e' (101)
    {0x38,0x6C,0x60,0xF8,0x60,0x60,0x60,0x00}, // 'f' (102)
    {0x00,0x00,0x7E,0xC6,0xC6,0x7E,0x06,0x7C}, // 'g' (103)
    {0xC0,0xC0,0xFC,0xC6,0xC6,0xC6,0xC6,0x00}, // 'h' (104)
    {0x18,0x00,0x38,0x18,0x18,0x18,0x3C,0x00}, // 'i' (105)
    {0x0C,0x00,0x1C,0x0C,0x0C,0xCC,0xCC,0x78}, // 'j' (106)
    {0xC0,0xC0,0xCC,0xD8,0xF0,0xD8,0xCC,0x00}, // 'k' (107)
    {0x38,0x18,0x18,0x18,0x18,0x18,0x3C,0x00}, // 'l' (108)
    {0x00,0x00,0xEC,0xFE,0xD6,0xD6,0xC6,0x00}, // 'm' (109)
    {0x00,0x00,0xFC,0xC6,0xC6,0xC6,0xC6,0x00}, // 'n' (110)
    {0x00,0x00,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, // 'o' (111)
    {0x00,0x00,0xFC,0xC6,0xC6,0xFC,0xC0,0xC0}, // 'p' (112)
    {0x00,0x00,0x7E,0xC6,0xC6,0x7E,0x06,0x06}, // 'q' (113)
    {0x00,0x00,0xDC,0xE6,0xC0,0xC0,0xC0,0x00}, // 'r' (114)
    {0x00,0x00,0x7C,0xC0,0x7C,0x06,0xFC,0x00}, // 's' (115)
    {0x30,0x30,0x7C,0x30,0x30,0x36,0x1C,0x00}, // 't' (116)
    {0x00,0x00,0xC6,0xC6,0xC6,0xC6,0x7E,0x00}, // 'u' (117)
    {0x00,0x00,0xC6,0xC6,0x6C,0x38,0x10,0x00}, // 'v' (118)
    {0x00,0x00,0xC6,0xD6,0xD6,0xFE,0x6C,0x00}, // 'w' (119)
    {0x00,0x00,0xC6,0x6C,0x38,0x6C,0xC6,0x00}, // 'x' (120)
    {0x00,0x00,0xC6,0xC6,0xC6,0x7E,0x06,0x7C}, // 'y' (121)
    {0x00,0x00,0xFE,0x0C,0x38,0x60,0xFE,0x00}, // 'z' (122)
    {0x1C,0x30,0x30,0xE0,0x30,0x30,0x1C,0x00}, // '{' (123)
    {0x18,0x18,0x18,0x18,0x18,0x18,0x18,0x00}, // '|' (124)
    {0x70,0x18,0x18,0x0E,0x18,0x18,0x70,0x00}, // '}' (125)
    {0x76,0xDC,0x00,0x00,0x00,0x00,0x00,0x00}, // '~' (126 -> 94)
    // Wave 82: French accented glyphs packed into spare cells 95..112 of the 16x8 (128-cell) atlas
    {0x0C,0x18,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, // 'é' (95)
    {0x30,0x18,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, // 'è' (96)
    {0x38,0x6C,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, // 'ê' (97)
    {0x66,0x00,0x7C,0xC6,0xFE,0xC0,0x7C,0x00}, // 'ë' (98)
    {0x30,0x18,0x78,0x0C,0x7C,0xCC,0x76,0x00}, // 'à' (99)
    {0x38,0x6C,0x78,0x0C,0x7C,0xCC,0x76,0x00}, // 'â' (100)
    {0x00,0x00,0x7C,0xC6,0xC0,0xC6,0x7C,0x30}, // 'ç' (101)
    {0x38,0x6C,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, // 'ô' (102)
    {0x30,0x18,0xC6,0xC6,0xC6,0xC6,0x7E,0x00}, // 'ù' (103)
    {0x38,0x6C,0xC6,0xC6,0xC6,0xC6,0x7E,0x00}, // 'û' (104)
    {0x38,0x6C,0x38,0x18,0x18,0x18,0x3C,0x00}, // 'î' (105)
    {0x66,0x00,0x38,0x18,0x18,0x18,0x3C,0x00}, // 'ï' (106)
    {0x0C,0x18,0xFE,0xC0,0xF8,0xC0,0xFE,0x00}, // 'É' (107)
    {0x30,0x18,0xFE,0xC0,0xF8,0xC0,0xFE,0x00}, // 'È' (108)
    {0x38,0x6C,0xFE,0xC0,0xF8,0xC0,0xFE,0x00}, // 'Ê' (109)
    {0x30,0x18,0x38,0x6C,0xFE,0xC6,0xC6,0x00}, // 'À' (110)
    {0x7C,0xC6,0xC0,0xC0,0xC6,0x7C,0x18,0x30}, // 'Ç' (111)
    {0x38,0x6C,0x7C,0xC6,0xC6,0xC6,0x7C,0x00}, // 'Ô' (112)
};

struct Color {
    u8 r, g, b, a;
};

static inline Color rgba(u8 r, u8 g, u8 b, u8 a = 255) { return Color{r, g, b, a}; }
static inline Color withAlpha(Color c, float mul) {
    const int na = int(std::lround(float(c.a) * std::clamp(mul, 0.f, 1.f)));
    return Color{c.r, c.g, c.b, u8(std::clamp(na, 0, 255))};
}

struct UiVert {
    float x, y;
    float u, v;
    u8 r, g, b, a;
};

// Virtual 960x544 column-major orthographic matrix (top-left origin)
static constexpr float kOrtho960x544[16] = {
    2.f / 960.f,  0.f,          0.f,  0.f,
    0.f,         -2.f / 544.f,  0.f,  0.f,
    0.f,          0.f,         -1.f,  0.f,
   -1.f,          1.f,          0.f,  1.f,
};

// Supported hardware resolutions
struct ResOption {
    int w, h;
    const char* label;
};
static constexpr ResOption kResOptions[4] = {
    {480, 272, "480x272"},
    {640, 368, "640x368"},
    {720, 408, "720x408"},
    {960, 544, "960x544"},
};

static int findResIndex(int w, int h) {
    for (int i = 0; i < 4; i++) {
        if (kResOptions[i].w == w && kResOptions[i].h == h) return i;
    }
    return 3;  // 960x544 default
}

// ---- Overlay State ----
VitaConfig* s_cfg = nullptr;
int s_fbW = 960;
int s_fbH = 544;
int s_bootMipmaps = 2;
VitaOverlayStats s_stats{};

GLuint s_fontTex = 0;
std::vector<UiVert> s_solidV;
std::vector<u16> s_solidI;
std::vector<UiVert> s_textV;
std::vector<u16> s_textI;

bool s_open = false;
bool s_dirty = false;
bool s_restartPending = false;
int s_tab = 0;         // Wave 82: 0 = VIDEO, 1 = AUDIO, 2 = CONTROLS, 3 = SYSTEM
constexpr int kTabCount = 4;
int s_sel[kTabCount] = {0, 0, 0, 0};
bool s_guideOpen = false;
int s_guideChar = 0;   // 0 = Sonic/Shadow, 1 = Knuckles/Rouge, 2 = Tails/Eggman

static inline bool isFr() {
    return s_cfg && s_cfg->menuLang == 1;
}

static inline const char* tr(const char* en, const char* fr) {
    return isFr() ? fr : en;
}

// Wave 98: the game's menu sounds, at the "sound effects" level of the Audio tab.
static inline void sfx(MenuSfx id) {
    if (s_cfg) vitaMenuSfxPlay(id, s_cfg->sfxVolume);
}

// A slider already at its end: the game has its own sound for that.
static float sliderValue(const VitaConfig& c) {
    return c.drawDistanceScale + (c.audioEnabled ? c.volume : 0.f) +
           float(c.musicVolume + c.voiceVolume + c.sfxVolume + c.stickDeadzonePct);
}

static inline bool checkRestartPending(const VitaConfig& c) {
    return (c.renderWidth != s_fbW || c.renderHeight != s_fbH || c.mipmaps != s_bootMipmaps);
}

// Match current config to one of the 3 release graphics presets (-1 = Custom).
static int detectGraphicsPreset(const VitaConfig& c) {
    if (!c.target30Fps) return -1;
    if (c.renderWidth == 960 && c.renderHeight == 544 &&
        std::fabs(c.drawDistanceScale - 1.00f) < 0.01f && c.mipmaps == 2 && c.cpuClockMhz == 500) {
        return 0;  // Native 960x544
    }
    if (c.renderWidth == 720 && c.renderHeight == 408 &&
        std::fabs(c.drawDistanceScale - 1.00f) < 0.01f && c.mipmaps == 2 && c.cpuClockMhz == 500) {
        return 1;  // Balanced 720x408
    }
    if (c.renderWidth == 640 && c.renderHeight == 368 &&
        std::fabs(c.drawDistanceScale - 0.85f) < 0.01f && c.mipmaps == 1 && c.cpuClockMhz == 444) {
        return 2;  // Battery 640x368
    }
    return -1;
}

// Smooth animation state
float s_fade = 0.0f;
float s_animSelY = 0.0f;
bool s_animSelInit = false;
float s_pulseT = 0.0f;

// Exit confirmation & toast banner
SceUInt64 s_exitConfirmUntilUs = 0;
char s_toastMsg[96] = "";
Color s_toastAccent = {46, 224, 134, 255};
float s_toastTimer = 0.0f;

// Input handling & auto-repeat
u32 s_prevBtns = 0;
bool s_comboLatch = false;
SceUInt64 s_lastUpdateUs = 0;
SceUInt64 s_blockUntilUs = 0;
u32 s_repDir = 0;
SceUInt64 s_repNextUs = 0;

void showToast(const char* msg, Color accent = rgba(46, 224, 134)) {
    std::snprintf(s_toastMsg, sizeof(s_toastMsg), "%s", msg ? msg : "");
    s_toastAccent = accent;
    s_toastTimer = 2.6f;
}

// ---- Font Atlas Upload (512x256 RGBA, 16x8 cells of 32x32: 2x crisp 16x16 glyph + 8px padding) ----
// Using a 2x hard-edged glyph atlas with GL_LINEAR gives 1:1 exact crisp pixels at 960x544 and
// exact 2:1 box-filtered 8x8 pixels at 480x272, while eliminating uneven stroke widths at 640x368 / 720x408!
void ensureFontTexture() {
    if (s_fontTex != 0) return;
    constexpr int kTexW = 512;
    constexpr int kTexH = 256;
    std::vector<u8> pixels(kTexW * kTexH * 4, 0);
    for (int ch = 0; ch < kGlyphCount; ch++) {
        const int col = ch & 15;
        const int row = ch >> 4;
        const int bx = col * 32 + 8;
        const int by = row * 32 + 8;
        for (int y = 0; y < 8; y++) {
            const u8 bits = kFont8x8[ch][y];
            for (int x = 0; x < 8; x++) {
                if (bits & (0x80u >> x)) {
                    for (int dy = 0; dy < 2; dy++) {
                        for (int dx = 0; dx < 2; dx++) {
                            const size_t idx = (size_t(by + y * 2 + dy) * kTexW + size_t(bx + x * 2 + dx)) * 4u;
                            pixels[idx + 0] = 255;
                            pixels[idx + 1] = 255;
                            pixels[idx + 2] = 255;
                            pixels[idx + 3] = 255;
                        }
                    }
                }
            }
        }
    }
    glGenTextures(1, &s_fontTex);
    glBindTexture(GL_TEXTURE_2D, s_fontTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, kTexW, kTexH, 0, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    // At 480x272 and 960x544, scale=2.0 maps 16x16 texels cleanly; GL_LINEAR also keeps 640x368/720x408 super clean.
    const GLint filt = (s_fbW == 480 || s_fbW == 960) ? GL_NEAREST : GL_LINEAR;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filt);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
}

// ---- 2D Batch Geometry Helpers ----
void addQuad(float x0, float y0, float x1, float y1, Color cTL, Color cTR, Color cBR, Color cBL) {
    const u16 base = u16(s_solidV.size());
    s_solidV.push_back({x0, y0, 0.f, 0.f, cTL.r, cTL.g, cTL.b, cTL.a});
    s_solidV.push_back({x1, y0, 0.f, 0.f, cTR.r, cTR.g, cTR.b, cTR.a});
    s_solidV.push_back({x1, y1, 0.f, 0.f, cBR.r, cBR.g, cBR.b, cBR.a});
    s_solidV.push_back({x0, y1, 0.f, 0.f, cBL.r, cBL.g, cBL.b, cBL.a});
    s_solidI.push_back(base + 0); s_solidI.push_back(base + 1); s_solidI.push_back(base + 2);
    s_solidI.push_back(base + 0); s_solidI.push_back(base + 2); s_solidI.push_back(base + 3);
}

void addRect(float x, float y, float w, float h, Color c) {
    addQuad(x, y, x + w, y + h, c, c, c, c);
}

void addRectGradV(float x, float y, float w, float h, Color cTop, Color cBot) {
    addQuad(x, y, x + w, y + h, cTop, cTop, cBot, cBot);
}

void addTriangle(float x0, float y0, float x1, float y1, float x2, float y2, Color c) {
    const u16 base = u16(s_solidV.size());
    s_solidV.push_back({x0, y0, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidV.push_back({x1, y1, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidV.push_back({x2, y2, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidI.push_back(base + 0); s_solidI.push_back(base + 1); s_solidI.push_back(base + 2);
}

void addPolyQuad(float x0, float y0, float x1, float y1, float x2, float y2, float x3, float y3, Color c) {
    const u16 base = u16(s_solidV.size());
    s_solidV.push_back({x0, y0, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidV.push_back({x1, y1, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidV.push_back({x2, y2, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidV.push_back({x3, y3, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidI.push_back(base + 0); s_solidI.push_back(base + 1); s_solidI.push_back(base + 2);
    s_solidI.push_back(base + 0); s_solidI.push_back(base + 2); s_solidI.push_back(base + 3);
}

// Smooth beveled/rounded rectangle (3 segments per corner) with optional vertical gradient.
void addRoundedRect(float x, float y, float w, float h, float r, Color cTop, Color cBot) {
    if (w <= 0.f || h <= 0.f) return;
    r = std::min(r, std::min(w * 0.5f, h * 0.5f));
    if (r < 1.f) {
        addRectGradV(x, y, w, h, cTop, cBot);
        return;
    }
    const int kSeg = (r >= 30.f) ? 12 : 4;  // Wave 94: smooth large curves (PS Vita drawing)
    auto lerpCol = [&](float py) -> Color {
        const float t = std::clamp((py - y) / h, 0.f, 1.f);
        return Color{
            u8(cTop.r + (cBot.r - cTop.r) * t),
            u8(cTop.g + (cBot.g - cTop.g) * t),
            u8(cTop.b + (cBot.b - cTop.b) * t),
            u8(cTop.a + (cBot.a - cTop.a) * t),
        };
    };
    const float cx = x + w * 0.5f;
    const float cy = y + h * 0.5f;
    const Color cc = lerpCol(cy);
    const u16 centerIdx = u16(s_solidV.size());
    s_solidV.push_back({cx, cy, 0.f, 0.f, cc.r, cc.g, cc.b, cc.a});

    const float corners[4][2] = {
        {x + w - r, y + r},          // top-right
        {x + w - r, y + h - r},      // bottom-right
        {x + r,     y + h - r},      // bottom-left
        {x + r,     y + r},          // top-left
    };
    const float startAng[4] = {-1.5707963f, 0.f, 1.5707963f, 3.1415926f};
    const u16 firstRing = u16(s_solidV.size());
    const int kTotal = 4 * (kSeg + 1);
    for (int ci = 0; ci < 4; ci++) {
        for (int s = 0; s <= kSeg; s++) {
            const float a = startAng[ci] + (1.5707963f * float(s) / float(kSeg));
            const float px = corners[ci][0] + std::cos(a) * r;
            const float py = corners[ci][1] + std::sin(a) * r;
            const Color pc = lerpCol(py);
            s_solidV.push_back({px, py, 0.f, 0.f, pc.r, pc.g, pc.b, pc.a});
        }
    }
    for (int i = 0; i < kTotal; i++) {
        const u16 a = u16(firstRing + i);
        const u16 b = u16(firstRing + ((i + 1) % kTotal));
        s_solidI.push_back(centerIdx);
        s_solidI.push_back(a);
        s_solidI.push_back(b);
    }
}

void addRoundedBorder(float x, float y, float w, float h, float r, float thick, Color c) {
    r = std::min(r, std::min(w * 0.5f, h * 0.5f));
    const int kSeg = (r >= 30.f) ? 12 : 4;
    const float corners[4][2] = {
        {x + w - r, y + r},
        {x + w - r, y + h - r},
        {x + r,     y + h - r},
        {x + r,     y + r},
    };
    const float startAng[4] = {-1.5707963f, 0.f, 1.5707963f, 3.1415926f};
    const float rIn = std::max(0.f, r - thick);
    const u16 base = u16(s_solidV.size());
    const int kTotal = 4 * (kSeg + 1);
    for (int ci = 0; ci < 4; ci++) {
        for (int s = 0; s <= kSeg; s++) {
            const float a = startAng[ci] + (1.5707963f * float(s) / float(kSeg));
            const float ca = std::cos(a), sa = std::sin(a);
            s_solidV.push_back({corners[ci][0] + ca * r,   corners[ci][1] + sa * r,   0.f, 0.f, c.r, c.g, c.b, c.a});
            s_solidV.push_back({corners[ci][0] + ca * rIn, corners[ci][1] + sa * rIn, 0.f, 0.f, c.r, c.g, c.b, c.a});
        }
    }
    for (int i = 0; i < kTotal; i++) {
        const int ni = (i + 1) % kTotal;
        const u16 o0 = u16(base + i * 2), i0 = u16(base + i * 2 + 1);
        const u16 o1 = u16(base + ni * 2), i1 = u16(base + ni * 2 + 1);
        s_solidI.push_back(o0); s_solidI.push_back(o1); s_solidI.push_back(i1);
        s_solidI.push_back(o0); s_solidI.push_back(i1); s_solidI.push_back(i0);
    }
}

void addCircle(float cx, float cy, float r, Color cTop, Color cBot) {
    addRoundedRect(cx - r, cy - r, r * 2.f, r * 2.f, r, cTop, cBot);
}

void addCircleBorder(float cx, float cy, float r, float thick, Color c) {
    addRoundedBorder(cx - r, cy - r, r * 2.f, r * 2.f, r, thick, c);
}

// ---- Text Helpers ----
// Never let any glyph render smaller than 8 real framebuffer pixels (prevents dropped strokes at 480x272 / 640x368).
static inline float minReadableScale() {
    return 960.f / float(std::max(1, s_fbW));
}

static inline float effectiveScale(float requested) {
    return std::max(requested, minReadableScale());
}

static inline float snapX(float vx) {
    const float pxScale = float(s_fbW) / 960.f;
    return std::floor(vx * pxScale + 0.5f) / pxScale;
}

static inline float snapY(float vy) {
    const float pyScale = float(s_fbH) / 544.f;
    return std::floor(vy * pyScale + 0.5f) / pyScale;
}

// Decode next UTF-8 codepoint into kFont8x8 glyph index (-1 = space or unsupported).
static int nextUtf8Glyph(const unsigned char*& p) {
    const unsigned char c0 = *p++;
    if (c0 < 0x80u) {
        if (c0 <= 32u || c0 > 126u) return -1;
        return int(c0) - 32;
    }
    if (c0 == 0xC3u && *p != 0u) {
        const unsigned char c1 = *p++;
        switch (c1) {
            case 0xA9u: return 95;   // é
            case 0xA8u: return 96;   // è
            case 0xAAu: return 97;   // ê
            case 0xABu: return 98;   // ë
            case 0xA0u: return 99;   // à
            case 0xA2u: return 100;  // â
            case 0xA7u: return 101;  // ç
            case 0xB4u: return 102;  // ô
            case 0xB9u: return 103;  // ù
            case 0xBBu: return 104;  // û
            case 0xAEu: return 105;  // î
            case 0xAFu: return 106;  // ï
            case 0x89u: return 107;  // É
            case 0x88u: return 108;  // È
            case 0x8Au: return 109;  // Ê
            case 0x80u: return 110;  // À
            case 0x87u: return 111;  // Ç
            case 0x94u: return 112;  // Ô
            default:    return -1;
        }
    }
    // Skip any other UTF-8 continuation bytes
    while ((*p & 0xC0u) == 0x80u) ++p;
    return -1;
}

float measureText(const char* s, float scale) {
    if (!s) return 0.f;
    int chars = 0;
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s);
    while (*p) {
        (void)nextUtf8Glyph(p);
        ++chars;
    }
    return float(chars) * (8.f * effectiveScale(scale));
}

void addTextRaw(float x, float y, const char* s, float scale, Color c) {
    if (!s || !*s) return;
    const float sc = effectiveScale(scale);
    const float adv = 8.f * sc;
    const float gw = 8.f * sc;
    const float gh = 8.f * sc;
    constexpr float invW = 1.f / 512.f;
    constexpr float invH = 1.f / 256.f;
    float cx = snapX(x);
    const float sy = snapY(y);
    const unsigned char* p = reinterpret_cast<const unsigned char*>(s);
    while (*p) {
        const int idx = nextUtf8Glyph(p);
        if (idx > 0 && idx < kGlyphCount) {
            const int col = idx & 15;
            const int row = idx >> 4;
            const float u0 = float(col * 32 + 8) * invW;
            const float v0 = float(row * 32 + 8) * invH;
            const float u1 = float(col * 32 + 24) * invW;
            const float v1 = float(row * 32 + 24) * invH;
            const u16 base = u16(s_textV.size());
            s_textV.push_back({cx,      sy,      u0, v0, c.r, c.g, c.b, c.a});
            s_textV.push_back({cx + gw, sy,      u1, v0, c.r, c.g, c.b, c.a});
            s_textV.push_back({cx + gw, sy + gh, u1, v1, c.r, c.g, c.b, c.a});
            s_textV.push_back({cx,      sy + gh, u0, v1, c.r, c.g, c.b, c.a});
            s_textI.push_back(base + 0); s_textI.push_back(base + 1); s_textI.push_back(base + 2);
            s_textI.push_back(base + 0); s_textI.push_back(base + 2); s_textI.push_back(base + 3);
        }
        cx += adv;
    }
}

void addText(float x, float y, const char* s, float scale, Color c, bool shadow = true) {
    if (shadow) {
        const float off = std::max(1.5f, 960.f / float(std::max(1, s_fbW)));
        addTextRaw(x + off, y + off, s, scale, rgba(0, 0, 0, u8((int(c.a) * 200) / 255)));
    }
    addTextRaw(x, y, s, scale, c);
}

void addTextCentered(float cx, float y, const char* s, float scale, Color c, bool shadow = true) {
    addText(cx - measureText(s, scale) * 0.5f, y, s, scale, c, shadow);
}

void addTextRight(float rx, float y, const char* s, float scale, Color c, bool shadow = true) {
    addText(rx - measureText(s, scale), y, s, scale, c, shadow);
}

// ---- Live Settings Apply ----
void applyAllLiveSettings() {
    if (!s_cfg) return;
    VitaConfig& c = *s_cfg;
    g_vitaDrawDistScale = std::clamp(c.drawDistanceScale, 0.25f, 2.0f);
    g_vitaAudioReverb = c.audioReverb;
    g_vitaMipmaps = std::clamp(c.mipmaps, 0, 2);
    setFastDiscConfig(c.fastDisc);
    vitaGxSetLogic60(c.logic60 && c.target30Fps);
    vitaGxSetMaxSkip(u32(std::clamp(c.maxSkip, 1, 3)));
    eglSwapInterval(eglGetDisplay(EGL_DEFAULT_DISPLAY), c.target30Fps ? 2 : 1);
    static int s_lastClockMhz = -1;  // Wave 68: 500 = built-in overclock; 0: plugin's clock
    if (c.cpuClockMhz != s_lastClockMhz) {
        s_lastClockMhz = c.cpuClockMhz;
        if (!vitaSetCpuClock(c.cpuClockMhz)) {
            showToast(tr("500 MHz needs PSVshell - running at 444 MHz",
                         "500 MHz requiert PSVshell - actif à 444 MHz"),
                      rgba(255, 190, 60));
        }
        s_stats.cpuMhz = scePowerGetArmClockFrequency();
    }
    audioSetVolume(c.audioEnabled && c.volume > 0.001f, c.volume);
    vitaMixSetLevels(c.musicVolume, c.voiceVolume, c.sfxVolume, c.voiceDucking);  // Wave 67
    g_vitaControlsLive.apply(c);
    vitaEventTestApply(vitaRunConfig(c));  // Wave 87
}

// ---- Menu Structure (Wave 82: 4 clean, release-ready tabs) ----
enum class ItemKind : u8 {
    Toggle,
    Slider,
    Stepper,
    Action,
};

enum class ItemId : u8 {
    // Tab 0: VIDEO (9 items)
    GraphicsPreset,
    Resolution,
    AspectRatio,
    FpsCap,
    DrawDistance,
    Mipmaps,
    HudMode,
    EventTest,
    EventTestId,
    // Tab 1: AUDIO (7 items)
    Volume,
    MusicVolume,
    VoiceVolume,
    SfxVolume,
    VoiceDucking,
    AudioReverb,
    MuteOmochao,
    // Tab 2: CONTROLS (8 items)
    ControlPreset,
    RightStickCam,
    LButtonRole,
    FastSpinDash,
    StickDeadzone,
    DiagonalBoost,
    ControlHints,
    ButtonGuide,
    // Tab 3: SYSTEM (9 items)
    MenuLanguage,
    CpuClock,
    FastDisc,
    PreventSleep,
    SkipBootLogos,
    UnlockAllStages,
    UnlockAllUpgrades,
    ResetDefaults,
    ExitGame,
};

struct MenuItemDef {
    ItemId id;
    const char* label;
    const char* labelFr;
    const char* desc;
    const char* descFr;
    ItemKind kind;
    bool needsRestart;
};

static const MenuItemDef kTab0Items[] = {
    {ItemId::GraphicsPreset, "Graphics Preset", "Profil graphique",
     "Quick setup: Native 960p, Balanced 720p, Battery.",
     "Réglage rapide : Natif, Équilibré ou Batterie.",
     ItemKind::Stepper, false},
    {ItemId::Resolution, "Resolution", "Résolution",
     "Internal Vita resolution (960x544 native best).",
     "Résolution interne Vita (960x544 natif conseil).",
     ItemKind::Stepper, true},
    {ItemId::AspectRatio, "Aspect Ratio", "Format d'image",
     "16:9 widescreen or classic 4:3 pillarboxed.",
     "Affichage 16:9 plein écran ou 4:3 classique.",
     ItemKind::Stepper, false},
    {ItemId::FpsCap, "Frame Rate", "Images / sec",
     "30 FPS smooth lock (best) or uncapped 60 FPS.",
     "30 FPS fluide (recommandé) ou 60 FPS max.",
     ItemKind::Stepper, false},
    {ItemId::DrawDistance, "Draw Distance", "Distance décor",
     "Stage draw range (1.00x = GameCube stock).",
     "Portée du décor (1.00x = identique GameCube).",
     ItemKind::Slider, false},
    {ItemId::Mipmaps, "Mipmaps", "Mipmaps",
     "Reduces floor/wall shimmer (Full recommended).",
     "Réduit le scintillement au loin (Complet).",
     ItemKind::Stepper, true},
    {ItemId::HudMode, "Performance HUD", "Affichage FPS",
     "On-screen FPS, speed, CPU/GPU load and clock.",
     "Affiche FPS, vitesse, charge CPU/GPU et MHz.",
     ItemKind::Stepper, false},
#if !defined(SA2B_PLAY_BUILD)  // Wave 93: test tools, measure build only
    {ItemId::EventTest, "Cutscene Test", "Test cinématiques",
     "Plays cutscenes instead of the boot intro.",
     "Joue des cinématiques à la place de l'intro.",
     ItemKind::Stepper, true},
    {ItemId::EventTestId, "Cutscene Number", "Cinématique no",
     "During a test: change it, close, press START.",
     "Pendant un test : changer, fermer, puis START.",
     ItemKind::Stepper, false},
#endif
};

static const MenuItemDef kTab1Items[] = {
    {ItemId::Volume, "Master Volume", "Volume général",
     "Master Vita audio output level (0% = muted).",
     "Volume global de la Vita (0% = muet).",
     ItemKind::Slider, false},
    {ItemId::MusicVolume, "Music", "Musique",
     "Music level (70% keeps character voices clear).",
     "Niveau musique (70% garde les voix claires).",
     ItemKind::Slider, false},
    {ItemId::VoiceVolume, "Voices", "Voix",
     "Character voices in cutscenes and stages.",
     "Voix des personnages en cinématique et jeu.",
     ItemKind::Slider, false},
    {ItemId::SfxVolume, "Sound Effects", "Effets sonores",
     "Rings, jumps, enemies and other sound effects.",
     "Anneaux, sauts, ennemis et autres bruitages.",
     ItemKind::Slider, false},
    {ItemId::VoiceDucking, "Music Ducking", "Baisse musique",
     "Lowers music slightly while a character talks.",
     "Baisse la musique quand un personnage parle.",
     ItemKind::Stepper, false},
    {ItemId::AudioReverb, "Audio Reverb", "Réverbération",
     "GameCube AXFX echo & reverb (runs on Core 0).",
     "Écho audio GameCube AXFX (tourne sur Core 0).",
     ItemKind::Toggle, false},
    {ItemId::MuteOmochao, "Mute Omochao", "Couper Omochao",
     "Silence Omochao stage hints (keeps voices/BGM).",
     "Coupe les conseils d'Omochao (garde voix/BGM).",
     ItemKind::Toggle, false},
};

static const MenuItemDef kTab2Items[] = {
    {ItemId::ControlPreset, "Control Preset", "Schéma touches",
     "Full Split: 1 button = 1 action (stages only).",
     "Moderne : 1 bouton = 1 action (niveaux seuls).",
     ItemKind::Stepper, false},
    {ItemId::RightStickCam, "Right-Stick Cam", "Caméra stick D",
     "Right stick orbits camera (stages only).",
     "Le stick droit tourne la caméra en niveau.",
     ItemKind::Stepper, false},
    {ItemId::LButtonRole, "L Button Role", "Action touche L",
     "Recenter snaps cam; Bounce/Dive frees Square.",
     "Recentrer caméra ou Rebond/Plongeon sur L.",
     ItemKind::Stepper, false},
    {ItemId::FastSpinDash, "Fast Spin Dash", "Spin Dash rapide",
     "Spin Dash hold: Stock 0.40s / Fast 0.12s / Turbo.",
     "Maintien Spin Dash : 0.40s / 0.12s / 0.06s.",
     ItemKind::Stepper, false},
    {ItemId::StickDeadzone, "Stick Deadzone", "Zone morte stick",
     "Left stick inner deadzone (10% recommended).",
     "Zone morte du stick gauche (10% recommandé).",
     ItemKind::Slider, false},
    {ItemId::DiagonalBoost, "Diagonal Boost", "Boost diagonales",
     "Boosts Vita stick diagonals for full run speed.",
     "Compense les diagonales du stick de la Vita.",
     ItemKind::Toggle, false},
    {ItemId::ControlHints, "HUD PS Icon", "Icônes PlayStation",
     "Replace top-right GC B icon with PS button.",
     "Remplace l'icône B GameCube par un bouton PS.",
     ItemKind::Toggle, false},
    {ItemId::ButtonGuide, "Button Guide", "Guide des touches",
     "Visual PS Vita controller map for each hero.",
     "Schéma visuel des touches Vita par personnage.",
     ItemKind::Action, false},
};

static const MenuItemDef kTab3Items[] = {
    {ItemId::MenuLanguage, "Menu Language", "Langue du menu",
     "Language for this Vita settings menu (EN / FR).",
     "Langue de ce menu d'options Vita (EN / FR).",
     ItemKind::Stepper, false},
    {ItemId::CpuClock, "CPU Clock", "Fréquence CPU",
     "500 MHz recommended (needs PSVshell for 500).",
     "500 MHz conseillé (PSVshell requis pour 500).",
     ItemKind::Stepper, false},
    {ItemId::FastDisc, "Fast Disc Read", "Lecture rapide",
     "Skip GameCube disc timing for faster loads.",
     "Accélère les chargements (ignore délai GC).",
     ItemKind::Toggle, false},
    {ItemId::PreventSleep, "Prevent Sleep", "Éviter la veille",
     "Keep screen awake during long cutscenes.",
     "Empêche l'écran de s'éteindre en cinématique.",
     ItemKind::Toggle, false},
    {ItemId::SkipBootLogos, "Skip Boot Logos", "Passer les logos",
     "Press START to skip SEGA / Sonic Team logos.",
     "START passe les logos SEGA / Sonic Team.",
     ItemKind::Toggle, false},
    {ItemId::UnlockAllStages, "Unlock All Stages", "Tous les niveaux",
     "[Extra] Unlock all 33 stages in RAM (save safe).",
     "[Extra] Débloque les 33 niveaux (sauvegarde OK).",
     ItemKind::Toggle, false},
    {ItemId::UnlockAllUpgrades, "All Char Upgrades", "Toutes capacités",
     "[Extra] Enable all 28 hero upgrades (save safe).",
     "[Extra] Active les 28 capacités (sauvegarde OK).",
     ItemKind::Toggle, false},
    {ItemId::ResetDefaults, "Reset Defaults", "Réinitialiser",
     "Restore recommended PS Vita defaults (960x544).",
     "Restaure les réglages recommandés (960x544).",
     ItemKind::Action, false},
    {ItemId::ExitGame, "Exit to LiveArea", "Quitter le jeu",
     "Flush Memory Card save and exit cleanly.",
     "Enregistre la carte mémoire et quitte propre.",
     ItemKind::Action, false},
};

static const MenuItemDef* getTabItems(int tab, int& count) {
    if (tab == 0) { count = int(sizeof(kTab0Items) / sizeof(kTab0Items[0])); return kTab0Items; }
    if (tab == 1) { count = int(sizeof(kTab1Items) / sizeof(kTab1Items[0])); return kTab1Items; }
    if (tab == 2) { count = int(sizeof(kTab2Items) / sizeof(kTab2Items[0])); return kTab2Items; }
    count = int(sizeof(kTab3Items) / sizeof(kTab3Items[0]));
    return kTab3Items;
}

bool handleItemChange(const MenuItemDef& item, int dir, bool activated, SceUInt64 nowUs, bool& wantExit) {
    if (!s_cfg) return false;
    VitaConfig& c = *s_cfg;
    bool changed = false;

    switch (item.id) {
    case ItemId::GraphicsPreset:
        if (dir != 0 || activated) {
            const int cur = detectGraphicsPreset(c);
            int next = 0;
            if (cur < 0) next = (dir < 0) ? 2 : 0;
            else next = (cur + (dir < 0 ? 2 : 1)) % 3;
            c.target30Fps = true;
            c.logic60 = true;
            c.maxSkip = 2;
            c.audioReverb = true;
            c.fastLighting = true;
            c.tex16Bit = true;
            c.useCgShaders = true;
            if (next == 0) {
                c.renderWidth = 960; c.renderHeight = 544;
                c.drawDistanceScale = 1.00f; c.mipmaps = 2; c.cpuClockMhz = 500;
            } else if (next == 1) {
                c.renderWidth = 720; c.renderHeight = 408;
                c.drawDistanceScale = 1.00f; c.mipmaps = 2; c.cpuClockMhz = 500;
            } else {
                c.renderWidth = 640; c.renderHeight = 368;
                c.drawDistanceScale = 0.85f; c.mipmaps = 1; c.cpuClockMhz = 444;
            }
            changed = true;
            s_restartPending = checkRestartPending(c);
            static const char* const kPreEn[3] = {"Native 960x544", "Balanced 720x408", "Battery 640x368"};
            static const char* const kPreFr[3] = {"Natif 960x544", "Équilibré 720x408", "Batterie 640x368"};
            char msg[96];
            if (s_restartPending) {
                std::snprintf(msg, sizeof(msg),
                              tr("Preset %s saved - relaunch to apply",
                                 "Profil %s enregistré - relancer le jeu"),
                              isFr() ? kPreFr[next] : kPreEn[next]);
            } else {
                std::snprintf(msg, sizeof(msg),
                              tr("Preset %s applied!", "Profil %s appliqué !"),
                              isFr() ? kPreFr[next] : kPreEn[next]);
            }
            showToast(msg, rgba(56, 178, 255));
        }
        break;
    case ItemId::DrawDistance:
        if (dir != 0) {
            const float nv = std::round((c.drawDistanceScale + float(dir) * 0.05f) * 20.f) / 20.f;
            c.drawDistanceScale = std::clamp(nv, 0.50f, 1.25f);
            changed = true;
        }
        break;
    case ItemId::AspectRatio:
        if (dir != 0 || activated) { c.widescreen = !c.widescreen; changed = true; }
        break;
    case ItemId::FpsCap:
        if (dir != 0 || activated) { c.target30Fps = !c.target30Fps; changed = true; }
        break;
    case ItemId::Resolution:
        if (dir != 0 || activated) {
            int idx = findResIndex(c.renderWidth, c.renderHeight);
            idx = (idx + (dir < 0 ? 3 : 1)) & 3;
            c.renderWidth = kResOptions[idx].w;
            c.renderHeight = kResOptions[idx].h;
            changed = true;
            s_restartPending = checkRestartPending(c);
            if (c.renderWidth != s_fbW || c.renderHeight != s_fbH) {
                showToast(tr("Resolution saved - relaunch game to apply",
                             "Résolution enregistrée - relancer le jeu"),
                          rgba(255, 190, 60));
            }
        }
        break;
    case ItemId::Mipmaps:
        if (dir != 0 || activated) {
            int nv = c.mipmaps + (dir < 0 ? -1 : 1);
            if (nv < 0) nv = 2;
            if (nv > 2) nv = 0;
            c.mipmaps = nv;
            changed = true;
            s_restartPending = checkRestartPending(c);
            if (c.mipmaps != s_bootMipmaps) {
                showToast(tr("Mipmaps saved - relaunch for full effect",
                             "Mipmaps enregistrés - relancer pour tout appliquer"),
                          rgba(255, 190, 60));
            }
        }
        break;
    case ItemId::Volume:
        if (dir != 0) {
            const float baseVol = c.audioEnabled ? c.volume : 0.0f;
            const float nv = std::round((baseVol + float(dir) * 0.05f) * 20.f) / 20.f;
            c.volume = std::clamp(nv, 0.0f, 1.0f);
            c.audioEnabled = (c.volume > 0.001f);
            changed = true;
        }
        break;
    case ItemId::MusicVolume:
    case ItemId::VoiceVolume:
    case ItemId::SfxVolume:
        if (dir != 0) {
            int& v = item.id == ItemId::MusicVolume ? c.musicVolume : item.id == ItemId::VoiceVolume ? c.voiceVolume : c.sfxVolume;
            v = std::clamp((v + dir * 5 + (dir > 0 ? 0 : 4)) / 5 * 5, 0, 100);
            changed = true;
        }
        break;
    case ItemId::VoiceDucking:
        if (dir != 0 || activated) {  // Off -> 3 -> 6 -> 9 -> 12 dB -> Off
            static constexpr int kSteps[5] = {0, 3, 6, 9, 12};
            int idx = 0;
            for (int k = 0; k < 5; k++) if (c.voiceDucking >= kSteps[k]) idx = k;
            idx = (idx + (dir < 0 ? 4 : 1)) % 5;
            c.voiceDucking = kSteps[idx];
            changed = true;
        }
        break;
    case ItemId::AudioReverb:
        if (dir != 0 || activated) { c.audioReverb = !c.audioReverb; changed = true; }
        break;
    case ItemId::MenuLanguage:
        if (dir != 0 || activated) {
            c.menuLang = (c.menuLang == 0) ? 1 : 0;
            changed = true;
        }
        break;
    case ItemId::CpuClock:
        if (dir != 0 || activated) {  // 500 -> 444 -> 333 -> System (0, Wave 59) -> 500 (Wave 68)
            static constexpr int kSteps[4] = {500, 444, 333, 0};
            int idx = c.cpuClockMhz >= 470 ? 0 : c.cpuClockMhz >= 400 ? 1 : c.cpuClockMhz > 0 ? 2 : 3;
            idx = (idx + (dir < 0 ? 3 : 1)) & 3;
            c.cpuClockMhz = kSteps[idx];
            changed = true;
        }
        break;
    case ItemId::FastDisc:
        if (dir != 0 || activated) { c.fastDisc = !c.fastDisc; changed = true; }
        break;
    case ItemId::PreventSleep:
        if (dir != 0 || activated) { c.preventSleep = c.preventSleep ? 0 : 1; changed = true; }
        break;
    case ItemId::MuteOmochao:
        if (dir != 0 || activated) { c.muteOmochao = !c.muteOmochao; changed = true; }
        break;
    case ItemId::ControlPreset:
        if (dir != 0 || activated) {
            c.controlPreset = (c.controlPreset == 0) ? 1 : 0;
            changed = true;
        }
        break;
    case ItemId::RightStickCam:
        if (dir != 0 || activated) {
            int nv = c.rightStickCam + (dir < 0 ? -1 : 1);
            if (nv < 0) nv = 2;
            if (nv > 2) nv = 0;
            c.rightStickCam = nv;
            changed = true;
        }
        break;
    case ItemId::LButtonRole:
        if (dir != 0 || activated) {
            int nv = c.lButtonRole + (dir < 0 ? -1 : 1);
            if (nv < 0) nv = 2;
            if (nv > 2) nv = 0;
            c.lButtonRole = nv;
            changed = true;
        }
        break;
    case ItemId::FastSpinDash:
        if (dir != 0 || activated) {
            int nv = c.fastSpinDash + (dir < 0 ? -1 : 1);
            if (nv < 0) nv = 2;
            if (nv > 2) nv = 0;
            c.fastSpinDash = nv;
            changed = true;
        }
        break;
    case ItemId::StickDeadzone:
        if (dir != 0) {
            c.stickDeadzonePct = std::clamp(c.stickDeadzonePct + dir * 5, 5, 25);
            changed = true;
        }
        break;
    case ItemId::DiagonalBoost:
        if (dir != 0 || activated) { c.diagonalBoost = !c.diagonalBoost; changed = true; }
        break;
    case ItemId::ControlHints:
        if (dir != 0 || activated) { c.controlHints = !c.controlHints; changed = true; }
        break;
    case ItemId::ButtonGuide:
        if (activated) {
            const VitaPromptSnapshot snap = unpackVitaPromptAtom(g_vitaPromptAtom.load(std::memory_order_relaxed));
            const int fam = (snap.inActiveStage || snap.isPaused) ? vitaCharFamily(snap.charId) : 0;
            s_guideChar = std::clamp(fam, 0, 2);
            s_guideOpen = true;
        }
        break;
    case ItemId::HudMode:
        if (dir != 0 || activated) {
            int nv = c.hudMode + (dir < 0 ? -1 : 1);
            if (nv < 0) nv = 2;
            if (nv > 2) nv = 0;
            c.hudMode = nv;
            changed = true;
        }
        break;
    case ItemId::EventTest:
        if (dir != 0 || activated) { c.eventTest = (c.eventTest + (dir < 0 ? 2 : 1)) % 3; changed = true; }
        break;
    case ItemId::EventTestId:
        if (dir != 0 || activated) { c.eventTestId = eventTestStep(c.eventTestId, dir); changed = true; }
        break;
    case ItemId::SkipBootLogos:
        if (dir != 0 || activated) { c.skipBootLogos = !c.skipBootLogos; changed = true; }
        break;
    case ItemId::UnlockAllStages:
        if (dir != 0 || activated) {
            c.unlockAllStages = !c.unlockAllStages;
            changed = true;
            showToast(c.unlockAllStages
                          ? tr("All 33 Stage Select stages unlocked (save safe)",
                               "33 niveaux débloqués (sauvegarde intacte)")
                          : tr("Unlock All Stages OFF (re-enter Stage Select)",
                               "Tous les niveaux désactivé (rouvrir sélection)"),
                      c.unlockAllStages ? rgba(46, 224, 134) : rgba(56, 178, 255));
        }
        break;
    case ItemId::UnlockAllUpgrades:
        if (dir != 0 || activated) {
            c.unlockAllUpgrades = !c.unlockAllUpgrades;
            changed = true;
            showToast(c.unlockAllUpgrades
                          ? tr("All 28 character upgrades enabled (save safe)",
                               "28 capacités activées (sauvegarde intacte)")
                          : tr("All Character Upgrades OFF (save restored)",
                               "Toutes capacités désactivé (sauvegarde restaurée)"),
                      c.unlockAllUpgrades ? rgba(46, 224, 134) : rgba(56, 178, 255));
        }
        break;
    case ItemId::ResetDefaults:
        if (activated) {
            const int keepLang = c.menuLang;
            const bool keepFirstRun = c.firstRunDone;
            c = VitaConfig{};
            c.menuLang = keepLang;
            c.firstRunDone = keepFirstRun;
            changed = true;
            s_restartPending = checkRestartPending(c);
            showToast(tr("Defaults restored (960x544, 1.00x, 30 FPS)",
                         "Réglages par défaut restaurés (960x544, 1.00x)"),
                      rgba(56, 178, 255));
        }
        break;
    case ItemId::ExitGame:
        if (activated) {
            if (nowUs <= s_exitConfirmUntilUs) {
                if (s_dirty) saveVitaConfig(c);
                wantExit = true;
            } else {
                s_exitConfirmUntilUs = nowUs + 3000000ull;
                showToast(tr("Press [X] again within 3s to exit to LiveArea",
                             "Appuyer encore sur [X] sous 3s pour quitter"),
                          rgba(255, 92, 108));
            }
        }
        break;
    }

    if (changed) {
        s_dirty = true;
        applyAllLiveSettings();
    }
    return changed;
}

// ---- Render Performance HUD ----
void buildHudGeometry() {
    if (!s_cfg || s_cfg->hudMode <= 0 || s_fade > 0.05f) return;
    const bool detailed = (s_cfg->hudMode >= 2);
    const float sc1 = effectiveScale(2.0f);
    const float sc2 = effectiveScale(1.75f);
    const float x = 14.f, y = 12.f;

    char b1[32], b2[64], b3[80] = "";
    std::snprintf(b1, sizeof(b1), "%4.1f FPS", double(s_stats.fps));
    std::snprintf(b2, sizeof(b2), " | %3.0f%% | %dx%d",
                  double(std::clamp(s_stats.speedPct, 0.f, 199.f)),
                  s_stats.activeResW, s_stats.activeResH);
    const float line1W = measureText(b1, sc1) + measureText(b2, sc1);
    float maxW = line1W;
    if (detailed) {
        const int mhz = s_stats.cpuMhz > 0 ? s_stats.cpuMhz : scePowerGetArmClockFrequency();
        std::snprintf(b3, sizeof(b3), "C1 %2.0f%%  C2 %4.1fms  %s %4.1fms  %dMHz",
                      double(std::clamp(s_stats.core1BusyPct, 0.f, 100.f)),
                      double(s_stats.prepMs),
                      s_stats.gpuMs > 0.f ? "GPU" : "C0",  // Wave 72: renMs was shown as "GPU" but is Core 0
                      double(s_stats.gpuMs > 0.f ? s_stats.gpuMs : s_stats.renMs),
                      mhz);
        maxW = std::max(maxW, measureText(b3, sc2));
    }
    const float w = maxW + 28.f;
    const float h = detailed ? (12.f + 8.f * sc1 + 8.f + 8.f * sc2 + 10.f) : (16.f + 8.f * sc1);

    addRoundedRect(x + 2.f, y + 2.f, w, h, 8.f, rgba(0, 0, 0, 105), rgba(0, 0, 0, 105));
    addRoundedRect(x, y, w, h, 8.f, rgba(10, 15, 28, 222), rgba(6, 10, 20, 232));
    addRoundedBorder(x, y, w, h, 8.f, 1.4f, rgba(72, 148, 255, 120));
    addRoundedRect(x + 3.f, y + 4.f, 4.f, h - 8.f, 2.f, rgba(36, 154, 255, 245), rgba(0, 212, 255, 245));

    const float fps = s_stats.fps;
    const Color fpsCol = (fps >= 28.5f) ? rgba(62, 232, 140)
                       : (fps >= 24.0f) ? rgba(255, 198, 66)
                                        : rgba(255, 90, 104);
    const float tx = x + 15.f;
    const float ty1 = y + (detailed ? 9.f : (h - 8.f * sc1) * 0.5f);
    addText(tx, ty1, b1, sc1, fpsCol);

    const Color spdCol = (s_stats.speedPct >= 97.f) ? rgba(220, 235, 252) : rgba(255, 198, 66);
    addText(tx + measureText(b1, sc1), ty1, b2, sc1, spdCol);

    if (detailed) {
        addText(tx, ty1 + 8.f * sc1 + 7.f, b3, sc2, rgba(168, 198, 235));
    }
}

// ---- Render Floating Toast Banner (Wave 83: SA2B Bleu NewMenu arcade frame) ----
void buildToastGeometry() {
    if (s_toastTimer <= 0.f || s_toastMsg[0] == '\0') return;
    const float alpha = std::clamp(s_toastTimer * 2.5f, 0.f, 1.f);
    const float sc = effectiveScale(1.75f);
    const float tw = measureText(s_toastMsg, sc);
    const float w = std::min(900.f, tw + 46.f);
    const float h = 8.f * sc + 16.f;
    const float x = (960.f - w) * 0.5f;
    const float y = 8.f;

    addRoundedRect(x + 2.f, y + 3.f, w, h, 9.f, withAlpha(rgba(0, 0, 0, 125), alpha),
                   withAlpha(rgba(0, 0, 0, 125), alpha));
    addRoundedRect(x, y, w, h, 9.f, withAlpha(rgba(10, 22, 54, 244), alpha),
                   withAlpha(rgba(6, 13, 34, 248), alpha));
    addRoundedRect(x + 3.f, y + 2.f, w - 6.f, h * 0.36f, 5.f,
                   withAlpha(rgba(255, 255, 255, 22), alpha), withAlpha(rgba(255, 255, 255, 4), alpha));
    addRoundedBorder(x, y, w, h, 9.f, 1.6f, withAlpha(s_toastAccent, alpha * 0.92f));
    addRoundedRect(x + 5.f, y + 5.f, 4.5f, h - 10.f, 2.f, withAlpha(rgba(255, 212, 56, 255), alpha),
                   withAlpha(s_toastAccent, alpha));
    addTextCentered(480.f + 3.f, y + (h - 8.f * sc) * 0.5f, s_toastMsg, sc,
                    withAlpha(rgba(246, 250, 255), alpha));
}

// ---- Vector Line, Arrow & True PlayStation Symbol Primitives ----
void addLine(float x0, float y0, float x1, float y1, float thick, Color c) {
    const float dx = x1 - x0, dy = y1 - y0;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.5f) return;
    const float nx = (-dy / len) * (thick * 0.5f);
    const float ny = (dx / len) * (thick * 0.5f);
    const u16 base = u16(s_solidV.size());
    s_solidV.push_back({x0 + nx, y0 + ny, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidV.push_back({x1 + nx, y1 + ny, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidV.push_back({x1 - nx, y1 - ny, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidV.push_back({x0 - nx, y0 - ny, 0.f, 0.f, c.r, c.g, c.b, c.a});
    s_solidI.push_back(base + 0); s_solidI.push_back(base + 1); s_solidI.push_back(base + 2);
    s_solidI.push_back(base + 0); s_solidI.push_back(base + 2); s_solidI.push_back(base + 3);
}

enum class PsSym : u8 { Cross, Circle, Square, Triangle };

// True geometric PlayStation symbols (Triangle, Circle, Cross, Square) rendered as crisp vectors.
void addPsSymbolRaw(PsSym sym, float cx, float cy, float r, float thick, Color c) {
    // Ensure stroke is at least ~1.5 real pixels thick even at 480x272
    const float t = std::max(thick, 1.5f * (960.f / float(std::max(1, s_fbW))));
    switch (sym) {
    case PsSym::Cross: {
        const float d = r * 0.86f;
        addLine(cx - d, cy - d, cx + d, cy + d, t, c);
        addLine(cx + d, cy - d, cx - d, cy + d, t, c);
        break;
    }
    case PsSym::Circle: {
        addRoundedBorder(cx - r, cy - r, r * 2.f, r * 2.f, r, t, c);
        break;
    }
    case PsSym::Square: {
        const float d = r * 0.86f;
        const float x0 = cx - d, y0 = cy - d, s = d * 2.f;
        addRect(x0, y0, s, t, c);
        addRect(x0, y0 + s - t, s, t, c);
        addRect(x0, y0 + t, t, std::max(0.f, s - 2.f * t), c);
        addRect(x0 + s - t, y0 + t, t, std::max(0.f, s - 2.f * t), c);
        break;
    }
    case PsSym::Triangle: {
        const float topX = cx, topY = cy - r * 0.94f;
        const float brX  = cx + r * 0.96f, brY = cy + r * 0.76f;
        const float blX  = cx - r * 0.96f, blY = cy + r * 0.76f;
        // Extend slightly at corners so mitered joins stay closed and crisp
        auto seg = [&](float ax, float ay, float bx, float by) {
            const float dx = bx - ax, dy = by - ay;
            const float len = std::sqrt(dx * dx + dy * dy);
            if (len < 0.5f) return;
            const float ext = t * 0.35f;
            const float ux = dx / len * ext, uy = dy / len * ext;
            addLine(ax - ux, ay - uy, bx + ux, by + uy, t, c);
        };
        seg(topX, topY, brX, brY);
        seg(brX, brY, blX, blY);
        seg(blX, blY, topX, topY);
        break;
    }
    }
}

void addPsSymbol(PsSym sym, float cx, float cy, float r, float thick, Color c, bool shadow = true) {
    if (shadow) {
        const float off = std::max(1.2f, 0.75f * (960.f / float(std::max(1, s_fbW))));
        addPsSymbolRaw(sym, cx + off, cy + off, r, thick, rgba(0, 0, 0, u8((int(c.a) * 190) / 255)));
    }
    addPsSymbolRaw(sym, cx, cy, r, thick, c);
}

// ---- Native Action-Window B-Button Replacer (Wave 84: frame-synced via CMD_HUD_PROMPT, zero red-B flash!) ----
void buildHudButtonReplacerGeometry() {
    if (!s_cfg || s_fade > 0.05f) return;
    const VitaConfig& c = *s_cfg;
    if (c.controlPreset != 1 || !c.controlHints) return;
    const VitaPromptSnapshot snap = unpackVitaPromptAtom(vitaGxRenderedHudPrompt());
    if (!snap.inActiveStage || snap.hudBtn == kHudBtnNone || snap.hudAlpha < 8u) return;

    const float a = float(snap.hudAlpha) / 255.0f;

    // Exact 640x480 -> virtual 960x544 projection matching vita_gx.cpp (supports both 16:9 and 4:3)
    const float pillarW = 544.f * (4.f / 3.f);
    const float offX = c.widescreen ? 0.f : 0.5f * (960.f - pillarW);
    const float scX  = (c.widescreen ? 960.f : pillarW) / 640.f;
    const float scY  = 544.f / 480.f;

    const float cx = offX + (float(snap.hudX0) + float(snap.hudW) * 0.5f) * scX;
    const float cy = (float(snap.hudY0) + float(snap.hudH) * 0.5f) * scY;
    const float sc = effectiveScale(1.75f);

    Color bgTop = rgba(232, 60, 78, 255), bgBot = rgba(182, 34, 52, 255), rim = rgba(255, 166, 176, 245);
    bool shoulderShape = false;
    PsSym psSym = PsSym::Circle;
    if (snap.hudBtn == kHudBtnR) {
        bgTop = rgba(36, 174, 255, 255); bgBot = rgba(16, 118, 214, 255); rim = rgba(164, 232, 255, 250);
        shoulderShape = true;
    } else if (snap.hudBtn == kHudBtnSq) {
        bgTop = rgba(226, 82, 168, 255); bgBot = rgba(176, 46, 126, 255); rim = rgba(255, 178, 226, 245);
        psSym = PsSym::Square;
    } else if (snap.hudBtn == kHudBtnTri) {
        bgTop = rgba(34, 198, 116, 255); bgBot = rgba(18, 146, 82, 255); rim = rgba(154, 252, 200, 245);
        psSym = PsSym::Triangle;
    }

    // Cover SA2B's red B quad cleanly (+4 px margin) while staying compact and native-looking
    const float baseW = float(snap.hudW) * scX + 4.f;
    const float baseH = float(snap.hudH) * scY + 4.f;
    const float w = std::max(baseW, shoulderShape ? (measureText("R", sc) + 22.f) : 42.f);
    const float h = std::max(baseH, 38.f);
    const float x = cx - w * 0.5f;
    const float y = cy - h * 0.5f;
    const float rad = shoulderShape ? 9.f : std::min(w, h) * 0.48f;

    // Dark opaque backing hides 100% of the GC red B circle underneath
    addRoundedRect(x - 1.5f, y - 1.5f, w + 3.f, h + 3.f, rad + 1.5f,
                   withAlpha(rgba(8, 12, 24, 255), a), withAlpha(rgba(4, 6, 14, 255), a));
    addRoundedRect(x, y, w, h, rad, withAlpha(bgTop, a), withAlpha(bgBot, a));
    addRoundedBorder(x, y, w, h, rad, 1.8f, withAlpha(rim, a));
    if (shoulderShape) {
        addTextCentered(cx, cy - 4.f * sc, "R", sc, withAlpha(rgba(255, 255, 255, 255), a), true);
    } else {
        const float symR = std::min(w, h) * 0.27f;
        addPsSymbol(psSym, cx, cy, symR, 2.8f, withAlpha(rgba(255, 255, 255, 255), a), true);
    }
}

// ---- Subtle Pause-Menu Reminder (ONLY shown on SA2B's Pause screen, zero clutter during gameplay) ----
void buildPauseHintGeometry() {
    if (!s_cfg || s_fade > 0.05f) return;
    const VitaPromptSnapshot snap = unpackVitaPromptAtom(g_vitaPromptAtom.load(std::memory_order_relaxed));
    if (!snap.isPaused) return;

    const char* msg = tr("SELECT + L/R : Vita Settings & Button Guide",
                         "SELECT + L/R : Options Vita & Guide touches");
    const float sc = effectiveScale(1.75f);
    const float tw = measureText(msg, sc);
    const float w = std::min(900.f, tw + 42.f);
    const float h = 8.f * sc + 16.f;
    const float x = (960.f - w) * 0.5f;
    const float y = 532.f - h;

    addRoundedRect(x + 2.f, y + 2.f, w, h, 9.f, rgba(0, 0, 0, 125), rgba(0, 0, 0, 125));
    addRoundedRect(x, y, w, h, 9.f, rgba(10, 22, 56, 232), rgba(6, 13, 36, 242));
    addRoundedBorder(x, y, w, h, 9.f, 1.6f, rgba(72, 180, 255, 195));
    addRoundedRect(x + 4.f, y + 5.f, 4.5f, h - 10.f, 2.f, rgba(255, 212, 56, 250), rgba(255, 174, 24, 250));
    addTextCentered(480.f + 2.f, y + (h - 8.f * sc) * 0.5f, msg, sc, rgba(240, 248, 255));
}

// ---- Wave 83: SA2B GameCube "Bleu NewMenu" Visual Primitives (newMenu.prs / options.prs / mainMenu.prs) ----
void addCrtScanlines(float x, float y, float w, float h, float step, Color lightRib, Color darkRib) {
    for (float ry = y + 1.f; ry + 2.f < y + h; ry += step) {
        addRect(x, ry, w, 1.4f, lightRib);
        if (ry + 2.6f < y + h) addRect(x, ry + 1.6f, w, 1.2f, darkRib);
    }
}

void addPsButtonBadge(PsSym sym, float cx, float cy, float r, Color bgTop, Color bgBot, Color rim, float a) {
    addCircle(cx, cy, r, withAlpha(bgTop, a), withAlpha(bgBot, a));
    addCircleBorder(cx, cy, r, 1.3f, withAlpha(rim, a));
    addPsSymbol(sym, cx, cy, r * 0.55f, 1.9f, withAlpha(rgba(255, 255, 255, 255), a), false);
}

// Iconic SA2B `newMenu#7` glowing neon red-and-white target corner brackets `[ ]` around the active selection bar.
void addTargetBrackets(float x, float y, float w, float h, Color coreCol, Color glowCol, float a) {
    const float arm = 14.f;
    const float xL = x - 2.f, xR = x + w + 2.f;
    const float yT = y - 1.f, yB = y + h + 1.f;
    auto strokeBracket = [&](float thick, Color col) {
        // Left `[`
        addLine(xL + arm, yT, xL, yT, thick, col);
        addLine(xL, yT, xL, yB, thick, col);
        addLine(xL, yB, xL + arm, yB, thick, col);
        // Right `]`
        addLine(xR - arm, yT, xR, yT, thick, col);
        addLine(xR, yT, xR, yB, thick, col);
        addLine(xR, yB, xR - arm, yB, thick, col);
    };
    // Soft outer neon bloom + crisp pure core
    strokeBracket(5.4f, withAlpha(glowCol, a * 0.45f));
    strokeBracket(3.6f, withAlpha(glowCol, a * 0.88f));
    strokeBracket(1.9f, withAlpha(coreCol, a));
}

// Crisp vector icons inside SA2B `options.prs`-style circular tab medallions.
void addTabIcon(int tabIdx, float cx, float cy, Color c) {
    switch (tabIdx) {
    case 0: {  // VIDEO: CRT/OLED monitor + stand
        addRoundedBorder(cx - 7.5f, cy - 6.5f, 15.f, 10.f, 2.f, 1.7f, c);
        addRect(cx - 1.f, cy + 3.f, 2.f, 3.2f, c);
        addRect(cx - 4.5f, cy + 5.5f, 9.f, 1.7f, c);
        break;
    }
    case 1: {  // AUDIO: Speaker cone + 2 sound waves
        addRect(cx - 6.5f, cy - 2.8f, 3.8f, 5.6f, c);
        addPolyQuad(cx - 3.2f, cy - 2.8f, cx + 1.2f, cy - 6.5f, cx + 1.2f, cy + 6.5f, cx - 3.2f, cy + 2.8f, c);
        addLine(cx + 3.6f, cy - 3.2f, cx + 4.8f, cy, 1.6f, c);
        addLine(cx + 4.8f, cy, cx + 3.6f, cy + 3.2f, 1.6f, c);
        addLine(cx + 6.0f, cy - 5.5f, cx + 7.6f, cy, 1.6f, c);
        addLine(cx + 7.6f, cy, cx + 6.0f, cy + 5.5f, 1.6f, c);
        break;
    }
    case 2: {  // CONTROLS: Miniature PS Vita handheld
        addRoundedBorder(cx - 9.f, cy - 5.f, 18.f, 10.f, 5.f, 1.7f, c);
        addRect(cx - 4.f, cy - 2.8f, 8.f, 5.6f, withAlpha(c, 0.92f));
        addCircle(cx - 6.2f, cy, 1.3f, c, c);
        addCircle(cx + 6.2f, cy, 1.3f, c, c);
        break;
    }
    default: {  // SYSTEM: 8-tooth precision gear
        addCircleBorder(cx, cy, 4.4f, 1.9f, c);
        static constexpr float kDir[8][2] = {
            {1.f, 0.f}, {0.707f, 0.707f}, {0.f, 1.f}, {-0.707f, 0.707f},
            {-1.f, 0.f}, {-0.707f, -0.707f}, {0.f, -1.f}, {0.707f, -0.707f},
        };
        for (int k = 0; k < 8; k++) {
            addLine(cx + kDir[k][0] * 4.4f, cy + kDir[k][1] * 4.4f,
                    cx + kDir[k][0] * 7.2f, cy + kDir[k][1] * 7.2f, 1.9f, c);
        }
        break;
    }
    }
}

// Shared SA2B GameCube "Bleu NewMenu" floating chrome arcade shell & CRT-scanline header bar.
void addSa2bArcadeShell(float a, const char* titleRight, float scTitle) {
    constexpr float kCardX = 28.f;
    constexpr float kCardY = 10.f;
    constexpr float kCardW = 904.f;
    constexpr float kCardH = 524.f;

    // 1. Translucent dimmed stage backdrop with subtle scanline vibe
    addRectGradV(0.f, 0.f, 960.f, 544.f,
                 withAlpha(rgba(3, 7, 20, 178), a),
                 withAlpha(rgba(4, 9, 24, 206), a));

    // 2. Soft drop shadow + brushed metallic chrome outer bezel + deep cobalt-navy interior
    addRoundedRect(kCardX - 4.f, kCardY + 6.f, kCardW + 8.f, kCardH + 6.f, 18.f,
                   withAlpha(rgba(0, 0, 0, 148), a), withAlpha(rgba(0, 0, 0, 148), a));
    addRoundedRect(kCardX, kCardY, kCardW, kCardH, 16.f,
                   withAlpha(rgba(10, 22, 56, 244), a),
                   withAlpha(rgba(6, 13, 36, 250), a));
    // Brushed chrome outer rim + electric cobalt inner trim
    addRoundedBorder(kCardX, kCardY, kCardW, kCardH, 16.f, 2.8f,
                     withAlpha(rgba(196, 220, 252, 225), a));
    addRoundedBorder(kCardX + 4.f, kCardY + 4.f, kCardW - 8.f, kCardH - 8.f, 13.f, 1.4f,
                     withAlpha(rgba(41, 168, 255, 205), a));

    // Bottom corner arcade rivets
    addCircle(kCardX + 16.f, kCardY + kCardH - 15.f, 2.4f,
              withAlpha(rgba(210, 230, 255, 130), a), withAlpha(rgba(110, 145, 200, 130), a));
    addCircle(kCardX + kCardW - 16.f, kCardY + kCardH - 15.f, 2.4f,
              withAlpha(rgba(210, 230, 255, 130), a), withAlpha(rgba(110, 145, 200, 130), a));

    // 3. Signature SA2B `newMenu.prs` CRT-scanline electric cobalt header plate
    const float hdrX = kCardX + 11.f, hdrY = kCardY + 8.f, hdrW = kCardW - 22.f, hdrH = 46.f;
    addRoundedRect(hdrX, hdrY, hdrW, hdrH, 10.f,
                   withAlpha(rgba(0, 152, 255, 248), a),
                   withAlpha(rgba(0, 70, 184, 250), a));
    // Subtle SA2B Hero/Dark diagonal crimson-blue slash right in the middle of the header
    addPolyQuad(458.f, hdrY, 474.f, hdrY, 456.f, hdrY + hdrH, 440.f, hdrY + hdrH,
                withAlpha(rgba(240, 38, 72, 225), a));
    addPolyQuad(474.f, hdrY, 482.f, hdrY, 464.f, hdrY + hdrH, 456.f, hdrY + hdrH,
                withAlpha(rgba(255, 214, 56, 235), a));
    // Fine horizontal CRT metallic ribs + top glass sheen
    addCrtScanlines(hdrX + 6.f, hdrY + 2.f, hdrW - 12.f, hdrH - 4.f, 4.f,
                    withAlpha(rgba(180, 242, 255, 56), a),
                    withAlpha(rgba(0, 14, 48, 52), a));
    addRoundedRect(hdrX + 4.f, hdrY + 2.f, hdrW - 8.f, 15.f, 6.f,
                   withAlpha(rgba(255, 255, 255, 42), a),
                   withAlpha(rgba(255, 255, 255, 6), a));
    addRoundedBorder(hdrX, hdrY, hdrW, hdrH, 10.f, 1.4f, withAlpha(rgba(220, 244, 255, 165), a));

    // 4. Golden SA2B winged speed emblem + crisp 8x8 header title
    const float ex = hdrX + 14.f, ey = hdrY + 12.f;
    // Dark outline silhouette behind golden emblem
    addTriangle(ex - 1.f, ey + 11.f, ex + 19.f, ey + 1.f, ex + 12.f, ey + 12.f, withAlpha(rgba(8, 10, 26, 230), a));
    addTriangle(ex + 5.f, ey + 12.f, ex + 26.f, ey + 6.f, ex + 13.f, ey + 23.f, withAlpha(rgba(8, 10, 26, 230), a));
    // Golden speed wings
    addTriangle(ex, ey + 10.f, ex + 17.f, ey + 2.f, ex + 11.f, ey + 11.f, withAlpha(rgba(255, 218, 64, 255), a));
    addTriangle(ex + 6.f, ey + 12.f, ex + 24.f, ey + 7.f, ex + 12.f, ey + 21.f, withAlpha(rgba(255, 186, 24, 255), a));

    const float tx = hdrX + 48.f;
    const float ty = hdrY + (hdrH - 8.f * scTitle) * 0.5f;
    addText(tx, ty, "SA2B", scTitle, withAlpha(rgba(255, 224, 82, 255), a));
    addText(tx + measureText("SA2B ", scTitle), ty, titleRight, scTitle,
            withAlpha(rgba(250, 253, 255, 255), a));
}

// ---- Render Visual PS Vita Controller Diagram Modal (Wave 83: SA2B Bleu NewMenu, bilingual FR/EN) ----
void buildButtonGuideModal(float a) {
    const VitaConfig& c = *s_cfg;
    const float scTitle = effectiveScale(2.0f);
    const float scMain  = effectiveScale(2.0f);
    const float scSub   = effectiveScale(1.75f);

    constexpr float kCardX = 28.f, kCardY = 10.f, kCardW = 904.f;
    addSa2bArcadeShell(a, tr("BUTTON GUIDE", "GUIDE TOUCHES"), scTitle);

    // Top-right Mode Status Pill (MODERN SPLIT / CLASSIC GC)
    const bool modern = (c.controlPreset == 1);
    const char* modeTxt = modern ? tr("MODERN SPLIT", "MODE MODERNE")
                                 : tr("CLASSIC GC",   "CLASSIQUE GC");
    const Color modeCol = modern ? rgba(60, 242, 152) : rgba(255, 212, 72);
    const float mbw = measureText(modeTxt, scSub) + 42.f, mbh = 32.f;
    const float mbx = kCardX + kCardW - 22.f - mbw, mby = kCardY + 15.f;
    addRoundedRect(mbx, mby, mbw, mbh, 16.f,
                   withAlpha(rgba(8, 14, 34, 232), a), withAlpha(rgba(5, 9, 24, 240), a));
    addRoundedBorder(mbx, mby, mbw, mbh, 16.f, 1.5f, withAlpha(modeCol, a * 0.85f));
    addCircle(mbx + 15.f, mby + mbh * 0.5f, 4.2f, withAlpha(modeCol, a), withAlpha(modeCol, a));
    addText(mbx + 26.f, mby + (mbh - 8.f * scSub) * 0.5f, modeTxt, scSub, withAlpha(modeCol, a));

    // Character Family Capsule Tabs ([L] SONIC/SHADOW | KNUX/ROUGE | TAILS/EGGMAN [R])
    const float tabBarY = kCardY + 60.f, tabH = 34.f, lrW = 42.f, lrH = 28.f;
    auto drawLrCap = [&](float lx, const char* lbl) {
        addRoundedRect(lx, tabBarY + 3.f, lrW, lrH, 8.f,
                       withAlpha(rgba(22, 36, 72, 242), a), withAlpha(rgba(12, 22, 48, 246), a));
        addRoundedRect(lx + 2.f, tabBarY + 5.f, lrW - 4.f, 10.f, 5.f,
                       withAlpha(rgba(255, 255, 255, 28), a), withAlpha(rgba(255, 255, 255, 4), a));
        addRoundedBorder(lx, tabBarY + 3.f, lrW, lrH, 8.f, 1.4f, withAlpha(rgba(196, 220, 252, 200), a));
        addTextCentered(lx + lrW * 0.5f, tabBarY + 3.f + (lrH - 8.f * scSub) * 0.5f,
                        lbl, scSub, withAlpha(rgba(248, 252, 255), a));
    };
    drawLrCap(kCardX + 16.f, "L");
    drawLrCap(kCardX + kCardW - 16.f - lrW, "R");

    static const char* const kCharTabs[3] = {"SONIC/SHADOW", "KNUX/ROUGE", "TAILS/EGGMAN"};
    static const char* const kScreenSub[3] = {"SPEED", "HUNTING", "MECH"};
    static const Color kCharHeroCol[3] = {rgba(30, 162, 255), rgba(255, 82, 50), rgba(255, 184, 28)};
    static const Color kCharDarkCol[3] = {rgba(255, 46, 84),  rgba(230, 62, 255), rgba(255, 59, 59)};

    const float tabsAreaX = kCardX + 68.f, tabsAreaW = kCardW - 136.f, tabGap = 12.f;
    const float tabW = (tabsAreaW - tabGap * 2.f) / 3.f;
    const int gTab = std::clamp(s_guideChar, 0, 2);
    for (int t = 0; t < 3; ++t) {
        const float tx = tabsAreaX + float(t) * (tabW + tabGap);
        const bool active = (t == gTab);
        if (active) {
            addRoundedRect(tx, tabBarY, tabW, tabH, 17.f,
                           withAlpha(rgba(0, 174, 255, 232), a), withAlpha(rgba(0, 82, 204, 238), a));
            addRoundedRect(tx + 4.f, tabBarY + 2.f, tabW - 8.f, 12.f, 6.f,
                           withAlpha(rgba(255, 255, 255, 44), a), withAlpha(rgba(255, 255, 255, 6), a));
            addRoundedBorder(tx, tabBarY, tabW, tabH, 17.f, 1.8f, withAlpha(rgba(255, 224, 85, 240), a));
        } else {
            addRoundedRect(tx, tabBarY, tabW, tabH, 17.f,
                           withAlpha(rgba(18, 36, 80, 210), a), withAlpha(rgba(11, 22, 54, 220), a));
            addRoundedBorder(tx, tabBarY, tabW, tabH, 17.f, 1.1f, withAlpha(rgba(130, 165, 220, 95), a));
        }
        // Dual Hero/Dark color orbs on the left of each character tab
        addCircle(tx + 18.f, tabBarY + tabH * 0.5f, 5.5f, withAlpha(kCharHeroCol[t], a), withAlpha(kCharHeroCol[t], a));
        addCircle(tx + 26.f, tabBarY + tabH * 0.5f, 5.5f, withAlpha(kCharDarkCol[t], a), withAlpha(kCharDarkCol[t], a));
        addTextCentered(tx + 20.f + (tabW - 24.f) * 0.5f, tabBarY + (tabH - 8.f * scSub) * 0.5f,
                        kCharTabs[t], scSub, withAlpha(active ? rgba(255, 255, 255) : rgba(175, 198, 232), a));
    }

    // ---- Center Detailed Vector PS Vita Console (x=308..652, y=188..340) ----
    const Color colL   = rgba(167, 158, 255, 255);
    const Color colR   = rgba(92,  224, 255, 255);
    const Color colTri = rgba(70,  240, 158, 255);
    const Color colSq  = rgba(255, 106, 213, 255);
    const Color colO   = rgba(255, 110, 136, 255);
    const Color colX   = rgba(102, 178, 255, 255);
    const Color colLs  = rgba(156, 200, 255, 255);
    const Color colRs  = rgba(90,  226, 255, 255);
    const Color colSel = rgba(255, 212, 71,  255);

    // Translucent smoked-crystal L & R shoulder triggers with top specular shine
    addRoundedRect(330.f, 172.f, 62.f, 20.f, 8.f, withAlpha(rgba(148, 136, 255, 225), a), withAlpha(rgba(72, 60, 168, 240), a));
    addRoundedBorder(330.f, 172.f, 62.f, 20.f, 8.f, 1.5f, withAlpha(colL, a));
    addLine(340.f, 177.f, 382.f, 177.f, 1.6f, withAlpha(rgba(255, 255, 255, 145), a));

    addRoundedRect(568.f, 172.f, 62.f, 20.f, 8.f, withAlpha(rgba(64, 204, 255, 225), a), withAlpha(rgba(18, 108, 196, 240), a));
    addRoundedBorder(568.f, 172.f, 62.f, 20.f, 8.f, 1.5f, withAlpha(colR, a));
    addLine(578.f, 177.f, 620.f, 177.f, 1.6f, withAlpha(rgba(255, 255, 255, 145), a));

    // Console drop shadow + brushed chrome outer bezel + midnight obsidian faceplate
    addRoundedRect(305.f, 194.f, 350.f, 154.f, 74.f, withAlpha(rgba(0, 0, 0, 135), a), withAlpha(rgba(0, 0, 0, 135), a));
    addRoundedRect(308.f, 188.f, 344.f, 152.f, 72.f,
                   withAlpha(rgba(184, 208, 244, 250), a), withAlpha(rgba(96, 124, 172, 252), a));
    addRoundedBorder(308.f, 188.f, 344.f, 152.f, 72.f, 1.8f, withAlpha(rgba(232, 242, 255, 230), a));
    addRoundedRect(315.f, 194.f, 330.f, 140.f, 66.f,
                   withAlpha(rgba(30, 43, 74, 254), a), withAlpha(rgba(11, 17, 34, 255), a));
    addRoundedBorder(315.f, 194.f, 330.f, 140.f, 66.f, 1.3f, withAlpha(rgba(64, 96, 152, 195), a));
    addLine(368.f, 199.f, 592.f, 199.f, 1.8f, withAlpha(rgba(255, 255, 255, 56), a));

    // Center 16:9 Miniature OLED Screen (x=398..562, y=205..305) with Hero/Dark diagonal split
    addRoundedRect(398.f, 205.f, 164.f, 100.f, 6.f,
                   withAlpha(rgba(10, 20, 46, 255), a), withAlpha(rgba(6, 12, 30, 255), a));
    addPolyQuad(400.f, 207.f, 492.f, 207.f, 468.f, 303.f, 400.f, 303.f, withAlpha(kCharHeroCol[gTab], a * 0.34f));
    addPolyQuad(492.f, 207.f, 560.f, 207.f, 560.f, 303.f, 468.f, 303.f, withAlpha(kCharDarkCol[gTab], a * 0.34f));
    addLine(492.f, 207.f, 468.f, 303.f, 2.2f, withAlpha(rgba(255, 224, 85, 235), a));
    addCrtScanlines(400.f, 208.f, 160.f, 94.f, 5.f,
                    withAlpha(rgba(255, 255, 255, 16), a), withAlpha(rgba(0, 0, 0, 28), a));
    addRoundedBorder(398.f, 205.f, 164.f, 100.f, 6.f, 1.7f, withAlpha(rgba(94, 152, 232, 215), a));
    addTextCentered(480.f, 240.f, kScreenSub[gTab], scMain, withAlpha(rgba(255, 255, 255), a));
    addTextCentered(480.f, 266.f, kCharTabs[gTab], effectiveScale(1.25f), withAlpha(rgba(255, 228, 107), a));

    // Sculpted Cross D-Pad with directional bevel arrows (centered at 352, 236)
    addCircle(352.f, 236.f, 18.f, withAlpha(rgba(8, 12, 24, 175), a), withAlpha(rgba(8, 12, 24, 175), a));
    addRoundedRect(337.f, 231.f, 30.f, 10.f, 2.8f, withAlpha(rgba(52, 70, 106, 248), a), withAlpha(rgba(34, 46, 74, 248), a));
    addRoundedRect(347.f, 221.f, 10.f, 30.f, 2.8f, withAlpha(rgba(52, 70, 106, 248), a), withAlpha(rgba(34, 46, 74, 248), a));
    addTriangle(352.f, 224.f, 349.f, 229.f, 355.f, 229.f, withAlpha(rgba(174, 204, 248, 220), a));
    addTriangle(352.f, 248.f, 349.f, 243.f, 355.f, 243.f, withAlpha(rgba(174, 204, 248, 220), a));
    addTriangle(340.f, 236.f, 345.f, 233.f, 345.f, 239.f, withAlpha(rgba(174, 204, 248, 220), a));
    addTriangle(364.f, 236.f, 359.f, 233.f, 359.f, 239.f, withAlpha(rgba(174, 204, 248, 220), a));

    // Left Speaker Perforations & Detailed Left Analog Stick (centered at 362, 289)
    addCircle(330.f, 286.f, 1.5f, withAlpha(rgba(8, 12, 24, 220), a), withAlpha(rgba(8, 12, 24, 220), a));
    addCircle(335.f, 286.f, 1.5f, withAlpha(rgba(8, 12, 24, 220), a), withAlpha(rgba(8, 12, 24, 220), a));
    addCircle(332.5f, 291.f, 1.5f, withAlpha(rgba(8, 12, 24, 220), a), withAlpha(rgba(8, 12, 24, 220), a));

    addCircle(362.f, 289.f, 15.f, withAlpha(rgba(18, 27, 50, 255), a), withAlpha(rgba(10, 16, 32, 255), a));
    addCircleBorder(362.f, 289.f, 15.f, 1.7f, withAlpha(colLs, a));
    addCircle(362.f, 289.f, 10.f, withAlpha(rgba(64, 88, 130, 250), a), withAlpha(rgba(28, 40, 66, 250), a));
    addCircle(359.5f, 286.5f, 3.2f, withAlpha(rgba(255, 255, 255, 48), a), withAlpha(rgba(255, 255, 255, 10), a));

    // PS Home Button (bottom-left) + SELECT & START pills (bottom-right, anatomically accurate!) + Front Camera
    addRoundedRect(374.f, 314.f, 16.f, 9.f, 4.5f, withAlpha(rgba(26, 42, 78, 235), a), withAlpha(rgba(16, 28, 54, 235), a));
    addRoundedBorder(374.f, 314.f, 16.f, 9.f, 4.5f, 1.1f, withAlpha(rgba(96, 138, 206, 175), a));

    // Real SELECT pill (centered at 550, 319) highlighted in gold for SEL+L!
    addRoundedRect(541.f, 314.f, 18.f, 9.f, 4.5f, withAlpha(rgba(66, 86, 126, 245), a), withAlpha(rgba(42, 56, 86, 245), a));
    addRoundedBorder(541.f, 314.f, 18.f, 9.f, 4.5f, 1.3f, withAlpha(colSel, a));
    // START pill (centered at 574, 319)
    addRoundedRect(565.f, 314.f, 18.f, 9.f, 4.5f, withAlpha(rgba(42, 58, 92, 225), a), withAlpha(rgba(28, 40, 68, 225), a));
    addRoundedBorder(565.f, 314.f, 18.f, 9.f, 4.5f, 1.1f, withAlpha(rgba(110, 142, 196, 150), a));
    // Front camera lens
    addCircle(588.f, 211.f, 2.8f, withAlpha(rgba(10, 16, 32, 250), a), withAlpha(rgba(10, 16, 32, 250), a));
    addCircleBorder(588.f, 211.f, 2.8f, 1.f, withAlpha(rgba(82, 114, 168, 170), a));

    // Right PlayStation Color-Coded Face Buttons Diamond (centered at 604, 236)
    auto drawFaceBtn = [&](float bxC, float byC, Color fillTop, Color fillBot, Color rimC, PsSym sym) {
        addCircle(bxC, byC, 10.5f, withAlpha(fillTop, a), withAlpha(fillBot, a));
        addCircleBorder(bxC, byC, 10.5f, 1.6f, withAlpha(rimC, a));
        addPsSymbol(sym, bxC, byC, 5.2f, 1.8f, withAlpha(rgba(255, 255, 255, 255), a), false);
    };
    drawFaceBtn(604.f, 214.f, rgba(26, 178, 102, 255), rgba(16, 128, 72, 255), colTri, PsSym::Triangle);
    drawFaceBtn(582.f, 236.f, rgba(210, 56, 148, 255), rgba(154, 34, 108, 255), colSq,  PsSym::Square);
    drawFaceBtn(626.f, 236.f, rgba(226, 46, 74, 255),  rgba(168, 26, 50, 255),  colO,   PsSym::Circle);
    drawFaceBtn(604.f, 258.f, rgba(32, 112, 240, 255), rgba(18, 76, 186, 255),  colX,   PsSym::Cross);

    // Right Speaker Perforations & Detailed Right Analog Stick (centered at 596, 293)
    addCircle(624.f, 286.f, 1.5f, withAlpha(rgba(8, 12, 24, 220), a), withAlpha(rgba(8, 12, 24, 220), a));
    addCircle(629.f, 286.f, 1.5f, withAlpha(rgba(8, 12, 24, 220), a), withAlpha(rgba(8, 12, 24, 220), a));
    addCircle(626.5f, 291.f, 1.5f, withAlpha(rgba(8, 12, 24, 220), a), withAlpha(rgba(8, 12, 24, 220), a));

    addCircle(596.f, 293.f, 15.f, withAlpha(rgba(14, 36, 66, 255), a), withAlpha(rgba(8, 22, 44, 255), a));
    addCircleBorder(596.f, 293.f, 15.f, 1.8f, withAlpha(colRs, a));
    addCircle(596.f, 293.f, 10.f, withAlpha(rgba(60, 144, 206, 245), a), withAlpha(rgba(26, 74, 126, 245), a));
    addCircle(593.5f, 290.5f, 3.2f, withAlpha(rgba(255, 255, 255, 52), a), withAlpha(rgba(255, 255, 255, 10), a));

    // ---- Dynamic Bilingual Labels (FR / EN) ----
    const int lr = std::clamp(c.lButtonRole, 0, 2);
    const char* lblL   = tr("Cam Left",   "Caméra G");
    const char* lblR   = tr("Cam Right",  "Caméra D");
    const char* lblSq  = tr("Action (X)", "Action (X)");
    const char* lblTri = tr("Cycle (Y)",  "Permuter (Y)");
    const char* lblO   = tr("Action (B)", "Action (B)");
    const char* lblX   = tr("Jump (A)",   "Saut (A)");
    const char* lblLs  = tr("Move",       "Déplacement");
    const char* lblRs  = (c.rightStickCam != 0) ? tr("Free Camera", "Caméra libre") : "C-Stick";
    const char* lblSel = tr("Vita Menu",  "Menu Vita");

    if (modern) {
        if (gTab == 0) {
            lblL   = (lr == 1) ? tr("Air Bounce",   "Rebond air")
                   : (lr == 2) ? tr("Cam Left",     "Caméra G")
                               : tr("Recenter Cam", "Recentrer");
            lblR   = "Light Dash";
            lblSq  = (lr == 1) ? tr("Interact",     "Interagir")
                               : tr("Act / Bounce", "Action/Rebond");
            lblTri = tr("Special / Y",  "Spécial / Y");
            lblO   = tr("Roll / Spin",  "Roul./SpinDash");
            lblX   = tr("Jump / Home",  "Saut / Homing");
        } else if (gTab == 1) {
            lblL   = (lr == 1) ? tr("Drill Dive",   "Plongeon")
                   : (lr == 2) ? tr("Cam Left",     "Caméra G")
                               : tr("Recenter Cam", "Recentrer");
            lblR   = tr("Dig / Dive",   "Creuser/Plong.");
            lblSq  = tr("Interact",     "Interagir");
            lblTri = tr("Sunglasses",   "Lunettes");
            lblO   = tr("Punch Combo",  "Combo Poings");
            lblX   = tr("Jump / Glide", "Saut / Planer");
        } else {
            lblL   = (lr == 1) ? tr("Mech Punch",   "Coup proche")
                   : (lr == 2) ? tr("Cam Left",     "Caméra G")
                               : tr("Recenter Cam", "Recentrer");
            lblR   = tr("Laser Lock",   "Visée Laser");
            lblSq  = tr("Interact",     "Porter/Poser");
            lblTri = tr("Special / Y",  "Spécial / Y");
            lblO   = tr("Mech Punch",   "Tir / Canon");
            lblX   = tr("Jump / Hover", "Saut / Vol");
        }
    }

    // Crisp SA2B Arcade Callout Pill Helper (key badge OR PlayStation symbol)
    auto addKeyPill = [&](float px, float py, float pw, float ph, Color acc, const char* keyTag, const char* lbl) {
        addRoundedRect(px, py, pw, ph, 8.f,
                       withAlpha(rgba(8, 15, 38, 236), a), withAlpha(rgba(5, 10, 26, 242), a));
        addRoundedBorder(px, py, pw, ph, 8.f, 1.4f, withAlpha(acc, a * 0.92f));
        addRoundedRect(px + 3.f, py + 4.f, 4.f, ph - 8.f, 2.f, withAlpha(acc, a), withAlpha(acc, a));
        const float kw = measureText(keyTag, scSub) + 12.f;
        addRoundedRect(px + 11.f, py + 4.f, kw, ph - 8.f, 5.f,
                       withAlpha(acc, a * 0.22f), withAlpha(acc, a * 0.14f));
        addRoundedBorder(px + 11.f, py + 4.f, kw, ph - 8.f, 5.f, 1.0f, withAlpha(acc, a * 0.72f));
        const float ty = py + (ph - 8.f * scSub) * 0.5f;
        addTextCentered(px + 11.f + kw * 0.5f, ty, keyTag, scSub, withAlpha(acc, a));
        addText(px + 11.f + kw + 8.f, ty, lbl, scSub, withAlpha(rgba(244, 249, 255), a));
    };

    auto addSymPill = [&](float px, float py, float pw, float ph, Color acc, PsSym sym, const char* lbl) {
        addRoundedRect(px, py, pw, ph, 8.f,
                       withAlpha(rgba(8, 15, 38, 236), a), withAlpha(rgba(5, 10, 26, 242), a));
        addRoundedBorder(px, py, pw, ph, 8.f, 1.4f, withAlpha(acc, a * 0.92f));
        addRoundedRect(px + 3.f, py + 4.f, 4.f, ph - 8.f, 2.f, withAlpha(acc, a), withAlpha(acc, a));
        addCircle(px + 21.f, py + ph * 0.5f, 9.f, withAlpha(acc, a * 0.25f), withAlpha(acc, a * 0.16f));
        addPsSymbol(sym, px + 21.f, py + ph * 0.5f, 5.6f, 2.0f, withAlpha(acc, a), false);
        addText(px + 35.f, py + (ph - 8.f * scSub) * 0.5f, lbl, scSub, withAlpha(rgba(244, 249, 255), a));
    };

    auto addTargetDot = [&](float tx, float ty, Color acc) {
        addCircle(tx, ty, 3.8f, withAlpha(rgba(255, 255, 255, 255), a), withAlpha(rgba(255, 255, 255, 255), a));
        addCircleBorder(tx, ty, 3.8f, 1.7f, withAlpha(acc, a));
    };

    // Left Column Pills (x=42..294, w=252)
    addKeyPill(42.f, 166.f, 252.f, 32.f, colL,   "L",     lblL);
    addLine(294.f, 182.f, 332.f, 182.f, 2.1f, withAlpha(colL, a));
    addTargetDot(332.f, 182.f, colL);

    addKeyPill(42.f, 273.f, 252.f, 32.f, colLs,  "LS",    lblLs);
    addLine(294.f, 289.f, 346.f, 289.f, 2.1f, withAlpha(colLs, a));
    addTargetDot(346.f, 289.f, colLs);

    // SELECT + L routed cleanly UNDER the PS Vita shell (y=356) straight up into the real SELECT pill (550, 325)!
    addKeyPill(42.f, 330.f, 252.f, 32.f, colSel, "SEL+L", lblSel);
    addLine(294.f, 346.f, 304.f, 346.f, 2.1f, withAlpha(colSel, a));
    addLine(304.f, 346.f, 304.f, 356.f, 2.1f, withAlpha(colSel, a));
    addLine(304.f, 356.f, 550.f, 356.f, 2.1f, withAlpha(colSel, a));
    addLine(550.f, 356.f, 550.f, 325.f, 2.1f, withAlpha(colSel, a));
    addTargetDot(550.f, 325.f, colSel);

    // Top-center Square Pill -> drops straight down x=582 into Square button (zero crossings!)
    const float sqPillW = std::max(222.f, 48.f + measureText(lblSq, scSub));
    const float sqPillX = std::min(640.f - sqPillW, 582.f - sqPillW * 0.65f);
    addSymPill(sqPillX, 114.f, sqPillW, 30.f, colSq, PsSym::Square, lblSq);
    addLine(582.f, 144.f, 582.f, 224.f, 2.1f, withAlpha(colSq, a));
    addTargetDot(582.f, 224.f, colSq);

    // Right Column Pills (x=666..918, w=252) - strictly ordered top-to-bottom, zero crossings!
    addKeyPill(666.f, 152.f, 252.f, 30.f, colR,   "R", lblR);
    addLine(666.f, 167.f, 634.f, 167.f, 2.1f, withAlpha(colR, a));
    addLine(634.f, 167.f, 626.f, 178.f, 2.1f, withAlpha(colR, a));
    addTargetDot(626.f, 178.f, colR);

    addSymPill(666.f, 192.f, 252.f, 30.f, colTri, PsSym::Triangle, lblTri);
    addLine(666.f, 207.f, 628.f, 207.f, 2.1f, withAlpha(colTri, a));
    addLine(628.f, 207.f, 616.f, 214.f, 2.1f, withAlpha(colTri, a));
    addTargetDot(616.f, 214.f, colTri);

    addSymPill(666.f, 232.f, 252.f, 30.f, colO,   PsSym::Circle,   lblO);
    addLine(666.f, 244.f, 638.f, 236.f, 2.1f, withAlpha(colO, a));
    addTargetDot(638.f, 236.f, colO);

    addSymPill(666.f, 272.f, 252.f, 30.f, colX,   PsSym::Cross,    lblX);
    addLine(666.f, 286.f, 642.f, 286.f, 2.1f, withAlpha(colX, a));
    addLine(642.f, 286.f, 614.f, 264.f, 2.1f, withAlpha(colX, a));
    addTargetDot(614.f, 264.f, colX);

    addKeyPill(666.f, 316.f, 252.f, 30.f, colRs,  "RS", lblRs);
    addLine(666.f, 331.f, 596.f, 331.f, 2.1f, withAlpha(colRs, a));
    addLine(596.f, 331.f, 596.f, 310.f, 2.1f, withAlpha(colRs, a));
    addTargetDot(596.f, 310.f, colRs);

    // Bottom SA2B Arcade Tip Box
    const float descX = kCardX + 18.f, descY = 418.f, descW = kCardW - 36.f, descH = 68.f;
    addRoundedRect(descX, descY, descW, descH, 10.f,
                   withAlpha(rgba(7, 14, 38, 240), a), withAlpha(rgba(5, 10, 28, 246), a));
    addRoundedBorder(descX, descY, descW, descH, 10.f, 1.6f, withAlpha(rgba(43, 136, 232, 200), a));
    addRoundedRect(descX + 6.f, descY + 7.f, 4.5f, descH - 14.f, 2.f,
                   withAlpha(rgba(61, 242, 152, 255), a), withAlpha(rgba(22, 188, 106, 255), a));

    addText(descX + 20.f, descY + 12.f,
            tr("MENUS, PAUSE & KART: Normal GC | CHAO: Modern!",
               "MENUS, PAUSE & KART : GC | CHAO : Moderne !"),
            scMain, withAlpha(rgba(61, 242, 152), a));
    if (modern) {
        const char* spinTxt =
            (c.fastSpinDash >= 2) ? tr("Tap: Somersault | Hold 0.06s: Turbo SpinDash",
                                       "Court : Roulade | 0.06s : SpinDash Turbo")
          : (c.fastSpinDash == 1) ? tr("Tap: Somersault | Hold 0.12s: Fast SpinDash",
                                       "Court : Roulade | 0.12s : SpinDash Rapide")
                                  : tr("Tap: Somersault | Hold 0.40s: Spin Dash",
                                       "Court : Roulade | 0.40s : Spin Dash");
        addPsButtonBadge(PsSym::Circle, descX + 29.f, descY + 46.f, 8.5f,
                         rgba(226, 46, 74, 255), rgba(168, 26, 50, 255), rgba(255, 150, 168, 230), a);
        addText(descX + 44.f, descY + 39.f, spinTxt, scSub, withAlpha(rgba(226, 238, 255), a));
    } else {
        addText(descX + 20.f, descY + 39.f,
                tr("Switch Control Preset to Modern Split to enable!",
                   "Passez le schéma en Moderne pour activer !"),
                scSub, withAlpha(rgba(255, 212, 72), a));
    }

    // Bottom PlayStation Legend Bar with color-filled PS button badges
    {
        const float legY = 499.f;
        const char* p1 = tr("L/R or </>: Character   ", "L/R ou </> : Persos   ");
        const char* p2 = " / ";
        const char* p3 = tr(" Back", " Retour");
        const float totalW = measureText(p1, scSub) + 22.f + measureText(p2, scSub) + 22.f + measureText(p3, scSub);
        float lx = kCardX + (kCardW - totalW) * 0.5f;
        const float symY = legY + 4.f * scSub;
        addText(lx, legY, p1, scSub, withAlpha(rgba(196, 216, 246), a)); lx += measureText(p1, scSub);
        addPsButtonBadge(PsSym::Circle, lx + 10.f, symY, 9.f,
                         rgba(222, 42, 70, 255), rgba(164, 22, 46, 255), rgba(255, 150, 168, 230), a); lx += 22.f;
        addText(lx, legY, p2, scSub, withAlpha(rgba(196, 216, 246), a)); lx += measureText(p2, scSub);
        addPsButtonBadge(PsSym::Cross,  lx + 10.f, symY, 9.f,
                         rgba(28, 98, 234, 255), rgba(16, 66, 178, 255), rgba(132, 198, 255, 230), a); lx += 22.f;
        addText(lx, legY, p3, scSub, withAlpha(rgba(244, 249, 255), a));
    }
}

// ---- Render Full Settings Overlay Menu (Wave 83: SA2B GameCube "Bleu NewMenu" + 8x8 Crisp Font) ----
void buildMenuGeometry(SceUInt64 nowUs) {
    if (!s_cfg || s_fade <= 0.005f) return;
    if (s_guideOpen) {
        buildButtonGuideModal(s_fade);
        return;
    }
    const float a = s_fade;
    const VitaConfig& c = *s_cfg;

    // Guaranteed crisp 8x8 bitmap scales across ALL resolutions (never drops below 8 real pixels on 480x272!)
    const float scTitle = effectiveScale(2.0f);
    const float scMain  = effectiveScale(2.0f);
    const float scSub   = effectiveScale(1.75f);  // 2.00 on 480x272, 1.75 on 640x368+
    const float scBtn   = effectiveScale(1.75f);

    constexpr float kCardX = 28.f;
    constexpr float kCardY = 10.f;
    constexpr float kCardW = 904.f;

    // 1..4. Brushed chrome frame + SA2B `newMenu.prs` CRT-scanline cobalt header + golden speed emblem
    addSa2bArcadeShell(a, tr("VITA OPTIONS", "OPTIONS VITA"), scTitle);

    // Live hardware status pill (top-right inside header: resolution | live CPU MHz | glowing dot + FPS)
    char resBuf[24], clkBuf[24], fpsBuf[24];
    const int liveMhz = s_stats.cpuMhz > 0 ? s_stats.cpuMhz : scePowerGetArmClockFrequency();
    std::snprintf(resBuf, sizeof(resBuf), "%dx%d", s_stats.activeResW, s_stats.activeResH);
    std::snprintf(clkBuf, sizeof(clkBuf), "%dMHz", liveMhz);
    std::snprintf(fpsBuf, sizeof(fpsBuf), "%4.1f FPS", double(s_stats.fps));
    const float resW = measureText(resBuf, scSub);
    const float clkW = measureText(clkBuf, scSub);
    const float fpsW = measureText(fpsBuf, scSub);
    const float badgeW = resW + clkW + fpsW + 78.f;
    const float badgeH = 32.f;
    const float badgeX = kCardX + kCardW - 22.f - badgeW;
    const float badgeY = kCardY + 15.f;
    addRoundedRect(badgeX, badgeY, badgeW, badgeH, 16.f,
                   withAlpha(rgba(7, 12, 30, 232), a),
                   withAlpha(rgba(5, 9, 22, 240), a));
    addRoundedBorder(badgeX, badgeY, badgeW, badgeH, 16.f, 1.4f,
                     withAlpha(rgba(220, 238, 255, 135), a));
    const Color clkCol = (liveMhz >= 490) ? rgba(107, 224, 255)
                       : (liveMhz >= 430) ? rgba(206, 228, 250)
                                          : rgba(255, 206, 72);
    const Color fpsCol = (s_stats.fps >= 28.5f) ? rgba(56, 242, 148)
                       : (s_stats.fps >= 24.0f) ? rgba(255, 206, 72)
                                                : rgba(255, 92, 108);
    const float bTextY = badgeY + (badgeH - 8.f * scSub) * 0.5f;
    float bx = badgeX + 14.f;
    addText(bx, bTextY, resBuf, scSub, withAlpha(rgba(207, 230, 255), a));
    bx += resW + 8.f;
    addRect(bx, badgeY + 7.f, 1.5f, 18.f, withAlpha(rgba(77, 116, 168, 200), a));
    bx += 9.f;
    addText(bx, bTextY, clkBuf, scSub, withAlpha(clkCol, a));
    bx += clkW + 8.f;
    addRect(bx, badgeY + 7.f, 1.5f, 18.f, withAlpha(rgba(77, 116, 168, 200), a));
    bx += 13.f;
    addCircle(bx, badgeY + badgeH * 0.5f, 3.8f, withAlpha(fpsCol, a), withAlpha(fpsCol, a));
    addTextRight(badgeX + badgeW - 13.f, bTextY, fpsBuf, scSub, withAlpha(fpsCol, a));

    // 5. Category Capsule Tabs with SA2B `options.prs` Circular Icon Medallions ([L] VIDEO | AUDIO | CONTROLS | SYSTEM [R])
    const float tabBarY = kCardY + 60.f;
    const float tabH = 36.f;
    const float lrW = 42.f, lrH = 30.f;
    auto drawLrKeycap = [&](float lx, const char* lbl) {
        addRoundedRect(lx, tabBarY + 3.f, lrW, lrH, 8.f,
                       withAlpha(rgba(22, 36, 72, 242), a), withAlpha(rgba(12, 22, 48, 246), a));
        addRoundedRect(lx + 2.f, tabBarY + 5.f, lrW - 4.f, 10.f, 5.f,
                       withAlpha(rgba(255, 255, 255, 30), a), withAlpha(rgba(255, 255, 255, 5), a));
        addRoundedBorder(lx, tabBarY + 3.f, lrW, lrH, 8.f, 1.4f, withAlpha(rgba(196, 220, 252, 205), a));
        addTextCentered(lx + lrW * 0.5f, tabBarY + 3.f + (lrH - 8.f * scSub) * 0.5f,
                        lbl, scSub, withAlpha(rgba(248, 252, 255), a));
    };
    drawLrKeycap(kCardX + 16.f, "L");
    drawLrKeycap(kCardX + kCardW - 16.f - lrW, "R");

    static const char* const kTabNamesEn[kTabCount] = {"VIDEO", "AUDIO", "CONTROLS", "SYSTEM"};
    static const char* const kTabNamesFr[kTabCount] = {"VIDÉO", "AUDIO", "CONTRÔLES", "SYSTÈME"};
    const char* const* tabNames = isFr() ? kTabNamesFr : kTabNamesEn;
    const float tabsAreaX = kCardX + 66.f;
    const float tabsAreaW = kCardW - 132.f;
    const float tabGap = 8.f;
    const float tabW = (tabsAreaW - tabGap * float(kTabCount - 1)) / float(kTabCount);
    for (int t = 0; t < kTabCount; t++) {
        const float tx = tabsAreaX + float(t) * (tabW + tabGap);
        const bool active = (t == s_tab);
        if (active) {
            addRoundedRect(tx, tabBarY, tabW, tabH, 18.f,
                           withAlpha(rgba(0, 174, 255, 236), a),
                           withAlpha(rgba(0, 82, 204, 242), a));
            addRoundedRect(tx + 4.f, tabBarY + 2.f, tabW - 8.f, 13.f, 6.f,
                           withAlpha(rgba(255, 255, 255, 48), a),
                           withAlpha(rgba(255, 255, 255, 6), a));
            addRoundedBorder(tx, tabBarY, tabW, tabH, 18.f, 1.9f,
                             withAlpha(rgba(150, 236, 255, 240), a));
            // Golden bottom accent bar
            addRoundedRect(tx + 36.f, tabBarY + tabH - 3.5f, tabW - 50.f, 3.0f, 1.5f,
                           withAlpha(rgba(255, 212, 56, 255), a),
                           withAlpha(rgba(255, 212, 56, 255), a));
        } else {
            addRoundedRect(tx, tabBarY, tabW, tabH, 18.f,
                           withAlpha(rgba(18, 36, 80, 210), a),
                           withAlpha(rgba(11, 22, 54, 220), a));
            addRoundedBorder(tx, tabBarY, tabW, tabH, 18.f, 1.1f,
                             withAlpha(rgba(130, 165, 220, 92), a));
        }
        // Circular SA2B `options.prs` icon medallion on the left of each tab
        const float medCx = tx + 18.f;
        const float medCy = tabBarY + tabH * 0.5f;
        const float medR = 12.f;
        if (active) {
            addCircle(medCx, medCy, medR, withAlpha(rgba(0, 198, 255, 255), a), withAlpha(rgba(0, 88, 214, 255), a));
            addCircleBorder(medCx, medCy, medR, 1.6f, withAlpha(rgba(255, 255, 255, 245), a));
        } else {
            addCircle(medCx, medCy, medR, withAlpha(rgba(20, 32, 68, 240), a), withAlpha(rgba(12, 20, 46, 245), a));
            addCircleBorder(medCx, medCy, medR, 1.1f, withAlpha(rgba(200, 222, 252, 165), a));
        }
        addTabIcon(t, medCx, medCy, withAlpha(active ? rgba(255, 255, 255, 255) : rgba(188, 210, 242, 210), a));

        const float lblCenterX = tx + 33.f + (tabW - 39.f) * 0.5f;
        addTextCentered(lblCenterX, tabBarY + (tabH - 8.f * scSub) * 0.5f - 0.5f, tabNames[t], scSub,
                        withAlpha(active ? rgba(255, 255, 255) : rgba(175, 198, 232), a));
    }

    // 6. Option Rows (7 @ 38px, 8 @ 34px, 9 @ 30px, 10 @ 27px; zero scrolling!)
    int itemCount = 0;
    const MenuItemDef* items = getTabItems(s_tab, itemCount);
    const int curSel = std::clamp(s_sel[s_tab], 0, std::max(0, itemCount - 1));

    const float listX = kCardX + 20.f;
    const float listW = kCardW - 40.f;
    const float listY = kCardY + 104.f;
    const float kRowH = (itemCount >= 10) ? 27.f : ((itemCount >= 9) ? 30.f : ((itemCount >= 8) ? 34.f : 38.f));
    const float kRowGap = (itemCount >= 9) ? 3.5f : ((itemCount >= 8) ? 3.5f : 4.5f);
    const float kRowStep = kRowH + kRowGap;

    const float targetSelY = listY + float(curSel) * kRowStep;
    if (!s_animSelInit) {
        s_animSelY = targetSelY;
        s_animSelInit = true;
    } else {
        s_animSelY += (targetSelY - s_animSelY) * 0.36f;
        if (std::fabs(targetSelY - s_animSelY) < 0.25f) s_animSelY = targetSelY;
    }

    // Clean alternating arcade row plates
    for (int i = 0; i < itemCount; i++) {
        const float ry = listY + float(i) * kRowStep;
        if ((i & 1) == 0) {
            addRoundedRect(listX, ry, listW, kRowH, 8.f,
                           withAlpha(rgba(28, 48, 92, 92), a),
                           withAlpha(rgba(20, 36, 72, 92), a));
        } else {
            addRoundedRect(listX, ry, listW, kRowH, 8.f,
                           withAlpha(rgba(4, 9, 24, 92), a),
                           withAlpha(rgba(4, 9, 24, 92), a));
        }
        addRoundedBorder(listX, ry, listW, kRowH, 8.f, 1.0f, withAlpha(rgba(130, 170, 235, 38), a));
    }

    // Smoothly animated SA2B `newMenu.prs` cobalt selection bar + pulsing neon red-white `[ ]` target brackets!
    const bool isDanger = (items[curSel].id == ItemId::ExitGame);
    const float pulse = 0.86f + 0.14f * std::sin(s_pulseT * 5.2f);
    const Color selL   = isDanger ? rgba(226, 38, 66, 152) : rgba(0, 148, 255, 155);
    const Color selR   = isDanger ? rgba(152, 20, 44, 128) : rgba(0, 72, 198, 128);
    const Color selRim = isDanger ? rgba(255, 118, 138, u8(225 * pulse)) : rgba(98, 220, 255, u8(230 * pulse));
    const Color brGlow = isDanger ? rgba(255, 56, 82, u8(245 * pulse))   : rgba(255, 42, 75, u8(240 * pulse));
    addRoundedRect(listX, s_animSelY, listW, kRowH, 9.f, withAlpha(selL, a), withAlpha(selR, a));
    addRoundedRect(listX + 3.f, s_animSelY + 2.f, listW - 6.f, kRowH * 0.42f, 6.f,
                   withAlpha(rgba(255, 255, 255, 34), a), withAlpha(rgba(255, 255, 255, 4), a));
    addRoundedBorder(listX, s_animSelY, listW, kRowH, 9.f, 1.6f, withAlpha(selRim, a));
    addTargetBrackets(listX, s_animSelY, listW, kRowH, rgba(255, 255, 255, 255), brGlow, a);

    // Golden arcade cursor triangle on active row
    const float triCy = s_animSelY + kRowH * 0.5f;
    const Color ptrCol = isDanger ? rgba(255, 174, 186, 255) : rgba(255, 212, 56, 255);
    addTriangle(listX + 11.f, triCy - 6.f, listX + 20.f, triCy, listX + 11.f, triCy + 6.f,
                withAlpha(rgba(8, 10, 24, 235), a));
    addTriangle(listX + 12.f, triCy - 4.8f, listX + 18.8f, triCy, listX + 12.f, triCy + 4.8f,
                withAlpha(ptrCol, a));

    // Render each option row
    for (int i = 0; i < itemCount; i++) {
        const MenuItemDef& it = items[i];
        const float ry = listY + float(i) * kRowStep;
        const float cy = ry + kRowH * 0.5f;
        const float textY = ry + (kRowH - 8.f * scMain) * 0.5f;
        const bool sel = (i == curSel);
        const Color labelCol = (it.id == ItemId::ExitGame)
                                   ? (sel ? rgba(255, 188, 198) : rgba(238, 126, 144))
                                   : (sel ? rgba(255, 255, 255) : rgba(208, 226, 250));

        const char* itemLabel = isFr() ? it.labelFr : it.label;
        const float lblX = listX + (sel ? 28.f : 20.f);
        addText(lblX, textY, itemLabel, scMain, withAlpha(labelCol, a));

        if (it.needsRestart) {
            const float rx = lblX + measureText(itemLabel, scMain) + 8.f;
            addText(rx, textY, "*", scMain, withAlpha(rgba(255, 212, 71), a));
        }

        const float rightX = listX + listW - 16.f;

        if (it.kind == ItemKind::Toggle) {
            bool on = false;
            if (it.id == ItemId::AudioReverb) on = c.audioReverb;
            else if (it.id == ItemId::FastDisc) on = c.fastDisc;
            else if (it.id == ItemId::PreventSleep) on = (c.preventSleep != 0);
            else if (it.id == ItemId::MuteOmochao) on = c.muteOmochao;
            else if (it.id == ItemId::DiagonalBoost) on = c.diagonalBoost;
            else if (it.id == ItemId::ControlHints) on = c.controlHints;
            else if (it.id == ItemId::SkipBootLogos) on = c.skipBootLogos;
            else if (it.id == ItemId::UnlockAllStages) on = c.unlockAllStages;
            else if (it.id == ItemId::UnlockAllUpgrades) on = c.unlockAllUpgrades;

            const float pw = 104.f;
            const float ph = std::min(26.f, kRowH - 6.f);
            const float px = rightX - pw, py = cy - ph * 0.5f;
            const Color bgTop = on ? rgba(28, 224, 128, 245) : rgba(22, 32, 62, 242);
            const Color bgBot = on ? rgba(10, 150, 82, 248)  : rgba(14, 20, 42, 246);
            addRoundedRect(px, py, pw, ph, ph * 0.5f, withAlpha(bgTop, a), withAlpha(bgBot, a));
            if (on) {
                addRoundedRect(px + 5.f, py + 2.f, pw - 10.f, ph * 0.38f, ph * 0.2f,
                               withAlpha(rgba(255, 255, 255, 58), a), withAlpha(rgba(255, 255, 255, 8), a));
            }
            addRoundedBorder(px, py, pw, ph, ph * 0.5f, 1.5f,
                             withAlpha(on ? rgba(156, 255, 208, 225) : rgba(130, 158, 204, 145), a));
            const float knobR = (ph - 6.f) * 0.5f;
            const float knobCx = on ? (px + pw - ph * 0.5f) : (px + ph * 0.5f);
            addCircle(knobCx, cy, knobR,
                      withAlpha(on ? rgba(255, 255, 255, 255) : rgba(176, 198, 228, 245), a),
                      withAlpha(on ? rgba(222, 236, 250, 255) : rgba(136, 158, 190, 245), a));
            addTextCentered(on ? (px + 38.f) : (px + 64.f), py + (ph - 8.f * scBtn) * 0.5f,
                            on ? "ON" : "OFF", scBtn,
                            withAlpha(on ? rgba(255, 255, 255) : rgba(164, 188, 222), a), false);
        } else if (it.kind == ItemKind::Slider) {
            float frac = 0.f;
            char valBuf[32];
            if (it.id == ItemId::DrawDistance) {
                frac = std::clamp((c.drawDistanceScale - 0.50f) / 0.75f, 0.f, 1.f);
                std::snprintf(valBuf, sizeof(valBuf), "%.2fx", double(c.drawDistanceScale));
            } else if (it.id == ItemId::StickDeadzone) {
                const int dz = std::clamp(c.stickDeadzonePct, 5, 25);
                frac = std::clamp(float(dz - 5) / 20.f, 0.f, 1.f);
                std::snprintf(valBuf, sizeof(valBuf), "%2d%%", dz);
            } else if (it.id == ItemId::MusicVolume || it.id == ItemId::VoiceVolume || it.id == ItemId::SfxVolume) {
                const int pv = std::clamp(it.id == ItemId::MusicVolume ? c.musicVolume
                                          : it.id == ItemId::VoiceVolume ? c.voiceVolume : c.sfxVolume, 0, 100);
                frac = float(pv) / 100.f;
                std::snprintf(valBuf, sizeof(valBuf), "%3d%%", pv);
            } else {
                const float effVol = c.audioEnabled ? std::clamp(c.volume, 0.f, 1.f) : 0.f;
                frac = effVol;
                std::snprintf(valBuf, sizeof(valBuf), "%3.0f%%", double(effVol * 100.f));
            }
            const float vw = measureText(valBuf, scMain);
            const float arrowW = measureText("<", scMain);
            const float valBlockW = vw + arrowW * 2.f + 16.f;
            const float trW = 168.f, trH = 12.f;
            const float trX = rightX - valBlockW - trW - 20.f;
            const float trY = cy - trH * 0.5f;

            // SA2B `mainMenu#6` glossy golden 3D capsule track + glowing golden orb thumb
            addRoundedRect(trX, trY, trW, trH, 6.f,
                           withAlpha(rgba(8, 13, 30, 240), a),
                           withAlpha(rgba(5, 9, 22, 245), a));
            addRoundedBorder(trX, trY, trW, trH, 6.f, 1.2f, withAlpha(rgba(130, 168, 225, 135), a));
            const float fillW = std::max(12.f, trW * frac);
            addRoundedRect(trX, trY, fillW, trH, 6.f,
                           withAlpha(rgba(255, 224, 72, 255), a),
                           withAlpha(rgba(255, 158, 0, 255), a));
            addRoundedRect(trX + 3.f, trY + 1.8f, std::max(4.f, fillW - 6.f), 3.6f, 1.8f,
                           withAlpha(rgba(255, 255, 255, 128), a), withAlpha(rgba(255, 255, 255, 32), a));
            const float orbCx = trX + trW * frac;
            addCircle(orbCx, cy, 8.8f, withAlpha(rgba(255, 246, 150, 255), a), withAlpha(rgba(255, 152, 0, 255), a));
            addCircleBorder(orbCx, cy, 8.8f, 1.5f, withAlpha(rgba(255, 255, 255, 240), a));
            addCircle(orbCx - 2.4f, cy - 2.6f, 2.5f, withAlpha(rgba(255, 255, 255, 215), a), withAlpha(rgba(255, 255, 255, 160), a));

            const Color arrowCol = sel ? rgba(255, 212, 56) : rgba(124, 158, 200);
            addTextRight(rightX, textY, ">", scMain, withAlpha(arrowCol, a));
            addTextRight(rightX - arrowW - 6.f, textY, valBuf, scMain,
                         withAlpha(sel ? rgba(255, 232, 105) : rgba(228, 240, 255), a));
            addTextRight(rightX - arrowW - vw - 12.f, textY, "<", scMain, withAlpha(arrowCol, a));
        } else if (it.kind == ItemKind::Stepper) {
            char valBuf[48] = "";
            if (it.id == ItemId::GraphicsPreset) {
                const int p = detectGraphicsPreset(c);
                static const char* const kPreEn[3] = {"Native 960x544", "Balanced 720x408", "Battery 640x368"};
                static const char* const kPreFr[3] = {"Natif 960x544", "Équilibré 720x408", "Batterie 640x368"};
                const char* lbl = (p >= 0 && p < 3) ? (isFr() ? kPreFr[p] : kPreEn[p])
                                                    : tr("Custom", "Personnalisé");
                std::snprintf(valBuf, sizeof(valBuf), "%s", lbl);
            } else if (it.id == ItemId::AspectRatio) {
                std::snprintf(valBuf, sizeof(valBuf), "%s",
                              c.widescreen ? tr("16:9 Wide", "16:9 Large")
                                           : tr("4:3 Classic", "4:3 Classique"));
            } else if (it.id == ItemId::FpsCap) {
                std::snprintf(valBuf, sizeof(valBuf), "%s", c.target30Fps ? "30 FPS" : "60 FPS");
            } else if (it.id == ItemId::Resolution) {
                std::snprintf(valBuf, sizeof(valBuf), "%s", kResOptions[findResIndex(c.renderWidth, c.renderHeight)].label);
            } else if (it.id == ItemId::Mipmaps) {
                static const char* const kMipEn[3] = {"Off", "Game", "Full"};
                static const char* const kMipFr[3] = {"Non", "Jeu", "Complet"};
                const int m = std::clamp(c.mipmaps, 0, 2);
                std::snprintf(valBuf, sizeof(valBuf), "%s", isFr() ? kMipFr[m] : kMipEn[m]);
            } else if (it.id == ItemId::MenuLanguage) {
                std::snprintf(valBuf, sizeof(valBuf), "%s", c.menuLang == 1 ? "Français" : "English");
            } else if (it.id == ItemId::CpuClock) {
                if (c.cpuClockMhz > 0) std::snprintf(valBuf, sizeof(valBuf), "%d MHz", c.cpuClockMhz);
                else std::snprintf(valBuf, sizeof(valBuf), "%s", tr("System", "Système"));
            } else if (it.id == ItemId::VoiceDucking) {
                if (c.voiceDucking > 0) std::snprintf(valBuf, sizeof(valBuf), "-%d dB", std::clamp(c.voiceDucking, 0, 20));
                else std::snprintf(valBuf, sizeof(valBuf), "%s", tr("Off", "Non"));
            } else if (it.id == ItemId::HudMode) {
                static const char* const kHudEn[3] = {"OFF", "Compact", "Detailed"};
                static const char* const kHudFr[3] = {"Non", "Compact", "Détaillé"};
                const int h = std::clamp(c.hudMode, 0, 2);
                std::snprintf(valBuf, sizeof(valBuf), "%s", isFr() ? kHudFr[h] : kHudEn[h]);
            } else if (it.id == ItemId::EventTest) {
                static const char* const kEvEn[3] = {"OFF", "One", "All in a row"};
                static const char* const kEvFr[3] = {"Non", "Une seule", "Toutes"};
                const int e = std::clamp(c.eventTest, 0, 2);
                std::snprintf(valBuf, sizeof(valBuf), "%s", isFr() ? kEvFr[e] : kEvEn[e]);
            } else if (it.id == ItemId::EventTestId) {
                std::snprintf(valBuf, sizeof(valBuf), "%04d%s", c.eventTestId,
                              c.eventTestId >= 400 ? tr(" (video)", " (vidéo)") : "");
            } else if (it.id == ItemId::ControlPreset) {
                std::snprintf(valBuf, sizeof(valBuf), "%s",
                              c.controlPreset ? tr("Modern Split", "Moderne")
                                              : tr("Classic GC", "Classique GC"));
            } else if (it.id == ItemId::RightStickCam) {
                static const char* const kCamEn[3] = {"OFF", "Normal", "Invert X"};
                static const char* const kCamFr[3] = {"Non", "Normal", "Inversé X"};
                const int r = std::clamp(c.rightStickCam, 0, 2);
                std::snprintf(valBuf, sizeof(valBuf), "%s", isFr() ? kCamFr[r] : kCamEn[r]);
            } else if (it.id == ItemId::LButtonRole) {
                static const char* const kRoleEn[3] = {"Recenter Cam", "Bounce / Dive", "Cam Left"};
                static const char* const kRoleFr[3] = {"Recentrer", "Rebond / Plong.", "Caméra G"};
                const int r = std::clamp(c.lButtonRole, 0, 2);
                std::snprintf(valBuf, sizeof(valBuf), "%s", isFr() ? kRoleFr[r] : kRoleEn[r]);
            } else if (it.id == ItemId::FastSpinDash) {
                static const char* const kSdEn[3] = {"Stock 0.40s", "Fast 0.12s", "Turbo 0.06s"};
                static const char* const kSdFr[3] = {"Orig. 0.40s", "Rapide 0.12s", "Turbo 0.06s"};
                const int sd = std::clamp(c.fastSpinDash, 0, 2);
                std::snprintf(valBuf, sizeof(valBuf), "%s", isFr() ? kSdFr[sd] : kSdEn[sd]);
            }
            // Sleek arcade stepper capsule with golden triangle arrows
            const float vw = measureText(valBuf, scBtn);
            const float pillW = std::max(190.f, vw + 62.f);
            const float pillH = std::min(26.f, kRowH - 6.f);
            const float px = rightX - pillW, py = cy - pillH * 0.5f;
            addRoundedRect(px, py, pillW, pillH, pillH * 0.5f,
                           withAlpha(sel ? rgba(9, 17, 42, 232) : rgba(9, 16, 38, 165), a),
                           withAlpha(sel ? rgba(6, 12, 32, 240) : rgba(6, 12, 28, 178), a));
            addRoundedBorder(px, py, pillW, pillH, pillH * 0.5f, 1.3f,
                             withAlpha(sel ? rgba(255, 224, 92, 185) : rgba(124, 160, 216, 85), a));
            const Color arrowCol = sel ? rgba(255, 212, 56, 255) : rgba(126, 159, 202, 220);
            addTriangle(px + 12.f, cy, px + 19.f, cy - 4.8f, px + 19.f, cy + 4.8f, withAlpha(arrowCol, a));
            addTriangle(px + pillW - 12.f, cy, px + pillW - 19.f, cy - 4.8f, px + pillW - 19.f, cy + 4.8f, withAlpha(arrowCol, a));
            addTextCentered(px + pillW * 0.5f, py + (pillH - 8.f * scBtn) * 0.5f, valBuf, scBtn,
                            withAlpha(sel ? rgba(255, 232, 102) : rgba(226, 238, 255), a));
        } else {
            // Glossy SA2B action button capsule
            const char* btnTxt = "OK";
            Color bTop = rgba(0, 174, 255, 238), bBot = rgba(0, 82, 204, 244), bRim = rgba(158, 235, 255, 225);
            if (it.id == ItemId::ButtonGuide) {
                btnTxt = tr("VIEW", "VOIR");
                bTop = rgba(0, 178, 255, 242); bBot = rgba(0, 86, 210, 246); bRim = rgba(164, 238, 255, 235);
            } else if (it.id == ItemId::ResetDefaults) {
                btnTxt = tr("RESET", "RÉINIT.");
                bTop = rgba(70, 92, 134, 236); bBot = rgba(46, 62, 96, 242); bRim = rgba(178, 200, 238, 195);
            } else if (it.id == ItemId::ExitGame) {
                const bool confirming = (nowUs <= s_exitConfirmUntilUs);
                btnTxt = confirming ? tr("CONFIRM [X]", "CONFIRMER [X]") : tr("EXIT", "QUITTER");
                bTop = rgba(240, 46, 82, 244); bBot = rgba(166, 18, 46, 248); bRim = rgba(255, 141, 161, 225);
            }
            const float bw = std::max(122.f, measureText(btnTxt, scBtn) + 30.f);
            const float bh = std::min(26.f, kRowH - 6.f);
            const float bx = rightX - bw, by = cy - bh * 0.5f;
            addRoundedRect(bx, by, bw, bh, bh * 0.5f, withAlpha(bTop, a), withAlpha(bBot, a));
            addRoundedRect(bx + 5.f, by + 2.f, bw - 10.f, bh * 0.38f, bh * 0.2f,
                           withAlpha(rgba(255, 255, 255, 52), a), withAlpha(rgba(255, 255, 255, 6), a));
            addRoundedBorder(bx, by, bw, bh, bh * 0.5f, 1.5f, withAlpha(bRim, a));
            addTextCentered(bx + bw * 0.5f, by + (bh - 8.f * scBtn) * 0.5f, btnTxt, scBtn,
                            withAlpha(rgba(255, 255, 255), a), false);
        }
    }

    // 7. Contextual Description Box (SA2B framed cobalt window with golden left accent bar)
    const float descX = kCardX + 20.f;
    const float descY = 422.f;
    const float descW = kCardW - 40.f;
    const float descH = 66.f;
    addRoundedRect(descX, descY, descW, descH, 10.f,
                   withAlpha(rgba(7, 14, 38, 240), a),
                   withAlpha(rgba(5, 10, 28, 246), a));
    addRoundedBorder(descX, descY, descW, descH, 10.f, 1.6f, withAlpha(rgba(43, 136, 232, 200), a));
    addRoundedRect(descX + 6.f, descY + 7.f, 4.5f, descH - 14.f, 2.f,
                   withAlpha(rgba(255, 212, 56, 255), a),
                   withAlpha(rgba(255, 168, 20, 255), a));

    const MenuItemDef& curItem = items[curSel];
    addText(descX + 20.f, descY + 12.f, isFr() ? curItem.descFr : curItem.desc, scMain,
            withAlpha(rgba(242, 247, 255), a));

    const char* statusLine = tr("LIVE: Applies immediately (auto-saved on close)",
                                "DIRECT : Appliqué de suite (sauvé à la sortie)");
    Color statusCol = rgba(61, 242, 152);
    if (curItem.needsRestart) {
        statusLine = tr("* Saved to config.ini - relaunch to apply",
                        "* Sauvé dans config.ini - relancer pour appliquer");
        statusCol = rgba(255, 212, 71);
    } else if (s_restartPending) {
        statusLine = tr("* Restart-only change saved - relaunch to apply",
                        "* Changement en attente - relancer le jeu");
        statusCol = rgba(255, 212, 71);
    } else if (curItem.id == ItemId::ExitGame) {
        statusLine = tr("Saves Memory Card safely before exiting",
                        "Sauvegarde la carte mémoire avant de quitter");
        statusCol = rgba(255, 142, 158);
    }
    addText(descX + 20.f, descY + 39.f, statusLine, scSub, withAlpha(statusCol, a));

    // 8. Bottom PlayStation Control Legend Bar with color-filled Cross / Circle badges
    {
        const float legY = 499.f;
        const char* p1 = tr("D-PAD:Move  </>:Edit  L/R:Tab  ",
                            "CROIX:Nav  </>:Modif  L/R:Ongl  ");
        const char* p2 = tr(" OK  ", " OK  ");
        const char* p3 = tr(" Close", " Fermer");
        const float totalW = measureText(p1, scSub) + 22.f + measureText(p2, scSub) + 22.f + measureText(p3, scSub);
        float lx = kCardX + (kCardW - totalW) * 0.5f;
        const float symY = legY + 4.f * scSub;
        addText(lx, legY, p1, scSub, withAlpha(rgba(196, 216, 246), a)); lx += measureText(p1, scSub);
        addPsButtonBadge(PsSym::Cross,  lx + 10.f, symY, 9.f,
                         rgba(28, 98, 234, 255), rgba(16, 66, 178, 255), rgba(132, 198, 255, 230), a); lx += 22.f;
        addText(lx, legY, p2, scSub, withAlpha(rgba(232, 242, 255), a)); lx += measureText(p2, scSub);
        addPsButtonBadge(PsSym::Circle, lx + 10.f, symY, 9.f,
                         rgba(222, 42, 70, 255), rgba(164, 22, 46, 255), rgba(255, 150, 168, 230), a); lx += 22.f;
        addText(lx, legY, p3, scSub, withAlpha(rgba(232, 242, 255), a));
    }
}

// Shared vitaGL 2D batched flush used by both in-game overlay and first-launch welcome screen.
void flushOverlayGeometry() {
    if (s_solidI.empty() && s_textI.empty()) return;

    // Switch cleanly to vitaGL 2D fixed-function state (vitaGxRenderFrame resets all CG/FF state next frame)
    glUseProgram(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindBuffer(GL_ELEMENT_ARRAY_BUFFER, 0);
    glDisableVertexAttribArray(0);
    glDisableVertexAttribArray(1);
    glDisableVertexAttribArray(2);

    glViewport(0, 0, s_fbW, s_fbH);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_FOG);
    glDisable(GL_LIGHTING);
    glDepthMask(GL_FALSE);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glEnable(GL_BLEND);
    glBlendEquation(GL_FUNC_ADD);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);

    glMatrixMode(GL_PROJECTION);
    glLoadMatrixf(kOrtho960x544);
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glMatrixMode(GL_TEXTURE);
    glLoadIdentity();

    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);

    if (!s_solidI.empty()) {
        glDisable(GL_TEXTURE_2D);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glVertexPointer(2, GL_FLOAT, sizeof(UiVert), &s_solidV[0].x);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(UiVert), &s_solidV[0].r);
        glDrawElements(GL_TRIANGLES, GLsizei(s_solidI.size()), GL_UNSIGNED_SHORT, s_solidI.data());
    }

    if (!s_textI.empty() && s_fontTex != 0) {
        glEnable(GL_TEXTURE_2D);
        glBindTexture(GL_TEXTURE_2D, s_fontTex);
        glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
        glEnableClientState(GL_TEXTURE_COORD_ARRAY);
        glVertexPointer(2, GL_FLOAT, sizeof(UiVert), &s_textV[0].x);
        glTexCoordPointer(2, GL_FLOAT, sizeof(UiVert), &s_textV[0].u);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(UiVert), &s_textV[0].r);
        glDrawElements(GL_TRIANGLES, GLsizei(s_textI.size()), GL_UNSIGNED_SHORT, s_textI.data());
        glBindTexture(GL_TEXTURE_2D, 0);
        glDisableClientState(GL_TEXTURE_COORD_ARRAY);
        glDisable(GL_TEXTURE_2D);
    }

    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_VERTEX_ARRAY);
}

// ---- Wave 94: First-Launch Welcome Screen (same look as the SELECT + L menu) ----
// One drawn PS Vita in the middle, each button tied to a label; two tabs: Modern / GameCube.
// labelA fades the label text in after a tab change (0..1).
void addStar5(float cx, float cy, float rOut, Color c) {
    const float rIn = rOut * 0.42f;
    float px[10], py[10];
    for (int k = 0; k < 10; k++) {
        const float ang = -1.5707963f + float(k) * 0.62831853f;
        const float r = (k & 1) ? rIn : rOut;
        px[k] = cx + std::cos(ang) * r;
        py[k] = cy + std::sin(ang) * r;
    }
    for (int k = 0; k < 10; k++) {
        const int n = (k + 1) % 10;
        addTriangle(cx, cy, px[k], py[k], px[n], py[n], c);
    }
}

void buildFirstLaunchGeometry(int selCard, float labelA, SceUInt64 nowUs) {
    constexpr float a = 1.0f;
    const float scTitle = effectiveScale(2.0f);
    const float scMain  = effectiveScale(2.0f);
    const float scSub   = effectiveScale(1.75f);
    const float scPill  = effectiveScale(1.5f);
    constexpr float kCardX = 28.f, kCardW = 904.f;
    const bool modern = (selCard == 0);
    const float pulse = 0.5f + 0.5f * std::sin(float(nowUs) * 0.0000065f);

    addSa2bArcadeShell(a, tr("WELCOME", "BIENVENUE"), scTitle);

    // Header pill: the language picked from the PS Vita system language (change it later in the menu).
    {
        const float lh = 32.f, ly = 25.f;
        const float wFr = measureText("FR", scSub), wEn = measureText("EN", scSub);
        const float lw = wFr + wEn + 46.f;
        const float lx = kCardX + kCardW - 22.f - lw;
        addRoundedRect(lx, ly, lw, lh, 16.f, rgba(8, 18, 46, 236), rgba(5, 10, 30, 242));
        addRoundedBorder(lx, ly, lw, lh, 16.f, 1.4f, rgba(220, 238, 255, 140));
        const float ty = ly + (lh - 8.f * scSub) * 0.5f;
        const bool fr = isFr();
        addText(lx + 15.f, ty, "FR", scSub, fr ? rgba(255, 255, 255) : rgba(91, 127, 184));
        addCircle(lx + 23.f + wFr, ly + lh * 0.5f, 2.2f, rgba(91, 127, 184), rgba(91, 127, 184));
        addText(lx + 31.f + wFr, ty, "EN", scSub, fr ? rgba(91, 127, 184) : rgba(255, 255, 255));
    }

    // Two capsule tabs (same style as the menu tabs) + red/white target brackets on the chosen one.
    constexpr float kTabY = 78.f, kTabW = 232.f, kTabH = 38.f;
    for (int t = 0; t < 2; t++) {
        const float tx = (t == 0) ? 236.f : 492.f;
        const bool on = (t == selCard);
        if (on) {
            addRoundedRect(tx, kTabY, kTabW, kTabH, 19.f, rgba(0, 174, 255, 236), rgba(0, 82, 204, 242));
            addRoundedRect(tx + 4.f, kTabY + 2.f, kTabW - 8.f, 13.f, 6.f, rgba(255, 255, 255, 48), rgba(255, 255, 255, 6));
            addRoundedBorder(tx, kTabY, kTabW, kTabH, 19.f, 1.9f, rgba(150, 236, 255, 240));
            addRoundedRect(tx + 42.f, kTabY + kTabH - 3.5f, kTabW - 56.f, 3.0f, 1.5f,
                           rgba(255, 212, 56, 255), rgba(255, 212, 56, 255));
        } else {
            addRoundedRect(tx, kTabY, kTabW, kTabH, 19.f, rgba(18, 36, 80, 210), rgba(11, 22, 54, 220));
            addRoundedBorder(tx, kTabY, kTabW, kTabH, 19.f, 1.1f, rgba(130, 165, 220, 92));
        }
        const float mcx = tx + 20.f, mcy = kTabY + kTabH * 0.5f, mr = 12.f;
        if (on) {
            addCircle(mcx, mcy, mr, rgba(0, 198, 255, 255), rgba(0, 88, 214, 255));
            addCircleBorder(mcx, mcy, mr, 1.6f, rgba(255, 255, 255, 245));
        } else {
            addCircle(mcx, mcy, mr, rgba(20, 32, 68, 240), rgba(12, 20, 46, 245));
            addCircleBorder(mcx, mcy, mr, 1.1f, rgba(200, 222, 252, 165));
        }
        const Color ic = on ? rgba(255, 255, 255) : rgba(188, 210, 242, 210);
        if (t == 0) {
            addTabIcon(2, mcx, mcy, ic);  // mini PS Vita
        } else {
            addRoundedBorder(mcx - 6.5f, mcy - 5.f, 12.f, 12.f, 2.f, 1.6f, ic);  // small cube
            addLine(mcx - 6.5f, mcy - 5.f, mcx - 3.f, mcy - 8.f, 1.4f, ic);
            addLine(mcx + 5.5f, mcy - 5.f, mcx + 9.f, mcy - 8.f, 1.4f, ic);
            addLine(mcx - 3.f, mcy - 8.f, mcx + 9.f, mcy - 8.f, 1.4f, ic);
            addLine(mcx + 9.f, mcy - 8.f, mcx + 9.f, mcy + 3.5f, 1.4f, ic);
            addLine(mcx + 9.f, mcy + 3.5f, mcx + 5.5f, mcy + 7.f, 1.4f, ic);
        }
        const char* name = (t == 0) ? tr("MODERN", "MODERNE") : "GAMECUBE";
        const Color nc = on ? rgba(255, 255, 255) : rgba(175, 198, 232);
        const float nw = measureText(name, scMain) + ((t == 0) ? 22.f : 0.f);
        const float nx = tx + 34.f + (kTabW - 40.f - nw) * 0.5f;
        const float ny = kTabY + (kTabH - 8.f * scMain) * 0.5f;
        addText(nx, ny, name, scMain, nc);
        if (t == 0) addStar5(nx + nw - 8.f, kTabY + kTabH * 0.5f, 8.f, rgba(255, 212, 56, 255));  // recommended
        if (on) {
            addTargetBrackets(tx - 2.f, kTabY - 2.f, kTabW + 4.f, kTabH + 4.f,
                              rgba(255, 255, 255, u8(232 + 23 * pulse)),
                              rgba(255, 58, 84, u8(190 + 60 * pulse)), a);
        }
    }

    addTextCentered(480.f, 132.f,
                    modern ? tr("One button per action, camera on the right stick",
                                "Une touche par action, caméra au stick droit")
                           : tr("The original GameCube layout", "La disposition GameCube d'origine"),
                    scSub, withAlpha(rgba(143, 196, 255), labelA));

    // Dark stage panel behind the PS Vita drawing.
    addRoundedRect(56.f, 158.f, 848.f, 292.f, 12.f, rgba(5, 12, 34, 236), rgba(4, 9, 26, 242));
    addRoundedBorder(56.f, 158.f, 848.f, 292.f, 12.f, 1.2f, rgba(31, 78, 154, 220));

    // ---- PS Vita drawing ----
    const Color stickRim = rgba(122, 162, 230);
    addRoundedRect(312.f, 200.f, 72.f, 16.f, 8.f, rgba(42, 66, 120), rgba(30, 50, 96));   // L shoulder
    addRoundedBorder(312.f, 200.f, 72.f, 16.f, 8.f, 1.f, rgba(77, 115, 184));
    addRoundedRect(576.f, 200.f, 72.f, 16.f, 8.f, rgba(42, 66, 120), rgba(30, 50, 96));   // R shoulder
    addRoundedBorder(576.f, 200.f, 72.f, 16.f, 8.f, 1.f, rgba(77, 115, 184));
    addRoundedRect(292.f, 208.f, 376.f, 170.f, 85.f, rgba(34, 56, 106), rgba(19, 36, 71));  // body
    addRoundedBorder(292.f, 208.f, 376.f, 170.f, 85.f, 2.f, rgba(143, 180, 236));
    addRoundedRect(300.f, 212.f, 360.f, 40.f, 20.f, rgba(255, 255, 255, 16), rgba(255, 255, 255, 2));
    addRoundedRect(394.f, 242.f, 172.f, 96.f, 5.f, rgba(11, 42, 102), rgba(5, 15, 44));     // screen
    addRoundedBorder(394.f, 242.f, 172.f, 96.f, 5.f, 1.f, rgba(77, 115, 184));
    addPolyQuad(474.f, 242.f, 484.f, 242.f, 470.f, 338.f, 460.f, 338.f, rgba(240, 38, 72, 128));
    addPolyQuad(484.f, 242.f, 489.f, 242.f, 475.f, 338.f, 470.f, 338.f, rgba(255, 214, 56, 128));
    addRoundedRect(334.f, 244.f, 20.f, 54.f, 4.f, rgba(51, 80, 140), rgba(51, 80, 140));   // D-pad
    addRoundedRect(317.f, 261.f, 54.f, 20.f, 4.f, rgba(51, 80, 140), rgba(51, 80, 140));
    for (float sx : {358.f, 602.f}) {                                                    // sticks
        addCircle(sx, 330.f, 17.f, rgba(42, 66, 120), rgba(30, 50, 96));
        addCircleBorder(sx, 330.f, 17.f, 1.5f, stickRim);
        addCircle(sx, 330.f, 9.f, rgba(26, 44, 85), rgba(26, 44, 85));
    }
    struct FaceBtn { PsSym s; float x, y; Color top, bot; };
    const FaceBtn kFace[4] = {
        {PsSym::Triangle, 618.f, 240.f, rgba(26, 178, 102), rgba(16, 128, 72)},
        {PsSym::Circle,   642.f, 264.f, rgba(226, 46, 74),  rgba(168, 26, 50)},
        {PsSym::Cross,    618.f, 288.f, rgba(32, 112, 240), rgba(18, 76, 186)},
        {PsSym::Square,   594.f, 264.f, rgba(210, 56, 143), rgba(154, 34, 108)},
    };
    for (const FaceBtn& f : kFace) addPsButtonBadge(f.s, f.x, f.y, 12.f, f.top, f.bot, rgba(255, 255, 255, 230), a);

    // ---- Labels: pill = badge + text, tied to its button by a line ----
    enum Lbl { kL, kLS, kR, kT, kO, kX, kRS, kSq, kLblCount };
    const char* txt[kLblCount];
    if (modern) {
        txt[kL]  = tr("Bounce / Dive", "Rebond / plongeon");
        txt[kLS] = tr("Move", "Bouger");
        txt[kR]  = tr("Dash/Dig/Shoot", "Dash/Creuser/Tir");
        txt[kT]  = tr("Special action", "Action spéciale");
        txt[kO]  = tr("Roll / Attack", "Roulade / coup");
        txt[kX]  = tr("Jump / Homing", "Saut / homing");
        txt[kRS] = tr("Free camera", "Caméra libre");
        txt[kSq] = tr("Interact / Chao", "Interagir / Chao");
    } else {
        txt[kL]  = tr("Camera left", "Caméra gauche");
        txt[kLS] = tr("Move", "Bouger");
        txt[kR]  = tr("Camera right", "Caméra droite");
        txt[kT]  = tr("Cycle action (Y)", "Changer action");
        txt[kO]  = tr("Action (B)", "Action (B)");
        txt[kX]  = tr("Jump (A)", "Saut (A)");
        txt[kRS] = tr("C-stick", "Stick C");
        txt[kSq] = tr("Action 2 (X)", "Action 2 (X)");
    }
    // side: 0 = right of the drawing, 1 = left (right-aligned), 2 = below (centered)
    struct Slot { float y; int side; float fromX, fromY; int badge; };  // badge: 0..3 face, 4 = L, 5 = R, 6 = stick
    const Slot slot[kLblCount] = {
        {175.f, 1, 330.f, 205.f, 4},
        {315.f, 1, 341.f, 330.f, 6},
        {175.f, 0, 630.f, 205.f, 5},
        {221.f, 0, 630.f, 240.f, 0},
        {261.f, 0, 654.f, 264.f, 1},
        {301.f, 0, 630.f, 292.f, 2},
        {341.f, 0, 619.f, 336.f, 6},
        {404.f, 2, 586.f, 275.f, 3},
    };
    constexpr float kPillH = 30.f;
    const float textH = 8.f * scPill;
    for (int i = 0; i < kLblCount; i++) {
        const Slot& s = slot[i];
        const float w = 46.f + measureText(txt[i], scPill);
        float px, toX, toY = s.y + kPillH * 0.5f;
        if (s.side == 0) {
            px = std::min(688.f, kCardX + kCardW - 14.f - w);
            toX = px;
        } else if (s.side == 1) {
            px = std::max(kCardX + 14.f, 272.f - w);
            toX = px + w;
        } else {
            px = 546.f - w * 0.5f;
            toX = 546.f;
            toY = s.y;
        }
        addLine(s.fromX, s.fromY, toX, toY, 1.5f, rgba(61, 142, 240, 230));
        addRoundedRect(px, s.y, w, kPillH, 15.f, rgba(12, 30, 76, 245), rgba(8, 20, 54, 248));
        addRoundedBorder(px, s.y, w, kPillH, 15.f, 1.3f, rgba(47, 127, 230, 235));
        const float bx = px + 17.f, by = s.y + kPillH * 0.5f;
        if (s.badge < 4) {
            const FaceBtn& f = kFace[s.badge];
            addPsButtonBadge(f.s, bx, by, 10.f, f.top, f.bot, rgba(255, 255, 255, 230), a);
        } else {
            addRoundedRect(bx - 11.f, by - 10.f, 22.f, 20.f, 5.f, rgba(28, 47, 96), rgba(18, 32, 70));
            addRoundedBorder(bx - 11.f, by - 10.f, 22.f, 20.f, 5.f, 1.f, rgba(196, 220, 252, 220));
            if (s.badge == 6) {
                addCircleBorder(bx, by, 5.5f, 1.5f, rgba(255, 255, 255));
            } else {
                addTextCentered(bx, by - textH * 0.5f, (s.badge == 4) ? "L" : "R", scPill, rgba(255, 255, 255));
            }
        }
        addText(px + 34.f, s.y + (kPillH - textH) * 0.5f, txt[i], scPill, withAlpha(rgba(244, 249, 255), labelA));
    }

    // ---- Bottom legend bar: < > choose, X play, later: SELECT + L ----
    {
        const char* t1 = tr("Choose", "Choisir");
        const char* t2 = tr("Play", "Jouer");
        const char* t3 = tr("Later: SELECT + L", "Plus tard : SELECT + L");
        const float w1 = measureText(t1, scSub), w2 = measureText(t2, scSub), w3 = measureText(t3, scPill);
        const float content = 40.f + w1 + 30.f + 26.f + w2 + 30.f + w3;
        const float bw = content + 48.f, bh = 40.f, bxL = 480.f - bw * 0.5f, byT = 470.f;
        addRoundedRect(bxL, byT, bw, bh, 20.f, rgba(8, 18, 50, 242), rgba(5, 11, 32, 246));
        addRoundedBorder(bxL, byT, bw, bh, 20.f, 1.3f, rgba(196, 220, 252, 130));
        const float cy = byT + bh * 0.5f, ty = cy - 4.f * scSub;
        float x = bxL + 24.f;
        const Color arrow = rgba(196, 216, 246);
        addTriangle(x, cy, x + 11.f, cy - 7.f, x + 11.f, cy + 7.f, arrow);
        addTriangle(x + 29.f, cy, x + 18.f, cy - 7.f, x + 18.f, cy + 7.f, arrow);
        x += 40.f;
        addText(x, ty, t1, scSub, rgba(196, 216, 246)); x += w1 + 30.f;
        addPsButtonBadge(PsSym::Cross, x + 11.f, cy, 11.f, rgba(32, 112, 240), rgba(18, 76, 186),
                         rgba(255, 255, 255, 230), a);
        x += 26.f;
        addText(x, ty, t2, scSub, rgba(255, 224, 82)); x += w2 + 14.f;
        addRect(x, cy - 11.f, 1.5f, 22.f, rgba(77, 116, 168, 220)); x += 16.f;
        addText(x, cy - 4.f * scPill, t3, scPill, rgba(143, 180, 236));
    }
}

}  // namespace

void vitaOverlayInit(VitaConfig* cfg, int activeFbW, int activeFbH) {
    s_cfg = cfg;
    s_fbW = activeFbW;
    s_fbH = activeFbH;
    s_bootMipmaps = cfg ? cfg->mipmaps : 2;
    s_stats.activeResW = activeFbW;
    s_stats.activeResH = activeFbH;
    s_stats.cpuMhz = scePowerGetArmClockFrequency();
    s_open = false;
    s_guideOpen = false;
    s_guideChar = 0;
    s_dirty = false;
    s_restartPending = false;
    s_fade = 0.0f;
    s_animSelInit = false;
    s_toastTimer = 0.0f;
    s_prevBtns = 0;
    s_comboLatch = false;
    s_lastUpdateUs = 0;
    s_blockUntilUs = 0;
    g_vitaInputBlocked.store(false, std::memory_order_relaxed);
    g_vitaOverlayPauseReq.store(false, std::memory_order_relaxed);
}

void vitaOverlaySetStats(const VitaOverlayStats& stats) {
    s_stats = stats;
    s_stats.activeResW = s_fbW;
    s_stats.activeResH = s_fbH;
}

void vitaOverlayEventToast(int eventId) {
    const int i = eventTestIndex(eventId);
    char msg[96];
    if (i >= 0 && i < kEventCount3d)
        std::snprintf(msg, sizeof(msg), tr("Cutscene %04d (%d/%d)", "Cinématique %04d (%d/%d)"), eventId, i + 1, kEventCount3d);
    else
        std::snprintf(msg, sizeof(msg), tr("Cutscene %04d", "Cinématique %04d"), eventId);
    showToast(msg, rgba(56, 178, 255));
}

bool vitaOverlayUpdate(const SceCtrlData& ctrl, SceUInt64 nowUs) {
    const float dt = (s_lastUpdateUs > 0 && nowUs > s_lastUpdateUs)
                         ? std::min(0.1f, float(nowUs - s_lastUpdateUs) * 1e-6f)
                         : 0.016f;
    s_lastUpdateUs = nowUs;

    if (s_toastTimer > 0.f) {
        s_toastTimer = std::max(0.f, s_toastTimer - dt);
    }
    s_pulseT += dt;

    const u32 btns = ctrl.buttons;
    const u32 pressed = btns & ~s_prevBtns;
    s_prevBtns = btns;

    // Toggle combo: SELECT + L or SELECT + R (distinct from START + SELECT emergency exit)
    const bool comboDown = ((btns & SCE_CTRL_SELECT) != 0u) &&
                           ((btns & (SCE_CTRL_LTRIGGER | SCE_CTRL_RTRIGGER)) != 0u) &&
                           ((btns & SCE_CTRL_START) == 0u);
    if (comboDown && !s_comboLatch) {
        s_comboLatch = true;
        s_open = !s_open;
        s_guideOpen = false;
        s_exitConfirmUntilUs = 0;
        if (s_open) {
            // In a level, the game is paused at the same time and plays its own pause sound.
            if (!unpackVitaPromptAtom(g_vitaPromptAtom.load(std::memory_order_relaxed)).inActiveStage) sfx(MenuSfx::Confirm);
            s_animSelInit = false;
            s_stats.cpuMhz = scePowerGetArmClockFrequency();
            g_vitaInputBlocked.store(true, std::memory_order_relaxed);
            g_vitaOverlayPauseReq.store(true, std::memory_order_release);
        } else {
            sfx(MenuSfx::Cancel);
            g_vitaOverlayPauseReq.store(false, std::memory_order_relaxed);
            if (s_dirty && s_cfg) {
                if (saveVitaConfig(*s_cfg)) {
                    s_dirty = false;
                    showToast(s_restartPending
                                  ? tr("Config saved (relaunch to apply)",
                                       "Options sauvées (relancer pour appliquer)")
                                  : tr("Configuration saved",
                                       "Configuration enregistrée"),
                              rgba(46, 224, 134));
                }
            }
            s_blockUntilUs = nowUs + 220000ull;  // 220 ms grace window so releasing keys doesn't leak
        }
    } else if (!comboDown) {
        s_comboLatch = false;
    }

    // Smooth open/close fade animation
    const float targetFade = s_open ? 1.0f : 0.0f;
    s_fade += (targetFade - s_fade) * std::min(1.0f, dt * 18.0f);
    if (std::fabs(targetFade - s_fade) < 0.01f) s_fade = targetFade;

    if (!s_open) {
        if (nowUs >= s_blockUntilUs) {
            g_vitaInputBlocked.store(false, std::memory_order_relaxed);
        }
        s_repDir = 0;
        return false;
    }

    g_vitaInputBlocked.store(true, std::memory_order_relaxed);

    // Handle dedicated Button Guide modal input
    if (s_guideOpen) {
        if (pressed & (SCE_CTRL_CIRCLE | SCE_CTRL_CROSS)) {
            s_guideOpen = false;
            sfx(MenuSfx::Cancel);
            return false;
        }
        if ((btns & SCE_CTRL_SELECT) == 0u) {
            if (pressed & (SCE_CTRL_LTRIGGER | SCE_CTRL_LEFT)) {
                s_guideChar = (s_guideChar + 2) % 3;
                sfx(MenuSfx::Move);
            } else if (pressed & (SCE_CTRL_RTRIGGER | SCE_CTRL_RIGHT)) {
                s_guideChar = (s_guideChar + 1) % 3;
                sfx(MenuSfx::Move);
            }
        }
        return false;
    }

    // Close menu with Circle
    if (pressed & SCE_CTRL_CIRCLE) {
        s_open = false;
        sfx(MenuSfx::Cancel);
        s_exitConfirmUntilUs = 0;
        g_vitaOverlayPauseReq.store(false, std::memory_order_relaxed);
        if (s_dirty && s_cfg) {
            if (saveVitaConfig(*s_cfg)) {
                s_dirty = false;
                showToast(s_restartPending
                              ? tr("Config saved (relaunch to apply)",
                                   "Options sauvées (relancer pour appliquer)")
                              : tr("Configuration saved",
                                   "Configuration enregistrée"),
                          rgba(46, 224, 134));
            }
        }
        s_blockUntilUs = nowUs + 220000ull;
        return false;
    }

    // Tab switching with L / R (when SELECT is not held)
    if ((btns & SCE_CTRL_SELECT) == 0u) {
        if (pressed & SCE_CTRL_LTRIGGER) {
            s_tab = (s_tab + kTabCount - 1) % kTabCount;
            sfx(MenuSfx::Move);
            s_animSelInit = false;
            s_exitConfirmUntilUs = 0;
        } else if (pressed & SCE_CTRL_RTRIGGER) {
            s_tab = (s_tab + 1) % kTabCount;
            sfx(MenuSfx::Move);
            s_animSelInit = false;
            s_exitConfirmUntilUs = 0;
        }
    }

    // Directional input (D-Pad + Left Analog Stick with deadzone) + smooth auto-repeat
    u32 navHeld = 0;
    if ((btns & SCE_CTRL_UP) || ctrl.ly < 64)    navHeld |= SCE_CTRL_UP;
    if ((btns & SCE_CTRL_DOWN) || ctrl.ly > 192) navHeld |= SCE_CTRL_DOWN;
    if ((btns & SCE_CTRL_LEFT) || ctrl.lx < 64)  navHeld |= SCE_CTRL_LEFT;
    if ((btns & SCE_CTRL_RIGHT) || ctrl.lx > 192) navHeld |= SCE_CTRL_RIGHT;

    u32 navFire = 0;
    bool repeat = false;
    if (navHeld == 0u) {
        s_repDir = 0u;
    } else if (navHeld != s_repDir) {
        navFire = navHeld;
        s_repDir = navHeld;
        s_repNextUs = nowUs + 270000ull;  // 270 ms initial repeat delay
    } else if (nowUs >= s_repNextUs) {
        navFire = navHeld;
        repeat = true;
        s_repNextUs = nowUs + 85000ull;   // 85 ms fast repeat
    }

    int itemCount = 0;
    const MenuItemDef* items = getTabItems(s_tab, itemCount);
    int& sel = s_sel[s_tab];

    if (navFire & SCE_CTRL_UP) {
        sel = (sel + itemCount - 1) % itemCount;
        sfx(MenuSfx::Move);
        s_exitConfirmUntilUs = 0;
    } else if (navFire & SCE_CTRL_DOWN) {
        sel = (sel + 1) % itemCount;
        sfx(MenuSfx::Move);
        s_exitConfirmUntilUs = 0;
    }

    int dir = 0;
    if (navFire & SCE_CTRL_LEFT) dir = -1;
    else if (navFire & SCE_CTRL_RIGHT) dir = +1;

    const bool activated = (pressed & SCE_CTRL_CROSS) != 0u;
    bool wantExit = false;
    if (dir != 0 || activated) {
        const bool slider = items[sel].kind == ItemKind::Slider;
        const float before = sliderValue(*s_cfg);
        const bool changed = handleItemChange(items[sel], dir, activated, nowUs, wantExit);
        if (slider && before == sliderValue(*s_cfg)) {
            if (!repeat) sfx(MenuSfx::Deny);  // once, not at every repeat while the button is held
        } else if (activated) {
            sfx(MenuSfx::Confirm);
        } else if (changed) {
            sfx(MenuSfx::Move);
        }
    }
    return wantExit;
}

void vitaOverlayRender() {
    if (!s_cfg) return;
    const bool drawHud = (s_cfg->hudMode > 0 && s_fade <= 0.05f);
    const bool drawMenu = (s_fade > 0.005f);
    const bool drawToast = (s_toastTimer > 0.f && s_toastMsg[0] != '\0');
    const VitaPromptSnapshot snap = unpackVitaPromptAtom(g_vitaPromptAtom.load(std::memory_order_relaxed));
    const VitaPromptSnapshot hudSnap = unpackVitaPromptAtom(vitaGxRenderedHudPrompt());
    const bool drawHudBtn = (s_fade <= 0.05f && s_cfg->controlPreset == 1 && s_cfg->controlHints &&
                             hudSnap.inActiveStage && hudSnap.hudBtn != kHudBtnNone && hudSnap.hudAlpha >= 8u);
    const bool drawPauseHint = (s_fade <= 0.05f && snap.isPaused);
    if (!drawHud && !drawMenu && !drawToast && !drawHudBtn && !drawPauseHint) return;

    ensureFontTexture();

    s_solidV.clear();
    s_solidI.clear();
    s_textV.clear();
    s_textI.clear();

    if (drawHud) buildHudGeometry();
    if (drawHudBtn) buildHudButtonReplacerGeometry();
    if (drawPauseHint) buildPauseHintGeometry();
    if (drawMenu) buildMenuGeometry(s_lastUpdateUs);
    if (drawToast) buildToastGeometry();

    if (s_solidI.empty() && s_textI.empty()) return;

    flushOverlayGeometry();
}

void vitaOverlayDrawStartupError(VitaStartupError error, int missing, int total) {
    char countBuf[96];
    const char* title = "";
    const char* l1 = "";
    const char* l2 = "";
    switch (error) {
    case VitaStartupError::None:
        return;
    case VitaStartupError::IsoMissing:
        title = tr("GAME DISC IMAGE NOT FOUND", "IMAGE DU JEU INTROUVABLE");
        l1 = tr("Copy your own USA disc image to:", "Copiez votre propre image du disque USA ici :");
        l2 = "ux0:data/sa2b/sa2b_usa.iso";
        break;
    case VitaStartupError::IsoBad:
        title = tr("GAME DISC IMAGE UNREADABLE", "IMAGE DU JEU ILLISIBLE");
        l1 = tr("Copy the file again (USA disc, plain .iso):", "Recopiez le fichier (disque USA, .iso simple) :");
        l2 = "ux0:data/sa2b/sa2b_usa.iso";
        break;
    case VitaStartupError::ModulesMissing:
        title = tr("GAME MODULES MISSING", "MODULES DU JEU MANQUANTS");
        std::snprintf(countBuf, sizeof(countBuf),
                      tr("%d of the %d .suprx files are missing in:", "%d fichiers .suprx sur %d manquent dans :"),
                      missing, total);
        l1 = countBuf;
#if defined(SA2B_PLAY_BUILD)
        l2 = "ux0:data/sa2b/modules_play/";
#else
        l2 = "ux0:data/sa2b/modules/";
#endif
        break;
    case VitaStartupError::Memory:
        title = tr("NOT ENOUGH MEMORY", "MÉMOIRE INSUFFISANTE");
        l1 = tr("Restart the PS Vita, then try again.", "Redémarrez la PS Vita, puis réessayez.");
        break;
    }
    ensureFontTexture();
    s_solidV.clear();
    s_solidI.clear();
    s_textV.clear();
    s_textI.clear();
    addRect(40.f, 150.f, 880.f, 244.f, rgba(0, 0, 0, 150));
    addTextCentered(480.f, 182.f, title, 3.0f, rgba(255, 255, 255, 255));
    addTextCentered(480.f, 244.f, l1, 2.0f, rgba(255, 224, 224, 255));
    addTextCentered(480.f, 280.f, l2, 2.0f, rgba(255, 214, 90, 255));
    addTextCentered(480.f, 346.f, tr("START + SELECT: quit", "START + SELECT : quitter"), 2.0f,
                    rgba(255, 255, 255, 255));
    flushOverlayGeometry();
}

void vitaOverlayRunFirstLaunch(VitaConfig& cfg) {
    s_cfg = &cfg;
    ensureFontTexture();

    int selCard = (cfg.controlPreset == 0) ? 1 : 0;  // 0 = Modern PS Vita, 1 = Classic GC
    float labelA = 1.0f;                              // label fade-in after a tab change
    SceUInt64 lastUs = sceKernelGetProcessTimeWide();

    // Sample initial pad state so a button still held from LiveArea never auto-confirms frame 0.
    SceCtrlData ctrl{};
    sceCtrlPeekBufferPositive(0, &ctrl, 1);
    uint32_t prevBtns = ctrl.buttons;
    bool prevStickL = (ctrl.lx < 64);
    bool prevStickR = (ctrl.lx > 192);

    bool confirmed = false;
    while (!confirmed) {
        sceCtrlPeekBufferPositive(0, &ctrl, 1);
        const uint32_t newly = ctrl.buttons & ~prevBtns;
        prevBtns = ctrl.buttons;

        const bool stickL = (ctrl.lx < 64);
        const bool stickR = (ctrl.lx > 192);
        const bool goLeft = (newly & (SCE_CTRL_LEFT | SCE_CTRL_LTRIGGER)) || (stickL && !prevStickL);
        const bool goRight = (newly & (SCE_CTRL_RIGHT | SCE_CTRL_RTRIGGER)) || (stickR && !prevStickR);
        prevStickL = stickL;
        prevStickR = stickR;

        const int before = selCard;
        if (goLeft) selCard = 0;
        else if (goRight) selCard = 1;
        else if (newly & (SCE_CTRL_CROSS | SCE_CTRL_START)) confirmed = true;
        if (selCard != before) labelA = 0.0f;
        if (confirmed) sfx(MenuSfx::Confirm);
        else if (selCard != before) sfx(MenuSfx::Move);
        else if (goLeft || goRight) sfx(MenuSfx::Deny);

        const SceUInt64 nowUs = sceKernelGetProcessTimeWide();
        const float dt = std::min(0.1f, float(nowUs - lastUs) * 1e-6f);
        lastUs = nowUs;
        labelA = std::min(1.0f, labelA + dt * 7.0f);  // ~140 ms fade

        glClearColor(0.02f, 0.04f, 0.12f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);

        s_solidV.clear();
        s_solidI.clear();
        s_textV.clear();
        s_textI.clear();

        buildFirstLaunchGeometry(selCard, labelA, nowUs);
        flushOverlayGeometry();
        vglSwapBuffers(GL_FALSE);
    }

    // Apply chosen preset cleanly & persist first_run_done = 1.
    cfg.controlPreset = (selCard == 0) ? 1 : 0;
    cfg.rightStickCam = (selCard == 0) ? 1 : 0;
    cfg.controlHints  = (selCard == 0);
    cfg.firstRunDone  = true;
    saveVitaConfig(cfg);

    // Wait briefly until Cross/Start is released so it doesn't skip boot logos immediately.
    const SceUInt64 waitEnd = sceKernelGetProcessTimeWide() + 250000ull;
    while (sceKernelGetProcessTimeWide() < waitEnd) {
        sceCtrlPeekBufferPositive(0, &ctrl, 1);
        if ((ctrl.buttons & (SCE_CTRL_CROSS | SCE_CTRL_START)) == 0u) break;
        sceKernelDelayThread(16000);
    }
}

void vitaOverlayShutdown() {
    if (s_fontTex != 0) {
        glDeleteTextures(1, &s_fontTex);
        s_fontTex = 0;
    }
    s_solidV.clear();
    s_solidI.clear();
    s_textV.clear();
    s_textI.clear();
    g_vitaInputBlocked.store(false, std::memory_order_relaxed);
    g_vitaOverlayPauseReq.store(false, std::memory_order_relaxed);
}

}  // namespace rt
