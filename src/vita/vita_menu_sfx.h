#pragma once
// Wave 98: the game's own menu sounds, for the SELECT + L menu and the welcome screen.
// They are read from the player's disc image (menu.mlt) at boot: nothing from the game is in the source
// or the VPK. Played by the audio thread on top of the game's sound, so they also work while the game
// loads, plays a cutscene or has not started yet.
// Platform-independent: tools/vita/tests/test_w98.cpp runs this same code on the Mac.
//
// How the game finds a menu sound (main.dol 0x8006B978, id 0x8000 + n): sequence n of bank 0 of the .mlt,
// a one-note MIDI track; its program gives the sample and the key. 0x8013DF4C plays it at
// 44100 * 2^((note - key) / 12) Hz (constant 90316.8 = 65536 * 44100 / 32000).

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace rt {

// What advertiseD.rel (the game's menus) plays: 0x8000 on a direction, 0x8001 on A, 0x8009 on B,
// 0x800A when the cursor is at its end or the choice is refused.
enum class MenuSfx : uint8_t { Move = 0, Confirm, Cancel, Deny, Count };
inline constexpr int kMenuSfxCount = int(MenuSfx::Count);
inline constexpr uint8_t kMenuSfxSequence[kMenuSfxCount] = {0x00, 0x01, 0x09, 0x0A};

namespace menusfx {

inline uint32_t be32(const uint8_t* p) {
    return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
}

struct Bank {
    const uint8_t* d = nullptr;
    size_t n = 0;
    bool ok(size_t at, size_t len) const { return at <= n && len <= n - at; }
    uint32_t u32(size_t at) const { return ok(at, 4) ? be32(d + at) : 0xFFFFFFFFu; }
    bool tag(size_t at, const char* t) const { return ok(at, 16) && std::memcmp(d + at, t, 8) == 0; }
};

struct Note {
    int program = -1, note = -1, velocity = 0, volume = 127;
};

// First note of a one-track MIDI sequence.
inline bool firstNote(const uint8_t* p, size_t n, Note& out) {
    size_t i = 0;
    while (i + 8 <= n && std::memcmp(p + i, "MTrk", 4) != 0) ++i;
    if (i + 8 > n) return false;
    i += 8;
    uint8_t status = 0;
    while (i < n) {
        while (i < n && (p[i] & 0x80u)) ++i;  // delta time, not needed
        if (++i >= n) return false;
        if (p[i] & 0x80u) status = p[i++];
        if (status == 0xFFu) {
            if (i + 2 > n || p[i] == 0x2Fu) return false;
            i += 2u + p[i + 1];
            continue;
        }
        const uint8_t kind = status & 0xF0u;
        const size_t len = (kind == 0xC0u || kind == 0xD0u) ? 1 : 2;
        if (kind < 0x80u || kind == 0xF0u || i + len > n) return false;
        if (kind == 0xC0u) out.program = p[i];
        if (kind == 0xB0u && p[i] == 7u) out.volume = p[i + 1];
        if (kind == 0x90u && p[i + 1] != 0u) {
            out.note = p[i];
            out.velocity = p[i + 1];
            return out.program >= 0;
        }
        i += len;
    }
    return false;
}

// GameCube DSP ADPCM: 8-byte frames, one header byte (predictor, scale) then 14 samples.
inline bool decodeAdpcm(const Bank& b, size_t header, size_t data, std::vector<int16_t>& out) {
    if (!b.ok(header, 0x50)) return false;
    const uint32_t samples = b.u32(header);
    if (samples == 0u || samples > 400000u) return false;
    if (!b.ok(data, (size_t(samples) + 13u) / 14u * 8u)) return false;
    int coef[16];
    for (int i = 0; i < 16; i++) coef[i] = int16_t(b.d[header + 0x1C + i * 2] << 8 | b.d[header + 0x1D + i * 2]);
    out.resize(samples);
    int h1 = 0, h2 = 0;
    for (uint32_t s = 0; s < samples; s++) {
        const uint8_t* const f = b.d + data + size_t(s / 14u) * 8u;
        const int pred = (f[0] >> 4) & 7, scale = 1 << (f[0] & 15);
        const uint32_t k = s % 14u;
        const uint8_t by = f[1 + k / 2];
        int nib = (k & 1u) ? (by & 15) : (by >> 4);
        if (nib > 7) nib -= 16;
        const int64_t v = (int64_t(nib * scale) * 2048 + 1024 + int64_t(coef[pred * 2]) * h1 + int64_t(coef[pred * 2 + 1]) * h2) >> 11;
        h2 = h1;
        h1 = int(std::clamp<int64_t>(v, -32768, 32767));
        out[s] = int16_t(h1);
    }
    return true;
}

// Sequence `seq` of bank 0 as 32 kHz mono, at the pitch the game plays it. False if the file differs.
inline bool decode(const uint8_t* mlt, size_t size, int seq, std::vector<int16_t>& out32k) {
    const Bank b{mlt, size};
    if (!b.tag(0, "gcaxMLT ") || !b.tag(0x10, "gcaxMLTM")) return false;
    size_t mpb = 0, msb = 0;
    const uint32_t entries = std::min<uint32_t>(b.u32(0x1C) / 16u, 64u);
    for (uint32_t i = 0; i < entries; i++) {
        const size_t e = 0x20 + size_t(i) * 16u;
        if (!b.ok(e, 16)) return false;
        if (b.d[e + 4] != 0) continue;  // bank number
        const size_t at = size_t(b.u32(e + 8)) + 0x20;
        if (b.tag(at, "gcaxMPB ")) mpb = at;
        if (b.tag(at, "gcaxMSB ")) msb = at;
    }
    if (!mpb || !msb || !b.tag(mpb + 0x10, "gcaxMPBW")) return false;

    const size_t seqBase = msb + 0x10;
    const uint32_t se = b.u32(seqBase + size_t(seq) * 4u);
    if (int(se >> 24) != seq) return false;
    const size_t sq = seqBase + (se & 0xFFFFFFu);
    if (!b.tag(sq, "gcaxMSBM") || !b.ok(sq + 16, b.u32(sq + 12))) return false;
    Note nt;
    if (!firstNote(b.d + sq + 16, b.u32(sq + 12), nt)) return false;

    const size_t wave = mpb + 0x20;
    const size_t mpbp = wave + b.u32(mpb + 0x1C);  // block sizes leave out their own 16-byte header
    if (!b.tag(mpbp, "gcaxMPBP")) return false;
    const size_t p = mpbp + 0x10;
    if (!b.ok(p, 16) || nt.program > b.d[p + 8]) return false;
    const size_t prog = p + (b.u32(p + 8) & 0xFFFFFFu) + size_t(nt.program) * 4u;
    const size_t layer = p + (b.u32(prog) & 0xFFFFFFu);
    const size_t split = p + (b.u32(layer) & 0xFFFFFFu);
    if (!b.ok(prog, 4) || !b.ok(layer, 4) || !b.ok(split, 16)) return false;
    const uint32_t sample = b.u32(split);
    if (sample > b.d[p]) return false;
    const int key = b.d[split + 0x0C], fine = int8_t(b.d[split + 0x0D]);

    const size_t header = p + 0x20 + size_t(sample) * 0x50u;
    if (!b.ok(header, 0x50)) return false;
    std::vector<int16_t> raw;
    if (!decodeAdpcm(b, header, wave + b.u32(header + 0x4C), raw)) return false;

    const double step = 44100.0 / 32000.0 * std::pow(2.0, (nt.note - key + fine / 128.0) / 12.0);
    const double gain = double(nt.velocity) / 127.0 * double(nt.volume) / 127.0;
    const int last = int(raw.size()) - 1;
    const size_t frames = std::min<size_t>(size_t(double(raw.size()) / step), 64000u);  // 2 s: the note length
    out32k.resize(frames);
    auto at = [&](int i) { return i < 0 || i > last ? 0.0 : double(raw[size_t(i)]); };
    for (size_t i = 0; i < frames; i++) {
        const double x = double(i) * step;
        const int k = int(x);
        const double t = x - k, a = at(k - 1), q = at(k), c = at(k + 1), e = at(k + 2);
        const double v = q + 0.5 * t * (c - a + t * (2 * a - 5 * q + 4 * c - e + t * (3 * (q - c) + e - a)));
        out32k[i] = int16_t(std::clamp(v * gain, -32768.0, 32767.0));
    }
    const size_t ramp = std::min<size_t>(64, frames);
    for (size_t i = 0; i < ramp; i++) out32k[frames - 1 - i] = int16_t(int(out32k[frames - 1 - i]) * int(i) / int(ramp));
    return frames > 0;
}

// A file of the disc image, by name (file table of the GameCube disc header).
inline bool readDiscFile(const char* iso, const char* name, std::vector<uint8_t>& out, size_t maxSize) {
    std::FILE* f = std::fopen(iso, "rb");
    if (!f) return false;
    bool done = false;
    uint8_t h[8];
    std::vector<uint8_t> fst;
    if (std::fseek(f, 0x424, SEEK_SET) == 0 && std::fread(h, 1, 8, f) == 8) {
        const uint32_t at = be32(h), size = be32(h + 4);
        if (size >= 12u && size <= (4u << 20) && std::fseek(f, long(at), SEEK_SET) == 0) {
            fst.resize(size);
            if (std::fread(fst.data(), 1, size, f) != size) fst.clear();
        }
    }
    if (!fst.empty()) {
        const uint32_t count = be32(&fst[8]);
        const size_t names = size_t(count) * 12u;
        const size_t len = std::strlen(name);
        for (uint32_t i = 1; i < count && names < fst.size(); i++) {
            const uint8_t* const e = &fst[size_t(i) * 12u];
            const size_t s = names + (be32(e) & 0xFFFFFFu);
            if (e[0] != 0 || s + len >= fst.size() || fst[s + len] != 0) continue;
            bool same = true;
            for (size_t k = 0; k < len && same; k++) same = std::tolower(fst[s + k]) == std::tolower(uint8_t(name[k]));
            if (!same) continue;
            const uint32_t size = be32(e + 8);
            if (size > 0u && size <= maxSize && std::fseek(f, long(be32(e + 4)), SEEK_SET) == 0) {
                out.resize(size);
                done = std::fread(out.data(), 1, size, f) == size;
            }
            break;
        }
    }
    std::fclose(f);
    return done;
}

}  // namespace menusfx

// load() before the audio thread starts; play() from any thread; mix() from the audio thread only.
class MenuSfxPlayer {
public:
    // Number of sounds ready (0 without the disc: the menu is then silent, as before).
    int load(const uint8_t* mlt, size_t size) {
        int n = 0;
        for (int i = 0; i < kMenuSfxCount; i++) {
            if (menusfx::decode(mlt, size, kMenuSfxSequence[i], m_pcm[i])) n++;
            else m_pcm[i].clear();
        }
        return n;
    }

    void play(MenuSfx id, int volumePct) {
        const uint32_t v = uint32_t(std::clamp(volumePct, 0, 100));
        uint32_t old = m_request.load(std::memory_order_relaxed);
        while (!m_request.compare_exchange_weak(old, ((old >> 16) + 1u) << 16 | v << 8 | uint32_t(id),
                                                std::memory_order_release, std::memory_order_relaxed)) {
        }
    }

    void mix(int16_t* stereo, uint32_t frames) {
        const uint32_t r = m_request.load(std::memory_order_acquire);
        if (r != m_seen) {
            m_seen = r;
            start(r & 0xFFu, int((r >> 8) & 0xFFu));
        }
        for (Voice& v : m_voices) {
            if (v.id < 0) continue;
            const std::vector<int16_t>& pcm = m_pcm[v.id];
            for (uint32_t i = 0; i < frames; i++) {
                if (v.pos >= pcm.size() || v.fade == 0) {
                    v.id = -1;
                    break;
                }
                int s = int(pcm[v.pos++]) * v.gain >> 15;
                if (v.fade > 0) s = s * --v.fade / kFade;
                for (int ch = 0; ch < 2; ch++) {
                    int16_t& o = stereo[i * 2 + uint32_t(ch)];
                    o = int16_t(std::clamp(int(o) + s, -32768, 32767));
                }
            }
        }
    }

    const std::vector<int16_t>& pcm(MenuSfx id) const { return m_pcm[int(id)]; }

private:
    static constexpr int kFade = 96;          // 3 ms, for a sound cut by the next one
    static constexpr int kCentre = 23170;     // -3 dB on each side: a centred sound
    struct Voice {
        int id = -1;
        size_t pos = 0;
        int gain = 0;
        int fade = -1;  // -1 = plays normally, else samples left
    };

    void start(uint32_t id, int volumePct) {
        if (id >= uint32_t(kMenuSfxCount) || m_pcm[id].empty() || volumePct == 0) return;
        Voice* slot = nullptr;
        for (Voice& v : m_voices) {
            if (v.id == int(id) && v.fade < 0) v.fade = kFade;  // same sound again: it starts over
            if (v.id < 0 && !slot) slot = &v;
        }
        if (!slot) slot = &*std::max_element(m_voices, m_voices + 4, [](const Voice& a, const Voice& b) { return a.pos < b.pos; });
        *slot = Voice{int(id), 0, kCentre * volumePct / 100, -1};
    }

    std::vector<int16_t> m_pcm[kMenuSfxCount];
    Voice m_voices[4];
    std::atomic<uint32_t> m_request{0};
    uint32_t m_seen = 0;
};

}  // namespace rt
