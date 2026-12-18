// Wave 60 differential test (tools/vita/gpr_test/run.sh): one side of the comparison.
// Compiled twice against two generated main.dol trees: SIDE 0 = reference code (SA2B_NO_GPR_LOCALS),
// SIDE 1 = integer registers as locals. Both are built with SA2B_TEST_STUBS, so every direct call
// goes to rt_tcall instead of the callee: each function runs alone, from a random state, and the
// harness (main.cpp) plays the callees the same way for both sides.
#include <cstdarg>
#include <cstdint>

#if SIDE == 0
#define SIDE_NS rt_old
#define SIDE_FN(x) old_##x
#else
#define SIDE_NS rt_new
#define SIDE_FN(x) new_##x
#endif
#define rt SIDE_NS
#include "runtime/ctx.h"
#include "dol_funcs.h"

#include "api.h"

namespace rt {
u8* g_mem = nullptr;
volatile u32 g_irqPending = 1;  // every back edge polls: the harness counts loop iterations
bool g_traceOn = false;
u32 g_relBase[256][32];
u32 g_profCurFn = 0;
u8* g_gxFastCur = nullptr;
u8* g_gxFastEnd = nullptr;
HleFn g_hooks[8192];
using PatchFn = bool (*)(Ctx&);
PatchFn g_patchPoints[1024];

void gxWrite(u32 v, int size) { h_mmio_wr(SIDE, 0xCC008000u, v, size); }
u32 mmio_rd(u32 a, int size) { return h_mmio_rd(SIDE, a, size); }
void mmio_wr(u32 a, u32 v, int size) { h_mmio_wr(SIDE, a, v, size); }
HleFn hleLookup(const char*) { return nullptr; }
void hleMissing(const char*, u32, Ctx&) {}
void service_irq(Ctx&) { h_poll(SIDE); }
void trace_enter(u32, Ctx&) {}
void fatal(const char*, ...) { h_abort(SIDE, 3); }
void runOverride(Ctx&, u32) {}
double hostFma(double a, double b, double c) { return a * b + c; }

// Deterministic stand-ins (the same on both sides; only their inputs are compared).
void Ctx::psqLoad(int d, u32 ea, bool w, int i) {
    const u32 v = rd32(ea) ^ gqr[i];
    f[d] = double(s32(v) >> 8) / 256.0;
    ps1[d] = w ? 1.0f : float(s32(rd32(ea + 4)) >> 8) / 256.0f;
    h_note(SIDE, 0x5051u, ea, u32(d));
}
void Ctx::psqStore(int s, u32 ea, bool w, int i) {
    wr32(ea, u32(s32(f[s] * 256.0)) ^ gqr[i]);
    if (!w) wr32(ea + 4, u32(s32(double(ps1[s]) * 256.0)));
    h_note(SIDE, 0x5053u, ea, u32(s));
}
void Ctx::call(u32 addr) { h_tcall(SIDE, this, addr, 1); }
void Ctx::unimplemented(u32 pc, u32) { h_note(SIDE, 0xDEADu, pc, 0); h_abort(SIDE, 2); }
void Ctx::syscall() {}
void Ctx::trap(u32 pc) { h_note(SIDE, 0x7AB0u, pc, 0); h_abort(SIDE, 4); }
u32 Ctx::timebaseLo() { return h_counter(SIDE); }
u32 Ctx::timebaseHi() { return 0u; }
void Ctx::mtspr(u32 n, u32 v) { spr[n & 1023] = v; }
u32 Ctx::mfspr(u32 n) { return spr[n & 1023]; }
void Ctx::mtmsr(u32 v) { msr = v; }
void Ctx::lswi(int, u32, u32) { h_abort(SIDE, 5); }
void Ctx::stswi(int, u32, u32) { h_abort(SIDE, 5); }

void rt_tcall(Ctx& c, u32 a) { h_tcall(SIDE, &c, a, 0); }
void rt_telide(Ctx&, u32 ea, u32 v) { h_elide(SIDE, ea, v); }

static GuestFn const kFns[] = {
#include "fnlist.inc"
};
}  // namespace rt

extern "C" void SIDE_FN(set_mem)(unsigned char* m) { rt::g_mem = m; }
extern "C" unsigned SIDE_FN(count)() { return unsigned(sizeof rt::kFns / sizeof rt::kFns[0]); }
extern "C" void SIDE_FN(run)(unsigned idx, void* ctx) { rt::kFns[idx](*static_cast<rt::Ctx*>(ctx)); }
extern "C" unsigned SIDE_FN(ctx_size)() { return unsigned(sizeof(rt::Ctx)); }
