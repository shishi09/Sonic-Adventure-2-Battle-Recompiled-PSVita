#include "recompiler/emit.h"

#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <map>
#include <set>

namespace sa2rc {

namespace {

std::string fmt(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    const int n = std::vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    if (n < int(sizeof buf)) return std::string(buf, n > 0 ? size_t(n) : 0);
    std::string s(size_t(n) + 1, '\0');
    va_start(ap, f);
    std::vsnprintf(s.data(), s.size(), f, ap);
    va_end(ap);
    s.resize(size_t(n));
    return s;
}

std::string hex(u32 v) { return fmt("0x%Xu", v); }

u32 maskOf(u32 mb, u32 me) {
    const u32 m1 = 0xFFFFFFFFu >> mb;
    const u32 m2 = me == 31 ? 0xFFFFFFFFu : ~(0xFFFFFFFFu >> (me + 1));
    return mb <= me ? (m1 & m2) : (m1 | m2);
}

bool isUncond(u32 bo) { return (bo & 0x14) == 0x14; }

struct Unsupported {
    std::string what;
};

// ---- Wave 60: PPC integer registers as C++ locals (Vita, main.dol) ----------------------------------
// r14..r31 are callee-saved in the PowerPC EABI: a callee may only read them to save them and must
// give them back unchanged. So inside a translated function they can live in C++ locals (_rN) that
// the C++ compiler keeps in ARM registers across calls, instead of c.r[N] stored before and
// reloaded after every call. c.r[N] then keeps the value it had at entry (the caller's), which is
// also exactly what the prologue saves and the epilogue restores: those stack save/restore pairs
// (stmw/lmw, stw/lwz to r1) are dropped, the restore becoming `_rN = c.r[N]`.
// Functions that do not follow the EABI (the _savegpr/_restgpr helpers, OS context code, code that
// continues another function) are found by an interprocedural analysis: per function, the
// registers it may read while they still hold the caller's value (rr) and those it may return
// modified (wr). Around a direct call to such a function the caller writes its locals back before
// and reloads them after, so the guest state stays exact. r1/r2/r13 become read-only-style locals
// whose writes also go to c.r (write-through), since every callee reads r1 at entry.
namespace gpr {

constexpr u32 kTrack = 0xFFFFC000u | (1u << 2) | (1u << 13);  // incoming-value tracking
constexpr u32 kLocal = 0xFFFFC000u;                            // r14..r31: lazily synced locals
constexpr u32 kWt = (1u << 1) | (1u << 2) | (1u << 13);       // r1, r2, r13: written-through locals
constexpr u32 kVolatile = 0x00001FF9u;                         // r0, r3..r12

struct Insn {
    u32 use = 0, def = 0;
    bool bad = false;       // not modelled: the function keeps c.r[] everywhere
    bool load = false, store = false, intData = false, multi = false, update = false, indexed = false;
    int base = -1;          // base register of a memory access (-1: none / absolute)
    s32 disp = 0;
    u32 size = 0;           // bytes accessed (lmw/stmw: all registers)
    u32 data = 0;           // first GPR loaded/stored (intData)
};

Insn decode(u32 w) {
    Insn g;
    const u32 op = w >> 26, d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20);
    auto U = [&](u32 r) { g.use |= 1u << r; };
    auto Df = [&](u32 r) { g.def |= 1u << r; };
    auto mem = [&](bool isLoad, u32 size, bool upd, bool intData) {
        g.load = isLoad;
        g.store = !isLoad;
        g.size = size;
        g.update = upd;
        g.intData = intData;
        g.data = d;
        if (a) {
            g.base = int(a);
            U(a);
            if (upd) Df(a);
        }
    };
    switch (op) {
    case 3: U(a); break;                                   // twi
    case 7: case 8: case 12: case 13: U(a); Df(d); break;  // mulli subfic addic addic.
    case 10: case 11: U(a); break;                         // cmpli cmpi
    case 14: case 15: if (a) U(a); Df(d); break;           // addi addis
    case 16: case 18: break;                               // bc b (calls: control flow)
    case 19: {
        const u32 xo = bits(w, 21, 30);
        if (!(xo == 16 || xo == 528 || xo == 0 || xo == 150 || xo == 257 || xo == 449 || xo == 193 ||
              xo == 225 || xo == 33 || xo == 289 || xo == 129 || xo == 417))
            g.bad = true;
        break;
    }
    case 20: U(d); U(a); Df(a); break;                     // rlwimi
    case 21: U(d); Df(a); break;                           // rlwinm
    case 23: U(d); U(b); Df(a); break;                     // rlwnm
    case 24: case 25: case 26: case 27: case 28: case 29: U(d); Df(a); break;
    case 32: case 33: mem(true, 4, op & 1, true); Df(d); break;   // lwz lwzu
    case 34: case 35: mem(true, 1, op & 1, true); Df(d); break;   // lbz lbzu
    case 36: case 37: mem(false, 4, op & 1, true); U(d); break;   // stw stwu
    case 38: case 39: mem(false, 1, op & 1, true); U(d); break;   // stb stbu
    case 40: case 41: case 42: case 43: mem(true, 2, op & 1, true); Df(d); break;  // lhz lha (u)
    case 44: case 45: mem(false, 2, op & 1, true); U(d); break;   // sth sthu
    case 46:                                                // lmw
        mem(true, 4 * (32 - d), false, true);
        g.multi = true;
        for (u32 i = d; i < 32; i++) Df(i);
        break;
    case 47:                                                // stmw
        mem(false, 4 * (32 - d), false, true);
        g.multi = true;
        for (u32 i = d; i < 32; i++) U(i);
        break;
    case 48: case 49: case 50: case 51: mem(true, (op < 50) ? 4 : 8, op & 1, false); break;    // lfs lfd (u)
    case 52: case 53: case 54: case 55: mem(false, (op < 54) ? 4 : 8, op & 1, false); break;   // stfs stfd (u)
    case 56: case 57: case 60: case 61: {                  // psq_l(u) psq_st(u)
        mem(op < 60, 8, op == 57 || op == 61, false);
        g.disp = sext(w & 0xFFF, 12);
        return g;
    }
    case 4: {
        const u32 xo10 = bits(w, 21, 30), xo6 = bits(w, 25, 30);
        if (xo6 == 6 || xo6 == 7 || xo6 == 38 || xo6 == 39) {  // psq_lx psq_stx psq_lux psq_stux
            mem(!(xo6 & 1), 8, xo6 >= 38, false);
            U(b);
            g.indexed = true;
        } else if (xo10 == 1014) {                             // dcbz_l
            mem(false, 32, false, false);
            U(b);
            g.indexed = true;
        }
        break;
    }
    case 59: case 63: break;                               // floating point only
    case 17: break;                                        // sc: Ctx::syscall() is a no-op (PPCSync)
    case 31: {
        const u32 xo = bits(w, 21, 30), xo9 = bits(w, 22, 30);
        switch (xo9) {
        case 266: case 10: case 138: case 40: case 8: case 136: case 235: case 75: case 11: case 491: case 459:
            if (bits(w, 21, 21)) g.bad = true;
            U(a); U(b); Df(d);
            return g;
        case 234: case 202: case 232: case 200: case 104:
            if (bits(w, 21, 21)) g.bad = true;
            U(a); Df(d);
            return g;
        default: break;
        }
        auto xmem = [&](bool isLoad, u32 size, bool upd, bool intData) {
            mem(isLoad, size, upd, intData);
            U(b);
            g.indexed = true;
        };
        switch (xo) {
        case 28: case 60: case 444: case 412: case 316: case 476: case 124: case 284: case 24: case 536: case 792:
            U(d); U(b); Df(a); break;
        case 824: case 26: case 922: case 954: U(d); Df(a); break;
        case 0: case 32: case 4: U(a); U(b); break;        // cmp cmpl tw
        case 23: case 20: xmem(true, 4, false, true); Df(d); break;
        case 55: xmem(true, 4, true, true); Df(d); break;
        case 87: xmem(true, 1, false, true); Df(d); break;
        case 119: xmem(true, 1, true, true); Df(d); break;
        case 279: case 343: case 790: xmem(true, 2, false, true); Df(d); break;
        case 311: case 375: xmem(true, 2, true, true); Df(d); break;
        case 534: xmem(true, 4, false, true); Df(d); break;
        case 151: case 662: case 150: xmem(false, 4, false, true); U(d); break;
        case 183: xmem(false, 4, true, true); U(d); break;
        case 215: xmem(false, 1, false, true); U(d); break;
        case 247: xmem(false, 1, true, true); U(d); break;
        case 407: case 918: xmem(false, 2, false, true); U(d); break;
        case 439: xmem(false, 2, true, true); U(d); break;
        case 535: case 599: xmem(true, xo == 535 ? 4 : 8, false, false); break;
        case 567: case 631: xmem(true, xo == 567 ? 4 : 8, true, false); break;
        case 663: case 727: case 983: xmem(false, xo == 727 ? 8 : 4, false, false); break;
        case 695: case 759: xmem(false, xo == 759 ? 8 : 4, true, false); break;
        case 19: case 83: case 339: case 371: Df(d); break;  // mfcr mfmsr mfspr mftb
        case 144: case 146: case 467: U(d); break;           // mtcrf mtmsr mtspr
        case 512: case 598: case 854: case 566: break;      // mcrxr sync eieio tlbsync
        case 86: case 54: case 278: case 246: case 470: case 982: if (a) U(a); U(b); break;  // cache ops
        case 306: U(b); break;                               // tlbie
        case 1014: xmem(false, 32, false, false); break;     // dcbz
        default: g.bad = true; break;                        // lswi stswi lswx stswx ...
        }
        break;
    }
    default: g.bad = true; break;                            // anything not modelled (rfi: op 19)
    }
    if (g.load || g.store) {
        if (!g.indexed && op != 56 && op != 57 && op != 60 && op != 61) g.disp = sext16(w & 0xFFFFu);
    }
    return g;
}

// _savegpr_K / _restgpr_K (MWCC runtime): stw/lwz rK..r31 at r11-4*(32-K).. then blr.
bool gprHelper(const Module& m, u32 t, bool& save, u32& k) {
    const u32 w = m.word(t);
    const u32 op = w >> 26;
    if (op != 36 && op != 32) return false;
    const u32 r = bits(w, 6, 10);
    if (r < 14) return false;
    for (u32 n = r, pc = t; n <= 31; n++, pc += 4) {
        const u32 x = m.word(pc);
        if ((x >> 26) != op || bits(x, 6, 10) != n || bits(x, 11, 15) != 11u || sext16(x & 0xFFFFu) != s32(n * 4) - 128)
            return false;
    }
    if (m.word(t + (32 - r) * 4) != 0x4E800020u) return false;
    save = op == 36;
    k = r;
    return true;
}

struct Summary {
    u32 rr = 0, wr = 0;
};
constexpr Summary kAnything{kTrack, kTrack | 2u};

struct Node {
    std::vector<u32> succ;
    bool call = false, condCall = false;
    u32 target = 0;              // direct call target (0 = indirect or none)
    bool ret = false;            // leaves by blr / bctr (return or indirect tail call)
    std::vector<u32> tails;      // leaves by a branch to these addresses (tail calls, fall-off)
    bool fallOff = false;        // runs off the end of the function into the next one
    bool tableDefault = false;   // switch (bctr with a jump table): its default leaves; never taken
    bool exit() const { return ret || !tails.empty(); }
};

struct State {
    bool vis = false;
    u32 inc = 0, mod = 0;  // kTrack: may still hold the incoming value / may be modified
    u32 spk = 0;           // registers holding entry r1 + sp[r]
    s32 sp[32]{};
    u32 sdk = 0;           // registers that may point into the stack at an unknown offset (loops over arrays)
    u32 slk = 0;           // registers whose incoming value sits in stack slot slot[r] (entry-r1 relative)
    s32 slot[32]{};
    bool chk = false;      // back chain stored by stwu r1: entry-r1 + chVal stored at chAt
    s32 chAt = 0, chVal = 0;
    u32 syn = 0, cri = 0;  // emission: _rN == c.r[N] / c.r[N] == incoming (kLocal)
};

bool joinInto(State& a, const State& b) {
    if (!b.vis) return false;
    if (!a.vis) {
        a = b;
        return true;
    }
    bool ch = false;
    auto orm = [&](u32& x, u32 y) { if ((x | y) != x) { x |= y; ch = true; } };
    auto andm = [&](u32& x, u32 y) { if ((x & y) != x) { x &= y; ch = true; } };
    orm(a.inc, b.inc);
    orm(a.mod, b.mod);
    andm(a.syn, b.syn);
    andm(a.cri, b.cri);
    u32 spk = a.spk & b.spk, slk = a.slk & b.slk;
    for (u32 r = 0; r < 32; r++) {
        if ((spk >> r & 1u) && a.sp[r] != b.sp[r]) spk &= ~(1u << r);
        if ((slk >> r & 1u) && a.slot[r] != b.slot[r]) slk &= ~(1u << r);
    }
    // a register stack-relative on one path but not exactly the same on all: may point anywhere in it
    orm(a.sdk, b.sdk | ((a.spk | b.spk) & ~spk));
    andm(a.spk, spk);
    andm(a.slk, slk);
    if (a.chk && (!b.chk || a.chAt != b.chAt || a.chVal != b.chVal)) {
        a.chk = false;
        ch = true;
    }
    return ch;
}

class Analysis;

// Guest-level data flow of one function (incoming values, stack slots) and its summary.
struct Flow {
    const Module& m;
    const Func& f;
    const ModuleInfo& mi;
    const Analysis& an;
    u32 base = 0;
    size_t n = 0;
    std::vector<Insn> ins;
    std::vector<Node> node;
    std::vector<State> in;   // state before each instruction
    State endOut;            // state after the last one (fall-off)
    bool ok = true;          // modelled (else: no locals, conservative summary)
    bool fallsOff = false;
    Flow(const Module& m_, const Func& f_, const ModuleInfo& mi_, const Analysis& an_)
        : m(m_), f(f_), mi(mi_), an(an_) {}
    bool inFunc(u32 a) const { return a >= base && a < f.end; }
    void build();
    void solve();
    Summary summary() const;
    // transfer (guest level) of instruction k; `withCall` false: a conditional call not taken
    void step(size_t k, const State& s, State& o, bool withCall) const;
    void storeAt(State& s, s32 off, u32 size, int reg) const;
    void loadAt(State& s, s32 off, u32 reg) const;
};

class Analysis {
public:
    const Module* dol = nullptr;
    const ModuleInfo* info = nullptr;
    std::map<u32, Summary> sum;
    std::map<u32, std::pair<bool, u32>> helpers;  // addr -> (save, K)
    bool helper(u32 t, bool& save, u32& k) const {
        auto it = helpers.find(t);
        if (it == helpers.end()) return false;
        save = it->second.first;
        k = it->second.second;
        return true;
    }
    Summary of(u32 t) const {
        auto it = sum.find(t);
        return it == sum.end() ? Summary{} : it->second;  // not a main.dol function: assume the EABI
    }
    void run(const Program& p);
    std::set<std::string> hostOnly;  // replaced entirely by host code (tools/vita/gen_hle_host_only.sh)
};

void Flow::build() {
    base = f.alias && f.body ? f.body : f.start;
    if (f.end <= base) {
        ok = false;
        return;
    }
    n = size_t((f.end - base) / 4u);
    ins.resize(n);
    node.resize(n);
    for (size_t k = 0; k < n; k++) {
        const u32 pc = base + u32(k) * 4u;
        const u32 w = m.word(pc);
        ins[k] = decode(w);
        const u32 op = w >> 26, d = bits(w, 6, 10);
        Node& nd = node[k];
        auto fall = [&]() {
            if (k + 1 < n) nd.succ.push_back(u32(k + 1));
            else { nd.tails.push_back(f.end); nd.fallOff = true; fallsOff = true; }
        };
        auto jump = [&](u32 t) {
            if (inFunc(t)) nd.succ.push_back((t - base) / 4u);
            else nd.tails.push_back(t);
        };
        if (op == 18) {
            const s32 li = sext(w & 0x03FFFFFC, 26);
            const u32 t = (w & 2) ? u32(li) : pc + u32(li);
            if (w & 1u) {
                if (t != pc + 4) { nd.call = true; nd.target = t; }
                fall();
            } else {
                jump(t);
            }
        } else if (op == 16) {
            const s32 bd = sext16(w & 0xFFFC);
            const u32 t = (w & 2) ? u32(bd) : pc + u32(bd);
            if (w & 1u) {
                nd.call = true;
                nd.target = t;
                nd.condCall = !isUncond(d);
                fall();
            } else {
                jump(t);
                if (!isUncond(d)) fall();
            }
        } else if (op == 19 && (bits(w, 21, 30) == 16 || bits(w, 21, 30) == 528)) {
            const u32 xo = bits(w, 21, 30);
            const u32 effBo = xo == 528 ? (d | 4u) : d;
            if (w & 1u) {
                nd.call = true;
                nd.condCall = !isUncond(effBo);
                fall();
            } else {
                bool table = false;
                if (xo == 528) {
                    auto it = mi.jumpTables.find(pc);
                    if (it != mi.jumpTables.end()) {
                        table = true;
                        for (u32 t : it->second)
                            if (inFunc(t)) nd.succ.push_back((t - base) / 4u);
                            else nd.tails.push_back(t);
                    }
                }
                if (table) nd.tableDefault = true;
                else nd.ret = true;
                if (!isUncond(effBo)) fall();
            }
        } else {
            fall();
        }
        if (ins[k].bad) ok = false;
    }
}

void Flow::storeAt(State& s, s32 off, u32 size, int reg) const {
    // A store to [off, off+size): slots it overlaps no longer hold incoming values, unless it is
    // the save of `reg` (still incoming) to its own slot.
    const bool save = reg >= 0 && (kTrack >> reg & 1u) && !(s.mod >> reg & 1u);
    for (u32 r = 0; r < 32; r++) {
        if (!(s.slk >> r & 1u)) continue;
        if (s.slot[r] + 4 <= off || off + s32(size) <= s.slot[r]) continue;
        if (save && u32(reg) == r && s.slot[r] == off && size == 4) continue;
        s.slk &= ~(1u << r);
    }
    if (s.chk && !(s.chAt + 4 <= off || off + s32(size) <= s.chAt)) s.chk = false;
    if (save && size == 4) {
        s.slk |= 1u << reg;
        s.slot[reg] = off;
    }
}

void Flow::loadAt(State& s, s32 off, u32 reg) const {
    const u32 bit = 1u << reg;
    if (reg == 1) {
        if (s.chk && s.chAt == off) { s.spk |= 2u; s.sp[1] = s.chVal; }
        else s.spk &= ~2u;
        return;
    }
    s.spk &= ~bit;
    if (!(kTrack & bit)) return;
    if ((s.slk & bit) && s.slot[reg] == off) {  // restore of the saved incoming value
        s.inc |= bit;
        s.mod &= ~bit;
    } else {
        s.inc &= ~bit;
        s.mod |= bit;
    }
}

void Flow::step(size_t k, const State& s, State& o, bool withCall) const {
    o = s;
    const Insn& g = ins[k];
    const u32 pc = base + u32(k) * 4u;
    const u32 w = m.word(pc);
    const u32 op = w >> 26, d = bits(w, 6, 10), a = bits(w, 11, 15);
    u32 handled = 0;  // defs already modelled
    // stack-relative values
    s32 newSp = 0;
    bool newSpKnown = false;
    int spDst = -1;
    if (op == 14 && a && (s.spk >> a & 1u)) { spDst = int(d); newSp = s.sp[a] + sext16(w & 0xFFFFu); newSpKnown = true; }
    if (op == 31 && bits(w, 21, 30) == 444 && d == bits(w, 16, 20)) {
        spDst = int(a);
        newSpKnown = (s.spk >> d & 1u) != 0;
        newSp = s.sp[d];
    }
    // memory
    const bool knownBase = g.base >= 0 && (s.spk >> g.base & 1u);
    if ((g.load || g.store) && knownBase) {
        if (g.indexed) {
            // base + index: an array on the stack. Like a store through any other pointer, it is
            // assumed not to reach the callee-save area (only an out-of-bounds bug could).
        } else {
            const s32 off = s.sp[g.base] + g.disp;
            if (g.store) {
                if (g.multi) {
                    for (u32 r = g.data; r < 32; r++) storeAt(o, off + s32((r - g.data) * 4), 4, int(r));
                } else {
                    storeAt(o, off, g.size, g.intData && g.size == 4 ? int(g.data) : -1);
                    if (g.update && g.intData && g.data == 1u && g.base == 1 && g.size == 4) {
                        o.chk = true;  // stwu r1: back chain
                        o.chAt = off;
                        o.chVal = s.sp[1];
                    }
                }
            } else if (g.intData) {
                if (g.multi) {
                    for (u32 r = g.data; r < 32; r++) loadAt(o, off + s32((r - g.data) * 4), r);
                    for (u32 r = g.data; r < 32; r++) handled |= 1u << r;
                } else if (g.size == 4 && !(g.update && g.data == u32(g.base))) {
                    loadAt(o, off, g.data);
                    handled |= 1u << g.data;
                }
            }
            if (g.update) { o.sp[g.base] = off; handled |= 1u << g.base; }
        }
    } else if (g.store && g.base < 0) {
        // absolute address: never the stack
    }
    // other definitions
    for (u32 r = 0; r < 32; r++) {
        if (!(g.def >> r & 1u) || (handled >> r & 1u)) continue;
        o.spk &= ~(1u << r);
        if (kTrack >> r & 1u) { o.inc &= ~(1u << r); o.mod |= 1u << r; }
    }
    // stack-derived pointers of unknown offset: defs clear, addi/mr/update forms keep it
    {
        u32 keep = 0;
        if (op == 14 && a && (s.sdk >> a & 1u)) keep |= 1u << d;
        if (op == 31 && bits(w, 21, 30) == 444 && d == bits(w, 16, 20) && (s.sdk >> d & 1u)) keep |= 1u << a;
        if (g.update && g.base >= 0 && (s.sdk >> g.base & 1u)) keep |= 1u << g.base;
        if (g.update && g.base >= 0 && (s.spk >> g.base & 1u) && g.indexed) keep |= 1u << g.base;
        o.sdk = (o.sdk & ~g.def) | keep;
    }
    if (spDst >= 0) {
        if (newSpKnown) { o.spk |= 1u << spDst; o.sp[spDst] = newSp; o.sdk &= ~(1u << spDst); }
        else o.spk &= ~(1u << spDst);
    }
    // calls
    const Node& nd = node[k];
    if (nd.call && withCall) {
        bool save = false;
        u32 hk = 0;
        if (nd.target && an.helper(nd.target, save, hk)) {
            const bool r11 = (o.spk >> 11 & 1u) != 0;
            for (u32 r = hk; r < 32; r++) {
                const s32 off = o.sp[11] - s32((32 - r) * 4);
                if (save) { if (r11) storeAt(o, off, 4, int(r)); }
                else if (r11) loadAt(o, off, r);
                else { o.inc &= ~(1u << r); o.mod |= 1u << r; }
            }
        } else if (nd.target) {
            const Summary S = an.of(nd.target);
            const u32 wr = S.wr & kTrack;
            o.inc &= ~wr;
            o.mod |= wr;
            o.spk &= ~wr;
            if (S.wr & 2u) o.spk &= ~2u;
        }
        o.spk &= ~kVolatile;
        o.sdk &= ~kVolatile;
    }
}

void Flow::solve() {
    in.assign(n, State{});
    State entry;
    entry.vis = true;
    entry.inc = kTrack;
    entry.spk = 2u;
    entry.sp[1] = 0;
    entry.syn = entry.cri = kLocal;
    const size_t e = (f.start - base) / 4u;
    in[e] = entry;
    std::vector<u8> queued(n, 0);
    std::vector<u32> work;
    work.push_back(u32(e));
    queued[e] = 1;
    endOut = State{};
    while (!work.empty()) {
        const u32 k = work.back();
        work.pop_back();
        queued[k] = 0;
        State o;
        step(k, in[k], o, true);
        if (node[k].condCall) {
            State o2;
            step(k, in[k], o2, false);
            joinInto(o, o2);
        }
        for (u32 sx : node[k].succ)
            if (joinInto(in[sx], o) && !queued[sx]) { queued[sx] = 1; work.push_back(sx); }
        if (fallsOff && k + 1 == n) joinInto(endOut, o);
    }
}

Summary Flow::summary() const {
    Summary S;
    for (size_t k = 0; k < n; k++) {
        const State& s = in[k];
        if (!s.vis) continue;
        const Insn& g = ins[k];
        const bool knownBase = g.base >= 0 && (s.spk >> g.base & 1u);
        u32 use = g.use & kTrack & s.inc;
        if (g.store && g.intData && knownBase && !g.indexed) {
            if (g.multi) { for (u32 r = g.data; r < 32; r++) use &= ~(1u << r); }
            else use &= ~(1u << g.data);  // a save of the caller's value, not a read
        }
        S.rr |= use;
        // Reading a slot that holds a caller's value into anything but its own register reads it.
        if (g.load && knownBase) {
            if (g.indexed) {
                // array read on the stack (see Flow::step)
            } else {
                const s32 off = s.sp[g.base] + g.disp;
                for (u32 r = 0; r < 32; r++) {
                    if (!(s.slk >> r & 1u) || s.slot[r] + 4 <= off || off + s32(g.size) <= s.slot[r]) continue;
                    bool own = false;
                    if (g.intData && !g.update && ((s.slot[r] - off) % 4) == 0) {
                        const u32 into = g.multi ? g.data + u32(s.slot[r] - off) / 4u : g.data;
                        own = into == r && (g.multi || g.size == 4);
                    }
                    if (!own) S.rr |= 1u << r;
                }
            }
        }
        const Node& nd = node[k];
        bool save = false;
        u32 hk = 0;
        if (nd.call && nd.target) {
            if (an.helper(nd.target, save, hk)) {
                if (save && !(s.spk >> 11 & 1u)) S.rr |= (0xFFFFFFFFu << hk) & s.inc;
                if (!save && (s.spk >> 11 & 1u)) {
                    // _restgpr reading a slot that holds another register's incoming value
                    for (u32 r = hk; r < 32; r++) {
                        const s32 off = s.sp[11] - s32((32 - r) * 4);
                        for (u32 q = 0; q < 32; q++)
                            if ((s.slk >> q & 1u) && q != r && s.slot[q] == off) S.rr |= 1u << q;
                    }
                }
            } else {
                S.rr |= an.of(nd.target).rr & s.inc;
            }
        }
        if (nd.exit()) {
            State x;
            step(k, s, x, true);  // branches define no GPR: after == before, except fall-off code
            if (nd.condCall) { State x2; step(k, s, x2, false); joinInto(x, x2); }
            S.wr |= x.mod & kTrack;
            if (!((x.spk >> 1 & 1u) && x.sp[1] == 0)) S.wr |= 2u;
            for (u32 t : nd.tails) {
                const Summary T = an.helper(t, save, hk) ? kAnything : an.of(t);
                S.rr |= T.rr & x.inc;
                S.wr |= T.wr;
            }
        }
    }
    return S;
}

void Analysis::run(const Program& p) {
    info = &p.info[0];
    dol = info->mod;
    for (auto& [a, f] : info->funcs) {
        bool save = false;
        u32 k = 0;
        if (gprHelper(*dol, a, save, k)) helpers[a] = {save, k};
    }
    std::map<u32, bool> fixedConservative;
    for (auto& [a, f] : info->funcs) {
        const bool cons = f.alias || helpers.count(a) != 0 || [&] {
            for (u32 pc = f.start; pc < f.end; pc += 4)
                if (p.patchPoints.count(pc)) return true;
            return false;
        }();
        // Host replacements follow the EABI (they never touch r14..r31 and give r1 back): their
        // GameCube body never runs, so its thread switches do not count.
        const bool host = !f.name.empty() && hostOnly.count(f.name) != 0;
        fixedConservative[a] = cons || host;
        sum[a] = host ? Summary{} : cons ? kAnything : Summary{};
    }
    for (int pass = 0; pass < 64; pass++) {
        bool changed = false;
        for (auto& [a, f] : info->funcs) {
            if (fixedConservative[a]) continue;
            Flow fl(*dol, f, *info, *this);
            fl.build();
            Summary S = kAnything;
            if (fl.ok) {
                fl.solve();
                S = fl.summary();
            }
            Summary& cur = sum[a];
            const Summary nw{cur.rr | S.rr, cur.wr | S.wr};
            if (nw.rr != cur.rr || nw.wr != cur.wr) { cur = nw; changed = true; }
        }
        if (!changed) break;
    }
    if (std::getenv("SA2B_GPR_ROOTS")) {
        // functions whose own code (callees assumed EABI) already returns registers modified
        Analysis clean;
        clean.dol = dol;
        clean.info = info;
        clean.helpers = helpers;
        for (auto& [a, f] : info->funcs) {
            if (fixedConservative[a]) continue;
            Flow fl(*dol, f, *info, clean);
            fl.build();
            if (!fl.ok) { std::fprintf(stderr, "root %08X notok\n", a); continue; }
            fl.solve();
            const Summary S = fl.summary();
            if (S.wr || (S.rr & kLocal)) std::fprintf(stderr, "root %08X rr=%08X wr=%08X\n", a, S.rr, S.wr);
        }
    }
    if (const char* dbg = std::getenv("SA2B_GPR_DEBUG")) {
        const u32 da = u32(std::strtoul(dbg, nullptr, 16));
        auto it = info->funcs.find(da);
        if (it != info->funcs.end()) {
            Flow fl(*dol, it->second, *info, *this);
            fl.build();
            fl.solve();
            for (size_t k = 0; k < fl.n; k++) {
                const State& s = fl.in[k];
                const Node& nd = fl.node[k];
                State o;
                fl.step(k, s, o, true);
                std::fprintf(stderr, "%08X %08X vis=%d inc=%08X mod=%08X spk=%08X sp1=%d sp11=%d slk=%08X call=%08X ret=%d tails=%zu outspk=%08X outsp1=%d\n",
                             fl.base + u32(k) * 4u, dol->word(fl.base + u32(k) * 4u), s.vis, s.inc, s.mod, s.spk, s.sp[1], s.sp[11], s.slk,
                             nd.target, nd.ret, nd.tails.size(), o.spk, o.sp[1]);
                for (u32 sx : nd.succ) std::fprintf(stderr, "  succ %08X\n", fl.base + sx * 4u);
            }
            const Summary S = fl.summary();
            std::fprintf(stderr, "summary rr=%08X wr=%08X (stored rr=%08X wr=%08X)\n", S.rr, S.wr, of(da).rr, of(da).wr);
        }
    }
}

// Per-function emission plan.
struct Plan {
    bool on = false;
    u32 local = 0, wt = 0;                      // registers as locals (kLocal / kWt)
    std::map<u32, u32> elideSave, elideRestore;  // pc -> registers
    std::map<u32, u32> callSpill, callReload;    // pc -> registers
    std::map<u32, u32> exitSpill;                // pc (f.end: fall-off) -> registers
};

const Analysis* g_analysis = nullptr;
bool g_testStubs = false;

Plan makePlan(const Module& m, const ModuleInfo& mi, const Func& f, const Program& p) {
    Plan pl;
    if (!g_analysis || !m.isDol() || f.alias || (f.body && f.body != f.start)) return pl;
    for (u32 pc = f.start; pc < f.end; pc += 4)
        if (p.patchPoints.count(pc)) return pl;
    Flow fl(m, f, mi, *g_analysis);
    fl.build();
    if (!fl.ok) return pl;
    fl.solve();
    u32 used = 0;
    for (const Insn& g : fl.ins) used |= g.use | g.def;
    pl.local = used & kLocal;
    pl.wt = used & kWt;
    if (!pl.local && !pl.wt) return pl;
    // The Cortex-A9 has ~8 registers that survive a call: with more locals than that clang spills
    // them to the native stack, which costs as much as c.r[] (measured: hot code had more loads and
    // stores with all functions converted). Only functions with few callee-saved registers get locals.
    {
        static const int maxLocals = [] {
            const char* e = std::getenv("SA2B_GPR_MAX_LOCALS");
            return e ? std::atoi(e) : 32;
        }();
        if (__builtin_popcount(pl.local) > maxLocals) return pl;
    }
    pl.on = true;
    const size_t n = fl.n;
    auto pcOf = [&](size_t k) { return fl.base + u32(k) * 4u; };

    // Candidate save/restore pairs (register, slot).
    std::set<std::pair<u32, s32>> pairs, rejected;
    std::map<u32, std::vector<std::pair<u32, s32>>> saveAt, restoreAt;  // pc -> (reg, slot)
    bool anyIndexedStack = false;
    for (size_t k = 0; k < n; k++) {
        const State& s = fl.in[k];
        if (!s.vis) continue;
        const Insn& g = fl.ins[k];
        if (!(g.load || g.store) || g.base < 0 || !(s.spk >> g.base & 1u)) continue;
        if (g.indexed) continue;  // arrays on the stack (see Flow::step)
        if (g.store && g.intData && !g.update && (g.size == 4 || g.multi)) {
            const s32 off = s.sp[g.base] + g.disp;
            const u32 first = g.data, last = g.multi ? 31u : g.data;
            for (u32 r = first; r <= last; r++) {
                if (!(kLocal >> r & 1u) || !(pl.local >> r & 1u) || (s.mod >> r & 1u)) continue;
                const s32 so = off + s32((r - first) * 4);
                pairs.insert({r, so});
                saveAt[pcOf(k)].push_back({r, so});
            }
        }
    }
    if (anyIndexedStack) pairs.clear();
    // A function that loses track of r1 (stack switch, r1 loaded from memory) may reach its own
    // frame through it: no elision there.
    for (size_t k = 0; k < n && !pairs.empty(); k++) {
        const State& s = fl.in[k];
        if (!s.vis) continue;
        if (!(s.spk & 2u)) pairs.clear();
        // an access through a pointer walking the stack (array loop) may reach the save area
        const Insn& g = fl.ins[k];
        if ((g.load || g.store) && g.base >= 0 && (s.sdk >> g.base & 1u)) pairs.clear();
        if (g.indexed && g.base >= 0 && (s.spk >> g.base & 1u)) pairs.clear();
    }
    // Every access overlapping a candidate slot must be one of its saves or one of its restores.
    for (size_t k = 0; k < n && !pairs.empty(); k++) {
        const State& s = fl.in[k];
        if (!s.vis) continue;
        const Insn& g = fl.ins[k];
        const Node& nd = fl.node[k];
        bool hsave = false;
        u32 hk = 0;
        if (nd.call && nd.target && g_analysis->helper(nd.target, hsave, hk)) {
            // helper accesses r11-relative slots: none of them may be elided
            if (!(s.spk >> 11 & 1u)) { pairs.clear(); break; }
            const s32 lo = s.sp[11] - s32((32 - hk) * 4), hi = s.sp[11];
            for (auto& pr : pairs)
                if (pr.second + 4 > lo && pr.second < hi) rejected.insert(pr);
            continue;
        }
        if (!(g.load || g.store) || g.base < 0 || !(s.spk >> g.base & 1u) || g.indexed) continue;
        const s32 off = s.sp[g.base] + g.disp;
        for (auto& pr : pairs) {
            if (pr.second + 4 <= off || off + s32(g.size) <= pr.second) continue;
            bool fine = false;
            if (g.store) {
                for (auto& sv : saveAt[pcOf(k)]) fine = fine || sv == pr;
            } else if (g.intData && !g.update && (g.size == 4 || g.multi)) {
                const u32 r = g.multi ? g.data + u32(pr.second - off) / 4u : g.data;
                const bool aligned = ((pr.second - off) % 4) == 0;
                if (aligned && r == pr.first && (s.slk >> r & 1u) && s.slot[r] == pr.second) {
                    fine = true;
                    restoreAt[pcOf(k)].push_back(pr);
                }
            }
            if (!fine) rejected.insert(pr);
        }
    }
    // Emission-level flow (synced / c.r incoming); restores need c.r[N] == incoming.
    for (int iter = 0; iter < 32; iter++) {
        auto accepted = [&](const std::pair<u32, s32>& pr) { return pairs.count(pr) && !rejected.count(pr); };
        std::vector<State> st(n);
        State entry = fl.in[(f.start - fl.base) / 4u];
        entry.syn = entry.cri = pl.local;
        st[(f.start - fl.base) / 4u] = entry;
        // phase-2 state rides in syn/cri of a copy of the guest state; guest parts come from fl.in
        std::vector<u8> queued(n, 0);
        std::vector<u32> work{u32((f.start - fl.base) / 4u)};
        queued[work[0]] = 1;
        bool newReject = false;
        pl.callSpill.clear();
        pl.callReload.clear();
        pl.exitSpill.clear();
        while (!work.empty()) {
            const u32 k = work.back();
            work.pop_back();
            queued[k] = 0;
            const State& g1 = fl.in[k];
            const Insn& g = fl.ins[k];
            const Node& nd = fl.node[k];
            const u32 pc = pcOf(k);
            u32 syn = st[k].syn, cri = st[k].cri;
            // restores accepted at this pc
            u32 restMask = 0;
            auto ra = restoreAt.find(pc);
            if (ra != restoreAt.end())
                for (auto& pr : ra->second)
                    if (accepted(pr)) {
                        if (!(cri >> pr.first & 1u)) { rejected.insert(pr); newReject = true; }
                        else restMask |= 1u << pr.first;
                    }
            syn &= ~(g.def & pl.local & ~restMask);
            syn |= restMask;
            u32 synTaken = syn, criTaken = cri;
            if (nd.call) {
                bool hsave = false;
                u32 hk = 0;
                u32 spill = 0, reload = 0;
                const u32 range = 0xFFFFFFFFu << (nd.target && g_analysis->helper(nd.target, hsave, hk) ? hk : 0u);
                if (nd.target && g_analysis->helper(nd.target, hsave, hk)) {
                    if (hsave) spill = range & pl.local & ~syn;
                    else reload = range & pl.local;
                } else if (nd.target) {
                    const Summary S = g_analysis->of(nd.target);
                    spill = (S.rr | S.wr) & pl.local & ~syn;
                    reload = S.wr & (pl.local | pl.wt);
                }
                // spills run before the (maybe conditional) call
                syn |= spill;
                for (u32 r = 14; r < 32; r++)
                    if (spill >> r & 1u) { if (g1.mod >> r & 1u) cri &= ~(1u << r); else cri |= 1u << r; }
                synTaken = syn | (reload & pl.local);
                criTaken = cri;
                for (u32 r = 14; r < 32; r++) {
                    if (!(reload >> r & 1u)) continue;
                    bool restoredInc = false;
                    if (nd.target && g_analysis->helper(nd.target, hsave, hk) && !hsave && (g1.spk >> 11 & 1u)) {
                        const s32 off = g1.sp[11] - s32((32 - r) * 4);
                        restoredInc = (g1.slk >> r & 1u) && g1.slot[r] == off;
                    }
                    if (restoredInc) criTaken |= 1u << r;
                    else criTaken &= ~(1u << r);
                }
                if (spill) pl.callSpill[pc] = spill;
                if (reload) pl.callReload[pc] = reload;
                if (!nd.condCall) { syn = synTaken; cri = criTaken; }
                else { synTaken &= syn; criTaken &= cri; syn = synTaken; cri = criTaken; }
            }
            if (nd.exit() || nd.tableDefault) {
                const u32 sp = pl.local & ~syn;
                if (sp) {
                    if (nd.ret || nd.tableDefault || nd.tails.size() > (nd.fallOff ? 1u : 0u)) pl.exitSpill[pc] |= sp;
                    if (nd.fallOff) pl.exitSpill[f.end] |= sp;
                }
            }
            State o;
            o.vis = true;
            o.syn = syn;
            o.cri = cri;
            for (u32 sx : nd.succ) {
                State& t = st[sx];
                bool ch = false;
                if (!t.vis) { t = o; ch = true; }
                else {
                    const u32 ns = t.syn & o.syn, nc = t.cri & o.cri;
                    ch = ns != t.syn || nc != t.cri;
                    t.syn = ns;
                    t.cri = nc;
                }
                if (ch && !queued[sx]) { queued[sx] = 1; work.push_back(sx); }
            }
        }
        if (!newReject) break;
    }
    // final elision sets
    pl.elideSave.clear();
    pl.elideRestore.clear();
    for (auto& [pc, v] : saveAt)
        for (auto& pr : v)
            if (pairs.count(pr) && !rejected.count(pr)) pl.elideSave[pc] |= 1u << pr.first;
    for (auto& [pc, v] : restoreAt)
        for (auto& pr : v)
            if (pairs.count(pr) && !rejected.count(pr)) pl.elideRestore[pc] |= 1u << pr.first;
    return pl;
}

}  // namespace gpr

// ---- Wave 64: direct calls that still store their return address in the play build ----
// blr is emitted as a C++ return, so the value a call stores in c.lr only matters to a callee that
// reads LR as data. A function needs it when the LR it was entered with reaches an instruction
// other than a store to the frame's LR save word (stw rS, 4(r1) or X+4(r1) after stwu r1,-X(r1)), a
// load back from that word, or mtlr: a forward pass over its body tracks which GPRs hold that value.
// Needs also come from the natives that read c.lr (VIGetRetraceCount: its spin detector keys on the
// caller), and pass up through tail branches (b/bc out of the body: the callee sees the caller's LR).
// An indirect tail branch (bctr without a jump table) to an unknown target counts as a need. Call
// sites to code no function starts at, and indirect calls, keep their store.
namespace lrneed {

struct Result {
    bool readsLr = false;      // reads the LR it was entered with
    bool unknownTail = false;  // bctr to an unknown target while LR holds the entry value
    bool innerUnknown = false; // same with LR holding a return address set inside (odd code)
    std::vector<std::pair<u32, u32>> tails, innerTails;  // (module id, target) of b/bc out of the body
};

constexpr u32 kArgRegs = 0x000007F8u;  // r3..r10
constexpr u32 kVol = 0x00001FF9u;      // r0, r3..r12

Result scan(const ModuleInfo& mi, const Func& f) {
    const Module& m = *mi.mod;
    const u32 base = f.alias && f.body ? f.body : f.start;
    Result res;
    if (f.end <= base || f.start < base || f.start >= f.end) return res;
    const size_t n = size_t((f.end - base) / 4u);
    // Frame size from the first stwu r1,-X(r1): the LR save word is then X+4(r1).
    s32 frame = -1;
    for (u32 pc = base; pc < f.end; pc += 4) {
        const u32 w = m.word(pc);
        if ((w >> 26) == 37u && bits(w, 6, 10) == 1u && bits(w, 11, 15) == 1u) {
            frame = -sext16(w & 0xFFFFu);
            break;
        }
    }
    auto isSlot = [&](s32 d) { return d == 4 || (frame > 0 && d == frame + 4); };
    struct St {
        bool seen = false, lrEntry = false;
        u32 mask = 0;
    };
    std::vector<St> in(n);
    std::vector<size_t> work;
    auto push = [&](size_t k, bool e, u32 mk) {
        St& s = in[k];
        const bool ne = s.lrEntry || e;
        const u32 nm = s.mask | mk;
        if (s.seen && ne == s.lrEntry && nm == s.mask) return;
        s.seen = true;
        s.lrEntry = ne;
        s.mask = nm;
        work.push_back(k);
    };
    auto tailTo = [&](u32 tmod, u32 t, bool e, u32 mk) {
        if (mk & kArgRegs) res.readsLr = true;  // the LR value passed on in an argument register
        (e ? res.tails : res.innerTails).push_back({tmod, t});
    };
    push(size_t((f.start - base) / 4u), true, 0u);
    while (!work.empty()) {
        const size_t k = work.back();
        work.pop_back();
        const u32 pc = base + u32(k) * 4u;
        const u32 w = m.word(pc);
        const u32 op = w >> 26;
        const bool e = in[k].lrEntry;
        u32 mk = in[k].mask;
        auto next = [&](bool ee, u32 mm) {
            if (k + 1 < n) push(k + 1, ee, mm);
            else tailTo(m.id, f.end, ee, mm);  // falls into the next function
        };
        if ((w & 0xFC1FFFFFu) == 0x7C0802A6u) {  // mflr rD
            const u32 d = bits(w, 6, 10);
            next(e, e ? (mk | 1u << d) : (mk & ~(1u << d)));
            continue;
        }
        if ((w & 0xFC1FFFFFu) == 0x7C0803A6u) {  // mtlr rS
            next((mk >> bits(w, 6, 10)) & 1u, mk);
            continue;
        }
        if (op == 18u || op == 16u) {
            u32 tmod = m.id, t;
            const Reloc* r = m.isDol() ? nullptr : m.relocOf(pc, false);
            if (r && r->type == (op == 18u ? R_PPC_REL24 : R_PPC_REL14)) {
                tmod = r->module;
                t = r->target;
            } else if (op == 18u) {
                const s32 li = sext(w & 0x03FFFFFC, 26);
                t = (w & 2) ? u32(li) : pc + u32(li);
            } else {
                const s32 bd = sext16(w & 0xFFFC);
                t = (w & 2) ? u32(bd) : pc + u32(bd);
            }
            const bool uncond = op == 18u || isUncond(bits(w, 6, 10));
            if (w & 1u) {
                if (tmod == m.id && t == pc + 4u) {  // bl to the next instruction: LR = its address
                    next(false, mk);
                    continue;
                }
                if (mk & kArgRegs) res.readsLr = true;
                next(false, mk & ~kVol);
                if (!uncond) next(e, mk);
                continue;
            }
            if (tmod == m.id && t >= base && t < f.end) push(size_t((t - base) / 4u), e, mk);
            else tailTo(tmod, t, e, mk);
            if (!uncond) next(e, mk);
            continue;
        }
        if (op == 19u && (bits(w, 21, 30) == 16u || bits(w, 21, 30) == 528u)) {
            const bool toLr = bits(w, 21, 30) == 16u;
            const bool uncond = isUncond(bits(w, 6, 10) | (toLr ? 0u : 4u));
            if (w & 1u) {  // indirect call (blrl/bctrl keep their c.lr store)
                if ((mk & kArgRegs) || (toLr && e)) res.readsLr = true;
                next(false, mk & ~kVol);
                if (!uncond) next(e, mk);
                continue;
            }
            if (!toLr) {
                auto it = mi.jumpTables.find(pc);
                if (it != mi.jumpTables.end()) {
                    for (u32 t : it->second) {
                        if (t >= base && t < f.end) push(size_t((t - base) / 4u), e, mk);
                        else tailTo(m.id, t, e, mk);
                    }
                } else {
                    if (mk & kArgRegs) res.readsLr = true;
                    (e ? res.unknownTail : res.innerUnknown) = true;
                }
            }
            if (!uncond) next(e, mk);  // (blr: return)
            continue;
        }
        if ((op == 36u || op == 32u) && bits(w, 11, 15) == 1u && isSlot(sext16(w & 0xFFFFu))) {
            const u32 d = bits(w, 6, 10);
            if (op == 36u) next(e, mk);                  // stw rS, LR word(r1)
            else next(e, e ? (mk | 1u << d) : (mk & ~(1u << d)));  // lwz rD, LR word(r1)
            continue;
        }
        const gpr::Insn g = gpr::decode(w);
        if ((g.use & mk) || (g.bad && mk)) res.readsLr = true;
        next(e, g.bad ? mk : (mk & ~g.def));
    }
    return res;
}

struct State {
    std::set<std::pair<u32, u32>> need;     // (module id, function start): callers keep `c.lr = ...`
    std::set<std::pair<u32, u32>> keepAll;  // functions whose call sites all keep it
    std::atomic<u64> kept{0}, elided{0};
};
State* g_state = nullptr;

void run(const Program& p, State& st) {
    std::map<std::pair<u32, u32>, Result> res;
    size_t byScan = 0, byNative = 0;
    for (const ModuleInfo& mi : p.info) {
        for (auto& [a, f] : mi.funcs) {
            Result r = scan(mi, f);
            if (r.readsLr) byScan++;
            if (mi.mod->isDol() && f.name == "VIGetRetraceCount") {
                r.readsLr = true;
                byNative++;
            }
            res.emplace(std::make_pair(mi.mod->id, a), std::move(r));
        }
    }
    auto needs = [&](const std::pair<u32, u32>& t) {
        auto it = res.find(t);
        return it == res.end() || it->second.readsLr;  // not a function start: unknown
    };
    size_t byUnknown = 0, byTail = 0;
    // A tail branch taken after an LR restore the scan did not recognise counts both ways: the
    // function's own calls keep their store (keepAll) and so do its callers (need).
    for (auto& [k, r] : res)
        if (!r.readsLr && (r.unknownTail || r.innerUnknown)) {
            r.readsLr = true;
            byUnknown++;
        }
    for (bool changed = true; changed;) {
        changed = false;
        for (auto& [k, r] : res) {
            if (r.readsLr) continue;
            bool hit = false;
            for (auto& t : r.tails) hit = hit || needs(t);
            for (auto& t : r.innerTails) hit = hit || needs(t);
            if (hit) {
                r.readsLr = true;
                byTail++;
                changed = true;
            }
        }
    }
    const bool dump = std::getenv("SA2B_LR_DUMP") != nullptr;
    for (auto& [k, r] : res) {
        if (r.readsLr) st.need.insert(k);
        bool all = r.innerUnknown;
        for (auto& t : r.innerTails) all = all || needs(t);
        if (all) st.keepAll.insert(k);
        if (dump && (r.readsLr || all))
            std::fprintf(stderr, "[lr] %u:%08X%s%s%s\n", k.first, k.second, r.readsLr ? " need" : "", all ? " keepAll" : "",
                         r.unknownTail ? " unknownTail" : "");
    }
    std::fprintf(stderr, "[lr] %zu functions need their caller's LR (mflr %zu, native %zu, unknown tail %zu, tail %zu); %zu keep every call's\n",
                 st.need.size(), byScan, byNative, byUnknown, byTail, st.keepAll.size());
}

}  // namespace lrneed

class FuncEmitter {
public:
    FuncEmitter(const Program& p, const ModuleInfo& mi, const Func& f, EmitStats& st,
                bool vitaMode = false, const std::map<u32, u32>* dolIndex = nullptr)
        : p_(p), mi_(mi), m_(*mi.mod), f_(f), st_(st), vitaMode_(vitaMode), dolIndex_(dolIndex) {}

    std::string run();
    // Wave 12: profiler tag of this function (0 = untagged). Re-set after every call so a sample
    // taken in the rest of the caller is not charged to the last function it called.
    void setProfTag(u32 t) { profTag_ = t; }

private:
    u32 profTag_ = 0;
    const Program& p_;
    const ModuleInfo& mi_;
    const Module& m_;
    const Func& f_;
    EmitStats& st_;
    bool vitaMode_ = false;
    const std::map<u32, u32>* dolIndex_ = nullptr;
    u32 pc_ = 0;
    size_t curIdx_ = 0;
    std::vector<std::string> lines_;
    std::set<u32> labels_;
    std::set<u32> preTargets_;
    std::vector<u8> liveOut_;
    std::string pendingRc0Reg_;
    bool usesPs_ = false;
    bool hasPatch_ = false;
    bool f32Local_ = false;  // true in vitaMode_ when any FPR is used and function has no patch points
    u32 usedFprMask_ = 0u;
    u32 writtenFprMask_ = 0u;
    u32 f64Mask_ = 0u;  // Wave 30: per-register bitmask of FPRs that stay 64-bit double locals
    // Wave 18: callee-saved FPRs (f14-f31) saved by the prologue (stfd fN, d(r1)) and restored by
    // the epilogue (lfd fN, d(r1)). Those two are copies of the caller's value, not double maths,
    // so they no longer keep the function out of f32Local. The save stores the untouched c.f[N],
    // the restore puts the exact double back in c.f[N], and the exits do not overwrite it.
    u32 savedFprMask_ = 0u;
    std::set<u32> fprSavePcs_, fprRestorePcs_;
    // Wave 60: integer registers as locals (gpr::makePlan)
    gpr::Plan gp_;
    static std::string regList(u32 mask, const char* fmtStr) {
        std::string t;
        for (u32 r = 0; r < 32; r++)
            if (mask >> r & 1u) t += fmt(fmtStr, r, r);
        return t;
    }
    static u32 maskAt(const std::map<u32, u32>& m, u32 pc) {
        auto it = m.find(pc);
        return it == m.end() ? 0u : it->second;
    }
    // c.r[N] = _rN before leaving the function (registers whose local differs from c.r)
    std::string gprExit(u32 pc) const { return gp_.on ? regList(maskAt(gp_.exitSpill, pc), "c.r[%u] = _r%u; ") : std::string(); }
    std::string gprCallSpill(u32 pc) const { return gp_.on ? regList(maskAt(gp_.callSpill, pc), "c.r[%u] = _r%u; ") : std::string(); }
    std::string gprCallReload(u32 pc) const { return gp_.on ? regList(maskAt(gp_.callReload, pc), "_r%u = c.r[%u]; ") : std::string(); }

    // Wave 30: basic-block provably-MEM1 GPR pointer tracker (sound, never misclassifies MMIO/LC).
    enum class PtrKind : u8 { Unknown = 0, Mem1 = 1, Const = 2, RelHi = 3 };
    PtrKind regKind_[32]{};
    u32 regConst_[32]{};
    void resetMem1State() {
        for (int i = 0; i < 32; i++) { regKind_[i] = PtrKind::Unknown; regConst_[i] = 0u; }
        regKind_[1] = regKind_[2] = regKind_[13] = PtrKind::Mem1;
    }
    void clobberCallerSaved() {
        regKind_[0] = PtrKind::Unknown;
        for (int i = 3; i <= 12; i++) regKind_[i] = PtrKind::Unknown;
    }
    bool isProvablyMem1LoadStore(u32 op, u32 d, u32 a, u32 w) const {
        if (a == 1u || a == 2u || a == 13u) return true;
        if (!vitaMode_ || a == 0u) return false;
        const bool isMulti = (op == 46u || op == 47u);
        const u32 span = isMulti ? ((32u - d) * 4u) : 8u;
        if (const Reloc* r = halfReloc()) {
            if (isMulti) return false;
            if (r->module != 0) return (regKind_[a] == PtrKind::RelHi && r->type == R_PPC_ADDR16_LO);
            if (regKind_[a] == PtrKind::Const && (r->type == R_PPC_ADDR16_LO || r->type == R_PPC_ADDR16)) {
                const u32 addr = regConst_[a] + u32(sext16(r->target & 0xFFFF));
                return addr >= 0x80000000u && addr <= (0x81800000u - span);
            }
            return false;
        }
        const s32 disp = sext16(w & 0xFFFFu);
        if (regKind_[a] == PtrKind::Mem1) return !isMulti && disp >= -0x4000 && disp <= 0x4000;
        if (regKind_[a] == PtrKind::Const) {
            const u32 addr = regConst_[a] + u32(disp);
            return addr >= 0x80000000u && addr <= (0x81800000u - span);
        }
        return false;
    }
    void updateMem1AfterInsn(u32 w);

    bool isF64(u32 k) const { return (f64Mask_ & (1u << k)) != 0u; }
    void analyzeFpr();
    std::string spillFpr(bool exiting = false) const {
        if (!f32Local_ || !writtenFprMask_) return {};
        // Wave 31: PowerPC EABI guarantees f14..f31 are callee-saved (SA2B has zero _savefpr/_restfpr
        // helpers and no HLE touches f14..f31). Skip spilling them across calls when !usesPs_
        // (stfd only preserves ps0, not ps1).
        const u32 mask = (!exiting && !usesPs_) ? (writtenFprMask_ & 0x3FFFu) : writtenFprMask_;
        if (!mask) return {};
        std::string s;
        for (u32 k = 0; k < 32u; k++) {
            if (!(mask & (1u << k))) continue;
            if (!(exiting && (savedFprMask_ & (1u << k)))) {
                s += isF64(k) ? fmt("c.f[%u] = _f%u; ", k, k) : fmt("c.f[%u] = double(_f%u); ", k, k);
            }
            if (usesPs_) s += fmt("c.ps1[%u] = _p%u; ", k, k);
        }
        return s;
    }
    std::string afterCall() const {
        std::string s = reloadFpr();
        if (profTag_) s += fmt("RT_PROF(0x%08Xu);", profTag_);
        return s;
    }
    std::string reloadFpr() const {
        if (!f32Local_ || !usedFprMask_) return {};
        const u32 mask = !usesPs_ ? (usedFprMask_ & 0x3FFFu) : usedFprMask_;
        if (!mask) return {};
        std::string s;
        for (u32 k = 0; k < 32u; k++) {
            if (!(mask & (1u << k))) continue;
            s += isF64(k) ? fmt("_f%u = c.f[%u]; ", k, k) : fmt("_f%u = float(c.f[%u]); ", k, k);
            if (usesPs_) s += fmt("_p%u = c.ps1[%u]; ", k, k);
        }
        return s;
    }

    bool isPatchedAt(u32 pc) const {
        return m_.isDol() && p_.patchPoints.find(pc) != p_.patchPoints.end();
    }
    bool canFuseBc(u32 nextPc, u32 crField, u32& outBo, u32& outBi) const {
        if (nextPc >= f_.end || preTargets_.count(nextPc) || isPatchedAt(nextPc)) return false;
        const u32 wn = m_.word(nextPc);
        if ((wn >> 26) != 16 || (wn & 1u)) return false;
        const u32 bo = bits(wn, 6, 10), bi = bits(wn, 11, 15);
        if ((bo & 0x14u) != 0x04u || (bi >> 2) != crField || (bi & 3u) >= 3u) return false;
        outBo = bo;
        outBi = bi;
        return true;
    }
    static std::string cmpRelCond(const std::string& lhs, const std::string& rhs, u32 bo, u32 bi) {
        const bool want = (bo & 0x08u) != 0;
        const char* op = nullptr;
        switch (bi & 3u) {
        case 0: op = want ? "<" : ">="; break;
        case 1: op = want ? ">" : "<="; break;
        default: op = want ? "==" : "!="; break;
        }
        return lhs + " " + op + " " + rhs;
    }
    void emitRc0(const std::string& reg) {
        if (curIdx_ < liveOut_.size() && (liveOut_[curIdx_] & 1u) == 0u) return;
        u32 bo = 0, bi = 0;
        if (canFuseBc(pc_ + 4, 0u, bo, bi)) {
            if (curIdx_ + 1 < liveOut_.size() && (liveOut_[curIdx_ + 1] & 1u) != 0u) {
                E("c.rc0(" + reg + ");");
            }
            pendingRc0Reg_ = reg;
            return;
        }
        E("c.rc0(" + reg + ");");
    }
    void computeCrLiveness();

    void E(const std::string& s) { lines_.push_back("    " + s); }

    // ---- addresses ----
    const ModuleInfo* infoOf(u32 id) const {
        for (const auto& i : p_.info)
            if (i.mod->id == id) return &i;
        return nullptr;
    }
    // Run-time guest address of a code/data address in module `mod`.
    std::string realAddr(u32 mod, u32 a) const {
        if (mod == 0) return hex(a);
        return fmt("(g_relBase[%u][%u] + 0x%Xu)", mod, relSecOf(a), a & 0xFFFFFF);
    }
    std::string callExpr(u32 mod, u32 a) const {
        const ModuleInfo* ti = infoOf(mod);
        if (gpr::g_testStubs && mod == 0 && m_.isDol()) return fmt("rt_tcall(c, 0x%08Xu)", a);
        if (ti && ti->funcs.count(a)) {
            if (vitaMode_ && !m_.isDol()) {
                if (mod == 0 && dolIndex_) {
                    auto it = dolIndex_->find(a);
                    if (it != dolIndex_->end()) return fmt("g_vita->dolFuncs[%uu](c)", it->second);
                }
                if (mod != m_.id) return "c.call(" + realAddr(mod, a) + ")";
            }
            return funcSymbol(*ti->mod, a) + "(c)";
        }
        // A direct branch to code no function starts at fails at run time ("no function starts
        // there"): reported so every such target gets found.
        if (ti) st_.unresolvedTargets[fmt("%s:%08X", ti->mod->name.c_str(), a)]++;
        return "c.call(" + realAddr(mod, a) + ")";
    }
    std::string retAddr() const { return realAddr(m_.id, pc_ + 4); }
    u32 bodyStart() const { return f_.alias && f_.body ? f_.body : f_.start; }
    bool inFunc(u32 a) const { return a >= bodyStart() && a < f_.end; }

    // ---- immediates (relocation aware) ----
    const Reloc* halfReloc() const { return m_.isDol() ? nullptr : m_.relocOf(pc_, true); }
    std::string relocTarget(const Reloc& r) const { return realAddr(r.module, r.target); }
    // Sign-extended 16-bit immediate (addi, loads/stores, cmpi...).
    std::string immS(u32 w) const {
        if (const Reloc* r = halfReloc()) {
            if (r->type == R_PPC_ADDR16_LO || r->type == R_PPC_ADDR16) {
                if (r->module == 0) return hex(u32(sext16(r->target & 0xFFFF)));
                return "lo16s(" + relocTarget(*r) + ")";
            }
            throw Unsupported{fmt("reloc type %u on simm", r->type)};
        }
        return hex(u32(sext16(w & 0xFFFF)));
    }
    // Unsigned 16-bit immediate (ori, andi., xori, cmpli).
    std::string immU(u32 w) const {
        if (const Reloc* r = halfReloc()) {
            if (r->type == R_PPC_ADDR16_LO || r->type == R_PPC_ADDR16) {
                if (r->module == 0) return hex(r->target & 0xFFFF);
                return "(" + relocTarget(*r) + " & 0xFFFFu)";
            }
            throw Unsupported{fmt("reloc type %u on uimm", r->type)};
        }
        return hex(w & 0xFFFF);
    }
    // Shifted immediate of addis/lis/oris/xoris/andis.
    std::string immHi(u32 w) const {
        if (const Reloc* r = halfReloc()) {
            if (r->type == R_PPC_ADDR16_HA) {
                if (r->module == 0) return hex((r->target + 0x8000u) & 0xFFFF0000u);
                return "ha16(" + relocTarget(*r) + ")";
            }
            if (r->type == R_PPC_ADDR16_HI) {
                if (r->module == 0) return hex(r->target & 0xFFFF0000u);
                return "(" + relocTarget(*r) + " & 0xFFFF0000u)";
            }
            throw Unsupported{fmt("reloc type %u on hi imm", r->type)};
        }
        return hex((w & 0xFFFF) << 16);
    }

    std::string R(u32 n) const {
        return (gp_.on && ((gp_.local | gp_.wt) >> n & 1u)) ? fmt("_r%u", n) : fmt("c.r[%u]", n);
    }
    std::string F(u32 n) const { return f32Local_ ? fmt("_f%u", n) : fmt("c.f[%u]", n); }
    std::string P1(u32 n) const { return f32Local_ ? fmt("_p%u", n) : fmt("c.ps1[%u]", n); }
    std::string RA0(u32 a) const { return a ? R(a) : std::string("0u"); }
    std::string eaD(u32 a, u32 w) const { return a ? "(" + R(a) + " + " + immS(w) + ")" : immS(w); }
    std::string eaX(u32 a, u32 b) const { return a ? "(" + R(a) + " + " + R(b) + ")" : R(b); }

    // ---- branches ----
    std::string branchCond(u32 bo, u32 bi) {
        std::vector<std::string> parts;
        if (!(bo & 0x04)) {
            E("c.ctr--;");
            parts.push_back((bo & 0x02) ? "c.ctr == 0" : "c.ctr != 0");
        }
        if (!(bo & 0x10)) {
            const std::string t = fmt("c.crbit(%u)", bi);
            parts.push_back((bo & 0x08) ? t : "!" + t);
        }
        if (parts.empty()) return "true";
        std::string s = parts[0];
        for (size_t i = 1; i < parts.size(); i++) s += " && " + parts[i];
        return s;
    }
    // Wave 64: the return address store of a direct call. RT_LR (dropped by the play build) when the
    // callee never reads the LR it is entered with (lrneed); a plain store otherwise.
    std::string callLr(u32 tmod, u32 target) const {
        const std::string v = retAddr();
        const lrneed::State* s = lrneed::g_state;
        if (!s) return "c.lr = " + v + ";";
        const ModuleInfo* ti = infoOf(tmod);
        const bool keep = !ti || !ti->funcs.count(target) || s->need.count({tmod, target}) ||
                          s->keepAll.count({m_.id, f_.start});
        (keep ? lrneed::g_state->kept : lrneed::g_state->elided)++;
        return keep ? "c.lr = " + v + ";" : "RT_LR(c, " + v + ");";
    }
    void branchTo(u32 tmod, u32 target, bool link, const std::string& cond) {
        const bool always = cond == "true";
        if (link) {
            E(callLr(tmod, target));
            const std::string gs = gprCallSpill(pc_);
            if (!gs.empty()) E(gs);  // Wave 60: before the condition (see gpr::makePlan)
            const std::string sp = spillFpr(), rl = gprCallReload(pc_) + afterCall();
            const std::string call = sp + callExpr(tmod, target) + ";" + (rl.empty() ? "" : " " + rl);
            E(always ? call : "if (" + cond + ") { " + call + " }");
            return;
        }
        if (tmod == m_.id && inFunc(target)) {
            labels_.insert(target);
            std::string jump = fmt("goto L_%08X;", target);
            if (target <= pc_) jump = "{ c.poll(); " + jump + " }";  // back-edge: let interrupts in
            E(always ? jump : "if (" + cond + ") " + jump);
            return;
        }
        const std::string sp = spillFpr(true) + gprExit(pc_);
        const std::string call = sp + callExpr(tmod, target) + "; return;";
        E(always ? call : "if (" + cond + ") { " + call + " }");
    }

    void insn(u32 w);
    void op31(u32 w);
    void op63(u32 w);
    void op59(u32 w);
    void op4(u32 w);
    void loadStore(u32 op, u32 w);
    void trapCond(u32 to, const std::string& a, const std::string& b);
};

void FuncEmitter::computeCrLiveness() {
    const u32 base = bodyStart();
    if (f_.end <= base) return;
    const size_t n = size_t((f_.end - base) / 4u);
    preTargets_.clear();
    if (base != f_.start) preTargets_.insert(f_.start);

    std::vector<u8> crRead(n, 0), crWrite(n, 0), exitLive(n, 0);
    std::vector<std::vector<u32>> succ(n);

    auto addTarget = [&](size_t k, u32 tmod, u32 t) {
        if (tmod == m_.id && inFunc(t)) {
            preTargets_.insert(t);
            succ[k].push_back((t - base) / 4u);
        } else {
            exitLive[k] = 0xFFu;
        }
    };
    auto addFall = [&](size_t k) {
        if (k + 1 < n) succ[k].push_back(u32(k + 1));
        else exitLive[k] = 0xFFu;
    };

    for (size_t k = 0; k < n; k++) {
        const u32 pc = base + u32(k) * 4u;
        const u32 w = m_.word(pc);
        const u32 op = w >> 26;
        const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20);

        if (isPatchedAt(pc)) crRead[k] = 0xFFu;

        switch (op) {
        case 18: {  // b / bl
            u32 tmod = m_.id, t = 0;
            if (const Reloc* r = m_.isDol() ? nullptr : m_.relocOf(pc, false); r && r->type == R_PPC_REL24) {
                tmod = r->module;
                t = r->target;
            } else {
                const s32 li = sext(w & 0x03FFFFFC, 26);
                t = (w & 2) ? u32(li) : pc + u32(li);
            }
            if (w & 1u) {
                if (!(tmod == m_.id && t == pc + 4u)) {
                    crRead[k] |= 0x1Cu;   // PowerPC EABI: CR2..CR4 callee-saved
                    crWrite[k] |= 0xE3u;  // PowerPC EABI: CR0,CR1,CR5..CR7 volatile
                }
                addFall(k);
            } else {
                addTarget(k, tmod, t);
            }
            break;
        }
        case 16: {  // bc / bcl
            if (!(d & 0x10u)) crRead[k] |= u8(1u << (a >> 2));
            u32 tmod = m_.id, t = 0;
            if (const Reloc* r = m_.isDol() ? nullptr : m_.relocOf(pc, false); r && r->type == R_PPC_REL14) {
                tmod = r->module;
                t = r->target;
            } else {
                const s32 bd = sext16(w & 0xFFFC);
                t = (w & 2) ? u32(bd) : pc + u32(bd);
            }
            if (w & 1u) {
                crRead[k] = 0xFFu;
                addFall(k);
            } else {
                addTarget(k, tmod, t);
                if (!isUncond(d)) addFall(k);
            }
            break;
        }
        case 19: {
            const u32 xo = bits(w, 21, 30);
            if (xo == 16 || xo == 528) {
                const u32 effBo = (xo == 528) ? (d | 4u) : d;
                if (!(effBo & 0x10u)) crRead[k] |= u8(1u << (a >> 2));
                if (w & 1u) {
                    crRead[k] = 0xFFu;
                    addFall(k);
                } else {
                    if (xo == 528) {
                        auto it = mi_.jumpTables.find(pc);
                        if (it != mi_.jumpTables.end()) {
                            for (u32 t : it->second) {
                                if (!inFunc(t)) continue;
                                preTargets_.insert(t);
                                succ[k].push_back((t - base) / 4u);
                            }
                        }
                    }
                    exitLive[k] |= (xo == 16) ? 0x1Cu : 0xFFu;
                    if (!isUncond(effBo)) addFall(k);
                }
            } else {
                switch (xo) {
                case 257: case 449: case 193: case 225:
                case 33: case 289: case 129: case 417:
                    crRead[k] |= u8((1u << (a >> 2)) | (1u << (b >> 2)) | (1u << (d >> 2)));
                    break;
                case 0:  // mcrf
                    crRead[k] |= u8(1u << (a >> 2));
                    crWrite[k] |= u8(1u << (d >> 2));
                    break;
                default:
                    break;
                }
                addFall(k);
            }
            break;
        }
        case 3:  // twi
        case 17: // sc
            crRead[k] = 0xFFu;
            addFall(k);
            break;
        case 10: case 11:  // cmpli / cmpi
            crWrite[k] = u8(1u << (d >> 2));
            addFall(k);
            break;
        case 13: case 28: case 29:  // addic. / andi. / andis.
            crWrite[k] = 1u;
            addFall(k);
            break;
        case 20: case 21: case 23:  // rlw*
            if (w & 1u) crWrite[k] = 1u;
            addFall(k);
            break;
        case 31: {
            const u32 xo = bits(w, 21, 30), xo9 = bits(w, 22, 30);
            if (xo == 0 || xo == 32) {
                crWrite[k] = u8(1u << (d >> 2));
            } else if (xo == 4 || xo == 19) {  // tw / mfcr
                crRead[k] = 0xFFu;
            } else if (xo == 144) {  // mtcrf
                const u32 crm = bits(w, 12, 19);
                for (int i = 0; i < 8; i++)
                    if (crm & (0x80u >> i)) crWrite[k] |= u8(1u << i);
            } else if (xo == 512) {  // mcrxr
                crWrite[k] = u8(1u << (d >> 2));
            } else if (xo == 150) {  // stwcx.
                crWrite[k] = 1u;
            } else if ((w & 1u) && (
                xo9 == 266 || xo9 == 10 || xo9 == 138 || xo9 == 234 || xo9 == 202 ||
                xo9 == 40 || xo9 == 8 || xo9 == 136 || xo9 == 232 || xo9 == 200 ||
                xo9 == 104 || xo9 == 235 || xo9 == 75 || xo9 == 11 || xo9 == 491 || xo9 == 459 ||
                xo == 28 || xo == 60 || xo == 444 || xo == 412 || xo == 316 || xo == 476 ||
                xo == 124 || xo == 284 || xo == 24 || xo == 536 || xo == 792 || xo == 824 ||
                xo == 26 || xo == 922 || xo == 954)) {
                crWrite[k] = 1u;
            }
            addFall(k);
            break;
        }
        case 59:
            if (w & 1u) crWrite[k] = 1u << 1;
            addFall(k);
            break;
        case 63: {
            const u32 xo = bits(w, 21, 30);
            if (xo == 0 || xo == 32 || xo == 64) crWrite[k] = u8(1u << (d >> 2));
            else if (w & 1u) crWrite[k] = 1u << 1;
            addFall(k);
            break;
        }
        case 4: {
            const u32 xo10 = bits(w, 21, 30);
            if (xo10 == 0 || xo10 == 32 || xo10 == 64 || xo10 == 96) crWrite[k] = u8(1u << (d >> 2));
            else if (w & 1u) crWrite[k] = 1u << 1;
            addFall(k);
            break;
        }
        default:
            addFall(k);
            break;
        }
    }

    std::vector<u8> liveIn(n, 0);
    liveOut_.assign(n, 0);
    bool changed = true;
    while (changed) {
        changed = false;
        for (size_t k = n; k-- > 0;) {
            u8 out = exitLive[k];
            for (u32 s : succ[k]) out |= liveIn[s];
            const u8 in = u8(crRead[k] | (out & ~crWrite[k]));
            if (out != liveOut_[k] || in != liveIn[k]) {
                liveOut_[k] = out;
                liveIn[k] = in;
                changed = true;
            }
        }
    }
}

void FuncEmitter::analyzeFpr() {
    usesPs_ = false;
    hasPatch_ = false;
    f32Local_ = false;
    usedFprMask_ = 0u;
    writtenFprMask_ = 0u;
    f64Mask_ = 0u;
    savedFprMask_ = 0u;
    fprSavePcs_.clear();
    fprRestorePcs_.clear();
    if (!vitaMode_) return;

    // Prologue: from the entry to the first branch or branch target. A stfd fN (N >= 14) to the
    // stack there, before any instruction that could write fN, saves the caller's value.
    s32 saveOff[32];
    for (s32& o : saveOff) o = -1;
    if (bodyStart() == f_.start) {
        u32 maybeWritten = 0u;
        for (u32 pc = f_.start; pc < f_.end; pc += 4) {
            if (pc != f_.start && preTargets_.count(pc)) break;
            if (isPatchedAt(pc)) break;
            const u32 w = m_.word(pc);
            const u32 op = w >> 26;
            if (op == 16 || op == 18 || op == 19 || op == 17) break;
            const u32 d = bits(w, 6, 10), a = bits(w, 11, 15);
            const s32 off = s32(s16(u16(w & 0xFFFFu)));
            if (op == 54 && a == 1u && d >= 14u && !(maybeWritten & (1u << d)) && saveOff[d] < 0 && off >= 0) {
                saveOff[d] = off;
                fprSavePcs_.insert(pc);
                continue;
            }
            // Over-approximation of FPR writes (any FP load or arithmetic names its target in d).
            if (op == 48 || op == 49 || op == 50 || op == 51 || op == 56 || op == 57 || op == 59 || op == 63 || op == 4 ||
                (op == 31 && (bits(w, 21, 30) == 535 || bits(w, 21, 30) == 567 || bits(w, 21, 30) == 599 || bits(w, 21, 30) == 631))) {
                maybeWritten |= (1u << d);
            }
        }
    }

    auto markR = [&](u32 r) { usedFprMask_ |= (1u << r); };
    auto markW = [&](u32 r) { usedFprMask_ |= (1u << r); writtenFprMask_ |= (1u << r); };
    auto mark64 = [&](u32 r) { f64Mask_ |= (1u << r); };

    // Pass 1: collect used/written FPRs and direct 64-bit double seeds.
    for (u32 pc = bodyStart(); pc < f_.end; pc += 4) {
        if (isPatchedAt(pc)) {
            hasPatch_ = true;
            continue;
        }
        const u32 w = m_.word(pc);
        const u32 op = w >> 26;
        const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20), cc = bits(w, 21, 25);
        switch (op) {
        case 48: case 49: markW(d); break;  // lfs / lfsu
        case 52: case 53: markR(d); break;  // stfs / stfsu
        case 50: case 51: case 54: case 55: {  // lfd / stfd
            if (op == 54 && fprSavePcs_.count(pc)) break;  // prologue save (Wave 18)
            const s32 off = s32(s16(u16(w & 0xFFFFu)));
            if (op == 50 && a == 1u && d >= 14u && saveOff[d] >= 0 && off == saveOff[d]) {
                fprRestorePcs_.insert(pc);  // epilogue restore (Wave 18)
                savedFprMask_ |= (1u << d);
                break;
            }
            if (op == 50 || op == 51) { markW(d); mark64(d); }
            else { markR(d); mark64(d); }  // stfd / stfdu (non-save): preserve exact 64-bit payload
            break;
        }
        case 56: case 57: usesPs_ = true; markW(d); break;  // psq_l / psq_lu
        case 60: case 61: usesPs_ = true; markR(d); break;  // psq_st / psq_stu
        case 31: {
            const u32 xo = bits(w, 21, 30);
            if (xo == 535 || xo == 567) markW(d);
            else if (xo == 663 || xo == 695) markR(d);
            else if (xo == 599 || xo == 631) { markW(d); mark64(d); }        // lfdx / lfdux
            else if (xo == 727 || xo == 759 || xo == 983) { markR(d); mark64(d); }  // stfdx / stfdux / stfiwx
            break;
        }
        case 59: {
            const u32 xo = bits(w, 26, 30);
            markW(d);
            if (xo == 24 || xo == 22) { markR(b); }
            else if (xo == 25) { markR(a); markR(cc); }
            else if (xo == 18 || xo == 20 || xo == 21) { markR(a); markR(b); }
            else { markR(a); markR(b); markR(cc); }
            break;
        }
        case 63: {
            const u32 xo5 = bits(w, 26, 30), xo = bits(w, 21, 30);
            if (xo5 == 23) { markW(d); markR(a); markR(b); markR(cc); }
            else if (xo5 == 26) { markW(d); markR(b); }
            else if (xo5 == 18 || xo5 == 20 || xo5 == 21) { markW(d); markR(a); markR(b); mark64(d); mark64(a); mark64(b); }
            else if (xo5 == 22) { markW(d); markR(b); mark64(d); mark64(b); }
            else if (xo5 == 25) { markW(d); markR(a); markR(cc); mark64(d); mark64(a); mark64(cc); }
            else if (xo5 == 28 || xo5 == 29 || xo5 == 30 || xo5 == 31) {
                markW(d); markR(a); markR(b); markR(cc); mark64(d); mark64(a); mark64(b); mark64(cc);
            } else if (xo == 0 || xo == 32) {
                markR(a); markR(b);
            } else if (xo == 12 || xo == 40 || xo == 72 || xo == 136 || xo == 264) {
                markW(d); markR(b);
            } else if (xo == 14 || xo == 15) {
                markW(d); markR(b); mark64(d);  // fctiw / fctiwz: only dst holds 64-bit int payload
            } else if (xo == 583) {
                markW(d); mark64(d);  // mffs
            } else if (xo == 711) {
                markR(b); mark64(b);  // mtfsf
            }
            break;
        }
        case 4: {
            usesPs_ = true;
            const u32 xo10 = bits(w, 21, 30), xo6 = bits(w, 25, 30), xo5 = bits(w, 26, 30);
            if (xo10 == 0 || xo10 == 32 || xo10 == 64 || xo10 == 96) {
                markR(a); markR(b);
            } else if (xo10 == 40 || xo10 == 72 || xo10 == 136 || xo10 == 264) {
                markW(d); markR(b);
            } else if (xo10 == 528 || xo10 == 560 || xo10 == 592 || xo10 == 624) {
                markW(d); markR(a); markR(b);
            } else if (xo10 == 1014) {
                // dcbz_l
            } else if (xo6 == 6 || xo6 == 38) {
                markW(d);
            } else if (xo6 == 7 || xo6 == 39) {
                markR(d);
            } else {
                markW(d);
                if (xo5 == 24 || xo5 == 26) { markR(b); }
                else if (xo5 == 12 || xo5 == 13 || xo5 == 25) { markR(a); markR(cc); }
                else if (xo5 == 18 || xo5 == 20 || xo5 == 21) { markR(a); markR(b); }
                else { markR(a); markR(b); markR(cc); }
            }
            break;
        }
        default:
            break;
        }
    }

    // Any prologue stfd save without a matching epilogue lfd restore is treated as a regular stfd.
    for (auto it = fprSavePcs_.begin(); it != fprSavePcs_.end(); ) {
        const u32 d = bits(m_.word(*it), 6, 10);
        if (!(savedFprMask_ & (1u << d))) {
            markR(d);
            mark64(d);
            it = fprSavePcs_.erase(it);
        } else {
            ++it;
        }
    }

    // Pass 2: fixed-point propagation of f64Mask_ through bit-preserving ops (fmr/fabs/fneg/fnabs/fsel/frsqrte).
    if (!hasPatch_ && f64Mask_ != 0u) {
        bool changed = true;
        while (changed) {
            changed = false;
            const u32 prev = f64Mask_;
            for (u32 pc = bodyStart(); pc < f_.end; pc += 4) {
                const u32 w = m_.word(pc);
                if ((w >> 26) != 63u) continue;
                const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20), cc = bits(w, 21, 25);
                const u32 xo5 = bits(w, 26, 30), xo = bits(w, 21, 30);
                if (xo5 == 23) {  // fsel
                    if (f64Mask_ & ((1u << a) | (1u << b) | (1u << cc))) f64Mask_ |= (1u << d);
                } else if (xo5 == 26) {  // frsqrte
                    if (f64Mask_ & (1u << b)) f64Mask_ |= (1u << d);
                } else if (xo == 40 || xo == 72 || xo == 136 || xo == 264) {  // fneg / fmr / fnabs / fabs
                    if (f64Mask_ & (1u << b)) f64Mask_ |= (1u << d);
                }
            }
            changed = (f64Mask_ != prev);
        }
    }

    f32Local_ = !hasPatch_ && (usedFprMask_ != 0u);
    if (!f32Local_) {
        savedFprMask_ = 0u;
        f64Mask_ = 0u;
        fprSavePcs_.clear();
        fprRestorePcs_.clear();
    }
}

void FuncEmitter::updateMem1AfterInsn(u32 w) {
    if (!vitaMode_) return;
    const u32 op = w >> 26;
    const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20);
    switch (op) {
    case 14: {  // addi / li
        if (const Reloc* r = halfReloc()) {
            if (r->module == 0) {
                const u32 lo = u32(sext16(r->target & 0xFFFF));
                if (a == 0u) { regKind_[d] = PtrKind::Const; regConst_[d] = lo; }
                else if (regKind_[a] == PtrKind::Const) { regKind_[d] = PtrKind::Const; regConst_[d] = regConst_[a] + lo; }
                else regKind_[d] = PtrKind::Unknown;
            } else if (a != 0u && regKind_[a] == PtrKind::RelHi && r->type == R_PPC_ADDR16_LO) {
                regKind_[d] = PtrKind::Mem1;
            } else {
                regKind_[d] = PtrKind::Unknown;
            }
        } else {
            const s32 lo = sext16(w & 0xFFFFu);
            if (a == 0u) { regKind_[d] = PtrKind::Const; regConst_[d] = u32(lo); }
            else if (regKind_[a] == PtrKind::Const) { regKind_[d] = PtrKind::Const; regConst_[d] = regConst_[a] + u32(lo); }
            else if (regKind_[a] == PtrKind::Mem1 && lo >= -0x4000 && lo <= 0x4000) regKind_[d] = PtrKind::Mem1;
            else regKind_[d] = PtrKind::Unknown;
        }
        break;
    }
    case 15: {  // addis / lis
        if (const Reloc* r = halfReloc()) {
            if (r->module == 0) {
                const u32 hi = (r->type == R_PPC_ADDR16_HA) ? ((r->target + 0x8000u) & 0xFFFF0000u)
                                                            : (r->target & 0xFFFF0000u);
                if (a == 0u) { regKind_[d] = PtrKind::Const; regConst_[d] = hi; }
                else if (regKind_[a] == PtrKind::Const) { regKind_[d] = PtrKind::Const; regConst_[d] = regConst_[a] + hi; }
                else regKind_[d] = PtrKind::Unknown;
            } else if (a == 0u && r->type == R_PPC_ADDR16_HA) {
                regKind_[d] = PtrKind::RelHi;
            } else {
                regKind_[d] = PtrKind::Unknown;
            }
        } else {
            const u32 hi = (w & 0xFFFFu) << 16;
            if (a == 0u) { regKind_[d] = PtrKind::Const; regConst_[d] = hi; }
            else if (regKind_[a] == PtrKind::Const) { regKind_[d] = PtrKind::Const; regConst_[d] = regConst_[a] + hi; }
            else regKind_[d] = PtrKind::Unknown;
        }
        break;
    }
    case 24: {  // ori
        if (const Reloc* r = halfReloc()) {
            if (r->module == 0 && regKind_[d] == PtrKind::Const) {
                regKind_[a] = PtrKind::Const;
                regConst_[a] = regConst_[d] | (r->target & 0xFFFFu);
            } else {
                regKind_[a] = PtrKind::Unknown;
            }
        } else if (d == a && (w & 0xFFFFu) == 0u) {
            // nop: preserve
        } else if (regKind_[d] == PtrKind::Const) {
            regKind_[a] = PtrKind::Const;
            regConst_[a] = regConst_[d] | (w & 0xFFFFu);
        } else {
            regKind_[a] = PtrKind::Unknown;
        }
        break;
    }
    case 18: {  // b / bl
        if (w & 1u) {
            // bl .+4 just reads PC into LR; any real call clobbers caller-saved GPRs.
            const s32 li = sext(w & 0x03FFFFFC, 26);
            const bool isGetPc = !(w & 2u) && li == 4 && (m_.isDol() || !m_.relocOf(pc_, false));
            if (!isGetPc) clobberCallerSaved();
        }
        break;
    }
    case 16:  // bc
        if (w & 1u) clobberCallerSaved();
        break;
    case 19: {  // bclr / bcctr / cr ops
        const u32 xo = bits(w, 21, 30);
        if ((xo == 16u || xo == 528u) && (w & 1u)) clobberCallerSaved();
        break;
    }
    case 17: resetMem1State(); break;  // sc
    case 3: case 10: case 11: case 59: case 63: break;  // no GPR writes
    case 7: case 8: case 12: case 13: regKind_[d] = PtrKind::Unknown; break;
    case 20: case 21: case 23: case 25: case 26: case 27: case 28: case 29:
        regKind_[a] = PtrKind::Unknown; break;
    case 57: case 61: regKind_[a] = PtrKind::Unknown; break;  // psq_lu / psq_stu
    case 56: case 60: break;
    case 4: {
        const u32 xo6 = bits(w, 25, 30);
        if (xo6 == 38u || xo6 == 39u) regKind_[a] = PtrKind::Unknown;
        break;
    }
    case 31: {
        const u32 xo = bits(w, 21, 30);
        if (xo == 444u && d == b) {  // mr rA, rS
            regKind_[a] = regKind_[d];
            regConst_[a] = regConst_[d];
        } else if (xo == 0u || xo == 32u || xo == 4u || xo == 144u || xo == 146u || xo == 467u ||
                   xo == 512u || xo == 86u || xo == 54u || xo == 278u || xo == 246u || xo == 470u ||
                   xo == 982u || xo == 598u || xo == 854u || xo == 306u || xo == 566u || xo == 1014u ||
                   xo == 725u || xo == 151u || xo == 215u || xo == 407u || xo == 662u || xo == 918u ||
                   xo == 150u || xo == 663u || xo == 727u || xo == 983u) {
            // No GPR writes
        } else if (xo == 597u) {
            resetMem1State();  // lswi
        } else if (xo == 183u || xo == 247u || xo == 439u || xo == 695u || xo == 759u ||
                   xo == 567u || xo == 631u) {
            regKind_[a] = PtrKind::Unknown;
        } else if (xo == 23u || xo == 87u || xo == 279u || xo == 343u || xo == 534u || xo == 790u ||
                   xo == 20u || xo == 19u || xo == 83u || xo == 339u || xo == 371u) {
            regKind_[d] = PtrKind::Unknown;
        } else if (xo == 55u || xo == 119u || xo == 311u || xo == 375u) {
            regKind_[d] = PtrKind::Unknown;
            regKind_[a] = PtrKind::Unknown;
        } else if (xo == 535u || xo == 599u) {
            // lfsx / lfdx: no GPR write
        } else {
            // ALU / shift / logical op31 writes either d or a: conservatively clear both.
            regKind_[d] = PtrKind::Unknown;
            regKind_[a] = PtrKind::Unknown;
        }
        break;
    }
    default:
        if (op >= 32u && op <= 55u) {
            if (op == 46u) {  // lmw
                for (u32 i = d; i < 32u; i++) regKind_[i] = PtrKind::Unknown;
            } else {
                const bool upd = (op & 1u) && op != 47u;
                if (upd) {
                    const s32 disp = sext16(w & 0xFFFFu);
                    if (!halfReloc() && regKind_[a] == PtrKind::Const) regConst_[a] += u32(disp);
                    else if (!halfReloc() && regKind_[a] == PtrKind::Mem1 && disp >= -0x4000 && disp <= 0x4000) {}
                    else regKind_[a] = PtrKind::Unknown;
                }
                if (op <= 35u || (op >= 40u && op <= 43u)) regKind_[d] = PtrKind::Unknown;
            }
        }
        break;
    }
    regKind_[1] = regKind_[2] = regKind_[13] = PtrKind::Mem1;
}

std::string FuncEmitter::run() {
    std::vector<std::pair<size_t, u32>> marks;
    E(vitaMode_ ? "const GMem _m{g_mem}; (void)_m;" : "u8* const _m = g_mem; (void)_m;");  // Wave 64: biased base
    computeCrLiveness();
    analyzeFpr();
    if (vitaMode_) gp_ = gpr::makePlan(m_, mi_, f_, p_);
    if (gp_.on) {
        for (u32 r = 0; r < 32; r++)
            if ((gp_.local | gp_.wt) >> r & 1u) E(fmt("u32 _r%u = c.r[%u];", r, r));
        st_.gprFunctions++;
        for (auto& [pc, m] : gp_.elideSave) st_.gprElidedSaves += u32(__builtin_popcount(m));
        for (auto& [pc, m] : gp_.elideRestore) st_.gprElidedRestores += u32(__builtin_popcount(m));
        st_.gprCallSyncs += gp_.callSpill.size() + gp_.callReload.size();
    }
    if (f32Local_) {
        for (u32 k = 0; k < 32u; k++) {
            if (!(usedFprMask_ & (1u << k))) continue;
            if (isF64(k)) E(fmt("double _f%u = c.f[%u];", k, k));
            else E(fmt("float _f%u = float(c.f[%u]);", k, k));
            if (usesPs_) E(fmt("float _p%u = c.ps1[%u];", k, k));
        }
    }
    pendingRc0Reg_.clear();
    resetMem1State();
    // An alias (an entry point inside another function, reached through a pointer) is that whole
    // function entered at its own address: branches back into the part before it stay local.
    if (bodyStart() != f_.start) {
        labels_.insert(f_.start);
        E(fmt("goto L_%08X;", f_.start));
    }
    curIdx_ = 0;
    for (u32 pc = bodyStart(); pc < f_.end; pc += 4, curIdx_++) {
        pc_ = pc;
        if (preTargets_.count(pc)) resetMem1State();
        marks.push_back({lines_.size(), pc});
        const u32 w = m_.word(pc);
        if ((w >> 26) != 16u) pendingRc0Reg_.clear();
        // Patch point (config/<game>/patchpoints.txt): native mod code runs before the instruction,
        // with the registers as the game has them, and may skip it.
        const auto pp = m_.isDol() ? p_.patchPoints.find(pc) : p_.patchPoints.end();
        const bool patched = pp != p_.patchPoints.end();
        if (patched) {
            pendingRc0Reg_.clear();
            resetMem1State();
            E(fmt("if (PatchFn pp = g_patchPoints[%d]; pp && pp(c)) [[unlikely]] goto P_%08X;", pp->second, pc));
            st_.patchPoints++;
        } else {
            const u32 op = w >> 26;
            const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20);
            const u32 xo = bits(w, 21, 30);
            const bool isCmp = (op == 10 || op == 11 || (op == 31 && (xo == 0 || xo == 32)));
            const u32 crF = d >> 2;
            u32 boN = 0, biN = 0;
            if (isCmp && canFuseBc(pc + 4, crF, boN, biN)) {
                try {
                    const bool isSigned = (op == 11 || (op == 31 && xo == 0));
                    const std::string lhs = isSigned ? ("s32(" + R(a) + ")") : R(a);
                    std::string rhs;
                    if (op == 10) rhs = immU(w);
                    else if (op == 11) rhs = "s32(" + immS(w) + ")";
                    else if (xo == 0) rhs = "s32(" + R(b) + ")";
                    else rhs = R(b);
                    if (curIdx_ + 1 < liveOut_.size() && (liveOut_[curIdx_ + 1] & (1u << crF)) != 0u) {
                        if (isSigned) E(fmt("c.cmps(%u, ", crF) + lhs + ", " + rhs + ");");
                        else E(fmt("c.cmpu(%u, ", crF) + lhs + ", " + rhs + ");");
                    }
                    pc += 4;
                    curIdx_++;
                    pc_ = pc;
                    marks.push_back({lines_.size(), pc});
                    const u32 wn = m_.word(pc);
                    u32 tmod = m_.id, t = 0;
                    if (const Reloc* r = m_.isDol() ? nullptr : m_.relocOf(pc_, false); r && r->type == R_PPC_REL14) {
                        tmod = r->module;
                        t = r->target;
                    } else {
                        const s32 bd = sext16(wn & 0xFFFC);
                        t = (wn & 2) ? u32(bd) : pc_ + u32(bd);
                    }
                    branchTo(tmod, t, false, cmpRelCond(lhs, rhs, boN, biN));
                    st_.instructions += 2;
                    continue;
                } catch (const Unsupported& u) {
                    E(fmt("c.unimplemented(0x%Xu, 0x%08Xu);  // ", pc, w) + u.what);
                    st_.unsupported[u.what]++;
                    st_.instructions++;
                    continue;
                }
            }
        }
        try {
            insn(w);
        } catch (const Unsupported& u) {
            E(fmt("c.unimplemented(0x%Xu, 0x%08Xu);  // ", pc, w) + u.what);
            st_.unsupported[u.what]++;
        }
        if (gp_.on) {  // Wave 60: r1/r2/r13 writes go to c.r as well
            const u32 wtDef = gpr::decode(w).def & gp_.wt;
            if (wtDef) E(regList(wtDef, "c.r[%u] = _r%u;"));
        }
        updateMem1AfterInsn(w);
        if (patched) { resetMem1State(); E(fmt("P_%08X:;", pc)); }
        st_.instructions++;
    }
    // Running off the end continues into the next function.
    const u32 last = m_.word(f_.end - 4);
    const u32 lop = last >> 26;
    const bool ends = (lop == 18 && !(last & 1)) ||
                      (lop == 19 && (bits(last, 21, 30) == 16 || bits(last, 21, 30) == 528) && !(last & 1) &&
                       isUncond(bits(last, 6, 10) | (bits(last, 21, 30) == 528 ? 4 : 0)));
    pc_ = f_.end - 4;
    std::string text;
    size_t mi = 0;
    for (size_t i = 0; i <= lines_.size(); i++) {
        while (mi < marks.size() && marks[mi].first == i) {
            if (labels_.count(marks[mi].second)) text += fmt("L_%08X:;\n", marks[mi].second);
            mi++;
        }
        if (i < lines_.size()) {
            text += lines_[i];
            text += '\n';
        }
    }
    if (!ends) text += "    " + spillFpr(true) + gprExit(f_.end) + callExpr(m_.id, f_.end) + "; return;\n";
    return text;
}

void FuncEmitter::trapCond(u32 to, const std::string& a, const std::string& b) {
    std::vector<std::string> c;
    if (to & 16) c.push_back("s32(" + a + ") < s32(" + b + ")");
    if (to & 8) c.push_back("s32(" + a + ") > s32(" + b + ")");
    if (to & 4) c.push_back(a + " == " + b);
    if (to & 2) c.push_back(a + " < " + b);
    if (to & 1) c.push_back(a + " > " + b);
    if (c.empty()) return;
    std::string s = c[0];
    for (size_t i = 1; i < c.size(); i++) s += " || " + c[i];
    if (to == 31) E(fmt("c.trap(0x%Xu);", pc_));
    else E("if (" + s + fmt(") c.trap(0x%Xu);", pc_));
}

void FuncEmitter::insn(u32 w) {
    const u32 op = w >> 26;
    const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20);
    switch (op) {
    case 18: {  // b / bl
        u32 tmod = m_.id, t;
        if (const Reloc* r = m_.isDol() ? nullptr : m_.relocOf(pc_, false); r && r->type == R_PPC_REL24) {
            tmod = r->module;
            t = r->target;
        } else {
            const s32 li = sext(w & 0x03FFFFFC, 26);
            t = (w & 2) ? u32(li) : pc_ + u32(li);
        }
        if ((w & 1) && tmod == m_.id && t == pc_ + 4) {  // bl to the next instruction: just reads the PC
            E("c.lr = " + retAddr() + ";");
            return;
        }
        branchTo(tmod, t, w & 1, "true");
        return;
    }
    case 16: {  // bc
        u32 tmod = m_.id, t;
        if (const Reloc* r = m_.isDol() ? nullptr : m_.relocOf(pc_, false); r && r->type == R_PPC_REL14) {
            tmod = r->module;
            t = r->target;
        } else {
            const s32 bd = sext16(w & 0xFFFC);
            t = (w & 2) ? u32(bd) : pc_ + u32(bd);
        }
        if (!pendingRc0Reg_.empty()) {
            const std::string reg = std::move(pendingRc0Reg_);
            pendingRc0Reg_.clear();
            branchTo(tmod, t, false, cmpRelCond("s32(" + reg + ")", "0", d, a));
            return;
        }
        branchTo(tmod, t, w & 1, branchCond(d, a));
        return;
    }
    case 19: {
        const u32 xo = bits(w, 21, 30);
        const bool lk = w & 1;
        if (xo == 16) {  // bclr
            const std::string cond = branchCond(d, a);
            const std::string sp = spillFpr(!lk) + (lk ? std::string() : gprExit(pc_)), rl = afterCall();
            if (lk) E("{ const u32 t = c.lr; c.lr = " + retAddr() + "; if (" + cond + ") { " + sp + "c.call(t);" + (rl.empty() ? "" : " " + rl) + " } }");
            else E(cond == "true" ? (sp + "return;") : "if (" + cond + ") { " + sp + "return; }");
            return;
        }
        if (xo == 528) {  // bcctr
            const std::string cond = branchCond(d | 4, a);
            const std::string sp = spillFpr(!lk) + (lk ? std::string() : gprExit(pc_)), rl = afterCall();
            if (lk) {
                E("c.lr = " + retAddr() + ";");
                const std::string body = sp + "c.call(c.ctr);" + (rl.empty() ? "" : " " + rl);
                E(cond == "true" ? body : "if (" + cond + ") { " + body + " }");
                return;
            }
            auto it = mi_.jumpTables.find(pc_);
            if (it != mi_.jumpTables.end()) {
                std::set<u32> targets(it->second.begin(), it->second.end());
                std::string cases;
                for (u32 t : targets) {
                    if (!inFunc(t)) continue;
                    labels_.insert(t);
                    cases += fmt(" case 0x%Xu: goto L_%08X;", m_.isDol() ? t : (t & 0xFFFFFF), t);
                }
                const std::string sel =
                    m_.isDol() ? std::string("c.ctr") : fmt("(c.ctr - g_relBase[%u][%u])", m_.id, relSecOf(f_.start));
                E("if (" + cond + ") { switch (" + sel + ") {" + cases + " default: " + sp + "c.call(c.ctr); return; } }");
                return;
            }
            E(cond == "true" ? (sp + "c.call(c.ctr); return;") : "if (" + cond + ") { " + sp + "c.call(c.ctr); return; }");
            return;
        }
        const std::string ea = fmt("c.crbit(%u)", a), eb = fmt("c.crbit(%u)", b);
        std::string v;
        switch (xo) {
        case 257: v = ea + " && " + eb; break;            // crand
        case 449: v = ea + " || " + eb; break;            // cror
        case 193: v = ea + " != " + eb; break;            // crxor
        case 225: v = "!(" + ea + " && " + eb + ")"; break;  // crnand
        case 33: v = "!(" + ea + " || " + eb + ")"; break;   // crnor
        case 289: v = ea + " == " + eb; break;            // creqv
        case 129: v = ea + " && !" + eb; break;           // crandc
        case 417: v = ea + " || !" + eb; break;           // crorc
        default: break;
        }
        if (!v.empty()) {
            E(fmt("c.setCrbit(%u, ", d) + v + ");");
            return;
        }
        if (xo == 0) {  // mcrf
            E(fmt("c.cr[%u] = c.cr[%u];", d >> 2, a >> 2));
            return;
        }
        if (xo == 150) {  // isync
            E("// isync");
            return;
        }
        throw Unsupported{fmt("op19 xo%u", xo)};
    }
    case 3: trapCond(d, R(a), immS(w)); return;  // twi
    case 7: E(R(d) + " = " + R(a) + " * " + immS(w) + ";"); return;  // mulli
    case 8: E(R(d) + " = c.addCarry(~" + R(a) + ", " + immS(w) + ", 1);"); return;  // subfic
    case 10: E(fmt("c.cmpu(%u, ", d >> 2) + R(a) + ", " + immU(w) + ");"); return;  // cmpli
    case 11: E(fmt("c.cmps(%u, s32(", d >> 2) + R(a) + "), s32(" + immS(w) + "));"); return;  // cmpi
    case 12: E(R(d) + " = c.addCarry(" + R(a) + ", " + immS(w) + ", 0);"); return;  // addic
    case 13:  // addic.
        E(R(d) + " = c.addCarry(" + R(a) + ", " + immS(w) + ", 0);");
        emitRc0(R(d));
        return;
    case 14: E(R(d) + " = " + (a ? R(a) + " + " + immS(w) : immS(w)) + ";"); return;  // addi / li
    case 15: E(R(d) + " = " + (a ? R(a) + " + " + immHi(w) : immHi(w)) + ";"); return;  // addis / lis
    case 17: E("c.syscall();"); return;  // sc
    case 20: case 21: case 23: {  // rlwimi / rlwinm / rlwnm
        const u32 mb = bits(w, 21, 25), me = bits(w, 26, 30);
        const u32 mask = maskOf(mb, me);
        std::string rot;
        if (op == 23) rot = "c.rotl(" + R(d) + ", " + R(b) + ")";
        else rot = b ? "c.rotl(" + R(d) + ", " + fmt("%u", b) + ")" : R(d);
        if (op == 20) E(R(a) + " = (" + rot + " & " + hex(mask) + ") | (" + R(a) + " & " + hex(~mask) + ");");
        else E(R(a) + " = " + (mask == 0xFFFFFFFFu ? rot : rot + " & " + hex(mask)) + ";");
        if (w & 1) emitRc0(R(a));
        return;
    }
    case 24: E(R(a) + " = " + R(d) + " | " + immU(w) + ";"); return;  // ori (nop when all zero)
    case 25: E(R(a) + " = " + R(d) + " | " + immHi(w) + ";"); return;  // oris
    case 26: E(R(a) + " = " + R(d) + " ^ " + immU(w) + ";"); return;  // xori
    case 27: E(R(a) + " = " + R(d) + " ^ " + immHi(w) + ";"); return;  // xoris
    case 28:  // andi.
        E(R(a) + " = " + R(d) + " & " + immU(w) + ";");
        emitRc0(R(a));
        return;
    case 29:  // andis.
        E(R(a) + " = " + R(d) + " & " + immHi(w) + ";");
        emitRc0(R(a));
        return;
    case 31: op31(w); return;
    case 59: op59(w); return;
    case 63: op63(w); return;
    case 4: op4(w); return;
    case 56: case 57: case 60: case 61: {  // psq_l / psq_lu / psq_st / psq_stu
        const bool wbit = bits(w, 16, 16), upd = op == 57 || op == 61;
        const u32 i = bits(w, 17, 19);
        const s32 off = sext(w & 0xFFF, 12);
        const std::string ea = a ? "(" + R(a) + fmt(" + 0x%Xu)", u32(off)) : hex(u32(off));
        if (f32Local_) {
            std::string call;
            if (isF64(d)) {
                call = (op < 60)
                    ? fmt("{ float _t0; c.psqLoadFastF(_m, _t0, _p%u, %u, %%s, %s, %u); _f%u = double(_t0); }", d, d, wbit ? "true" : "false", i, d)
                    : fmt("{ float _t0 = float(_f%u); c.psqStoreFastF(_m, _t0, _p%u, %u, %%s, %s, %u); }", d, d, d, wbit ? "true" : "false", i);
            } else {
                call = (op < 60)
                    ? fmt("c.psqLoadFastF(_m, _f%u, _p%u, %u, %%s, %s, %u);", d, d, d, wbit ? "true" : "false", i)
                    : fmt("c.psqStoreFastF(_m, _f%u, _p%u, %u, %%s, %s, %u);", d, d, d, wbit ? "true" : "false", i);
            }
            if (upd) E("{ const u32 ea = " + ea + "; " + fmt(call.c_str(), "ea") + " " + R(a) + " = ea; }");
            else E(fmt(call.c_str(), ea.c_str()));
        } else {
            const char* fn = op < 60 ? "psqLoadFast" : "psqStoreFast";
            if (upd) E(fmt("{ const u32 ea = %s; c.%s(_m, %u, ea, %s, %u); ", ea.c_str(), fn, d, wbit ? "true" : "false", i) + R(a) + " = ea; }");
            else E(fmt("c.%s(_m, %u, %s, %s, %u);", fn, d, ea.c_str(), wbit ? "true" : "false", i));
        }
        return;
    }
    default:
        if (op >= 32 && op <= 55) {
            loadStore(op, w);
            return;
        }
        throw Unsupported{fmt("op%u", op)};
    }
}

void FuncEmitter::loadStore(u32 op, u32 w) {
    const u32 d = bits(w, 6, 10), a = bits(w, 11, 15);
    const bool upd = (op & 1) && op != 47 && op != 46;  // odd opcodes are the update forms (except lmw/stmw)
    const bool mem1Base = isProvablyMem1LoadStore(op, d, a, w);
    const std::string sfx = mem1Base ? "_mem(_m, " : "_m(_m, ";
    const std::string ea = upd ? "ea" : eaD(a, w);
    std::string body;
    switch (op) {
    case 32: case 33:
        if (op == 32 && (maskAt(gp_.elideRestore, pc_) >> d & 1u)) {  // Wave 60: restore of the caller's value
            E(fmt("_r%u = c.r[%u];", d, d));
            return;
        }
        body = R(d) + " = rd32" + sfx + ea + ");";
        break;
    case 34: case 35: body = R(d) + " = rd8" + sfx + ea + ");"; break;
    case 36: case 37:
        if (op == 36 && (maskAt(gp_.elideSave, pc_) >> d & 1u)) {  // Wave 60: save never read back
            if (gpr::g_testStubs) E("rt_telide(c, " + ea + ", " + R(d) + ");");
            return;
        }
        body = "wr32" + sfx + ea + ", " + R(d) + ");";
        break;
    case 38: case 39: body = "wr8" + sfx + ea + ", " + R(d) + ");"; break;
    case 40: case 41: body = R(d) + " = rd16" + sfx + ea + ");"; break;
    case 42: case 43: body = R(d) + " = u32(s32(s16(u16(rd16" + sfx + ea + ")))));"; break;
    case 44: case 45: body = "wr16" + sfx + ea + ", " + R(d) + ");"; break;
    case 46:  // lmw
        if (gp_.on) {
            const u32 el = maskAt(gp_.elideRestore, pc_);
            std::string t = "{ const u32 ea = " + eaD(a, w) + ";";
            for (u32 i = d; i < 32; i++)
                t += (el >> i & 1u) ? fmt(" _r%u = c.r[%u];", i, i) : " " + R(i) + " = rd32" + sfx + fmt("ea + %uu);", (i - d) * 4);
            E(t + " }");
            return;
        }
        E("{ const u32 ea = " + eaD(a, w) + ";" + fmt(" for (u32 i = %u; i < 32; i++) c.r[i] = rd32%sea + (i - %u) * 4); }", d, sfx.c_str(), d));
        return;
    case 47:  // stmw
        if (gp_.on) {
            const u32 el = maskAt(gp_.elideSave, pc_);
            std::string t = "{ const u32 ea = " + eaD(a, w) + ";";
            for (u32 i = d; i < 32; i++) {
                if (el >> i & 1u) { if (gpr::g_testStubs) t += fmt(" rt_telide(c, ea + %uu, ", (i - d) * 4) + R(i) + ");"; }
                else t += " wr32" + sfx + fmt("ea + %uu, ", (i - d) * 4) + R(i) + ");";
            }
            E(t + " }");
            return;
        }
        E("{ const u32 ea = " + eaD(a, w) + ";" + fmt(" for (u32 i = %u; i < 32; i++) wr32%sea + (i - %u) * 4, c.r[i]); }", d, sfx.c_str(), d));
        return;
    case 48: case 49:
        if (f32Local_) {
            if (isF64(d)) {
                body = usesPs_ ? (fmt("{ const float _t = rdf32f%s", sfx.c_str()) + ea + fmt("); _f%u = double(_t); _p%u = _t; }", d, d))
                               : (fmt("_f%u = rdf32%s", d, sfx.c_str()) + ea + ");");
            } else {
                body = usesPs_ ? (fmt("_f%u = _p%u = rdf32f%s", d, d, sfx.c_str()) + ea + ");")
                               : (fmt("_f%u = rdf32f%s", d, sfx.c_str()) + ea + ");");
            }
        } else if (vitaMode_ && !usesPs_) {
            body = fmt("c.f[%u] = rdf32%s", d, sfx.c_str()) + ea + ");";
        } else {
            body = fmt("{ const float _t = rdf32f%s", sfx.c_str()) + ea + fmt("); c.f[%u] = double(_t); c.ps1[%u] = _t; }", d, d);
        }
        break;
    case 50: case 51:
        if (fprRestorePcs_.count(pc_)) {
            body = fmt("c.f[%u] = rdf64", d) + sfx + ea + ");";
            if (usedFprMask_ & (1u << d)) body += isF64(d) ? fmt(" _f%u = c.f[%u];", d, d) : fmt(" _f%u = float(c.f[%u]);", d, d);
            break;
        }
        body = F(d) + " = rdf64" + sfx + ea + ");";
        break;
    case 52: case 53: body = ((f32Local_ && !isF64(d)) ? "wrf32f" : "wrf32") + sfx + ea + ", " + F(d) + ");"; break;
    case 54: case 55:
        body = "wrf64" + sfx + ea + ", " + (fprSavePcs_.count(pc_) ? fmt("c.f[%u]", d) : ((f32Local_ && !isF64(d)) ? ("double(" + F(d) + ")") : F(d))) + ");";
        break;
    default: throw Unsupported{fmt("op%u", op)};
    }
    if (upd) {
        const bool isLoad = op <= 35 || (op >= 40 && op <= 43) || op == 48 || op == 49 || op == 50 || op == 51;
        // Load with update: the loaded register wins over rA only in invalid forms (rA == rD).
        if (isLoad) E("{ const u32 ea = " + R(a) + " + " + immS(w) + "; " + R(a) + " = ea; " + body + " }");
        else E("{ const u32 ea = " + R(a) + " + " + immS(w) + "; " + body + " " + R(a) + " = ea; }");
    } else {
        E(body);
    }
}

void FuncEmitter::op31(u32 w) {
    const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20);
    const u32 xo = bits(w, 21, 30), xo9 = bits(w, 22, 30);
    const bool rc = w & 1, oe = bits(w, 21, 21);
    const std::string D = R(d), A = R(a), B = R(b);
    // XO-form arithmetic (OE in bit 21).
    std::string arith;
    switch (xo9) {
    case 266: arith = A + " + " + B; break;                              // add
    case 10: arith = "c.addCarry(" + A + ", " + B + ", 0)"; break;       // addc
    case 138: arith = "c.addCarry(" + A + ", " + B + ", c.ca)"; break;   // adde
    case 234: arith = "c.addCarry(" + A + ", 0xFFFFFFFFu, c.ca)"; break; // addme
    case 202: arith = "c.addCarry(" + A + ", 0u, c.ca)"; break;          // addze
    case 40: arith = B + " - " + A; break;                               // subf
    case 8: arith = "c.addCarry(~" + A + ", " + B + ", 1)"; break;       // subfc
    case 136: arith = "c.addCarry(~" + A + ", " + B + ", c.ca)"; break;  // subfe
    case 232: arith = "c.addCarry(~" + A + ", 0xFFFFFFFFu, c.ca)"; break;  // subfme
    case 200: arith = "c.addCarry(~" + A + ", 0u, c.ca)"; break;         // subfze
    case 104: arith = "0u - " + A; break;                                // neg
    case 235: arith = A + " * " + B; break;                              // mullw
    case 75: arith = "c.mulhw(" + A + ", " + B + ")"; break;             // mulhw
    case 11: arith = "c.mulhwu(" + A + ", " + B + ")"; break;            // mulhwu
    case 491: arith = "c.divw(" + A + ", " + B + ")"; break;             // divw
    case 459: arith = "c.divwu(" + A + ", " + B + ")"; break;            // divwu
    default: break;
    }
    if (!arith.empty()) {
        if (oe) throw Unsupported{fmt("op31 xo%u with OE", xo9)};
        E(D + " = " + arith + ";");
        if (rc) emitRc0(D);
        return;
    }
    // X-form logical: rS = d, rA = a (destination).
    std::string logic;
    switch (xo) {
    case 28: logic = R(d) + " & " + B; break;                // and
    case 60: logic = R(d) + " & ~" + B; break;               // andc
    case 444: logic = d == b ? R(d) : R(d) + " | " + B; break;  // or / mr
    case 412: logic = R(d) + " | ~" + B; break;              // orc
    case 316: logic = R(d) + " ^ " + B; break;               // xor
    case 476: logic = "~(" + R(d) + " & " + B + ")"; break;  // nand
    case 124: logic = "~(" + R(d) + " | " + B + ")"; break;  // nor
    case 284: logic = "~(" + R(d) + " ^ " + B + ")"; break;  // eqv
    case 24: logic = "c.slw(" + R(d) + ", " + B + ")"; break;  // slw
    case 536: logic = "c.srw(" + R(d) + ", " + B + ")"; break; // srw
    case 792: logic = "c.sraw(" + R(d) + ", " + B + ")"; break;  // sraw
    case 824: logic = "c.sraw(" + R(d) + ", " + fmt("%uu", b) + ")"; break;  // srawi
    case 26: logic = "c.cntlzw(" + R(d) + ")"; break;          // cntlzw
    case 922: logic = "u32(s32(s16(u16(" + R(d) + "))))"; break;  // extsh
    case 954: logic = "u32(s32(s8(u8(" + R(d) + "))))"; break;    // extsb
    default: break;
    }
    if (!logic.empty()) {
        E(A + " = " + logic + ";");
        if (rc) emitRc0(A);
        return;
    }
    const std::string ea = eaX(a, b);
    auto upd = [&](const std::string& body) { E("{ const u32 ea = " + A + " + " + B + "; " + body + " }"); };
    switch (xo) {
    case 0: E(fmt("c.cmps(%u, s32(", d >> 2) + A + "), s32(" + B + "));"); return;  // cmp
    case 32: E(fmt("c.cmpu(%u, ", d >> 2) + A + ", " + B + ");"); return;          // cmpl
    case 4: trapCond(d, A, B); return;                                            // tw
    case 23: E(D + " = rd32_m(_m, " + ea + ");"); return;                                // lwzx
    case 55: upd(A + " = ea; " + D + " = rd32_m(_m, ea);"); return;                      // lwzux
    case 87: E(D + " = rd8_m(_m, " + ea + ");"); return;                                 // lbzx
    case 119: upd(A + " = ea; " + D + " = rd8_m(_m, ea);"); return;                      // lbzux
    case 279: E(D + " = rd16_m(_m, " + ea + ");"); return;                               // lhzx
    case 311: upd(A + " = ea; " + D + " = rd16_m(_m, ea);"); return;                     // lhzux
    case 343: E(D + " = u32(s32(s16(u16(rd16_m(_m, " + ea + ")))));"); return;           // lhax
    case 375: upd(A + " = ea; " + D + " = u32(s32(s16(u16(rd16_m(_m, ea)))));"); return; // lhaux
    case 151: E("wr32_m(_m, " + ea + ", " + D + ");"); return;                           // stwx
    case 183: upd("wr32_m(_m, ea, " + D + "); " + A + " = ea;"); return;                 // stwux
    case 215: E("wr8_m(_m, " + ea + ", " + D + ");"); return;                            // stbx
    case 247: upd("wr8_m(_m, ea, " + D + "); " + A + " = ea;"); return;                  // stbux
    case 407: E("wr16_m(_m, " + ea + ", " + D + ");"); return;                           // sthx
    case 439: upd("wr16_m(_m, ea, " + D + "); " + A + " = ea;"); return;                 // sthux
    case 534: E(D + " = bswap32(rd32_m(_m, " + ea + "));"); return;                      // lwbrx
    case 662: E("wr32_m(_m, " + ea + ", bswap32(" + D + "));"); return;                  // stwbrx
    case 790: E(D + " = bswap16(u16(rd16_m(_m, " + ea + ")));"); return;                 // lhbrx
    case 918: E("wr16_m(_m, " + ea + ", bswap16(u16(" + D + ")));"); return;             // sthbrx
    case 20: E(D + " = rd32_m(_m, " + ea + ");"); return;                                // lwarx
    case 150:                                                                      // stwcx.
        E("wr32_m(_m, " + ea + ", " + D + ");");
        E("c.cr[0] = u8(2 | c.so);");
        return;
    case 535:
        if (f32Local_) {
            if (isF64(d)) E(usesPs_ ? (fmt("{ const float _t = rdf32f_m(_m, ") + ea + fmt("); _f%u = double(_t); _p%u = _t; }", d, d))
                                    : (fmt("_f%u = rdf32_m(_m, ", d) + ea + ");"));
            else E(usesPs_ ? (fmt("_f%u = _p%u = rdf32f_m(_m, ", d, d) + ea + ");") : (fmt("_f%u = rdf32f_m(_m, ", d) + ea + ");"));
        }
        else if (vitaMode_ && !usesPs_) E(fmt("c.f[%u] = rdf32_m(_m, ", d) + ea + ");");
        else E(fmt("{ const float _t = rdf32f_m(_m, ") + ea + fmt("); c.f[%u] = double(_t); c.ps1[%u] = _t; }", d, d));
        return;  // lfsx
    case 567:
        if (f32Local_) {
            if (isF64(d)) upd(A + " = ea; " + (usesPs_ ? fmt("{ const float _t = rdf32f_m(_m, ea); _f%u = double(_t); _p%u = _t; }", d, d)
                                                       : fmt("_f%u = rdf32_m(_m, ea);", d)));
            else upd(A + " = ea; " + (usesPs_ ? fmt("_f%u = _p%u = rdf32f_m(_m, ea);", d, d) : fmt("_f%u = rdf32f_m(_m, ea);", d)));
        }
        else if (vitaMode_ && !usesPs_) upd(A + " = ea; " + fmt("c.f[%u] = rdf32_m(_m, ea);", d));
        else upd(A + " = ea; " + fmt("{ const float _t = rdf32f_m(_m, ea); c.f[%u] = double(_t); c.ps1[%u] = _t; }", d, d));
        return;  // lfsux
    case 599: E(F(d) + " = rdf64_m(_m, " + ea + ");"); return;                           // lfdx
    case 631: upd(A + " = ea; " + F(d) + " = rdf64_m(_m, ea);"); return;                 // lfdux
    case 663: E(((f32Local_ && !isF64(d)) ? "wrf32f_m(_m, " : "wrf32_m(_m, ") + ea + ", " + F(d) + ");"); return;                       // stfsx
    case 695: upd(((f32Local_ && !isF64(d)) ? "wrf32f_m(_m, ea, " : "wrf32_m(_m, ea, ") + F(d) + "); " + A + " = ea;"); return;             // stfsux
    case 727: E("wrf64_m(_m, " + ea + ", " + F(d) + ");"); return;                       // stfdx
    case 759: upd("wrf64_m(_m, ea, " + F(d) + "); " + A + " = ea;"); return;             // stfdux
    case 983: E("wr32_m(_m, " + ea + ", u32(bits64(" + F(d) + ")));"); return;           // stfiwx
    case 19: E(D + " = c.getCr();"); return;                                       // mfcr
    case 144: E(fmt("c.mtcrf(0x%Xu, ", bits(w, 12, 19)) + D + ");"); return;      // mtcrf
    case 83: E(D + " = c.msr;"); return;                                           // mfmsr
    case 146: E("c.mtmsr(" + D + ");"); return;                                    // mtmsr
    case 339: case 467: case 371: {                                                // mfspr / mtspr / mftb
        const u32 n = a | (b << 5);
        if (xo == 371) {
            E(D + (n == 269 ? " = c.timebaseHi();" : " = c.timebaseLo();"));
            return;
        }
        const bool to = xo == 467;
        std::string reg;
        if (n == 8) reg = "c.lr";
        else if (n == 9) reg = "c.ctr";
        else if (n >= 912 && n <= 919) reg = fmt("c.gqr[%u]", n - 912);
        if (n == 1) E(to ? "c.setXer(" + D + ");" : D + " = c.getXer();");
        else if (!reg.empty()) E(to ? reg + " = " + D + ";" : D + " = " + reg + ";");
        else E(to ? fmt("c.mtspr(%u, ", n) + D + ");" : D + fmt(" = c.mfspr(%u);", n));
        return;
    }
    case 512:  // mcrxr
        E(fmt("c.cr[%u] = u8(c.so << 3 | c.ov << 2 | c.ca << 1); c.so = c.ov = c.ca = 0;", d >> 2));
        return;
    case 86: case 54: case 278: case 246: case 470: case 982: case 598: case 854: case 306: case 566:
        E("// cache/sync");
        return;
    case 1014: E("c.dcbz(" + ea + ");"); return;  // dcbz
    case 597: E(fmt("c.lswi(%u, ", d) + RA0(a) + fmt(", %u);", b ? b : 32)); return;   // lswi
    case 725: E(fmt("c.stswi(%u, ", d) + RA0(a) + fmt(", %u);", b ? b : 32)); return;  // stswi
    default: throw Unsupported{fmt("op31 xo%u", xo)};
    }
}

void FuncEmitter::op59(u32 w) {
    const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20), cc = bits(w, 21, 25);
    const u32 xo = bits(w, 26, 30);
    if (vitaMode_) {
        // Wave 30: per-register typed FPR locals. When all inputs are float locals, compute in
        // native 32-bit float; when any input is a 64-bit double local (e.g. int->float via
        // lfd 2^52 + fsubs), compute in double FIRST and round to float (exact Gekko op59 semantics).
        const std::string A = F(a), B = F(b), C = F(cc);
        bool inDouble = !f32Local_;
        if (f32Local_) {
            if (xo == 24 || xo == 22) inDouble = isF64(b);
            else if (xo == 25) inDouble = isF64(a) || isF64(cc);
            else if (xo == 18 || xo == 20 || xo == 21) inDouble = isF64(a) || isF64(b);
            else inDouble = isF64(a) || isF64(b) || isF64(cc);
        }
        std::string e;
        switch (xo) {
        case 21: e = A + " + " + B; break;
        case 20: e = A + " - " + B; break;
        case 25: e = A + " * " + C; break;
        case 18: e = A + " / " + B; break;
        case 29: e = "(" + A + " * " + C + " + " + B + ")"; break;
        case 28: e = "(" + A + " * " + C + " - " + B + ")"; break;
        case 31: e = "-(" + A + " * " + C + " + " + B + ")"; break;
        case 30: e = "-(" + A + " * " + C + " - " + B + ")"; break;
        case 24: e = inDouble ? ("c.fres(" + B + ")") : ("c.fres_f(" + B + ")"); break;
        case 22: e = inDouble ? ("__builtin_sqrt(" + B + ")") : ("__builtin_sqrtf(" + B + ")"); break;
        default: throw Unsupported{fmt("op59 xo%u", xo)};
        }
        if (f32Local_) {
            const std::string resF = inDouble ? ("float(" + e + ")") : e;
            if (isF64(d)) {
                if (usesPs_) E(fmt("{ const float t = %s; _f%u = double(t); _p%u = t; }", resF.c_str(), d, d));
                else E(fmt("_f%u = double(%s);", d, resF.c_str()));
            } else {
                if (usesPs_) E(fmt("{ const float t = %s; _f%u = t; _p%u = t; }", resF.c_str(), d, d));
                else E(fmt("_f%u = %s;", d, resF.c_str()));
            }
        } else if (usesPs_) {
            E(fmt("{ const float t = float(%s); c.f[%u] = double(t); c.ps1[%u] = t; }", e.c_str(), d, d));
        } else {
            E(fmt("c.f[%u] = double(float(%s));", d, e.c_str()));
        }
        if (w & 1) E("c.rc1();");
        return;
    }
    const std::string A = F(a), B = F(b), C = F(cc);
    std::string e;
    switch (xo) {
    case 21: e = A + " + " + B; break;
    case 20: e = A + " - " + B; break;
    case 25: e = A + " * " + C; break;
    case 18: e = A + " / " + B; break;
    case 29: e = "__builtin_fma(" + A + ", " + C + ", " + B + ")"; break;
    case 28: e = "__builtin_fma(" + A + ", " + C + ", -" + B + ")"; break;
    case 31: e = "-__builtin_fma(" + A + ", " + C + ", " + B + ")"; break;
    case 30: e = "-__builtin_fma(" + A + ", " + C + ", -" + B + ")"; break;
    case 24: e = "c.fres(" + B + ")"; break;
    case 22: e = "__builtin_sqrt(" + B + ")"; break;
    default: throw Unsupported{fmt("op59 xo%u", xo)};
    }
    // Single-precision results fill both paired-single slots (Gekko).
    E(fmt("{ const double t = c.rs(%s); c.f[%u] = t; c.ps1[%u] = t; }", e.c_str(), d, d));
    if (w & 1) E("c.rc1();");
}

void FuncEmitter::op63(u32 w) {
    const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20), cc = bits(w, 21, 25);
    const u32 xo5 = bits(w, 26, 30), xo = bits(w, 21, 30);
    const std::string A = F(a), B = F(b), C = F(cc), D = F(d);
    if (f32Local_) {
        std::string e64;
        switch (xo5) {
        case 18: e64 = A + " / " + B; break;
        case 20: e64 = A + " - " + B; break;
        case 21: e64 = A + " + " + B; break;
        case 22: e64 = "__builtin_sqrt(" + B + ")"; break;
        case 25: e64 = A + " * " + C; break;
        case 28: e64 = "(" + A + " * " + C + " - " + B + ")"; break;
        case 29: e64 = "(" + A + " * " + C + " + " + B + ")"; break;
        case 30: e64 = "-(" + A + " * " + C + " - " + B + ")"; break;
        case 31: e64 = "-(" + A + " * " + C + " + " + B + ")"; break;
        default: break;
        }
        if (!e64.empty()) {
            E(D + " = " + e64 + ";");
            if (w & 1) E("c.rc1();");
            return;
        }
        if (xo5 == 23) {
            if (isF64(d)) E(D + " = c.fsel(double(" + A + "), double(" + C + "), double(" + B + "));");
            else E(D + " = c.fsel_f(" + A + ", " + C + ", " + B + ");");
            if (w & 1) E("c.rc1();");
            return;
        }
        if (xo5 == 26) {
            if (isF64(d)) E(D + " = c.frsqrte(double(" + B + "));");
            else E(D + " = c.frsqrte_f(" + B + ");");
            if (w & 1) E("c.rc1();");
            return;
        }
        switch (xo) {
        case 0: case 32:
            if (isF64(a) || isF64(b)) E(fmt("c.fcmp(%u, double(", d >> 2) + A + "), double(" + B + "));");
            else E(fmt("c.fcmpf(%u, ", d >> 2) + A + ", " + B + ");");
            return;
        case 12: {  // frsp
            const std::string bf = isF64(b) ? ("float(" + B + ")") : B;
            if (isF64(d)) {
                if (usesPs_) E(fmt("{ const float t = %s; _f%u = double(t); _p%u = t; }", bf.c_str(), d, d));
                else E(D + " = double(" + bf + ");");
            } else {
                if (usesPs_) E(fmt("{ const float t = %s; _f%u = t; _p%u = t; }", bf.c_str(), d, d));
                else E(D + " = " + bf + ";");
            }
            break;
        }
        case 14: E(D + " = dbl(0xFFF8000000000000ull | c.fctiw(double(" + B + "), false));"); break;
        case 15: E(D + " = dbl(0xFFF8000000000000ull | c.fctiw(double(" + B + "), true));"); break;
        case 40:
            if (isF64(d)) E(D + " = dbl(bits64(double(" + B + ")) ^ 0x8000000000000000ull);");
            else E(D + " = flt(bits32(" + B + ") ^ 0x80000000u);");
            break;
        case 72:
            if (isF64(d) && !isF64(b)) E(D + " = double(" + B + ");");
            else E(D + " = " + B + ";");
            break;
        case 136:
            if (isF64(d)) E(D + " = dbl(bits64(double(" + B + ")) | 0x8000000000000000ull);");
            else E(D + " = flt(bits32(" + B + ") | 0x80000000u);");
            break;
        case 264:
            if (isF64(d)) E(D + " = dbl(bits64(double(" + B + ")) & 0x7FFFFFFFFFFFFFFFull);");
            else E(D + " = flt(bits32(" + B + ") & 0x7FFFFFFFu);");
            break;
        case 38: E(fmt("c.fpscr |= 0x%Xu;", 0x80000000u >> d)); break;
        case 70: E(fmt("c.fpscr &= ~0x%Xu;", 0x80000000u >> d)); break;
        case 134: {
            const u32 sh = 28 - 4 * (d >> 2);
            E(fmt("c.fpscr = (c.fpscr & ~0x%Xu) | 0x%Xu;", 0xFu << sh, bits(w, 16, 19) << sh));
            break;
        }
        case 583: E(D + " = dbl(0xFFF8000000000000ull | c.fpscr);"); break;
        case 711: {
            const u32 fm = bits(w, 7, 14);
            u32 m = 0;
            for (int i = 0; i < 8; i++)
                if (fm & (0x80 >> i)) m |= 0xFu << (28 - 4 * i);
            E(fmt("c.fpscr = (c.fpscr & ~0x%Xu) | (u32(bits64(", m) + B + fmt(")) & 0x%Xu);", m));
            break;
        }
        case 64:
            E(fmt("c.cr[%u] = u8((c.fpscr >> %u) & 0xF);", d >> 2, 28 - 4 * (a >> 2)));
            return;
        default: throw Unsupported{fmt("op63 xo%u", xo)};
        }
        if (w & 1) E("c.rc1();");
        return;
    }
    std::string e;
    switch (xo5) {
    case 18: e = A + " / " + B; break;
    case 20: e = A + " - " + B; break;
    case 21: e = A + " + " + B; break;
    case 22: e = "__builtin_sqrt(" + B + ")"; break;
    case 23: e = "c.fsel(" + A + ", " + C + ", " + B + ")"; break;
    case 25: e = A + " * " + C; break;
    case 26: e = "c.frsqrte(" + B + ")"; break;
    case 28: e = vitaMode_ ? ("(" + A + " * " + C + " - " + B + ")") : ("__builtin_fma(" + A + ", " + C + ", -" + B + ")"); break;
    case 29: e = vitaMode_ ? ("(" + A + " * " + C + " + " + B + ")") : ("__builtin_fma(" + A + ", " + C + ", " + B + ")"); break;
    case 30: e = vitaMode_ ? ("-(" + A + " * " + C + " - " + B + ")") : ("-__builtin_fma(" + A + ", " + C + ", -" + B + ")"); break;
    case 31: e = vitaMode_ ? ("-(" + A + " * " + C + " + " + B + ")") : ("-__builtin_fma(" + A + ", " + C + ", " + B + ")"); break;
    default: break;
    }
    if (!e.empty()) {
        E(D + " = " + e + ";");
        if (w & 1) E("c.rc1();");
        return;
    }
    switch (xo) {
    case 0: case 32: E(fmt("c.fcmp(%u, ", d >> 2) + A + ", " + B + ");"); return;  // fcmpu / fcmpo
    case 12:
        if (vitaMode_ && !usesPs_) E(fmt("c.f[%u] = double(float(%s));", d, B.c_str()));
        else if (vitaMode_) E(fmt("{ const float t = float(%s); c.f[%u] = double(t); c.ps1[%u] = t; }", B.c_str(), d, d));
        else E(fmt("{ const double t = c.rs(%s); c.f[%u] = t; c.ps1[%u] = t; }", B.c_str(), d, d));
        break;  // frsp
    case 14: E(D + " = dbl(0xFFF8000000000000ull | c.fctiw(" + B + ", false));"); break;  // fctiw
    case 15: E(D + " = dbl(0xFFF8000000000000ull | c.fctiw(" + B + ", true));"); break;   // fctiwz
    case 40: E(D + " = dbl(bits64(" + B + ") ^ 0x8000000000000000ull);"); break;         // fneg
    case 72: E(D + " = " + B + ";"); break;                                               // fmr
    case 136: E(D + " = dbl(bits64(" + B + ") | 0x8000000000000000ull);"); break;         // fnabs
    case 264: E(D + " = dbl(bits64(" + B + ") & 0x7FFFFFFFFFFFFFFFull);"); break;         // fabs
    case 38: E(fmt("c.fpscr |= 0x%Xu;", 0x80000000u >> d)); break;                        // mtfsb1
    case 70: E(fmt("c.fpscr &= ~0x%Xu;", 0x80000000u >> d)); break;                       // mtfsb0
    case 134: {                                                                           // mtfsfi
        const u32 sh = 28 - 4 * (d >> 2);
        E(fmt("c.fpscr = (c.fpscr & ~0x%Xu) | 0x%Xu;", 0xFu << sh, bits(w, 16, 19) << sh));
        break;
    }
    case 583: E(D + " = dbl(0xFFF8000000000000ull | c.fpscr);"); break;  // mffs
    case 711: {                                                          // mtfsf
        const u32 fm = bits(w, 7, 14);
        u32 m = 0;
        for (int i = 0; i < 8; i++)
            if (fm & (0x80 >> i)) m |= 0xFu << (28 - 4 * i);
        E(fmt("c.fpscr = (c.fpscr & ~0x%Xu) | (u32(bits64(", m) + B + fmt(")) & 0x%Xu);", m));
        break;
    }
    case 64:  // mcrfs
        E(fmt("c.cr[%u] = u8((c.fpscr >> %u) & 0xF);", d >> 2, 28 - 4 * (a >> 2)));
        return;
    default: throw Unsupported{fmt("op63 xo%u", xo)};
    }
    if (w & 1) E("c.rc1();");
}

void FuncEmitter::op4(u32 w) {
    const u32 d = bits(w, 6, 10), a = bits(w, 11, 15), b = bits(w, 16, 20), cc = bits(w, 21, 25);
    const u32 xo10 = bits(w, 21, 30), xo6 = bits(w, 25, 30), xo5 = bits(w, 26, 30);
    if (vitaMode_) {
        auto pairF = [&](const std::string& e0, const std::string& e1) {
            if (f32Local_) {
                if (isF64(d)) E(fmt("{ const float t0 = %s, t1 = %s; _f%u = double(t0); _p%u = t1; }", e0.c_str(), e1.c_str(), d, d));
                else E(fmt("{ const float t0 = %s, t1 = %s; _f%u = t0; _p%u = t1; }", e0.c_str(), e1.c_str(), d, d));
            } else {
                E(fmt("{ const float t0 = %s, t1 = %s; c.f[%u] = double(t0); c.ps1[%u] = t1; }", e0.c_str(), e1.c_str(), d, d));
            }
            if (w & 1) E("c.rc1();");
        };
        const std::string A0 = (f32Local_ && !isF64(a)) ? F(a) : ("float(" + F(a) + ")");
        const std::string A1 = P1(a);
        const std::string B0 = (f32Local_ && !isF64(b)) ? F(b) : ("float(" + F(b) + ")");
        const std::string B1 = P1(b);
        const std::string C0 = (f32Local_ && !isF64(cc)) ? F(cc) : ("float(" + F(cc) + ")");
        const std::string C1 = P1(cc);
        switch (xo10) {
        case 0: case 32: E(fmt("c.fcmpf(%u, ", d >> 2) + A0 + ", " + B0 + ");"); return;
        case 64: case 96: E(fmt("c.fcmpf(%u, ", d >> 2) + A1 + ", " + B1 + ");"); return;
        case 40: pairF("flt(bits32(" + B0 + ") ^ 0x80000000u)", "flt(bits32(" + B1 + ") ^ 0x80000000u)"); return;
        case 72: pairF(B0, B1); return;
        case 136: pairF("flt(bits32(" + B0 + ") | 0x80000000u)", "flt(bits32(" + B1 + ") | 0x80000000u)"); return;
        case 264: pairF("flt(bits32(" + B0 + ") & 0x7FFFFFFFu)", "flt(bits32(" + B1 + ") & 0x7FFFFFFFu)"); return;
        case 528: pairF(A0, B0); return;
        case 560: pairF(A0, B1); return;
        case 592: pairF(A1, B0); return;
        case 624: pairF(A1, B1); return;
        case 1014: E("c.dcbz(" + eaX(a, b) + ");"); return;
        default: break;
        }
        if (xo6 == 6 || xo6 == 7 || xo6 == 38 || xo6 == 39) {
            const bool wbit = bits(w, 21, 21);
            const u32 i = bits(w, 22, 24);
            if (f32Local_) {
                std::string call;
                if (isF64(d)) {
                    call = (xo6 & 1)
                        ? fmt("{ float _t0 = float(_f%u); c.psqStoreFastF(_m, _t0, _p%u, %u, %%s, %s, %u); }", d, d, d, wbit ? "true" : "false", i)
                        : fmt("{ float _t0; c.psqLoadFastF(_m, _t0, _p%u, %u, %%s, %s, %u); _f%u = double(_t0); }", d, d, wbit ? "true" : "false", i, d);
                } else {
                    call = (xo6 & 1)
                        ? fmt("c.psqStoreFastF(_m, _f%u, _p%u, %u, %%s, %s, %u);", d, d, d, wbit ? "true" : "false", i)
                        : fmt("c.psqLoadFastF(_m, _f%u, _p%u, %u, %%s, %s, %u);", d, d, d, wbit ? "true" : "false", i);
                }
                if (xo6 >= 38) E("{ const u32 ea = " + R(a) + " + " + R(b) + "; " + fmt(call.c_str(), "ea") + " " + R(a) + " = ea; }");
                else E(fmt(call.c_str(), eaX(a, b).c_str()));
            } else {
                const char* fn = (xo6 & 1) ? "psqStoreFast" : "psqLoadFast";
                if (xo6 >= 38) E("{ const u32 ea = " + R(a) + " + " + R(b) + fmt("; c.%s(_m, %u, ea, %s, %u); ", fn, d, wbit ? "true" : "false", i) + R(a) + " = ea; }");
                else E(fmt("c.%s(_m, %u, %s, %s, %u);", fn, d, eaX(a, b).c_str(), wbit ? "true" : "false", i));
            }
            return;
        }
        switch (xo5) {
        case 10: pairF(A0 + " + " + B1, C1); return;
        case 11: pairF(C0, A0 + " + " + B1); return;
        case 12: pairF(A0 + " * " + C0, A1 + " * " + C0); return;
        case 13: pairF(A0 + " * " + C1, A1 + " * " + C1); return;
        case 14: pairF("(" + A0 + " * " + C0 + " + " + B0 + ")", "(" + A1 + " * " + C0 + " + " + B1 + ")"); return;
        case 15: pairF("(" + A0 + " * " + C1 + " + " + B0 + ")", "(" + A1 + " * " + C1 + " + " + B1 + ")"); return;
        case 18: pairF(A0 + " / " + B0, A1 + " / " + B1); return;
        case 20: pairF(A0 + " - " + B0, A1 + " - " + B1); return;
        case 21: pairF(A0 + " + " + B0, A1 + " + " + B1); return;
        case 23: pairF("c.fsel_f(" + A0 + ", " + C0 + ", " + B0 + ")", "c.fsel_f(" + A1 + ", " + C1 + ", " + B1 + ")"); return;
        case 24: pairF("c.fres_f(" + B0 + ")", "c.fres_f(" + B1 + ")"); return;
        case 25: pairF(A0 + " * " + C0, A1 + " * " + C1); return;
        case 26: pairF("c.frsqrte_f(" + B0 + ")", "c.frsqrte_f(" + B1 + ")"); return;
        case 28: pairF("(" + A0 + " * " + C0 + " - " + B0 + ")", "(" + A1 + " * " + C1 + " - " + B1 + ")"); return;
        case 29: pairF("(" + A0 + " * " + C0 + " + " + B0 + ")", "(" + A1 + " * " + C1 + " + " + B1 + ")"); return;
        case 30: pairF("-(" + A0 + " * " + C0 + " - " + B0 + ")", "-(" + A1 + " * " + C1 + " - " + B1 + ")"); return;
        case 31: pairF("-(" + A0 + " * " + C0 + " + " + B0 + ")", "-(" + A1 + " * " + C1 + " + " + B1 + ")"); return;
        default: throw Unsupported{fmt("op4 xo%u", xo10)};
        }
    }
    auto pair = [&](const std::string& e0, const std::string& e1, bool round = true) {
        if (round) E(fmt("{ const double t0 = c.rs(%s), t1 = c.rs(%s); c.f[%u] = t0; c.ps1[%u] = t1; }", e0.c_str(), e1.c_str(), d, d));
        else E(fmt("{ const double t0 = %s, t1 = %s; c.f[%u] = t0; c.ps1[%u] = t1; }", e0.c_str(), e1.c_str(), d, d));
        if (w & 1) E("c.rc1();");
    };
    const std::string A0 = F(a), A1 = P1(a), B0 = F(b), B1 = P1(b), C0 = F(cc), C1 = P1(cc);
    switch (xo10) {
    case 0: case 32: E(fmt("c.fcmp(%u, ", d >> 2) + A0 + ", " + B0 + ");"); return;   // ps_cmpu0 / ps_cmpo0
    case 64: case 96: E(fmt("c.fcmp(%u, ", d >> 2) + A1 + ", " + B1 + ");"); return;  // ps_cmpu1 / ps_cmpo1
    case 40: pair("dbl(bits64(" + B0 + ") ^ 0x8000000000000000ull)", "dbl(bits64(" + B1 + ") ^ 0x8000000000000000ull)", false); return;
    case 72: pair(B0, B1, false); return;  // ps_mr
    case 136: pair("dbl(bits64(" + B0 + ") | 0x8000000000000000ull)", "dbl(bits64(" + B1 + ") | 0x8000000000000000ull)", false); return;
    case 264: pair("dbl(bits64(" + B0 + ") & 0x7FFFFFFFFFFFFFFFull)", "dbl(bits64(" + B1 + ") & 0x7FFFFFFFFFFFFFFFull)", false); return;
    case 528: pair(A0, B0, false); return;  // ps_merge00
    case 560: pair(A0, B1, false); return;  // ps_merge01
    case 592: pair(A1, B0, false); return;  // ps_merge10
    case 624: pair(A1, B1, false); return;  // ps_merge11
    case 1014: E("c.dcbz(" + eaX(a, b) + ");"); return;  // dcbz_l
    default: break;
    }
    if (xo6 == 6 || xo6 == 7 || xo6 == 38 || xo6 == 39) {  // psq_lx / psq_stx / psq_lux / psq_stux
        const bool wbit = bits(w, 21, 21);
        const u32 i = bits(w, 22, 24);
        const char* fn = (xo6 & 1) ? "psqStoreFast" : "psqLoadFast";
        if (xo6 >= 38) E("{ const u32 ea = " + R(a) + " + " + R(b) + fmt("; c.%s(_m, %u, ea, %s, %u); ", fn, d, wbit ? "true" : "false", i) + R(a) + " = ea; }");
        else E(fmt("c.%s(_m, %u, %s, %s, %u);", fn, d, eaX(a, b).c_str(), wbit ? "true" : "false", i));
        return;
    }
    auto fma = [](const std::string& x, const std::string& y, const std::string& z) { return "__builtin_fma(" + x + ", " + y + ", " + z + ")"; };
    switch (xo5) {
    case 10: pair(A0 + " + " + B1, C1); return;  // ps_sum0
    case 11: pair(C0, A0 + " + " + B1); return;  // ps_sum1
    case 12: pair(A0 + " * " + C0, A1 + " * " + C0); return;  // ps_muls0
    case 13: pair(A0 + " * " + C1, A1 + " * " + C1); return;  // ps_muls1
    case 14: pair(fma(A0, C0, B0), fma(A1, C0, B1)); return;  // ps_madds0
    case 15: pair(fma(A0, C1, B0), fma(A1, C1, B1)); return;  // ps_madds1
    case 18: pair(A0 + " / " + B0, A1 + " / " + B1); return;  // ps_div
    case 20: pair(A0 + " - " + B0, A1 + " - " + B1); return;  // ps_sub
    case 21: pair(A0 + " + " + B0, A1 + " + " + B1); return;  // ps_add
    case 23: pair("c.fsel(" + A0 + ", " + C0 + ", " + B0 + ")", "c.fsel(" + A1 + ", " + C1 + ", " + B1 + ")", false); return;  // ps_sel
    case 24: pair("c.fres(" + B0 + ")", "c.fres(" + B1 + ")"); return;  // ps_res
    case 25: pair(A0 + " * " + C0, A1 + " * " + C1); return;  // ps_mul
    case 26: pair("c.frsqrte(" + B0 + ")", "c.frsqrte(" + B1 + ")"); return;  // ps_rsqrte
    case 28: pair(fma(A0, C0, "-" + B0), fma(A1, C1, "-" + B1)); return;  // ps_msub
    case 29: pair(fma(A0, C0, B0), fma(A1, C1, B1)); return;  // ps_madd
    case 30: pair("-" + fma(A0, C0, "-" + B0), "-" + fma(A1, C1, "-" + B1)); return;  // ps_nmsub
    case 31: pair("-" + fma(A0, C0, B0), "-" + fma(A1, C1, B1)); return;  // ps_nmadd
    default: throw Unsupported{fmt("op4 xo%u", xo10)};
    }
}

std::string funcDecl(const Module& m, u32 a) { return "void " + funcSymbol(m, a) + "(Ctx& __restrict c)"; }

std::string emitFunction(const Program& p, const ModuleInfo& mi, const Func& f, EmitStats& st, int hookSlot, u32 fnSlot,
                         bool vitaMode = false, const std::map<u32, u32>* dolIndex = nullptr) {
    std::string out;
    out += "// " + (f.name.empty() ? std::string() : f.name + " ") +
           fmt("%s 0x%08X-0x%08X%s\n", mi.mod->name.c_str(), f.start, f.end, f.alias ? " (alias)" : "");
    st.functions++;
    const std::string sym = funcSymbol(*mi.mod, f.start);
    out += funcDecl(*mi.mod, f.start) + " {\n";
    if (mi.mod->isDol() && !vitaMode) out += fmt("    c.enter(0x%Xu);\n", f.start);
    u32 profTag = 0;
    if (vitaMode && (hookSlot >= 0 || (f.end - f.start) >= 64u)) {
        profTag = mi.mod->isDol() ? f.start : (((mi.mod->id & 0x7Fu) << 24) | (f.start & 0x00FFFFFFu));
        out += fmt("    RT_PROF(0x%08Xu);\n", profTag);
    }
    if (hookSlot >= 0) {
        // Named functions check their hook slot first: the runtime fills it with a host replacement
        // (SDK functions replaced by name, enhancement hooks), else the translated body runs.
        st.hle++;
        if (mi.mod->isDol()) {
            out += fmt("    if (HleFn h = g_hooks[%d]) [[unlikely]] {\n        h(c);\n        return;\n    }\n", hookSlot);
        } else if (vitaMode) {
            out += fmt("    if (g_vita->relHookCount > %uu) {\n        if (RelHookFn h = g_vita->relHooks[%d]) [[unlikely]] {\n            if (h(c)) return;\n        }\n    }\n",
                       u32(hookSlot), hookSlot);
        } else {
            out += fmt("    if (RelHookFn h = g_relHooks[%d]) [[unlikely]] {\n        if (h(c)) return;\n    }\n", hookSlot);
        }
        out += "    " + sym + "_orig(c);\n}\n";
        out += "void " + sym + "_orig(Ctx& __restrict c) {\n";
    }
    // Every function can be replaced at run time (the mod host runs patched functions in the
    // interpreter): its override flag is checked first. Omitted on Vita for code size and speed.
    if (!vitaMode) {
        out += fmt("    if (g_fnOverride[%u]) [[unlikely]] {\n        runOverride(c, %uu);\n        return;\n    }\n", fnSlot, fnSlot);
    }
    {
        FuncEmitter fe(p, mi, f, st, vitaMode, dolIndex);
        fe.setProfTag(profTag);
        out += fe.run();
    }
    out += "}\n";
    return out;
}

const char* kPrelude =
    "// Generated from the user's own disc by the SA2B recompiler. Never commit.\n"
    "#include \"runtime/ctx.h\"\n"
    "namespace rt {\nextern HleFn g_hooks[];\nextern u8 g_fnOverride[];\n}\n";
const char* kVitaRelPrelude =
    "// Generated from the user's own disc by the SA2B recompiler (PS Vita .suprx). Never commit.\n"
    "#define SA2B_VITA_REL 1\n"
    "#include \"runtime/vita_abi.h\"\n";
// Declared only where used, so adding a patch point rebuilds just the files it touches.
const char* kPatchDecl = "namespace rt {\nusing PatchFn = bool (*)(Ctx&);\nextern PatchFn g_patchPoints[];\n}\n";

}  // namespace

std::vector<OutputFile> emitProgram(const Program& p, EmitStats& st, int dolChunks, size_t relChunkInsns, bool vitaMode) {
    std::vector<OutputFile> files;
    const ModuleInfo& dol = p.info[0];
    // Wave 60: integer registers as locals in main.dol. Off by default since the Vita A/B test
    // (2026-12-11, HANDOFF §3bf: no gain beyond run-to-run noise); SA2B_GPR_LOCALS=1 turns it on.
    // Off reproduces the Wave 59 output byte for byte. SA2B_TEST_STUBS=1 routes direct calls
    // through rt_tcall for tools/vita/gpr_test.
    gpr::Analysis gprAnalysis;
    gpr::g_analysis = nullptr;
    gpr::g_testStubs = std::getenv("SA2B_TEST_STUBS") != nullptr;
    const char* gprOn = std::getenv("SA2B_GPR_LOCALS");
    if (vitaMode && gprOn && std::strcmp(gprOn, "0") != 0) {
        const char* hostList = std::getenv("SA2B_HLE_HOST_ONLY");
        if (std::FILE* hf = std::fopen(hostList ? hostList : "config/GSNE8P/hle_host_only.txt", "r")) {
            char line[256];
            while (std::fgets(line, sizeof line, hf)) {
                std::string nm(line);
                while (!nm.empty() && (nm.back() == '\n' || nm.back() == '\r' || nm.back() == ' ')) nm.pop_back();
                if (!nm.empty() && nm[0] != '#') gprAnalysis.hostOnly.insert(nm);
            }
            std::fclose(hf);
        }
        std::fprintf(stderr, "[gpr] %zu host-only HLE names\n", gprAnalysis.hostOnly.size());
        gprAnalysis.run(p);
        gpr::g_analysis = &gprAnalysis;
        std::string t = "# addr\trr\twr\thelper(S/R)\tK  (Wave 60: registers a function may read while they hold its caller's value / may return modified)\n";
        for (auto& [a, f] : dol.funcs) {
            const gpr::Summary S = gprAnalysis.of(a);
            bool save = false;
            u32 k = 0;
            const bool h = gprAnalysis.helper(a, save, k);
            t += fmt("%08X\t%08X\t%08X\t%s\t%u\n", a, S.rr, S.wr, h ? (save ? "S" : "R") : "-", h ? k : 0u);
        }
        files.push_back({"gpr_abi.tsv", std::move(t)});
    }
    // Wave 64: which direct calls must keep their c.lr store in the play build (lrneed).
    lrneed::State lrState;
    lrneed::g_state = nullptr;
    if (vitaMode) {
        lrneed::run(p, lrState);
        lrneed::g_state = &lrState;
    }
    const char* testDecl = gpr::g_testStubs ? "namespace rt {\nvoid rt_tcall(Ctx& c, u32 a);\nvoid rt_telide(Ctx& c, u32 ea, u32 v);\n}\n" : "";
    std::map<u32, int> hookSlot;
    std::map<u32, u32> dolIndex;
    {
        u32 idx = 0;
        for (auto& [a, f] : dol.funcs) {
            dolIndex.emplace(a, idx++);
            if (!f.name.empty()) hookSlot.emplace(a, int(hookSlot.size()));
        }
    }
    struct RelHookSlotInfo {
        u32 modId;
        u32 addr;
        std::string name;
    };
    std::map<std::pair<u32, u32>, int> relHookSlot;
    std::vector<RelHookSlotInfo> relHookList;
    for (size_t i = 1; i < p.info.size(); i++) {
        const ModuleInfo& mi = p.info[i];
        for (auto& [a, f] : mi.funcs) {
            if (!f.name.empty()) {
                relHookSlot.emplace(std::make_pair(mi.mod->id, a), int(relHookList.size()));
                relHookList.push_back({mi.mod->id, a, f.name});
            }
        }
    }
    auto slotOf = [&](const ModuleInfo& mi, u32 a) {
        if (!mi.mod->isDol()) {
            auto it = relHookSlot.find({mi.mod->id, a});
            return it == relHookSlot.end() ? -1 : it->second;
        }
        auto it = hookSlot.find(a);
        return it == hookSlot.end() ? -1 : it->second;
    };
    // Declarations of every main.dol function (REL code calls them directly on PC).
    {
        std::string h = std::string("#pragma once\n") + kPrelude + "namespace rt {\n";
        for (auto& [a, f] : dol.funcs) {
            h += funcDecl(*dol.mod, a) + ";\n";
            if (hookSlot.count(a)) h += "void " + funcSymbol(*dol.mod, a) + "_orig(Ctx& __restrict c);\n";
        }
        h += "}\n";
        files.push_back({"dol_funcs.h", std::move(h)});
    }
    // main.dol in chunks of roughly equal size.
    {
        u64 total = 0;
        for (auto& [a, f] : dol.funcs) total += (f.end - f.start) / 4 + 8;
        auto it = dol.funcs.begin();
        u64 done = 0;
        u32 fnSlot = 0;
        for (int ch = 0; ch < dolChunks; ch++) {
            const u64 goal = total * u64(ch + 1) / u64(dolChunks);
            std::string body;
            while (it != dol.funcs.end() && (done < goal || ch == dolChunks - 1)) {
                done += (it->second.end - it->second.start) / 4 + 8;
                body += emitFunction(p, dol, it->second, st, slotOf(dol, it->first), fnSlot++, vitaMode, &dolIndex);
                ++it;
            }
            std::string t = std::string(kPrelude) + testDecl + (body.find("g_patchPoints") != std::string::npos ? kPatchDecl : "") +
                            "#include \"dol_funcs.h\"\nnamespace rt {\n" + body + "}\n";
            files.push_back({fmt("dol_%02d.cpp", ch), std::move(t)});
        }
        std::string t = std::string(kPrelude) + kPatchDecl + "#include \"dol_funcs.h\"\n#include \"runtime/modules.h\"\nnamespace rt {\n"
                        "extern const FuncEntry kDolFuncs[] = {\n";
        for (auto& [a, f] : dol.funcs)
            t += fmt("    {0x%08Xu, &", a) + funcSymbol(*dol.mod, a) + fmt(", 0x%08Xu, 0x%08Xu},\n", f.alias && f.body ? f.body : f.start, f.end);
        t += "};\n";
        t += fmt("extern const u32 kDolFuncCount = %zuu;\n", dol.funcs.size());
        if (vitaMode) {
            t += "extern const GuestFn kDolFnPtrs[] = {\n";
            for (auto& [a, f] : dol.funcs)
                t += "    &" + funcSymbol(*dol.mod, a) + ",\n";
            t += "};\n";
        }
        t += "extern const NameEntry kDolNames[] = {\n";
        size_t named = 0;
        for (auto& [a, f] : dol.funcs)
            if (!f.name.empty()) t += fmt("    {0x%08Xu, \"", a) + f.name + "\"},\n", named++;
        if (!named) t += "    {0, nullptr},\n";
        t += "};\n";
        t += fmt("extern const u32 kDolNameCount = %zuu;\n", named);
        // Hook slots in slot order: name, address and the translated body (for calling the original).
        std::vector<std::pair<int, u32>> bySlot;
        for (auto& [a, sl] : hookSlot) bySlot.push_back({sl, a});
        std::sort(bySlot.begin(), bySlot.end());
        t += "extern const HookEntry kHookTable[] = {\n";
        for (auto& [sl, a] : bySlot)
            t += fmt("    {\"%s\", 0x%08Xu, &%s_orig},\n", dol.funcs.at(a).name.c_str(), a, funcSymbol(*dol.mod, a).c_str());
        if (bySlot.empty()) t += "    {nullptr, 0, nullptr},\n";
        t += "};\n";
        t += fmt("extern const u32 kHookCount = %zuu;\nHleFn g_hooks[%zu];\n", bySlot.size(),
                 bySlot.empty() ? size_t(1) : bySlot.size());
        t += "extern const RelHookEntry kRelHookTable[] = {\n";
        for (const auto& rh : relHookList)
            t += fmt("    {\"%s\", %uu, 0x%08Xu},\n", rh.name.c_str(), rh.modId, rh.addr);
        if (relHookList.empty()) t += "    {nullptr, 0u, 0u},\n";
        t += "};\n";
        t += fmt("extern const u32 kRelHookCount = %zuu;\nRelHookFn g_relHooks[%zu];\n", relHookList.size(),
                 relHookList.empty() ? size_t(1) : relHookList.size());
        // Patch points in slot order: the runtime registers native mod code by address.
        std::vector<u32> points(p.patchPoints.size());
        for (auto& [a, sl] : p.patchPoints) points[size_t(sl)] = a;
        t += "extern const u32 kPatchPointAddrs[] = {";
        for (u32 a : points) t += fmt("0x%08Xu, ", a);
        if (points.empty()) t += "0";
        t += fmt("};\nextern const u32 kPatchPointCount = %zuu;\nPatchFn g_patchPoints[%zu];\n}\n", points.size(),
                 points.empty() ? size_t(1) : points.size());
        files.push_back({"dol_table.cpp", std::move(t)});
        if (gpr::g_analysis) {
            std::fprintf(stderr, "[gpr] %zu main.dol functions with integer locals, %zu saves and %zu restores dropped, %zu call sites synced\n",
                         st.gprFunctions, st.gprElidedSaves, st.gprElidedRestores, st.gprCallSyncs);
        }
        gpr::g_analysis = nullptr;  // REL modules keep c.r[] (they are built apart, ABI unchanged)
    }
    // Each REL: its declarations, its code in chunks, and its function table.
    std::string index = std::string(kPrelude) + "#include \"runtime/modules.h\"\nnamespace rt {\n";
    std::string indexList = "extern const RelModuleCode kRelModules[] = {\n";
    std::string vitaManifest;
    size_t nrel = 0;
    u32 slotBase = u32(dol.funcs.size());
    for (size_t i = 1; i < p.info.size(); i++) {
        const ModuleInfo& mi = p.info[i];
        const Module& m = *mi.mod;
        const std::string base = fmt("rel_%s", m.name.substr(0, m.name.find('.')).c_str());
        std::vector<OutputFile> chunks;
        auto it = mi.funcs.begin();
        u32 fnSlot = slotBase;
        while (it != mi.funcs.end()) {
            std::string t = std::string(vitaMode ? kVitaRelPrelude : kPrelude) + "#include \"" + base + ".h\"\nnamespace rt {\n";
            size_t n = 0;
            while (it != mi.funcs.end() && (n < relChunkInsns || n == 0)) {
                n += (it->second.end - it->second.start) / 4;
                t += emitFunction(p, mi, it->second, st, slotOf(mi, it->first), fnSlot++, vitaMode, &dolIndex);
                ++it;
            }
            t += "}\n";
            chunks.push_back({fmt("%s_%02d.cpp", base.c_str(), int(chunks.size())), std::move(t)});
        }
        if (vitaMode) {
            std::string h = std::string("#pragma once\n") + kVitaRelPrelude + "namespace rt {\n";
            for (auto& [a, f] : mi.funcs) {
                h += funcDecl(m, a) + ";\n";
                if (slotOf(mi, a) >= 0) h += "void " + funcSymbol(m, a) + "_orig(Ctx& __restrict c);\n";
            }
            h += "}\n";
            files.push_back({base + ".h", std::move(h)});
            for (auto& ch : chunks) files.push_back(std::move(ch));
            std::string t = std::string(kVitaRelPrelude) + "#include \"" + base + ".h\"\nnamespace rt {\n";
            t += "const VitaHostApi* g_vita = nullptr;\n";
            t += "u8* g_mem = nullptr;\n";
            t += "volatile u32* g_irqPendingPtr = nullptr;\n";
            t += "bool* g_traceOnPtr = nullptr;\n";
            t += "u32 (*g_relBasePtr)[32] = nullptr;\n";
            t += "u32* g_profCurFnPtr = nullptr;\n";
            t += "u32 mmio_rd(u32 a, int sz) { return g_vita->mmio_rd(a, sz); }\n";
            t += "void mmio_wr(u32 a, u32 v, int sz) { g_vita->mmio_wr(a, v, sz); }\n";
            t += "void service_irq(Ctx& c) { g_vita->service_irq(c); }\n";
            t += "void trace_enter(u32 a, Ctx& c) { g_vita->trace_enter(a, c); }\n";
            t += "double hostFma(double a, double b, double c) { return g_vita->hostFma(a, b, c); }\n";
            t += "void Ctx::psqLoad(int d, u32 ea, bool w, int i) { g_vita->psqLoad(*this, d, ea, w, i); }\n";
            t += "void Ctx::psqStore(int s, u32 ea, bool w, int i) { g_vita->psqStore(*this, s, ea, w, i); }\n";
            t += "void Ctx::call(u32 addr) { g_vita->call(*this, addr); }\n";
            t += "void Ctx::unimplemented(u32 pc, u32 insn) { g_vita->unimplemented(*this, pc, insn); __builtin_unreachable(); }\n";
            t += "void Ctx::syscall() { g_vita->syscall(*this); }\n";
            t += "void Ctx::trap(u32 pc) { g_vita->trap(*this, pc); }\n";
            t += "u32 Ctx::timebaseLo() { return g_vita->timebaseLo(*this); }\n";
            t += "u32 Ctx::timebaseHi() { return g_vita->timebaseHi(*this); }\n";
            t += "void Ctx::mtspr(u32 n, u32 v) { g_vita->mtspr(*this, n, v); }\n";
            t += "u32 Ctx::mfspr(u32 n) { return g_vita->mfspr(*this, n); }\n";
            t += "void Ctx::mtmsr(u32 v) { g_vita->mtmsr(*this, v); }\n";
            t += "void Ctx::lswi(int d, u32 ea, u32 n) { g_vita->lswi(*this, d, ea, n); }\n";
            t += "void Ctx::stswi(int s, u32 ea, u32 n) { g_vita->stswi(*this, s, ea, n); }\n";
            t += fmt("static const FuncEntry k%sFuncs[] = {\n", base.c_str());
            for (auto& [a, f] : mi.funcs)
                t += fmt("    {0x%08Xu, &", a) + funcSymbol(m, a) + fmt(", 0x%08Xu, 0x%08Xu},\n", f.alias && f.body ? f.body : f.start, f.end);
            t += "};\n";
            t += fmt("static const RelModuleCode kThisRel = {%uu, \"%s\", k%sFuncs, %zuu, %uu};\n}\n",
                     m.id, m.name.c_str(), base.c_str(), mi.funcs.size(), slotBase);
            t += "extern \"C\" int module_start(unsigned int args, void* argp) {\n"
                 "    if (args < sizeof(rt::VitaRelBootArgs) || !argp) return 1;\n"
                 "    auto* b = static_cast<rt::VitaRelBootArgs*>(argp);\n"
                 "    if (!b->host || b->host->abi != rt::kVitaRelAbi) return 1;\n"
                 "    rt::g_vita = b->host;\n"
                 "    rt::g_mem = b->host->mem;\n"
                 "    rt::g_irqPendingPtr = b->host->irqPending;\n"
                 "    rt::g_traceOnPtr = b->host->traceOn;\n"
                 "    rt::g_relBasePtr = b->host->relBase;\n"
                 "    rt::g_profCurFnPtr = b->host->profCurFn;\n"
                 "    if (b->outModule) *b->outModule = &rt::kThisRel;\n"
                 "    return 0;\n"
                 "}\n"
                 "extern \"C\" int module_stop(unsigned int, void*) { return 0; }\n";
            files.push_back({base + "_table.cpp", std::move(t)});
            indexList += fmt("    {%uu, \"%s\", nullptr, %zuu, %uu},\n", m.id, m.name.c_str(), mi.funcs.size(), slotBase);
            vitaManifest += fmt("%u\t%s\t%zu\n", m.id, base.c_str(), chunks.size());
        } else {
            // Declarations: its own functions, and those of other modules it calls directly (the Chao
            // World modules call into ChaoMain, module 60), found in the code as m<id>_<address>(.
            std::set<std::string> foreign;
            const std::string own = fmt("m%u_", m.id);
            for (const auto& ch : chunks)
                for (size_t at = ch.text.find('m'); at != std::string::npos; at = ch.text.find('m', at + 1)) {
                    size_t e = at + 1;
                    while (e < ch.text.size() && std::isdigit(u8(ch.text[e]))) e++;
                    if (e == at + 1 || e + 10 > ch.text.size() || ch.text[e] != '_' || ch.text[e + 9] != '(') continue;
                    if (at > 0 && (std::isalnum(u8(ch.text[at - 1])) || ch.text[at - 1] == '_')) continue;
                    bool hex = true;
                    for (size_t k = e + 1; k < e + 9; k++) hex = hex && std::isxdigit(u8(ch.text[k]));
                    const std::string sym = ch.text.substr(at, e + 9 - at);
                    if (hex && sym.compare(0, own.size(), own) != 0) foreign.insert(sym);
                }
            std::string h = std::string("#pragma once\n") + kPrelude + "#include \"dol_funcs.h\"\nnamespace rt {\n";
            bool hasRelHooks = false;
            for (auto& [a, f] : mi.funcs) {
                h += funcDecl(m, a) + ";\n";
                if (slotOf(mi, a) >= 0) {
                    h += "void " + funcSymbol(m, a) + "_orig(Ctx& __restrict c);\n";
                    hasRelHooks = true;
                }
            }
            if (hasRelHooks) h += "extern RelHookFn g_relHooks[];\n";
            for (const auto& sym : foreign) h += "void " + sym + "(Ctx& __restrict c);\n";
            h += "}\n";
            files.push_back({base + ".h", std::move(h)});
            for (auto& ch : chunks) files.push_back(std::move(ch));
            std::string t = std::string(kPrelude) + "#include \"" + base + ".h\"\n#include \"runtime/modules.h\"\nnamespace rt {\n";
            t += fmt("extern const FuncEntry k%sFuncs[] = {\n", base.c_str());
            for (auto& [a, f] : mi.funcs)
                t += fmt("    {0x%08Xu, &", a) + funcSymbol(m, a) + fmt(", 0x%08Xu, 0x%08Xu},\n", f.alias && f.body ? f.body : f.start, f.end);
            t += "};\n}\n";
            files.push_back({base + "_table.cpp", std::move(t)});
            index += fmt("extern const FuncEntry k%sFuncs[];\n", base.c_str());
            indexList += fmt("    {%uu, \"%s\", k%sFuncs, %zuu, %uu},\n", m.id, m.name.c_str(), base.c_str(), mi.funcs.size(), slotBase);
        }
        slotBase += u32(mi.funcs.size());
        nrel++;
    }
    indexList += "};\n";
    index += indexList + fmt("extern const u32 kRelModuleCount = %zuu;\n", nrel);
    index += fmt("extern const u32 kFnSlotCount = %uu;\nu8 g_fnOverride[%u];\n}\n", slotBase, vitaMode ? 1u : slotBase);
    files.push_back({"rel_index.cpp", std::move(index)});
    if (vitaMode) files.push_back({"vita_rel_manifest.tsv", std::move(vitaManifest)});
    if (lrneed::g_state) {
        std::fprintf(stderr, "[lr] direct call sites: %llu keep c.lr, %llu RT_LR (dropped by the play build)\n",
                     (unsigned long long)lrState.kept.load(), (unsigned long long)lrState.elided.load());
        lrneed::g_state = nullptr;
    }
    return files;
}

}  // namespace sa2rc
