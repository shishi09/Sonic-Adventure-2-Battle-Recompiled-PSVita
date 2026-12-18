// Wave 52 — object display culling kernels (pure math, no runtime dependency, testable on the Mac).
//
// The game culls each Chunk / Ginja model with a view-space sphere test against 6 values at
// 0x803578C0 (far, near, right, left, top, bottom) and 2 projection factors at 0x803578E8 (kx, ky):
//   culled when  d + r <= near,  d - r > far,  kx(vx - r) > R(d + r),  kx(vx + r) < L(d + r),
//                ky(vy + r) > T(d + r),  ky(vy - r) < B(d + r)        (d = -vz)
// With r = 0 these are four planes through the eye. A whole object can be skipped when a sphere
// that contains every model it draws is *geometrically* outside one of those planes (normalised
// signed distance > radius): then no part of it can reach the screen.
//
// The GPU shows a wider view than the game's 4:3 planes in widescreen, so x is widened by `wide`
// (kx / wide). The far and near values are not used: models the game draws unclipped could still
// be visible past the game's far value or in front of its near value (the GPU planes may differ).
// Only "entirely behind the eye" (d + R <= 0) and the 4 side planes through the eye are tested.
#pragma once

#include <cmath>

namespace w52 {

struct CullPlanes {
    float px[4]{}, py[4]{}, pd[4]{};  // outside when px*vx + py*vy + pd*d > radius (unit normals)
    int nSide = 0;
    bool ok = false;
};

inline bool finitef(float v) { return std::isfinite(v); }

// clip = { far, near, right, left, top, bottom } (only [2..5] used); wide / tall >= 1 widen x / y.
inline void buildPlanes(const float clip[6], float kx, float ky, float wide, float tall, CullPlanes& p) {
    p = CullPlanes{};
    p.ok = true;
    const float kxw = kx / wide, kyt = ky / tall;
    // { coefficient of vx, coefficient of vy, coefficient of d } for each "outside" half-space.
    const float raw[4][3] = {
        {kxw, 0.f, -clip[2]},   // right : kx*vx - R*d > 0
        {-kxw, 0.f, clip[3]},   // left  : L*d - kx*vx > 0
        {0.f, kyt, -clip[4]},   // top   : ky*vy - T*d > 0
        {0.f, -kyt, clip[5]},   // bottom: B*d - ky*vy > 0
    };
    for (int i = 0; i < 4; i++) {
        const float a = raw[i][0], b = raw[i][1], e = raw[i][2];
        const float n = std::sqrt(a * a + b * b + e * e);
        if (!finitef(n) || n < 1e-12f) continue;
        // The straight-ahead point (0, 0, d = 1) must be inside, or the plane is not a view edge.
        if (e / n > -1e-6f) continue;
        p.px[p.nSide] = a / n;
        p.py[p.nSide] = b / n;
        p.pd[p.nSide] = e / n;
        p.nSide++;
    }
}

// True when the view-space sphere (vx, vy, vz, R) cannot be visible.
inline bool sphereOutside(const CullPlanes& p, float vx, float vy, float vz, float R) {
    if (!p.ok) return false;
    const float d = -vz;
    if (d + R <= 0.f) return true;
    for (int i = 0; i < p.nSide; i++) {
        if (p.px[i] * vx + p.py[i] * vy + p.pd[i] * d > R) return true;
    }
    return false;
}

// 3x4 row-major matrix (Ninja / GX layout) times point.
inline void mulPoint(const float m[12], float x, float y, float z, float& ox, float& oy, float& oz) {
    ox = m[0] * x + m[1] * y + m[2] * z + m[3];
    oy = m[4] * x + m[5] * y + m[6] * z + m[7];
    oz = m[8] * x + m[9] * y + m[10] * z + m[11];
}

// Upper bound of how much the 3x3 part can stretch a vector, so a model-space radius times this
// is a view-space radius that covers it. With orthogonal columns (rotation × scale, the usual
// Ninja case) it is exactly the largest column length; otherwise (shear) the Frobenius norm.
inline float maxAxisScale(const float m[12]) {
    float l[3];
    for (int col = 0; col < 3; col++) {
        const float a = m[col], b = m[4 + col], c = m[8 + col];
        l[col] = a * a + b * b + c * c;
    }
    const float best = std::fmax(l[0], std::fmax(l[1], l[2]));
    bool ortho = true;
    for (int i = 0; i < 3 && ortho; i++) {
        for (int j = i + 1; j < 3; j++) {
            const float dot = m[i] * m[j] + m[4 + i] * m[4 + j] + m[8 + i] * m[8 + j];
            if (dot * dot > 1e-6f * l[i] * l[j]) { ortho = false; break; }
        }
    }
    return std::sqrt(ortho ? best : (l[0] + l[1] + l[2])) * 1.0001f;
}

// Distance from the object's view-space pivot to the far side of one model's sphere.
// Returns a negative value when the inputs are not finite (the caller then refuses to learn).
inline float modelReach(const float m[12], float cx, float cy, float cz, float r, float pvx, float pvy,
                        float pvz) {
    float vx, vy, vz;
    mulPoint(m, cx, cy, cz, vx, vy, vz);
    const float dx = vx - pvx, dy = vy - pvy, dz = vz - pvz;
    const float reach = std::sqrt(dx * dx + dy * dy + dz * dz) + std::fabs(r) * maxAxisScale(m);
    return finitef(reach) ? reach : -1.f;
}

}  // namespace w52
