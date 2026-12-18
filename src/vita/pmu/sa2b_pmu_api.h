// Wave 72: the table sa2b_pmu_user.suprx fills in for the game (see sa2b_pmu_kernel.c).
#pragma once

#include <stdint.h>

#define SA2B_PMU_MAGIC 0x5A2B7201
#define SA2B_PMU_CNTEN 0x8000003Fu  // cycle counter + the 6 event counters

// One reading of the calling core's counters. pmcr bit 0 and cnten say whether they were still
// counting (something else may have stopped them: context switch code, resume from sleep).
typedef struct Sa2bPmuSample {
    uint32_t ev[6];
    uint32_t cycles;
    uint32_t pmcr;
    uint32_t cnten;
    uint32_t core;
} Sa2bPmuSample;

typedef struct Sa2bPmuApi {
    int (*version)(void);                             // SA2B_PMU_MAGIC when the kernel plugin answers
    int (*program)(uint32_t ev0123, uint32_t ev45);   // one event code per byte, low byte = counter 0/4; resets and starts
    int (*read)(Sa2bPmuSample* out);
} Sa2bPmuApi;

typedef struct Sa2bPmuBootArgs {
    Sa2bPmuApi* api;
} Sa2bPmuBootArgs;
