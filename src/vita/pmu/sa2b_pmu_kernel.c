// Wave 72: sa2b_pmu.skprx, a small kernel plugin that reads the Cortex-A9 performance counters.
//
// Why a kernel plugin: the counters are CP15 registers that user code may only touch when the kernel
// allows it, and retail firmware does not (Sony's libperf is gated by a devkit switch).
// What it does: two syscalls that program and read the PMU registers of the core they are called on.
// It patches nothing, hooks nothing, starts no thread and writes no system memory. Measurement only:
// it is packed in build/sa2b_vita_pmu.vpk alone, never in the normal or play VPK.
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysmem.h>

#include "sa2b_pmu_api.h"

// TPIDRURO swap around kernel calls made on a syscall (taiHEN plugin convention).
#define ENTER_SYSCALL(state)                                                              \
    do {                                                                                  \
        __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(state));                   \
        __asm__ volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state << 16) : "memory");   \
    } while (0)
#define EXIT_SYSCALL(state)                                                               \
    do {                                                                                  \
        __asm__ volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state) : "memory");         \
    } while (0)

// ARMv7 PMU registers (CP15 c9).
#define PMU_WRITE(crm, op2, v) __asm__ volatile("mcr p15, 0, %0, c9, " #crm ", " #op2 ::"r"(v))
#define PMU_READ(crm, op2, v) __asm__ volatile("mrc p15, 0, %0, c9, " #crm ", " #op2 : "=r"(v))
#define ISB() __asm__ volatile("isb" ::: "memory")

static inline uint32_t irqOff(void) {
    uint32_t cpsr;
    __asm__ volatile("mrs %0, cpsr\n\tcpsid i" : "=r"(cpsr)::"memory");
    return cpsr;
}
static inline void irqRestore(uint32_t cpsr) { __asm__ volatile("msr cpsr_c, %0" ::"r"(cpsr) : "memory"); }

int sa2bPmuVersion(void) { return SA2B_PMU_MAGIC; }

int sa2bPmuProgram(uint32_t ev0123, uint32_t ev45) {
    const uint32_t flags = irqOff();
    PMU_WRITE(c12, 0, 0u);           // PMCR: stop
    PMU_WRITE(c14, 2, 0x8000003Fu);  // PMINTENCLR: no overflow interrupt
    for (uint32_t i = 0; i < 6; i++) {
        PMU_WRITE(c12, 5, i);  // PMSELR
        ISB();
        PMU_WRITE(c13, 1, ((i < 4 ? ev0123 >> (8 * i) : ev45 >> (8 * (i - 4))) & 0xFFu));  // PMXEVTYPER
    }
    PMU_WRITE(c12, 3, 0x8000003Fu);    // PMOVSR: clear overflow flags
    PMU_WRITE(c12, 1, SA2B_PMU_CNTEN); // PMCNTENSET
    PMU_WRITE(c12, 0, 7u);             // PMCR: reset all counters, start
    ISB();
    irqRestore(flags);
    return 0;
}

int sa2bPmuRead(Sa2bPmuSample* out) {
    Sa2bPmuSample s;
    const uint32_t flags = irqOff();
    PMU_READ(c13, 0, s.cycles);  // PMCCNTR
    for (uint32_t i = 0; i < 6; i++) {
        PMU_WRITE(c12, 5, i);
        ISB();
        PMU_READ(c13, 2, s.ev[i]);  // PMXEVCNTR
    }
    PMU_READ(c12, 0, s.pmcr);
    PMU_READ(c12, 1, s.cnten);
    irqRestore(flags);
    uint32_t mpidr;
    __asm__ volatile("mrc p15, 0, %0, c0, c0, 5" : "=r"(mpidr));
    s.core = mpidr & 3u;

    uint32_t state;
    ENTER_SYSCALL(state);
    const int ret = ksceKernelMemcpyKernelToUser(out, &s, sizeof(s));
    EXIT_SYSCALL(state);
    return ret;
}

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize argc, const void* args) {
    (void)argc;
    (void)args;
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void* args) {
    (void)argc;
    (void)args;
    return SCE_KERNEL_STOP_SUCCESS;
}
