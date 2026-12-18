// Wave 72: sa2b_pmu_user.suprx. Imports the kernel plugin's syscalls (SA2BPmuForUser) and hands them
// to the game. A separate module so the game never imports them itself: without the plugin this
// module fails to load and the game runs without counters.
#include <psp2/kernel/modulemgr.h>
#include "sa2b_pmu_api.h"

int sa2bPmuVersion(void);
int sa2bPmuProgram(uint32_t ev0123, uint32_t ev45);
int sa2bPmuRead(Sa2bPmuSample* out);

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize argc, const void* args) {
    if (argc < sizeof(Sa2bPmuBootArgs) || !args) return SCE_KERNEL_START_FAILED;
    Sa2bPmuApi* api = ((const Sa2bPmuBootArgs*)args)->api;
    if (!api) return SCE_KERNEL_START_FAILED;
    api->version = sa2bPmuVersion;
    api->program = sa2bPmuProgram;
    api->read = sa2bPmuRead;
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void* args) {
    (void)argc;
    (void)args;
    return SCE_KERNEL_STOP_SUCCESS;
}
