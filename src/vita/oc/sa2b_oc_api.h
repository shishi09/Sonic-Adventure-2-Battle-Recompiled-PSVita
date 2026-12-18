// Wave 68: the table sa2b_oc_user.suprx fills in for the game (see sa2b_oc_kernel.c).
#pragma once

#define SA2B_OC_MAGIC 0x5A2B0C01

typedef struct Sa2bOcApi {
    int (*version)(void);    // SA2B_OC_MAGIC when the kernel plugin answers
    int (*state)(void);      // bit 0 ready, bit 1 PSVshell loaded; < 0 setup error
    int (*setArm)(int mhz);  // 500 = overclock, else ScePower (<= 444); < 0 on error
    int (*getArm)(void);     // current ARM clock in MHz
} Sa2bOcApi;

typedef struct Sa2bOcBootArgs {
    Sa2bOcApi* api;
} Sa2bOcBootArgs;
