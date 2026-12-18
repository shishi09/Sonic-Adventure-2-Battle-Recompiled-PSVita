// Wave 68: sa2b_oc.skprx, a small kernel plugin that lets the game run the ARM cores at 500 MHz.
//
// User code cannot go above 444 MHz: ScePower refuses it. The SoC's ARM PLL can run at 500 MHz
// (multiplier 15, divider field 16 in the pervasive clock register, the same values the community
// overclock plugins use). Here:
//   - 500 MHz: ScePower is first set to 444 MHz (dividers and bus ratios as for 444), then the
//     pervasive ARM clock is set to 15/16, and ScePower's own record of the clock (data segment
//     0x41C8 = MHz, 0x41CC = multiplier) is updated so scePowerGetArmClockFrequency() reports 500.
//   - Any other value goes through ScePower unchanged (clamped to 444).
// The game calls it through syscalls (library SA2BOcForUser, see sa2b_oc.yml), from the small user
// module sa2b_oc_user.suprx. Nothing runs on its own: no thread, no hook.
// PSVshell already patches the pervasive function when it is loaded, so the patch is skipped then.
// The game itself decides whether a PSVshell profile owns the clock (vita_oc.cpp).
#include <psp2kern/kernel/modulemgr.h>
#include <psp2kern/kernel/sysmem.h>
#include <psp2kern/power.h>
#include <taihen.h>

int module_get_export_func(SceUID pid, const char* modname, uint32_t libnid, uint32_t funcnid, uintptr_t* func);
int module_get_offset(SceUID pid, SceUID modid, int segidx, size_t offset, uintptr_t* addr);

#define SA2B_OC_MAGIC 0x5A2B0C01

// ARM / TPIDRURO swap around kernel calls made on a syscall (taiHEN plugin convention).
#define ENTER_SYSCALL(state)                                                              \
    do {                                                                                  \
        __asm__ volatile("mrc p15, 0, %0, c13, c0, 3" : "=r"(state));                   \
        __asm__ volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state << 16) : "memory");   \
    } while (0)
#define EXIT_SYSCALL(state)                                                               \
    do {                                                                                  \
        __asm__ volatile("mcr p15, 0, %0, c13, c0, 3" ::"r"(state) : "memory");         \
    } while (0)

static int (*s_pervArmClock)(int mul, int ndiv) = 0;  // ScePervasiveForDriver 0xE9D95643 (SceLowio)
static volatile int* s_powerMhz = 0;                   // ScePower data +0x41C8
static volatile int* s_powerMul = 0;                   // ScePower data +0x41CC
static SceUID s_injectId = -1;
static int s_state = 0;  // bit 0 ready, bit 1 PSVshell loaded; < 0 setup error

static int moduleLoaded(const char* name, SceUID* modid) {
    tai_module_info_t info;
    info.size = sizeof(info);
    if (taiGetModuleInfoForKernel(KERNEL_PID, name, &info) < 0) return 0;
    if (modid) *modid = info.modid;
    return 1;
}

static int setArm(int mhz) {
    if (s_state <= 0) return -1;
    if (mhz >= 500) {
        const int ret = kscePowerSetArmClockFrequency(444);
        if (ret < 0) return ret;
        s_pervArmClock(15, 16);
        *s_powerMhz = 500;
        *s_powerMul = 15;
        return 0;
    }
    if (mhz < 41) mhz = 41;
    if (mhz > 444) mhz = 444;
    return kscePowerSetArmClockFrequency(mhz);
}

int sa2bOcVersion(void) { return SA2B_OC_MAGIC; }

int sa2bOcState(void) {
    uint32_t state;
    ENTER_SYSCALL(state);
    const int ret = s_state;
    EXIT_SYSCALL(state);
    return ret;
}

int sa2bOcSetArm(int mhz) {
    uint32_t state;
    ENTER_SYSCALL(state);
    const int ret = setArm(mhz);
    EXIT_SYSCALL(state);
    return ret;
}

int sa2bOcGetArm(void) {
    uint32_t state;
    ENTER_SYSCALL(state);
    const int ret = kscePowerGetArmClockFrequency();
    EXIT_SYSCALL(state);
    return ret;
}

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize argc, const void* args) {
    (void)argc;
    (void)args;
    const int psvshell = moduleLoaded("PSVshell", 0);
    uintptr_t fn = 0;
    if (module_get_export_func(KERNEL_PID, "SceLowio", 0xE692C727, 0xE9D95643, &fn) < 0 || (fn & 1u) == 0u) {
        s_state = -1;
        return SCE_KERNEL_START_SUCCESS;
    }
    SceUID powerMod = -1;
    uintptr_t mhzAddr = 0, mulAddr = 0;
    if (!moduleLoaded("ScePower", &powerMod) || module_get_offset(KERNEL_PID, powerMod, 1, 0x41C8, &mhzAddr) < 0 ||
        module_get_offset(KERNEL_PID, powerMod, 1, 0x41CC, &mulAddr) < 0) {
        s_state = -2;
        return SCE_KERNEL_START_SUCCESS;
    }
    // The community 500 MHz plugins replace one Thumb instruction of the pervasive clock function
    // (export address + 0x1D, i.e. 0x1E bytes after its start) by a NOP before calling it with 15/16;
    // most likely a range check on the multiplier. Same patch here, released in module_stop.
    static const unsigned char kThumbNop[2] = {0x00, 0xBF};
    if (!psvshell) {
        s_injectId = taiInjectAbsForKernel(KERNEL_PID, (void*)(fn + 0x1Du), kThumbNop, sizeof(kThumbNop));
        if (s_injectId < 0) {
            s_state = -3;
            return SCE_KERNEL_START_SUCCESS;
        }
    }
    s_pervArmClock = (int (*)(int, int))fn;
    s_powerMhz = (volatile int*)mhzAddr;
    s_powerMul = (volatile int*)mulAddr;
    s_state = psvshell ? 3 : 1;
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void* args) {
    (void)argc;
    (void)args;
    if (s_state > 0 && kscePowerGetArmClockFrequency() > 444) kscePowerSetArmClockFrequency(444);
    if (s_injectId >= 0) taiInjectReleaseForKernel(s_injectId);
    s_injectId = -1;
    s_state = 0;
    return SCE_KERNEL_STOP_SUCCESS;
}
