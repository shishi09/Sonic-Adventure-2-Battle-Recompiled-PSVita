// Wave 97 on the Mac: the short pixel shaders give the same screen colour as the general ones for
// every state that picks them, and the screen share of a triangle is right.
#include "vita/vita_pixel_fast.h"
#include <cmath>
#include <cstdio>
#include <random>

struct float2 { float x, y; };
struct float3 { float r, g, b; };
struct float4 {
    union { struct { float3 rgb; float a; }; float v[4]; };
    float4() : rgb{0, 0, 0}, a(0) {}
    float4(float3 c, float al) : rgb(c), a(al) {}
};
float3 operator*(float3 a, float3 b) { return {a.r * b.r, a.g * b.g, a.b * b.b}; }
float3 operator*(float3 a, float k) { return {a.r * k, a.g * k, a.b * k}; }
float4 operator*(float4 a, float4 b) { return {a.rgb * b.rgb, a.a * b.a}; }
float3 lerp(float3 a, float3 b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
struct half4 {  // 16-bit floats
    __fp16 v[4];
    half4(const float4& f) { for (int i = 0; i < 4; i++) v[i] = __fp16(f.v[i]); }
    operator float4() const { float4 f; for (int i = 0; i < 4; i++) f.v[i] = v[i]; return f; }
};
half4 operator*(const half4& a, const half4& b) { float4 f; for (int i = 0; i < 4; i++) f.v[i] = float(a.v[i]) * float(b.v[i]); return half4(f); }
float4 tex2D(float4 t, float2) { return t; }
const float4 DROPPED = float4({0, 0, 0}, -100.f);
#include "w97_shaders.inc"

// The game's blend, on a screen with 8 bits per colour.
void blend(const rt::PixelState& s, bool one, float4 c, const float (&dst)[3], int (&out)[3], bool& depth) {
    const bool drop = c.a == -100.f;
    depth = !drop && s.depthWrite;
    for (float& v : c.v) v = std::round(std::min(1.f, v) * 255.f) / 255.f;  // the shader's output has 8 bits
    const float a = c.a;
    for (int i = 0; i < 3; i++) {
        float r = dst[i];
        if (!drop) r = !s.blend ? c.v[i] : c.v[i] * (s.blendAlphaSrc ? c.a : 1.f) + dst[i] * (one ? 1.f : 1.f - a);
        out[i] = int(std::lround(std::min(1.f, r) * 255.f));
    }
}

int main() {
    using namespace rt;
    std::mt19937 rng(97);
    std::uniform_int_distribution<int> u8d(0, 255), bit(0, 1), small(0, 5);
    int used[3]{}, worst = 0;
    long hist[4]{}, sum = 0, colours = 0;
    long bad = 0;
    for (long n = 0; n < 4000000; n++) {
        PixelState s{bit(rng) && bit(rng) && bit(rng), small(rng) != 0, bool(bit(rng)), bool(bit(rng)), true, bool(bit(rng)), bool(bit(rng)), small(rng) != 0,
                     bit(rng) ? 0.f : float(u8d(rng)) * (1.f / 255.f)};
        const bool one = bit(rng);
        const int kind = pixelFastKind(s);
        used[kind]++;
        if (kind == PIXEL_ANY) continue;
        const auto chan = [&] { const int k = small(rng); return k == 0 ? 0.f : k == 1 ? 1.f : float(u8d(rng)) * (1.f / 255.f); };
        float4 t, c;
        for (int i = 0; i < 4; i++) t.v[i] = chan(), c.v[i] = chan();
        if (bit(rng) && bit(rng)) c.a = 1.f, t.a = s.alphaRef;  // right on the reference
        const float2 uv{}, at{4.f, s.alphaRef};
        const float4 ref = s.alphaTest ? kCgFragAlphaSrc_run(uv, c, t, 1.f, at) : kCgFragOpaqueSrc_run(uv, c, t, 1.f, at);
        const float4 got = kind == PIXEL_TEXCOL ? kCgFragTexColSrc_run(uv, c, t, 1.f, at) : kCgFragTexColGreaterSrc_run(uv, c, t, 1.f, at);
        const float dst[3] = {chan(), chan(), chan()};
        int a[3], b[3];
        bool da, db;
        blend(s, one, ref, dst, a, da);
        blend(s, one, got, dst, b, db);
        for (int i = 0; i < 3; i++) {
            const int d = b[i] - a[i];
            worst = std::max(worst, std::abs(d));
            hist[std::min(3, std::abs(d))]++;
            sum += d;
            colours++;
        }
        bad += da != db;
    }
    printf("shaders: general %d, texcol %d, texcol+greater %d | worst colour difference %d/255, depth differences %ld\n", used[0], used[1], used[2], worst, bad);
    const double bias = double(sum) / double(colours);
    printf("colours: same %.3f%%, 1/255 off %.3f%%, 2/255 off %.4f%%, more %ld | average shift %.5f/255\n", 100. * hist[0] / colours,
           100. * hist[1] / colours, 100. * hist[2] / colours, hist[3], bias);
    // half4 rounds: rarely 1, 2 when colour and alpha both round the other way. No drift, or layers would add it up.
    bool ok = worst <= 2 && hist[2] * 1000 < colours && std::fabs(bias) < 0.01 && bad == 0 && used[1] > 1000 && used[2] > 1000;

    const auto share = [](float ax, float ay, float bx, float by, float cx, float cy, float w) {
        const float t[3][3] = {{ax * w, ay * w, w}, {bx * w, by * w, w}, {cx * w, cy * w, w}};
        return triScreenShare(t);
    };
    const auto near = [&](const char* what, float got, float want) {
        const bool good = std::fabs(got - want) < 1e-4f;
        printf("share %-18s %.4f want %.4f %s\n", what, double(got), double(want), good ? "ok" : "BAD");
        ok = ok && good;
    };
    near("half the screen", share(-1, -1, 1, -1, -1, 1, 1), 0.5f);
    near("far, other way", share(-1, -1, -1, 1, 1, -1, 500), 0.5f);
    near("huge", share(-50, -50, 50, -50, 0, 80, 3), 1.f);
    near("outside", share(2, 2, 3, 2, 2, 3, 1), 0.f);
    const float behind[3][3] = {{0, 0, -1}, {1, 0, -2}, {0, 1, -3}};
    near("behind", triScreenShare(behind), 0.f);
    // Random ones (w of both signs) against counting points.
    std::uniform_real_distribution<float> r(-3.f, 3.f), w(-1.f, 4.f);
    float worstShare = 0.f;
    for (int n = 0; n < 300; n++) {
        float t[3][3];
        for (auto& p : t) p[0] = r(rng), p[1] = r(rng), p[2] = w(rng);
        int in = 0;
        const int N = 200;
        for (int y = 0; y < N; y++)
            for (int x = 0; x < N; x++) {
                // Point of the view = sum of bar[i] * p[i] with bar >= 0: solve with cross products.
                const double q[3] = {-1 + (x + .5) * 2 / N, -1 + (y + .5) * 2 / N, 1};
                const auto det = [](const double* a, const double* b, const double* c) {
                    return a[0] * (b[1] * c[2] - b[2] * c[1]) - a[1] * (b[0] * c[2] - b[2] * c[0]) + a[2] * (b[0] * c[1] - b[1] * c[0]);
                };
                double p[3][3];
                for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++) p[i][k] = t[i][k];
                const double d = det(p[0], p[1], p[2]);
                in += det(q, p[1], p[2]) / d >= 0 && det(p[0], q, p[2]) / d >= 0 && det(p[0], p[1], q) / d >= 0;
            }
        worstShare = std::max(worstShare, std::fabs(triScreenShare(t) - float(in) / (N * N)));
    }
    printf("share, 300 random triangles: worst difference %.4f\n", double(worstShare));
    ok = ok && worstShare < 0.01f;
    puts(ok ? "W97 OK" : "W97 FAILED");
    return !ok;
}
