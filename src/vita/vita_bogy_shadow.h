#pragma once
// Wave 96: King Boom Boo, shadow of the ghost while it hides under the floor or inside the tower.
//
// The game (boss_bigbogyD 1:8010, state byte 1 of the boss work = 2) draws a small "shadow snake" model
// seen from above into the corner of the screen, copies it to a 256x256 texture (GXCopyTex) and adds
// that texture to the arena as a second texture stage. vita_gx.cpp has neither the copy nor the second
// stage, so nothing showed where to dig. Here the same model, same animation frame, is drawn squashed
// on the surface instead: the arena floor is flat (y = -40) and the tower is a 16-sided prism, radius
// 135, around (200, 0), so the result is the same picture.
//
// Pure geometry here (tools/vita/tests/run_w96.sh); the draw is bogyShadowDraw() in vita_hle_fast.cpp.
#include <cmath>

namespace rt {

inline constexpr float kBogyTowerX = 200.f, kBogyTowerZ = 0.f;  // boss_bigbogyD 4:A50
inline constexpr float kBogyTowerR = 135.f;                     // corners of the 16-sided tower
inline constexpr float kBogyLift = 0.8f;                        // above the surface, against z-fighting
inline constexpr float kBogyFlat = 0.003f;                      // model height left (35 units -> 0.1)

// model -> world, 3x4 row-major. Floor: the game's Translate * RotateY * Scale, with the height removed.
// sinY/cosY: the game's rotation, x' = c x + s z, z' = -s x + c z.
inline void bogyShadowFloor(float out[12], float x, float groundY, float z, float sinY, float cosY, float scale) {
    const float m[12] = {cosY * scale,  0.f,       sinY * scale, x,
                         0.f,           kBogyFlat, 0.f,          groundY + kBogyLift,
                         -sinY * scale, 0.f,       cosY * scale, z};
    for (int i = 0; i < 12; i++) out[i] = m[i];
}

// Tower: the game's light is level, far outside, aimed at the tower axis, its up vector is (0, -1, 0)
// and the picture was taken from above with up = +z. So model z -> down, model x -> sideways.
inline bool bogyShadowTower(float out[12], float x, float y, float z, float scale) {
    float dx = x - kBogyTowerX, dz = z - kBogyTowerZ;
    const float len = std::sqrt(dx * dx + dz * dz);
    if (!(len > 1.f)) return false;
    dx /= len;
    dz /= len;
    const float r = kBogyTowerR + kBogyLift;
    const float m[12] = {dz * scale,  dx * kBogyFlat, 0.f,    kBogyTowerX + dx * r,
                         0.f,         0.f,            -scale, y,
                         -dx * scale, dz * kBogyFlat, 0.f,    kBogyTowerZ + dz * r};
    for (int i = 0; i < 12; i++) out[i] = m[i];
    return true;
}

// out = a * b (3x4 row-major, last row 0 0 0 1)
inline void bogyMul(float out[12], const float a[12], const float b[12]) {
    for (int r = 0; r < 3; r++)
        for (int k = 0; k < 4; k++)
            out[r * 4 + k] = a[r * 4] * b[k] + a[r * 4 + 1] * b[4 + k] + a[r * 4 + 2] * b[8 + k] + (k == 3 ? a[r * 4 + 3] : 0.f);
}

}  // namespace rt
