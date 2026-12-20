// Wave 97: short pixel shaders for the usual draws, and an estimate of how much of the screen the
// see-through draws cover. Pure code, tested on the Mac (tools/vita/tests/test_w97.cpp).
//
// kCgFragOpaqueSrc / kCgFragAlphaSrc handle every texture mode and alpha test with a chain of tests
// per pixel. A solid pixel pays it once, but steam or mist drawn 20 times over pays it 20 times.
#pragma once
#include <algorithm>
#include <cstddef>

namespace rt {

// texture * colour, no test. half4 is enough: the screen has 8 bits per colour.
inline constexpr const char* kCgFragTexColSrc = R"(
float4 main(
    float2 vUv : TEXCOORD0,
    float4 vCol : COLOR0,
    uniform sampler2D uTex) : COLOR
{
    half4 t = tex2D(uTex, vUv);
    half4 c = vCol;
    return t * c;
}
)";

// texture * colour, kept when alpha > reference. float4: the reference can be an exact texture value.
inline constexpr const char* kCgFragTexColGreaterSrc = R"(
float4 main(
    float2 vUv : TEXCOORD0,
    float4 vCol : COLOR0,
    uniform sampler2D uTex,
    uniform float2 uAlphaTest) : COLOR
{
    float4 c = tex2D(uTex, vUv) * vCol;
    if (c.a <= uAlphaTest.y) discard;
    return c;
}
)";

enum PixelFast : int { PIXEL_ANY = 0, PIXEL_TEXCOL = 1, PIXEL_TEXCOL_GREATER = 2 };

struct PixelState {
    bool gpuLit, modulate /* textured, texture * colour */, blend, blendAlphaSrc /* src = SRC_ALPHA */,
        blendKeepsDst /* dst = ONE or ONE_MINUS_SRC_ALPHA, added */, depthWrite, alphaTest, alphaGreater;
    float alphaRef;
};

// Which shader gives the same picture as the general one.
inline int pixelFastKind(const PixelState& s) {
    if (s.gpuLit || !s.modulate) return PIXEL_ANY;
    if (!s.alphaTest) return PIXEL_TEXCOL;
    if (!s.alphaGreater) return PIXEL_ANY;
    // "alpha > 0" only drops pixels of alpha 0: blended without depth write, those change nothing.
    if (s.alphaRef == 0.f && s.blend && s.blendAlphaSrc && s.blendKeepsDst && !s.depthWrite) return PIXEL_TEXCOL;
    return PIXEL_TEXCOL_GREATER;
}

// Part of the view (0..1) covered by a triangle given in clip coordinates (x, y, w). Cut at w > 0
// and at the four sides of the view.
inline float triScreenShare(const float (&tri)[3][3]) {
    float a[10][3], b[10][3];
    int n = 3;
    for (int i = 0; i < 3; i++)
        for (int k = 0; k < 3; k++) a[i][k] = tri[i][k];
    const auto dist = [](const float* p, int plane) {
        switch (plane) {
        case 0: return p[2] - 1e-4f;
        case 1: return p[2] + p[0];
        case 2: return p[2] - p[0];
        case 3: return p[2] + p[1];
        default: return p[2] - p[1];
        }
    };
    for (int plane = 0; plane < 5; plane++) {
        int m = 0;
        for (int i = 0; i < n; i++) {
            const float *p = a[i], *q = a[(i + 1) % n];
            const float dp = dist(p, plane), dq = dist(q, plane);
            if (dp >= 0.f) {
                for (int k = 0; k < 3; k++) b[m][k] = p[k];
                m++;
            }
            if ((dp >= 0.f) != (dq >= 0.f)) {
                const float t = dp / (dp - dq);
                for (int k = 0; k < 3; k++) b[m][k] = p[k] + (q[k] - p[k]) * t;
                m++;
            }
        }
        n = m;
        if (n < 3) return 0.f;
        for (int i = 0; i < n; i++)
            for (int k = 0; k < 3; k++) a[i][k] = b[i][k];
    }
    float area = 0.f;
    for (int i = 0; i < n; i++) {
        const float *p = a[i], *q = a[(i + 1) % n];
        area += (p[0] / p[2]) * (q[1] / q[2]) - (q[0] / q[2]) * (p[1] / p[2]);
    }
    return (area < 0.f ? -area : area) * 0.125f;  // half of the sum, over a view of 2 x 2
}

}  // namespace rt
