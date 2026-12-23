#include "installer/ui.h"

#include "installer/fonts.inc"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <map>

#define STB_TRUETYPE_IMPLEMENTATION
#define STBTT_STATIC
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#pragma GCC diagnostic ignored "-Wsign-compare"
#endif
#include "installer/third_party/stb_truetype.h"
#if defined(__clang__) || defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

namespace installer::ui {

using launcher::Font;

SDL_Renderer* g_ren = nullptr;

Tex makeTex(const Image& img) {
    Tex out;
    if (img.w <= 0 || img.h <= 0) return out;
    out.t = SDL_CreateTexture(g_ren, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, img.w, img.h);
    if (!out.t) return out;
    SDL_UpdateTexture(out.t, nullptr, img.rgba.data(), img.w * 4);
    SDL_SetTextureBlendMode(out.t, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(out.t, SDL_SCALEMODE_LINEAR);
    out.w = float(img.w), out.h = float(img.h);
    return out;
}
void freeTex(Tex& t) {
    if (t.t) SDL_DestroyTexture(t.t);
    t = {};
}
void draw(const Tex& t, SDL_FRect src, SDL_FRect dst, float r, float g, float b, float a, SDL_BlendMode blend) {
    if (!t) return;
    SDL_SetTextureColorModFloat(t.t, r, g, b);
    SDL_SetTextureAlphaModFloat(t.t, std::clamp(a, 0.f, 1.f));
    SDL_SetTextureBlendMode(t.t, blend);
    SDL_RenderTexture(g_ren, t.t, &src, &dst);
}
void draw(const Tex& t, SDL_FRect dst, float r, float g, float b, float a, SDL_BlendMode blend) { draw(t, {0, 0, t.w, t.h}, dst, r, g, b, a, blend); }
void gradient(SDL_FRect r, SDL_FColor tl, SDL_FColor tr, SDL_FColor br, SDL_FColor bl) {
    const SDL_Vertex v[4] = {{{r.x, r.y}, tl, {0, 0}}, {{r.x + r.w, r.y}, tr, {0, 0}}, {{r.x + r.w, r.y + r.h}, br, {0, 0}}, {{r.x, r.y + r.h}, bl, {0, 0}}};
    const int idx[6] = {0, 1, 2, 0, 2, 3};
    SDL_SetRenderDrawBlendMode(g_ren, SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(g_ren, nullptr, v, 4, idx, 6);
}
void fill(SDL_FRect r, SDL_FColor c) { gradient(r, c, c, c, c); }

namespace {

std::vector<uint32_t> codepoints(const std::string& s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        uint32_t c = uint8_t(s[i]);
        const int n = c < 0x80 ? 1 : c < 0xE0 ? 2 : c < 0xF0 ? 3 : 4;
        if (n > 1) {
            c &= 0x3Fu >> (n - 1);
            for (int k = 1; k < n && i + size_t(k) < s.size(); k++) c = c << 6 | (uint8_t(s[i + size_t(k)]) & 0x3F);
        }
        i += size_t(n);
        out.push_back(c);
    }
    return out;
}

const stbtt_fontinfo& font(const unsigned char* data) {
    static std::map<const unsigned char*, stbtt_fontinfo> all;
    auto it = all.find(data);
    if (it == all.end()) {
        it = all.emplace(data, stbtt_fontinfo{}).first;
        stbtt_InitFont(&it->second, data, 0);
    }
    return it->second;
}

// Coverage mask -> coloured label: light top-to-bottom gradient, dark outline, drop shadow.
Image buildLabel(const std::vector<uint8_t>& mask, int w, int h, int outline, int shadow, int gradTop, int gradH) {
    const int pad = outline + shadow + 2;
    Image img;
    img.w = w + 2 * pad, img.h = h + 2 * pad;
    std::vector<float> m(size_t(img.w) * img.h, 0.f), dil(m.size(), 0.f);
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) m[size_t(y + pad) * img.w + x + pad] = mask[size_t(y) * w + x] / 255.f;
    for (int y = 0; y < img.h; y++)
        for (int x = 0; x < img.w; x++) {
            float v = 0;
            for (int dy = -outline; dy <= outline; dy++)
                for (int dx = -outline; dx <= outline; dx++) {
                    if (dx * dx + dy * dy > outline * outline + outline) continue;
                    const int sx = x + dx, sy = y + dy;
                    if (sx >= 0 && sy >= 0 && sx < img.w && sy < img.h) v = std::max(v, m[size_t(sy) * img.w + sx]);
                }
            dil[size_t(y) * img.w + x] = v;
        }
    img.rgba.assign(size_t(img.w) * img.h * 4, 0);
    for (int y = 0; y < img.h; y++)
        for (int x = 0; x < img.w; x++) {
            float r = 0, g = 0, b = 0, a = 0;
            auto over = [&](float cr, float cg, float cb, float ca) {
                r = cr * ca + r * (1 - ca), g = cg * ca + g * (1 - ca), b = cb * ca + b * (1 - ca), a = ca + a * (1 - ca);
            };
            const int sx = x - shadow, sy = y - shadow;
            if (sx >= 0 && sy >= 0) over(0.02f, 0.03f, 0.10f, 0.75f * dil[size_t(sy) * img.w + sx]);
            over(0.04f, 0.05f, 0.16f, dil[size_t(y) * img.w + x]);
            const float shade = 1.f - 0.26f * std::clamp(float(y - pad - gradTop) / float(std::max(1, gradH)), 0.f, 1.f);
            over(shade, std::min(1.f, shade * 1.01f), std::min(1.f, shade * 1.06f), m[size_t(y) * img.w + x]);
            uint8_t* p = &img.rgba[(size_t(y) * img.w + x) * 4];
            p[0] = uint8_t(a > 0 ? std::clamp(r / a, 0.f, 1.f) * 255 : 0);
            p[1] = uint8_t(a > 0 ? std::clamp(g / a, 0.f, 1.f) * 255 : 0);
            p[2] = uint8_t(a > 0 ? std::clamp(b / a, 0.f, 1.f) * 255 : 0);
            p[3] = uint8_t(std::clamp(a, 0.f, 1.f) * 255);
        }
    return img;
}

// Signed distance shapes -> anti-aliased pictures.
struct Canvas {
    Image img;
    Canvas(int w, int h) {
        img.w = w, img.h = h;
        img.rgba.assign(size_t(w) * h * 4, 0);
    }
    void shape(const std::function<float(float, float)>& dist, float r, float g, float b, float a = 1) {
        for (int y = 0; y < img.h; y++)
            for (int x = 0; x < img.w; x++) {
                const float cov = std::clamp(0.5f - dist(x + 0.5f, y + 0.5f), 0.f, 1.f) * a;
                if (cov <= 0) continue;
                uint8_t* p = &img.rgba[(size_t(y) * img.w + x) * 4];
                const float da = p[3] / 255.f, na = cov + da * (1 - cov);
                const float c[3] = {r, g, b};
                for (int k = 0; k < 3; k++) p[k] = uint8_t(std::clamp((c[k] * cov + p[k] / 255.f * da * (1 - cov)) / na, 0.f, 1.f) * 255 + 0.5f);
                p[3] = uint8_t(na * 255 + 0.5f);
            }
    }
    static float box(float x, float y, float cx, float cy, float hw, float hh, float r) {  // rounded rectangle
        const float dx = std::abs(x - cx) - hw + r, dy = std::abs(y - cy) - hh + r;
        return std::hypot(std::max(dx, 0.f), std::max(dy, 0.f)) + std::min(std::max(dx, dy), 0.f) - r;
    }
    static float segment(float x, float y, float ax, float ay, float bx, float by, float w) {
        const float t = std::clamp(((x - ax) * (bx - ax) + (y - ay) * (by - ay)) / ((bx - ax) * (bx - ax) + (by - ay) * (by - ay)), 0.f, 1.f);
        return std::hypot(x - ax - t * (bx - ax), y - ay - t * (by - ay)) - w;
    }
    void rect(float cx, float cy, float hw, float hh, float r, float cr, float cg, float cb, float a = 1) {
        shape([=](float x, float y) { return box(x, y, cx, cy, hw, hh, r); }, cr, cg, cb, a);
    }
    void circle(float cx, float cy, float rad, float cr, float cg, float cb, float a = 1) {
        shape([=](float x, float y) { return std::hypot(x - cx, y - cy) - rad; }, cr, cg, cb, a);
    }
    void ring(float cx, float cy, float rad, float w, float cr, float cg, float cb, float a = 1) {
        shape([=](float x, float y) { return std::abs(std::hypot(x - cx, y - cy) - rad) - w; }, cr, cg, cb, a);
    }
    void line(float ax, float ay, float bx, float by, float w, float cr, float cg, float cb, float a = 1) {
        shape([=](float x, float y) { return segment(x, y, ax, ay, bx, by, w); }, cr, cg, cb, a);
    }
    void cross(float cx, float cy, float s, float w, float r, float g, float b) { line(cx - s, cy - s, cx + s, cy + s, w, r, g, b), line(cx + s, cy - s, cx - s, cy + s, w, r, g, b); }
};

}  // namespace

Label makeLabel(const std::string& text) {
    // letters a bit wider than drawn, like the game's; room above for accents, below for the cedilla
    const stbtt_fontinfo& f = font(kRussoOne);
    constexpr float kCap = 66;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 1;
    stbtt_GetCodepointBox(&f, 'H', &x0, &y0, &x1, &y1);
    const float sy = kCap / float(y1), sx = sy * 1.16f;
    const int top = 24, h = top + int(kCap) + 18;
    float width = 0;
    const std::vector<uint32_t> cps = codepoints(text);
    auto advance = [&](size_t i) {
        int adv, lsb;
        stbtt_GetCodepointHMetrics(&f, int(cps[i]), &adv, &lsb);
        const int kern = i + 1 < cps.size() ? stbtt_GetCodepointKernAdvance(&f, int(cps[i]), int(cps[i + 1])) : 0;
        return float(adv + kern) * sx + 2;
    };
    for (size_t i = 0; i < cps.size(); i++) width += advance(i);
    const int w = int(width) + 8;
    std::vector<uint8_t> mask(size_t(w) * h, 0);
    float x = 3;
    for (size_t i = 0; i < cps.size(); i++) {
        int gw, gh, ox, oy;
        if (unsigned char* bmp = stbtt_GetCodepointBitmapSubpixel(&f, sx, sy, x - std::floor(x), 0, int(cps[i]), &gw, &gh, &ox, &oy)) {
            for (int y = 0; y < gh; y++)
                for (int k = 0; k < gw; k++) {
                    const int px = int(std::floor(x)) + ox + k, py = top + int(kCap) + oy + y;
                    if (px >= 0 && py >= 0 && px < w && py < h) mask[size_t(py) * w + px] = std::max(mask[size_t(py) * w + px], bmp[y * gw + k]);
                }
            stbtt_FreeBitmap(bmp, nullptr);
        }
        x += advance(i);
    }
    Label l;
    l.tex = makeTex(buildLabel(mask, w, h, 4, 5, top, int(kCap)));
    l.cap = kCap, l.top = float(top + 4 + 5 + 2);
    return l;
}

bool Text::fromDisc(const Font& f) {
    std::vector<std::vector<float>> cov(kGlyphs, std::vector<float>(size_t(kCell) * kCell, 0.f));
    for (int g = 0; g < kGlyphs; g++) {
        int lo = Font::kCell, hi = -1;
        std::vector<float> raw(size_t(kCell) * kCell, 0.f);
        for (int y = 0; y < Font::kCell; y++)
            for (int x = 0; x < Font::kCell; x++)
                if (f.pixel(g, x, y)) {
                    lo = std::min(lo, x), hi = std::max(hi, x);
                    for (int sy = 0; sy < kS; sy++)
                        for (int sx = 0; sx < kS; sx++) raw[size_t((y + kPad) * kS + sy) * kCell + (x + kPad) * kS + sx] = 1.f;
                }
        m_left[g] = hi < 0 ? 0.f : float(lo), m_width[g] = hi < 0 ? 8.f : float(hi - lo + 1);
        for (int y = 1; y + 1 < kCell; y++)  // round the blocky 3x pixels off a little
            for (int x = 1; x + 1 < kCell; x++) {
                float s = 0;
                for (int dy = -1; dy <= 1; dy++)
                    for (int dx = -1; dx <= 1; dx++) s += raw[size_t(y + dy) * kCell + x + dx];
                cov[size_t(g)][size_t(y) * kCell + x] = s / 9;
            }
    }
    return build(cov);
}

bool Text::fromOwnFont() {
    const stbtt_fontinfo& f = font(kComicNeue);
    std::vector<std::vector<float>> cov(kGlyphs, std::vector<float>(size_t(kCell) * kCell, 0.f));
    const float scale = stbtt_ScaleForPixelHeight(&f, 22.f * kS);
    static const std::map<int, int> kHigh = {{0x80, 0x20AC}, {0x85, 0x2026}, {0x91, 0x2018}, {0x92, 0x2019}, {0x93, 0x201C}, {0x94, 0x201D}, {0x96, 0x2013}, {0x97, 0x2014}, {0x9C, 0x153}};
    for (int g = 0; g < kGlyphs; g++) {
        int c = g + 0x20;
        if (auto it = kHigh.find(c); it != kHigh.end()) c = it->second;
        int adv = 0, lsb = 0, gw = 0, gh = 0, ox = 0, oy = 0;
        stbtt_GetCodepointHMetrics(&f, c, &adv, &lsb);
        m_left[g] = 0, m_width[g] = std::max(3.f, float(adv) * scale / kS - 1.2f);
        if (unsigned char* bmp = stbtt_GetCodepointBitmap(&f, scale, scale, c, &gw, &gh, &ox, &oy)) {
            for (int y = 0; y < gh; y++)
                for (int x = 0; x < gw; x++) {
                    const int px = kPad * kS + ox + x, py = (kPad + 18) * kS + oy + y;
                    if (px >= 0 && py >= 0 && px < kCell && py < kCell) cov[size_t(g)][size_t(py) * kCell + px] = bmp[y * gw + x] / 255.f;
                }
            stbtt_FreeBitmap(bmp, nullptr);
        }
    }
    return build(cov);
}

bool Text::build(std::vector<std::vector<float>>& cov) {
    const int cols = 16, rows = (kGlyphs + cols - 1) / cols;
    Image img;
    img.w = cols * kCell, img.h = rows * kCell;
    img.rgba.assign(size_t(img.w) * img.h * 4, 0);
    std::vector<std::pair<int, int>> disc;
    for (int dy = -4; dy <= 4; dy++)
        for (int dx = -4; dx <= 4; dx++)
            if (dx * dx + dy * dy <= 18) disc.push_back({dx, dy});
    std::vector<float> ring(size_t(kCell) * kCell);
    for (int g = 0; g < kGlyphs; g++) {
        const std::vector<float>& c = cov[size_t(g)];
        std::fill(ring.begin(), ring.end(), 0.f);
        for (int y = 4; y + 4 < kCell; y++)
            for (int x = 4; x + 4 < kCell; x++)
                if (const float v = c[size_t(y) * kCell + x]; v > 0)
                    for (auto [dx, dy] : disc) {
                        float& r = ring[size_t(y + dy) * kCell + x + dx];
                        r = std::max(r, v);
                    }
        const int ox = (g % cols) * kCell, oy = (g / cols) * kCell;
        for (int y = 0; y < kCell; y++)
            for (int x = 0; x < kCell; x++) {
                const float fg = c[size_t(y) * kCell + x], ol = ring[size_t(y) * kCell + x];
                const float a = fg + ol * 0.85f * (1 - fg), k = a > 0 ? fg / a : 0;
                uint8_t* p = &img.rgba[(size_t(oy + y) * img.w + ox + x) * 4];
                p[0] = p[1] = p[2] = uint8_t(k * 255), p[3] = uint8_t(std::clamp(a, 0.f, 1.f) * 255);
            }
    }
    freeTex(m_atlas);
    m_atlas = makeTex(img);
    return bool(m_atlas);
}

namespace {
std::vector<int> glyphs(const std::string& s) {  // UTF-8 -> glyph indices (Windows-1252)
    std::vector<int> out;
    static const std::map<uint32_t, uint32_t> kMap = {{0x20AC, 0x80}, {0x2026, 0x85}, {0x2018, 0x91}, {0x2019, 0x92}, {0x201C, 0x93}, {0x201D, 0x94}, {0x2013, 0x96}, {0x2014, 0x97}, {0x153, 0x9C}};
    for (uint32_t c : codepoints(s)) {
        if (auto it = kMap.find(c); it != kMap.end()) c = it->second;
        out.push_back(c >= 0x20 && c <= 0xFF ? int(c - 0x20) : '?' - 0x20);
    }
    return out;
}
}  // namespace

float Text::measure(const std::string& s, float scale) const {
    float w = 0;
    for (int g : glyphs(s)) w += m_width[g] + 2;
    return w * scale;
}
void Text::draw(const std::string& s, float x, float y, float scale, SDL_FColor col, int align) const {
    if (!m_atlas) return;
    if (align) x -= measure(s, scale) * (align == 1 ? 0.5f : 1.f);
    for (int g : glyphs(s)) {
        // a margin of 2 pixels each side: the outline, and glyphs that lean out of their width
        const float sx = float((g % 16) * kCell) + (m_left[g] + kPad - 2) * kS, sy = float((g / 16) * kCell);
        const float cw = (m_width[g] + 4) * kS;
        ui::draw(m_atlas, {sx, sy, cw, float(kCell)}, {x - 2 * scale, y - kPad * scale, cw / kS * scale, float(kCell) / kS * scale}, col.r, col.g, col.b, col.a);
        x += (m_width[g] + 2) * scale;
    }
}
int Text::drawWrapped(const std::string& s, float x, float y, float w, float scale, SDL_FColor col, int align, float lineH, size_t maxLines) const {
    std::vector<std::string> lines;
    std::string line, word;
    auto flushWord = [&] {
        const std::string t = line.empty() ? word : line + " " + word;
        if (!line.empty() && measure(t, scale) > w) lines.push_back(line), line = word;
        else line = t;
        word.clear();
    };
    // French puts spaces inside its quotes and before : ; ! ?, where a line never breaks
    auto glued = [&](size_t i) {
        const std::string next = s.substr(i + 1, 2);
        return word.ends_with("\u00ab") || next == "\u00bb" || (!next.empty() && std::string_view(":;!?").find(next[0]) != std::string_view::npos);
    };
    for (size_t i = 0; i < s.size(); i++) {
        const char ch = s[i];
        if (ch == ' ' && !glued(i)) flushWord();
        else if (ch == '\n') flushWord(), lines.push_back(line), line.clear();
        else word += ch;
    }
    flushWord();
    if (!line.empty()) lines.push_back(line);
    if (lines.size() > maxLines) lines.resize(maxLines), lines.back() += "...";
    for (size_t i = 0; i < lines.size(); i++) draw(lines[i], align == 1 ? x + w / 2 : align == 2 ? x + w : x, y + float(i) * lineH * scale, scale, col, align);
    return int(lines.size());
}

Image softRing(float r, float g, float b) {
    Image img;
    img.w = img.h = 64;
    img.rgba.resize(64 * 64 * 4);
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 64; x++) {
            const float d = std::hypot(x - 31.5f, y - 31.5f) / 30.f;
            const float ring = std::exp(-std::pow((d - 0.86f) / 0.1f, 2.f)), body = d < 0.9f ? 0.35f : 0.f;
            const float a = std::clamp(std::max(ring, body * (1 - std::pow(1 - d, 3.f))), 0.f, 1.f) * (d < 1.05f ? 1.f : 0.f);
            uint8_t* p = &img.rgba[size_t(y * 64 + x) * 4];
            p[0] = uint8_t(r * 255), p[1] = uint8_t(g * 255), p[2] = uint8_t(b * 255), p[3] = uint8_t(a * 255);
        }
    return img;
}

Image vitaPicture() {
    Canvas c(960, 430);
    const float cy = 215;
    // the body: a wide oval-ended slab with a lighter rim
    c.rect(480, cy, 474, 207, 186, 0.02f, 0.02f, 0.05f);
    c.rect(480, cy, 470, 203, 183, 0.42f, 0.47f, 0.60f);
    c.rect(480, cy, 464, 197, 178, 0.075f, 0.085f, 0.13f);
    c.rect(480, cy, 288, 178, 14, 0.03f, 0.035f, 0.06f);
    // the screen
    const SDL_FRect s = kVitaScreen;
    c.rect(s.x + s.w / 2, s.y + s.h / 2, s.w / 2 + 3, s.h / 2 + 3, 5, 0.25f, 0.30f, 0.42f);
    c.rect(s.x + s.w / 2, s.y + s.h / 2, s.w / 2, s.h / 2, 3, 0.01f, 0.015f, 0.04f);
    // directional buttons
    c.rect(104, 166, 14, 42, 6, 0.55f, 0.60f, 0.72f), c.rect(104, 166, 42, 14, 6, 0.55f, 0.60f, 0.72f);
    c.rect(104, 166, 12, 40, 5, 0.13f, 0.15f, 0.21f), c.rect(104, 166, 40, 12, 5, 0.13f, 0.15f, 0.21f);
    // sticks
    for (float x : {128.f, 832.f}) {
        c.circle(x, 262, 31, 0.55f, 0.60f, 0.72f), c.circle(x, 262, 28.5f, 0.10f, 0.11f, 0.16f);
        c.circle(x, 262, 21, 0.20f, 0.23f, 0.31f), c.circle(x, 262, 16, 0.14f, 0.16f, 0.22f);
    }
    // the four face buttons
    const Spot tri{kVitaCross.x, 112, 19}, sq{810, 148, 19}, crossB{kVitaCross.x, kVitaCross.y, 19}, circ = kVitaCircle;
    for (const Spot& b : {tri, sq, crossB, circ}) c.circle(b.x, b.y, b.r, 0.55f, 0.60f, 0.72f), c.circle(b.x, b.y, b.r - 2, 0.12f, 0.14f, 0.20f);
    c.line(tri.x, tri.y - 9, tri.x - 9, tri.y + 6, 1.4f, 0.35f, 0.95f, 0.75f), c.line(tri.x, tri.y - 9, tri.x + 9, tri.y + 6, 1.4f, 0.35f, 0.95f, 0.75f);
    c.line(tri.x - 9, tri.y + 6, tri.x + 9, tri.y + 6, 1.4f, 0.35f, 0.95f, 0.75f);
    c.shape([=](float x, float y) { return std::abs(Canvas::box(x, y, sq.x, sq.y, 7.5f, 7.5f, 0.5f)) - 1.3f; }, 1, 0.55f, 0.85f);
    c.cross(crossB.x, crossB.y, 7.5f, 1.5f, 0.55f, 0.75f, 1);
    c.ring(circ.x, circ.y, 8.5f, 1.4f, 1, 0.45f, 0.45f);
    // SELECT, START, PS
    for (const Spot& b : {kVitaSelect, kVitaStart, kVitaPs}) c.circle(b.x, b.y, b.r, 0.55f, 0.60f, 0.72f), c.circle(b.x, b.y, b.r - 1.6f, 0.13f, 0.15f, 0.21f);
    return c.img;
}

}  // namespace installer::ui
