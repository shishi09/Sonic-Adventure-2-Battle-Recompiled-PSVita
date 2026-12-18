// Wave 60 differential test of "integer registers as C++ locals" (src/recompiler/emit.cpp, gpr::).
// Every main.dol function is run alone from random states twice: once as the reference translation
// (c.r[] everywhere) and once with locals. Callees are played by h_tcall the same way for both:
// EABI callees clobber the volatile registers (r0, r3-r12, f0-f13, cr0/1/5-7, ctr, xer, lr) with the
// same pseudo-random values and keep the rest; the _savegpr/_restgpr helpers do their real work; and
// a callee the analysis says reads (rr) or returns modified (wr) a callee-saved register has those
// values logged / overwritten. The two runs must log the same events (calls with their arguments,
// hardware accesses) and end with the same registers and memory - except the stack slots of the
// saves the new code drops (h_elide). Usage: see run.sh.
#include <csetjmp>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>
#include <string>
#include <vector>

#define rt rt_main
#include "runtime/ctx.h"
#undef rt
#include "api.h"

extern "C" {
void old_set_mem(unsigned char*);
unsigned old_count();
void old_run(unsigned, void*);
unsigned old_ctx_size();
void new_set_mem(unsigned char*);
unsigned new_count();
void new_run(unsigned, void*);
unsigned new_ctx_size();
}

using Ctx = rt_main::Ctx;
using u8 = std::uint8_t;
using u32 = std::uint32_t;
using u64 = std::uint64_t;
static constexpr size_t kMem = 0x02000000;

struct Abi {
    u32 addr = 0, rr = 0, wr = 0;
    char helper = 0;
    u32 k = 0;
};
static std::vector<Abi> g_abi;
static std::map<u32, size_t> g_index;

struct Event {
    u32 kind, a, b;
    std::vector<u32> regs;
    bool operator==(const Event& o) const { return kind == o.kind && a == o.a && b == o.b && regs == o.regs; }
};
struct Side {
    std::vector<Event> log;
    std::set<u32> elided;
    u32 polls = 0, calls = 0, counter = 0, mmioReads = 0;
    u8* mem = nullptr;
};
static Side g_side[2];
static jmp_buf g_jmp;
static int g_code = 0;
static u64 g_seed = 0;
static unsigned g_curIdx = 0;
static int g_curSeed = 0, g_curSide = 0;

static u64 mix(u64 x) {
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}
static u8* hp(u8* m, u32 a) { return m + ((a >> 28) == 0xE ? (0x01800000u | (a & 0x3FFF)) : (a & (kMem - 1))); }
static u32 rd(u8* m, u32 a) {
    const u8* p = hp(m, a);
    return u32(p[0]) << 24 | u32(p[1]) << 16 | u32(p[2]) << 8 | p[3];
}
static void wr(u8* m, u32 a, u32 v) {
    u8* p = hp(m, a);
    p[0] = u8(v >> 24); p[1] = u8(v >> 16); p[2] = u8(v >> 8); p[3] = u8(v);
}
static u32 crPacked(const Ctx& c) {
    u32 v = 0;
    for (int i = 0; i < 8; i++) v |= u32(c.cr[i] & 0xF) << (28 - 4 * i);
    return v;
}

extern "C" {
void h_mmio_wr(int side, unsigned a, unsigned v, int size) { g_side[side].log.push_back({4, a, v, {u32(size)}}); }
unsigned h_mmio_rd(int side, unsigned a, int size) {
    Side& S = g_side[side];
    S.log.push_back({3, a, u32(size), {}});
    return u32(mix(g_seed ^ (u64(a) << 20) ^ S.mmioReads++));
}
void h_poll(int side) {
    if (++g_side[side].polls > 20000) h_abort(side, 1);
}
[[noreturn]] void h_abort(int, int code) {
    g_code = code;
    longjmp(g_jmp, 1);
}
void h_note(int side, unsigned kind, unsigned a, unsigned b) { g_side[side].log.push_back({kind, a, b, {}}); }
unsigned h_counter(int side) { return ++g_side[side].counter * 1000u; }
void h_elide(int side, unsigned ea, unsigned v) {
    g_side[side].elided.insert(ea & ~3u);
    // GPR_TEST_ELIDE_COPY=1: store the value anyway, to tell a wild read of the slot from a register bug
    if (std::getenv("GPR_TEST_ELIDE_COPY")) wr(g_side[side].mem, ea, v);
}

void h_tcall(int side, void* ctxp, unsigned addr, int indirect) {
    Side& S = g_side[side];
    Ctx& c = *static_cast<Ctx*>(ctxp);
    if (++S.calls > 3000) h_abort(side, 1);
    Event e{indirect ? 2u : 1u, addr, 0, {}};
    // GPR_TEST_IGNORE_LR=1 (Wave 64 play build test): the return address a call passes is not compared
    static const bool ignoreLr = std::getenv("GPR_TEST_IGNORE_LR") != nullptr;
    e.regs = {c.r[1], c.r[2], c.r[13], ignoreLr ? 0u : c.lr, crPacked(c)};
    for (int r = 3; r <= 10; r++) e.regs.push_back(c.r[r]);
    for (int f = 1; f <= 8; f++) {
        u64 b;
        std::memcpy(&b, &c.f[f], 8);
        e.regs.push_back(u32(b >> 32));
        e.regs.push_back(u32(b));
    }
    const Abi* ab = nullptr;
    if (!indirect) {
        auto it = g_index.find(addr);
        if (it != g_index.end()) ab = &g_abi[it->second];
    }
    if (ab && ab->helper) {  // _savegpr_K / _restgpr_K: their real effect
        for (u32 n = ab->k; n < 32; n++) {
            const u32 a = c.r[11] - 4u * (32u - n);
            if (ab->helper == 'S') wr(S.mem, a, c.r[n]);
            else c.r[n] = rd(S.mem, a);
        }
        S.log.push_back(e);
        return;
    }
    if (ab)
        for (u32 r = 0; r < 32; r++)
            if ((ab->rr >> r & 1u) && r != 1) e.regs.push_back(c.r[r]);
    S.log.push_back(std::move(e));
    u64 h = mix(g_seed ^ (u64(S.calls) << 32) ^ addr);
    auto next = [&]() { h = mix(h); return u32(h); };
    if ((c.r[3] >> 25) == 0x40u) wr(S.mem, c.r[3] & ~3u, next());  // a callee writing through its argument
    c.r[0] = next();
    for (int r = 3; r <= 12; r++) c.r[r] = next();
    for (int f = 0; f <= 13; f++) {
        c.f[f] = double(int(next() & 0xFFFF) - 0x8000) / 64.0;
        c.ps1[f] = float(int(next() & 0xFFFF) - 0x8000) / 64.0f;
    }
    for (int k : {0, 1, 5, 6, 7}) c.cr[k] = u8(next() & 0xF);
    c.ctr = next();
    c.ca = next() & 1u;
    c.lr = next();
    if (ab) {
        for (u32 r = 2; r < 32; r++)
            if (ab->wr >> r & 1u)  // (r2/r13, the SDA bases, stay MEM1 pointers as in the game: Wave 64's
                c.r[r] = (r == 2u || r == 13u) ? 0x80400000u + (next() & 0x001FFFF0u) : next();  // unchecked accesses rely on it)
        if (ab->wr & 2u) c.r[1] = 0x80C00000u + (next() & 0x000FFFF0u);
    }
}
}  // extern "C"

static void randomCtx(Ctx& c, u64 seed) {
    std::memset(static_cast<void*>(&c), 0, sizeof c);
    u64 h = seed;
    auto next = [&]() { h = mix(h); return u32(h); };
    for (int r = 0; r < 32; r++) {
        const u32 v = next();
        switch (v % 3) {
        case 0: c.r[r] = next() & 0xFF; break;
        case 1: c.r[r] = 0x80000000u | (next() & 0x017FFFFCu); break;
        default: c.r[r] = next(); break;
        }
    }
    c.r[1] = 0x80E00000u + (next() & 0x000FFFF0u);
    c.r[2] = 0x80400000u + (next() & 0x000FFFF0u);
    c.r[13] = 0x80500000u + (next() & 0x000FFFF0u);
    for (int f = 0; f < 32; f++) {
        c.f[f] = double(int(next() & 0xFFFFF) - 0x80000) / 256.0;
        c.ps1[f] = float(int(next() & 0xFFFF) - 0x8000) / 256.0f;
    }
    for (int k = 0; k < 8; k++) c.cr[k] = u8(next() & 0xF);
    c.lr = next();
    c.ctr = next() & 0xFF;
    c.ca = next() & 1u;
    c.msr = 0x8000;
    if ((next() & 7u) == 0) c.gqr[next() & 7u] = 0x00040004u;  // sometimes a quantized GQR
}

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: gpr_test gpr_abi.tsv [seeds=3] [first=0] [count=all]\n");
        return 2;
    }
    const int seeds = argc > 2 ? std::atoi(argv[2]) : 3;
    if (old_ctx_size() != sizeof(Ctx) || new_ctx_size() != sizeof(Ctx)) {
        std::fprintf(stderr, "Ctx layout differs\n");
        return 2;
    }
    if (std::FILE* f = std::fopen(argv[1], "r")) {
        char line[256];
        while (std::fgets(line, sizeof line, f)) {
            if (line[0] == '#') continue;
            Abi a;
            char h[8] = {0};
            if (std::sscanf(line, "%x %x %x %7s %u", &a.addr, &a.rr, &a.wr, h, &a.k) >= 4) {
                a.helper = (h[0] == 'S' || h[0] == 'R') ? h[0] : 0;
                g_index[a.addr] = g_abi.size();
                g_abi.push_back(a);
            }
        }
        std::fclose(f);
    }
    const unsigned n = old_count();
    if (n != new_count() || n != g_abi.size()) {
        std::fprintf(stderr, "function counts differ: old %u new %u abi %zu\n", n, new_count(), g_abi.size());
        return 2;
    }
    const unsigned first = argc > 3 ? unsigned(std::atoi(argv[3])) : 0u;
    const unsigned count = argc > 4 ? unsigned(std::atoi(argv[4])) : n;
    // +64: a word access at the very top of the 32 MiB window reads a few bytes past it
    std::vector<u8> pristine(kMem + 64), memA(kMem + 64), memB(kMem + 64);
    std::signal(SIGSEGV, [](int) {
        std::fprintf(stderr, "crash in function index %u (%08X) seed %d side %d\n", g_curIdx, g_abi[g_curIdx].addr, g_curSeed, g_curSide);
        std::_Exit(3);
    });
    std::signal(SIGBUS, [](int) { std::fprintf(stderr, "bus error in function index %u\n", g_curIdx); std::_Exit(3); });
    {
        u64 h = 12345;
        for (size_t i = 0; i < kMem; i += 4) {
            h = mix(h);
            u32 v;
            switch (h % 4) {
            case 0: v = 0x80000000u | (u32(h >> 8) & 0x017FFFFCu); break;
            case 1: v = u32(h >> 40) & 0xFFFF; break;
            case 2: v = 0x3F800000u + (u32(h >> 20) & 0x00FFFFFFu); break;
            default: v = u32(h >> 32); break;
            }
            wr(pristine.data(), 0x80000000u + u32(i), v);
        }
    }
    old_set_mem(memA.data());
    new_set_mem(memB.data());
    g_side[0].mem = memA.data();
    g_side[1].mem = memB.data();
    size_t tests = 0, normal = 0, aborted = 0, bad = 0, elidedTests = 0;
    std::set<u32> badFns;
    for (unsigned idx = first; idx < n && idx < first + count; idx++) {
        for (int s = 0; s < seeds; s++) {
            g_seed = mix((u64(idx) << 16) ^ u64(s) ^ 0xC0FFEEull);
            std::memcpy(memA.data(), pristine.data(), kMem);
            std::memcpy(memB.data(), pristine.data(), kMem);
            Ctx ca, cb;
            randomCtx(ca, g_seed);
            std::memcpy(static_cast<void*>(&cb), &ca, sizeof ca);
            int code[2];
            for (int side = 0; side < 2; side++) {
                g_side[side].log.clear();
                g_side[side].elided.clear();
                g_side[side].polls = g_side[side].calls = g_side[side].counter = g_side[side].mmioReads = 0;
            }
            g_curIdx = idx;
            g_curSeed = s;
            g_curSide = 0;
            if (!setjmp(g_jmp)) { old_run(idx, &ca); code[0] = 0; } else code[0] = g_code;
            g_curSide = 1;
            if (!setjmp(g_jmp)) { new_run(idx, &cb); code[1] = 0; } else code[1] = g_code;
            tests++;
            std::string why;
            if (code[0] != code[1]) why = "different end (" + std::to_string(code[0]) + " vs " + std::to_string(code[1]) + ")";
            else if (g_side[0].log.size() != g_side[1].log.size()) why = "event count " + std::to_string(g_side[0].log.size()) + " vs " + std::to_string(g_side[1].log.size());
            else {
                for (size_t i = 0; i < g_side[0].log.size() && why.empty(); i++)
                    if (!(g_side[0].log[i] == g_side[1].log[i])) {
                        const Event& x = g_side[0].log[i];
                        const Event& y = g_side[1].log[i];
                        char b[256];
                        std::snprintf(b, sizeof b, "event %zu: kind %u/%u addr %08X/%08X", i, x.kind, y.kind, x.a, y.a);
                        why = b;
                        if (std::getenv("GPR_TEST_ALLDIFF")) {
                            for (size_t j = (i > 6 ? i - 6 : 0); j <= i; j++) {
                                const Event& p = g_side[0].log[j];
                                const Event& q = g_side[1].log[j];
                                std::printf("  ev %zu: %u %08X %08X | %u %08X %08X", j, p.kind, p.a, p.b, q.kind, q.a, q.b);
                                for (size_t r = 0; r < p.regs.size() && r < 13; r++) std::printf(" %08X/%08X", p.regs[r], q.regs[r]);
                                std::printf("\n");
                            }
                        }
                        for (size_t r = 0; r < x.regs.size() && r < y.regs.size(); r++)
                            if (x.regs[r] != y.regs[r]) {
                                std::snprintf(b, sizeof b, " reg#%zu %08X/%08X", r, x.regs[r], y.regs[r]);
                                why += b;
                                break;
                            }
                    }
            }
            if (why.empty() && code[0] == 0 && std::memcmp(&ca, &cb, sizeof ca) != 0) {
                char b[160];
                why = "registers:";
                for (int r = 0; r < 32; r++)
                    if (ca.r[r] != cb.r[r]) { std::snprintf(b, sizeof b, " r%d %08X/%08X", r, ca.r[r], cb.r[r]); why += b; }
                if (why == "registers:") why += " (non-GPR state)";
            }
            if (why.empty() && std::memcmp(memA.data(), memB.data(), kMem) != 0) {
                for (size_t i = 0; i < kMem; i += 4) {
                    if (std::memcmp(&memA[i], &memB[i], 4) == 0) continue;
                    const u32 ga = 0x80000000u + u32(i);
                    if (g_side[1].elided.count(ga) || g_side[1].elided.count(ga | 0x40000000u)) continue;
                    char b[96];
                    std::snprintf(b, sizeof b, "memory %08X: %08X / %08X", ga, rd(memA.data(), ga), rd(memB.data(), ga));
                    if (why.empty()) why = b;
                    if (!std::getenv("GPR_TEST_ALLDIFF")) break;
                    std::printf("  diff %s (pristine %08X)\n", b, rd(pristine.data(), ga));
                }
            }
            if (!g_side[1].elided.empty()) elidedTests++;
            if (code[0] == 0) normal++; else aborted++;
            if (!why.empty()) {
                bad++;
                if (badFns.insert(g_abi[idx].addr).second || badFns.size() < 40)
                    std::printf("MISMATCH %08X seed %d: %s\n", g_abi[idx].addr, s, why.c_str());
            }
        }
        if ((idx & 255u) == 0u) {
            std::fprintf(stderr, "  %u/%u functions, %zu mismatches so far\n", idx, n, bad);
        }
    }
    std::printf("tests %zu (returned %zu, stopped %zu), with dropped saves %zu, mismatches %zu in %zu functions\n",
                tests, normal, aborted, elidedTests, bad, badFns.size());
    return bad ? 1 : 0;
}
