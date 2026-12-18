#pragma once
// Waves 89-90: native decoding of the game's videos, and their real speed.
#include <cstdint>

namespace rt {

// Running totals since the start of the game (Core 1 writes, Core 0 reads for the cutscene report).
struct MpegTotals {
    uint32_t pictures[4] = {};  // decoded, by type: 1 = I, 2 = P, 3 = B
    uint32_t decodeUs[4] = {};
    uint32_t shown = 0;         // pictures converted to colours: what the player really sees
    uint32_t convertUs = 0;
    uint32_t jobs = 0, helped = 0;  // groups of macroblocks, those done by Core 2
    uint32_t lateGaps = 0;      // more than 50 ms between two of them (1.5 pictures at 30 per second)

    MpegTotals operator-(const MpegTotals& o) const {
        MpegTotals d;
        for (int i = 0; i < 4; i++) d.pictures[i] = pictures[i] - o.pictures[i], d.decodeUs[i] = decodeUs[i] - o.decodeUs[i];
        d.shown = shown - o.shown, d.convertUs = convertUs - o.convertUs, d.lateGaps = lateGaps - o.lateGaps;
        d.jobs = jobs - o.jobs, d.helped = helped - o.helped;
        return d;
    }
};

void vitaMpegInstall(int cores);                         // after registerDol; config.ini video_cores
// Runs fn(second) on Core 2 and fn(first) here, then waits for both. False = nothing done (one core only).
bool vitaMpegSplit(void (*fn)(void*), void* first, void* second);
void vitaMpegConverted(uint64_t startUs, uint64_t endUs);  // Core 1, one picture converted
MpegTotals vitaMpegTotals();

}  // namespace rt
