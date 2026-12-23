// Drawing for the installer's window, in the look of the game's own menus. The art itself (title
// backdrop, logo, menu bars, message font) is read from the player's disc once one is chosen; before
// that the window uses shapes of its own and two free fonts (res/installer/, SIL Open Font License).
// The drawing follows the PC launcher's (src/launcher/main.cpp).
#pragma once

#include "launcher/disc.h"

#include <SDL3/SDL.h>

#include <cstdint>
#include <string>
#include <vector>

namespace installer::ui {

using launcher::Image;

constexpr float kW = 1280, kH = 720;  // layout space
extern SDL_Renderer* g_ren;

struct Tex {
    SDL_Texture* t = nullptr;
    float w = 0, h = 0;
    explicit operator bool() const { return t != nullptr; }
};
Tex makeTex(const Image& img);
void freeTex(Tex& t);
void draw(const Tex& t, SDL_FRect src, SDL_FRect dst, float r = 1, float g = 1, float b = 1, float a = 1, SDL_BlendMode blend = SDL_BLENDMODE_BLEND);
void draw(const Tex& t, SDL_FRect dst, float r = 1, float g = 1, float b = 1, float a = 1, SDL_BlendMode blend = SDL_BLENDMODE_BLEND);
void gradient(SDL_FRect r, SDL_FColor tl, SDL_FColor tr, SDL_FColor br, SDL_FColor bl);
void fill(SDL_FRect r, SDL_FColor c);

// Button words and page titles: chunky italic-free capitals with an outline, a shadow and a gradient.
struct Label {
    Tex tex;
    float cap = 0, top = 0;  // height of the capitals, and where they start, in the image
};
Label makeLabel(const std::string& text);

// Body text: the game's message font from the disc, or our own (drawn into the same kind of atlas).
class Text {
public:
    bool fromDisc(const launcher::Font& f);
    bool fromOwnFont();
    void draw(const std::string& s, float x, float y, float scale, SDL_FColor col, int align = 0) const;
    float measure(const std::string& s, float scale) const;
    int drawWrapped(const std::string& s, float x, float y, float w, float scale, SDL_FColor col, int align = 0, float lineH = 30, size_t maxLines = 99) const;

private:
    static constexpr int kS = 3, kPad = 4, kCell = (launcher::Font::kCell + 2 * kPad) * kS, kGlyphs = launcher::Font::kCount;
    bool build(std::vector<std::vector<float>>& coverage);
    Tex m_atlas;
    float m_left[kGlyphs] = {}, m_width[kGlyphs] = {};
};

Image softRing(float r, float g, float b);

// A picture of the console, drawn here (960x430); kVita*: where its parts are, in the picture.
Image vitaPicture();
struct Spot {
    float x, y, r;
};
constexpr SDL_FRect kVitaScreen{210, 62, 540, 306};
constexpr Spot kVitaCross{846, 184, 19}, kVitaCircle{882, 148, 19}, kVitaSelect{826, 344, 11}, kVitaStart{868, 344, 11}, kVitaPs{104, 344, 13};

}  // namespace installer::ui
