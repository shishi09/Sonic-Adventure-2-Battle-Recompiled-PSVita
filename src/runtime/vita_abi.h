#pragma once
// PS Vita dynamic REL module (.suprx) ABI.
// Each GameCube .rel module is compiled as a standalone freestanding PS Vita .suprx module.
// When eboot.bin loads a .suprx via sceKernelLoadStartModule(path, sizeof(boot), &boot, ...),
// module_start receives VitaRelBootArgs, binds g_vita, and returns its RelModuleCode descriptor.
#include "runtime/ctx.h"
#include "runtime/modules.h"

namespace rt {

constexpr u32 kVitaRelAbi = 3;

struct VitaHostApi {
    u32 abi;
    u8* mem;
    volatile u32* irqPending;
    bool* traceOn;
    u32 (*relBase)[32];
    u32* profCurFn;
    const GuestFn* dolFuncs;
    u32 dolFuncCount;

    u32 (*mmio_rd)(u32 a, int size);
    void (*mmio_wr)(u32 a, u32 v, int size);
    void (*service_irq)(Ctx& c);
    void (*trace_enter)(u32 addr, Ctx& c);
    double (*hostFma)(double a, double b, double c);

    void (*psqLoad)(Ctx& c, int d, u32 ea, bool w, int i);
    void (*psqStore)(Ctx& c, int s, u32 ea, bool w, int i);
    void (*call)(Ctx& c, u32 addr);
    void (*unimplemented)(Ctx& c, u32 pc, u32 insn);
    void (*syscall)(Ctx& c);
    void (*trap)(Ctx& c, u32 pc);
    u32 (*timebaseLo)(Ctx& c);
    u32 (*timebaseHi)(Ctx& c);
    void (*mtspr)(Ctx& c, u32 n, u32 v);
    u32 (*mfspr)(Ctx& c, u32 n);
    void (*mtmsr)(Ctx& c, u32 v);
    void (*lswi)(Ctx& c, int d, u32 ea, u32 n);
    void (*stswi)(Ctx& c, int s, u32 ea, u32 n);

    // Appended in Wave 27 while keeping kVitaRelAbi = 3 so existing .suprx modules stay compatible.
    const RelHookFn* relHooks;
    u32 relHookCount;
};

struct VitaRelBootArgs {
    const VitaHostApi* host;
    const RelModuleCode** outModule;
};

#if defined(SA2B_VITA_REL)
extern const VitaHostApi* g_vita;
#endif

}  // namespace rt
