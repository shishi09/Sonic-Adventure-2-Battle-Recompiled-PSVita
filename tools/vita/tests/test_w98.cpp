// Wave 98 test on the Mac: menu sounds read from the disc, mixer, and repair of the shifted config.ini.
// Usage: t <menu.mlt> <shifted config.ini or -> <output folder> [disc.iso]
#include "vita/vita_menu_sfx.h"
#include "vita/vita_config.h"

#include <cstdlib>
#include <fstream>
#include <iterator>
#include <random>
#include <string>

using namespace rt;
static int g_fail = 0;
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); g_fail++; } } while (0)

static std::vector<uint8_t> readAll(const char* p) {
    std::ifstream f(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), {}};
}
static void wav(const std::string& path, const std::vector<int16_t>& s) {
    std::FILE* f = std::fopen(path.c_str(), "wb");
    const uint32_t n = uint32_t(s.size() * 2), h[] = {0x46464952, 36 + n, 0x45564157, 0x20746D66, 16, 0x00010001, 32000, 64000, 0x00100002, 0x61746164, n};
    std::fwrite(h, 1, 44, f); std::fwrite(s.data(), 2, s.size(), f); std::fclose(f);
}

int main(int argc, char** argv) {
    if (argc < 4) return 2;
    const std::vector<uint8_t> mlt = readAll(argv[1]);
    const std::string out = argv[3];
    MenuSfxPlayer pl;
    CHECK(pl.load(mlt.data(), mlt.size()) == kMenuSfxCount);
    static const char* const kNames[] = {"move", "confirm", "cancel", "deny"};
    for (int i = 0; i < kMenuSfxCount; i++) {
        const auto& s = pl.pcm(MenuSfx(i));
        int peak = 0, clipped = 0; double e = 0;
        for (int16_t v : s) { peak = std::max(peak, std::abs(int(v))); clipped += std::abs(int(v)) >= 32767; e += double(v) * v; }
        std::printf("%-8s %5zu samples %4.0f ms, peak %5d, rms %5.0f, at full scale %d\n", kNames[i], s.size(),
                    s.size() / 32.0, peak, std::sqrt(e / std::max<size_t>(1, s.size())), clipped);
        CHECK(peak > 1000 && s.size() > 500);
        wav(out + "/" + kNames[i] + ".wav", s);
    }
    if (argc > 4) {
        std::vector<uint8_t> iso;
        CHECK(menusfx::readDiscFile(argv[4], "menu.mlt", iso, 4u << 20));
        CHECK(iso == mlt);
        CHECK(!menusfx::readDiscFile(argv[4], "no_such.mlt", iso, 4u << 20));
    }
    CHECK(!menusfx::readDiscFile("/nonexistent", "menu.mlt", *new std::vector<uint8_t>, 4u << 20));

    // Mixer: silence stays silence, a sound ends, a fast repeat and full-scale game sound stay in range.
    std::vector<int16_t> buf(1024, 0);
    pl.mix(buf.data(), 512);
    for (int16_t v : buf) CHECK(v == 0);
    pl.play(MenuSfx::Move, 0);
    pl.mix(buf.data(), 512);
    for (int16_t v : buf) CHECK(v == 0);
    pl.play(MenuSfx::Confirm, 100);
    size_t heard = 0;
    for (int k = 0; k < 200; k++) {
        std::fill(buf.begin(), buf.end(), 0);
        pl.mix(buf.data(), 512);
        for (size_t i = 0; i < 1024; i += 2) { CHECK(buf[i] == buf[i + 1]); heard += buf[i] != 0; }
    }
    CHECK(heard > 500);
    for (int16_t v : buf) CHECK(v == 0);
    for (int k = 0; k < 400; k++) {
        if (k % 5 == 0) pl.play(MenuSfx(k / 5 % 4), 100);
        std::fill(buf.begin(), buf.end(), int16_t(k & 1 ? 32767 : -32768));
        pl.mix(buf.data(), 512);
    }

    // Damaged files: never a read out of bounds (run with SAN=-fsanitize=address,undefined).
    std::mt19937 rng(98);
    for (int k = 0; k < 3000; k++) {
        std::vector<uint8_t> bad = mlt;
        if (k % 3 == 0) bad.resize(rng() % bad.size());
        for (int j = 0; j < 12 && !bad.empty(); j++) {
            static const size_t kZones[] = {0x10, 0x56220, 0x56F80, 0x57000, 0x7F520, 0x7F630, 0x7F900};
            const size_t at = kZones[rng() % 7] + rng() % 160;
            if (at < bad.size()) bad[at] = uint8_t(rng());
        }
        bad.shrink_to_fit();
        std::vector<int16_t> o;
        for (uint8_t s : kMenuSfxSequence) menusfx::decode(bad.data(), bad.size(), s, o);
    }

    // Settings: every field of a file survives save + load; a healthy file is never "repaired".
    const std::string ini = out + "/t.ini";
    VitaConfig c{};
    c.rightStickCam = 2; c.lButtonRole = 0; c.controlHints = false; c.stickDeadzonePct = 5; c.mergeLit = 0; c.hintsSeenMask = 1;
    CHECK(saveVitaConfig(c, ini.c_str()));
    VitaConfig r = loadVitaConfig(ini.c_str());
    CHECK(!r.repairedWave96 && r.rightStickCam == 2 && r.lButtonRole == 0 && !r.controlHints && r.stickDeadzonePct == 5 && r.mergeLit == 0);

    if (std::string(argv[2]) != "-") {
        std::ofstream(ini, std::ios::binary) << std::ifstream(argv[2], std::ios::binary).rdbuf();
        for (int pass = 0; pass < 2; pass++) {
            r = loadVitaConfig(ini.c_str());
            CHECK(r.repairedWave96 == (pass == 0));
            // The player's settings of the day before (build/config_card_2026-12-19.ini).
            CHECK(r.controlPreset == 1 && r.controlHints && r.rightStickCam == 2 && r.lButtonRole == 1);
            CHECK(r.stickDeadzonePct == 10 && r.diagonalBoost && r.fastSpinDash == 1 && r.skipBootLogos);
            CHECK(r.audioNativeVoice == 1 && r.audioLateWaitMs == 15 && r.eventTest == 0 && r.eventTestId == 15);
            CHECK(r.displayThreadCore0 == 0 && r.menuLang == 1 && r.firstRunDone && r.musicVolume == 70);
        }
    }
    // The same file saved again by Wave 97 after the player corrected the camera, L and the spin dash.
    {
        std::ofstream(ini) << "control_preset = 1\nright_stick_cam = 2\nl_button_role = 0\nstick_deadzone = 5\n"
                              "diagonal_boost = 1\ncontrol_hints = 0\nhints_seen_mask = 15\nfast_spin_dash = 1\n"
                              "skip_boot_logos = 1\naudio_native_voice = 0\naudio_late_wait_ms = 1\nevent_test = 1\n"
                              "event_test_id = 0\nvideo_cores = 1\ndisplay_thread_core0 = 1\nmenu_lang = 1\nfirst_run_done = 1\n";
        for (int pass = 0; pass < 2; pass++) {
            r = loadVitaConfig(ini.c_str());
            CHECK(r.repairedWave96 == (pass == 0) && r.controlPreset == 1 && r.controlHints);
            CHECK(r.rightStickCam == 2 && r.lButtonRole == 0 && r.fastSpinDash == 1 && r.stickDeadzonePct == 10);
            CHECK(r.diagonalBoost && r.skipBootLogos && r.audioNativeVoice == 1 && r.audioLateWaitMs == 15);
            CHECK(r.eventTest == 0 && r.videoCores == 2 && r.displayThreadCore0 == 0 && r.menuLang == 1 && r.firstRunDone);
        }
    }
    std::printf(g_fail ? "W98: %d FAILED\n" : "W98 ALL OK\n", g_fail);
    return g_fail != 0;
}
