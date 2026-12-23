// Compressed disc images read as if they were plain ones, for the web page (tools/web): any part of the disc,
// unpacked on demand, so that the page never needs room for a second copy. Formats: .rvz and .wia
// (GameCube; Dolphin's docs/WiaAndRvz.md), .gcz, .ciso, and plain images.
//
// Built alone, as a library the page calls (no main): disc_open, disc_size, disc_read, disc_error.
#include <bzlib.h>
#include <lzma.h>
#include <zlib.h>
#include <zstd.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#define WEB_EXPORT(name) extern "C" __attribute__((export_name(#name)))
// The packed file itself, read by the page: the count of bytes read (all of them, unless it ends).
extern "C" __attribute__((import_module("env"), import_name("file_read"))) int fileRead(double at, uint8_t* to, uint32_t n);

namespace {

using Bytes = std::vector<uint8_t>;
constexpr uint64_t kGameCubeDisc = 1459978240;

uint32_t be32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint64_t be64(const uint8_t* p) { return uint64_t(be32(p)) << 32 | be32(p + 4); }
uint32_t le32(const uint8_t* p) { return uint32_t(p[3]) << 24 | uint32_t(p[2]) << 16 | uint32_t(p[1]) << 8 | p[0]; }
uint64_t le64(const uint8_t* p) { return uint64_t(le32(p + 4)) << 32 | le32(p); }

std::string g_error;
bool fail(const std::string& why) { return g_error = why, false; }
bool file(uint64_t at, Bytes& to, size_t n) {
    if (n > (1u << 30)) return fail("damaged");
    to.resize(n);
    return (!n || fileRead(double(at), to.data(), uint32_t(n)) == int(n)) || fail("truncated");
}

// The console's filler between files: a generator started from 17 words (WiaAndRvz.md, "junk data").
class Junk {
public:
    void start(const uint8_t* seed, size_t skip) {
        for (size_t i = 0; i < 17; i++) m_w[i] = be32(seed + 4 * i);
        for (size_t i = 17; i < kWords; i++) m_w[i] = m_w[i - 17] << 23 ^ m_w[i - 16] >> 9 ^ m_w[i - 1];
        for (int i = 0; i < 4; i++) step();
        m_at = 0;
        for (; skip >= kBytes; skip -= kBytes) step();
        m_at = skip;
    }
    void fill(uint8_t* to, size_t n) {
        for (; n; n--) {
            if (m_at == kBytes) step(), m_at = 0;
            const uint32_t w = m_w[m_at / 4];
            switch (m_at++ & 3) {
            case 0: *to++ = uint8_t(w >> 24); break;
            case 1: *to++ = uint8_t(w >> 18); break;  // (18, not 16: how the discs were really made)
            case 2: *to++ = uint8_t(w >> 8); break;
            case 3: *to++ = uint8_t(w); break;
            }
        }
    }

private:
    static constexpr size_t kWords = 521, kBytes = kWords * 4;
    void step() {
        for (size_t i = 0; i < 32; i++) m_w[i] ^= m_w[i + kWords - 32];
        for (size_t i = 32; i < kWords; i++) m_w[i] ^= m_w[i - 32];
    }
    uint32_t m_w[kWords];
    size_t m_at = 0;
};

struct Image {
    uint64_t size = 0;
    uint32_t chunk = 0;  // the disc is unpacked by pieces of this size
    virtual ~Image() = default;
    virtual bool unpack(uint64_t index, uint8_t* to, size_t n) = 0;  // piece `index`, `n` bytes long
};

struct Plain : Image {
    bool unpack(uint64_t index, uint8_t* to, size_t n) override { return fileRead(double(index * chunk), to, uint32_t(n)) == int(n) || fail("truncated"); }
};

struct Ciso : Image {
    std::vector<int64_t> where;
    bool open(const Bytes& h) {
        chunk = le32(&h[4]);
        if (chunk < 0x8000 || chunk > (64u << 20) || chunk % 0x8000) return fail("damaged");
        Bytes map;
        if (!file(8, map, 0x7FF8)) return false;
        int64_t at = 0x8000;
        for (uint8_t used : map) where.push_back(used == 1 ? at : -1), at += used == 1 ? chunk : 0;
        size = kGameCubeDisc;
        return true;
    }
    bool unpack(uint64_t index, uint8_t* to, size_t n) override {
        std::memset(to, 0, n);
        if (index >= where.size() || where[index] < 0) return true;
        return fileRead(double(where[index]), to, uint32_t(n)) >= 0 || fail("truncated");  // (the last one may be cut short)
    }
};

struct Gcz : Image {
    Bytes table;
    uint64_t data = 0, packed = 0;
    uint32_t count = 0;
    bool open(const Bytes& h) {
        packed = le64(&h[8]), size = le64(&h[16]), chunk = le32(&h[24]), count = le32(&h[28]);
        if (chunk < 512 || chunk > (64u << 20) || count != (size + chunk - 1) / chunk) return fail("damaged");
        data = 32 + 12ull * count;
        return file(32, table, 8ull * count);
    }
    bool unpack(uint64_t index, uint8_t* to, size_t n) override {
        const uint64_t raw = le64(&table[8 * index]), at = raw & ~(1ull << 63), end = index + 1 < count ? le64(&table[8 * index + 8]) & ~(1ull << 63) : packed;
        Bytes in;
        if (end < at || !file(data + at, in, size_t(end - at))) return fail("damaged");
        if (raw >> 63) return in.size() >= n ? (std::memcpy(to, in.data(), n), true) : fail("damaged");
        Bytes out(chunk);
        uLongf got = chunk;
        if (uncompress(out.data(), &got, in.data(), uLong(in.size())) != Z_OK || got < n) return fail("damaged");
        std::memcpy(to, out.data(), n);
        return true;
    }
};

struct Wia : Image {
    enum { None, Purge, Bzip2, Lzma, Lzma2, Zstd };
    struct Raw { uint64_t start, end; uint32_t group, groups; };
    struct Group { uint64_t at; uint32_t size, unpackedSize; bool compressed; };
    bool rvz = false;
    uint32_t method = 0;
    uint8_t head[0x80], props[8] = {};
    std::vector<Raw> raws;
    std::vector<Group> groups;
    std::unique_ptr<ZSTD_DCtx, size_t (*)(ZSTD_DCtx*)> zstd{ZSTD_createDCtx(), ZSTD_freeDCtx};

    bool open(const Bytes& h) {
        rvz = h[0] == 'R';
        Bytes d;
        const uint32_t discSize = be32(&h[12]);
        size = be64(&h[0x24]);
        if (discSize < 0xDC || discSize > 4096 || !file(0x48, d, discSize)) return fail("damaged");
        if (be32(&d[0]) != 1) return fail("wii");
        method = be32(&d[4]), chunk = be32(&d[12]);
        if (method > Zstd || chunk < 0x8000 || chunk % 0x8000 || chunk > (256u << 20)) return fail("damaged");
        std::memcpy(head, &d[16], 0x80);
        std::memcpy(props, &d[0xD5], 7);
        const uint32_t nRaw = be32(&d[0xB4]), nGroup = be32(&d[0xC4]), each = rvz ? 12 : 8;
        if (nRaw > 4096 || nGroup > (1u << 24)) return fail("damaged");
        Bytes in, t;
        if (!file(be64(&d[0xB8]), in, be32(&d[0xC0])) || !decompress(in, t, 24ull * nRaw)) return false;
        for (uint32_t i = 0; i < nRaw; i++) {
            const uint8_t* p = &t[24 * i];
            const uint64_t at = be64(p);
            raws.push_back({at & ~0x7FFFull, at + be64(p + 8), be32(p + 16), be32(p + 20)});
        }
        if (!file(be64(&d[0xC8]), in, be32(&d[0xD0])) || !decompress(in, t, uint64_t(each) * nGroup)) return false;
        for (uint32_t i = 0; i < nGroup; i++) {
            const uint8_t* p = &t[each * i];
            const uint32_t s = be32(p + 4);
            groups.push_back({4ull * be32(p), rvz ? s & 0x7FFFFFFF : s, rvz ? be32(p + 8) : 0, !rvz || s >> 31});
        }
        return true;
    }
    bool unpack(uint64_t index, uint8_t* to, size_t n) override {
        const uint64_t begin = index * chunk;
        std::memset(to, 0, n);
        Bytes piece;
        for (const Raw& r : raws) {  // (each covers a run of whole pieces, counted from its own start)
            if (r.end <= begin || r.start >= begin + n) continue;
            for (uint64_t k = r.start < begin ? (begin - r.start) / chunk : 0; r.start + k * chunk < std::min<uint64_t>(r.end, begin + n); k++) {
                const uint64_t at = r.start + k * chunk;
                const size_t len = size_t(std::min<uint64_t>(chunk, r.end - at));
                if (k >= r.groups || r.group + k >= groups.size()) return fail("damaged");
                if (!group(groups[size_t(r.group + k)], at, len, piece)) return false;
                const uint64_t from = std::max(at, begin), until = std::min<uint64_t>(at + len, begin + n);
                if (from < until) std::memcpy(to + (from - begin), &piece[size_t(from - at)], size_t(until - from));
            }
        }
        if (begin < 0x80) std::memcpy(to + begin, head + begin, std::min<size_t>(n, size_t(0x80 - begin)));
        return true;
    }

private:
    bool group(const Group& g, uint64_t at, size_t len, Bytes& out) {
        if (!g.size) return out.assign(len, 0), true;
        Bytes in, data;
        if (!file(g.at, in, g.size)) return false;
        const size_t want = g.unpackedSize ? g.unpackedSize : len;
        if (!g.compressed) data.swap(in);
        else if (!decompress(in, data, want)) return false;
        if (data.size() < want) return fail("damaged");
        if (!g.unpackedSize) return out.swap(data), out.resize(len), true;
        // RVZ packing: runs of real bytes, and runs of the console's filler given by its seed
        out.assign(len, 0);
        size_t done = 0;
        for (size_t p = 0; p + 4 <= want;) {
            const uint32_t s = be32(&data[p]), run = s & 0x7FFFFFFF;
            p += 4;
            if (run > len - done) return fail("damaged");
            if (s >> 31) {
                if (want - p < 68) return fail("damaged");
                junk.start(&data[p], size_t((at + done) % 0x8000));
                junk.fill(&out[done], run), p += 68;
            } else {
                if (run > want - p) return fail("damaged");
                std::memcpy(&out[done], &data[p], run), p += run;
            }
            done += run;
        }
        return done == len || fail("damaged");
    }
    bool decompress(const Bytes& in, Bytes& out, uint64_t want) {
        out.assign(size_t(want), 0);
        if (!want) return true;
        switch (method) {
        case None:
            if (in.size() < want) return fail("damaged");
            std::memcpy(out.data(), in.data(), size_t(want));
            return true;
        case Purge:  // (runs of bytes at given places, zeros elsewhere; a SHA-1 ends it)
            for (size_t p = 0; p + 8 + 20 <= in.size();) {
                const uint32_t at = be32(&in[p]), n = be32(&in[p + 4]);
                p += 8;
                if (n > in.size() - p || at > want || n > want - at) return fail("damaged");
                std::memcpy(&out[at], &in[p], n), p += n;
            }
            return true;
        case Bzip2: {
            unsigned n = unsigned(want);
            return (BZ2_bzBuffToBuffDecompress(reinterpret_cast<char*>(out.data()), &n, reinterpret_cast<char*>(const_cast<uint8_t*>(in.data())), unsigned(in.size()), 0, 0) == BZ_OK && n == want) || fail("damaged");
        }
        case Lzma:
        case Lzma2: {
            lzma_options_lzma o{};
            lzma_filter f[2] = {{method == Lzma ? LZMA_FILTER_LZMA1 : LZMA_FILTER_LZMA2, &o}, {LZMA_VLI_UNKNOWN, nullptr}};
            if (method == Lzma) {
                const uint32_t d = props[0];
                if (d >= 9 * 5 * 5) return fail("damaged");
                o.lc = d % 9, o.lp = d / 9 % 5, o.pb = d / 45, o.dict_size = le32(&props[1]);
            } else {
                if (props[0] > 40) return fail("damaged");
                o.dict_size = props[0] == 40 ? UINT32_MAX : (2u | (props[0] & 1)) << (props[0] / 2 + 11);
            }
            o.dict_size = std::max<uint32_t>(LZMA_DICT_SIZE_MIN, uint32_t(std::min<uint64_t>(o.dict_size, std::max<uint64_t>(want, 4096))));
            lzma_stream s = LZMA_STREAM_INIT;
            if (lzma_raw_decoder(&s, f) != LZMA_OK) return fail("damaged");
            s.next_in = in.data(), s.avail_in = in.size(), s.next_out = out.data(), s.avail_out = out.size();
            const lzma_ret r = lzma_code(&s, LZMA_FINISH);
            const bool ok = !s.avail_out && (r == LZMA_OK || r == LZMA_STREAM_END || r == LZMA_BUF_ERROR);
            lzma_end(&s);
            return ok || fail("damaged");
        }
        case Zstd: {
            const size_t n = ZSTD_decompressDCtx(zstd.get(), out.data(), out.size(), in.data(), in.size());
            return (!ZSTD_isError(n) && n == want) || fail("damaged");
        }
        }
        return fail("damaged");
    }
    Junk junk;
};

std::unique_ptr<Image> g_image;
struct Piece { uint64_t index = UINT64_MAX, used = 0; Bytes data; };
Piece g_pieces[8];
uint64_t g_clock = 0;
Bytes g_buffer;

}  // namespace

// 1 when the page's file (`size` bytes long) is a disc image this can read, else 0 and disc_error says why:
// "unknown" (not an image), "wii", "damaged", "truncated".
WEB_EXPORT(disc_open) int disc_open(double size) {
    g_error.clear(), g_image.reset();
    for (Piece& p : g_pieces) p = {};
    Bytes h;
    if (size < 0x8000 || !file(0, h, 0x48)) return fail("unknown");
    if (!std::memcmp(h.data(), "RVZ\1", 4) || !std::memcmp(h.data(), "WIA\1", 4)) {
        auto w = std::make_unique<Wia>();
        if (!w->open(h)) return 0;
        g_image = std::move(w);
    } else if (le32(h.data()) == 0xB10BC001) {
        auto g = std::make_unique<Gcz>();
        if (!g->open(h)) return 0;
        g_image = std::move(g);
    } else if (!std::memcmp(h.data(), "CISO", 4)) {
        auto c = std::make_unique<Ciso>();
        if (!c->open(h)) return 0;
        g_image = std::move(c);
    } else if (be32(&h[0x1C]) == 0xC2339F3D) {
        g_image = std::make_unique<Plain>();
        g_image->size = uint64_t(size), g_image->chunk = 1 << 20;
    } else return fail(be32(&h[0x18]) == 0x5D1C9EA3 ? "wii" : "unknown");
    return 1;
}
WEB_EXPORT(disc_size) double disc_size() { return g_image ? double(g_image->size) : 0; }
WEB_EXPORT(disc_error) const char* disc_error() { return g_error.c_str(); }
// Where disc_read puts what it reads: room for `n` bytes.
WEB_EXPORT(disc_buffer) uint8_t* disc_buffer(uint32_t n) { return g_buffer.resize(std::max<size_t>(n, g_buffer.size())), g_buffer.data(); }
// Reads the plain disc into disc_buffer: the count (less than `n` only at the end), or -1.
WEB_EXPORT(disc_read) int disc_read(double at, uint32_t n) {
    if (!g_image || n > g_buffer.size()) return -1;
    uint64_t pos = uint64_t(at);
    if (pos >= g_image->size) return 0;
    n = uint32_t(std::min<uint64_t>(n, g_image->size - pos));
    for (uint32_t done = 0; done < n;) {
        const uint64_t index = pos / g_image->chunk;
        Piece* p = std::find_if(std::begin(g_pieces), std::end(g_pieces), [&](const Piece& x) { return x.index == index; });
        if (p == std::end(g_pieces)) {
            // (a few pieces are kept; fewer when they are big)
            p = std::min_element(std::begin(g_pieces), std::begin(g_pieces) + (g_image->chunk > (2u << 20) ? 2 : 8), [](const Piece& a, const Piece& b) { return a.used < b.used; });
            p->index = UINT64_MAX;
            p->data.resize(size_t(std::min<uint64_t>(g_image->chunk, g_image->size - index * g_image->chunk)));
            if (!g_image->unpack(index, p->data.data(), p->data.size())) return -1;
            p->index = index;
        }
        p->used = ++g_clock;
        const size_t from = size_t(pos - index * g_image->chunk), k = std::min<size_t>(n - done, p->data.size() - from);
        std::memcpy(g_buffer.data() + done, p->data.data() + from, k);
        done += uint32_t(k), pos += k;
    }
    return int(n);
}
