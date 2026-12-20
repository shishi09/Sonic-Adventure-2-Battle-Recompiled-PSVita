// Wave 96: the hidden King Boom Boo silhouette lies on the arena surface, outward, right way round.
#include "vita/vita_bogy_shadow.h"
#include <cstdio>
static int fails = 0;
#define CHECK(x) do { if (!(x)) { fails++; std::printf("FAIL line %d: %s\n", __LINE__, #x); } } while (0)
struct V { float x, y, z; };
static V ap(const float* m, V p) {
    return {m[0] * p.x + m[1] * p.y + m[2] * p.z + m[3], m[4] * p.x + m[5] * p.y + m[6] * p.z + m[7],
            m[8] * p.x + m[9] * p.y + m[10] * p.z + m[11]};
}
static float det(const float* m) {
    return m[0] * (m[5] * m[10] - m[6] * m[9]) - m[1] * (m[4] * m[10] - m[6] * m[8]) + m[2] * (m[4] * m[9] - m[5] * m[8]);
}
int main() {
    const float s = 1.5f;
    const V pts[] = {{20, -30, 0}, {-20, 5, 0}, {0, -30, 55}, {0, 5, 55}, {12, -12, 30}};
    for (int i = 0; i < 64; i++) {
        const float a = float(i) * 6.2831853f / 64.f;
        float m[12];
        rt::bogyShadowFloor(m, 380.f, -40.f, 20.f, std::sin(a), std::cos(a), s);
        CHECK(det(m) > 0.f);  // same winding as the model: the faces seen from above stay visible
        for (V p : pts) {
            const V w = ap(m, p);
            CHECK(w.y > -39.6f && w.y < -39.0f);
            // same x/z as the game's full-height draw (Translate * RotateY * Scale)
            CHECK(std::fabs(w.x - (380.f + s * (std::cos(a) * p.x + std::sin(a) * p.z))) < 1e-3f);
            CHECK(std::fabs(w.z - (20.f + s * (-std::sin(a) * p.x + std::cos(a) * p.z))) < 1e-3f);
        }
        // the boss is kept at radius 130 inside the tower
        CHECK(rt::bogyShadowTower(m, 200.f + 130.f * std::cos(a), 20.f, 130.f * std::sin(a), s));
        CHECK(det(m) > 0.f);
        for (V p : pts) {
            const V w = ap(m, p);
            const float out = (w.x - 200.f) * std::cos(a) + w.z * std::sin(a);
            CHECK(out > 135.f && out < 136.5f);              // in front of every face of the tower
            CHECK(std::fabs(w.y - (20.f - s * p.z)) < 1e-3f);  // body hangs down, like the game's picture
        }
    }
    float m[12];
    CHECK(!rt::bogyShadowTower(m, 200.f, 0.f, 0.f, 1.f));
    const float A[12] = {0, 0, 1, 5, 0, 1, 0, 6, -1, 0, 0, 7}, B[12] = {2, 0, 0, 1, 0, 3, 0, 2, 0, 0, 4, 3};
    rt::bogyMul(m, A, B);
    const V a = ap(m, {1, 2, 3}), b = ap(A, ap(B, {1, 2, 3}));
    CHECK(a.x == b.x && a.y == b.y && a.z == b.z);
    std::printf(fails ? "w96: %d FAILED\n" : "w96: OK\n", fails);
    return fails != 0;
}
