// Wave 68: sa2b_oc_user.suprx. Imports the kernel plugin's syscalls (SA2BOcForUser) and hands them
// to the game. A separate module so the game itself never imports them: if the kernel plugin is
// missing (taiHEN refused it), loading this module fails and the game stays at 444 MHz.
#include <psp2/kernel/modulemgr.h>
#include "sa2b_oc_api.h"

int sa2bOcVersion(void);
int sa2bOcState(void);
int sa2bOcSetArm(int mhz);
int sa2bOcGetArm(void);

void _start() __attribute__((weak, alias("module_start")));
int module_start(SceSize argc, const void* args) {
    if (argc < sizeof(Sa2bOcBootArgs) || !args) return SCE_KERNEL_START_FAILED;
    Sa2bOcApi* api = ((const Sa2bOcBootArgs*)args)->api;
    if (!api) return SCE_KERNEL_START_FAILED;
    api->version = sa2bOcVersion;
    api->state = sa2bOcState;
    api->setArm = sa2bOcSetArm;
    api->getArm = sa2bOcGetArm;
    return SCE_KERNEL_START_SUCCESS;
}

int module_stop(SceSize argc, const void* args) {
    (void)argc;
    (void)args;
    return SCE_KERNEL_STOP_SUCCESS;
}
