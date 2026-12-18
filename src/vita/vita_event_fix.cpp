// Wave 88: cutscene 0015 shadow fix, Vita side (see vita_event_fix.h).
#include "vita/vita_event_fix.h"

#include "runtime/interp.h"
#include "runtime/runtime.h"
#include "vita/vita_config.h"

#include <atomic>

namespace rt {

extern std::atomic<bool> g_relLinked[256];  // src/runtime/dispatch.cpp
bool g_vitaEventShadowFix = true;           // config.ini event_shadow_fix (set before the cores start)

void vitaEventFixInit(const VitaConfig& cfg) {
    g_vitaEventShadowFix = cfg.eventShadowFix != 0;
    log("[vita] event_shadow_fix=%d\n", cfg.eventShadowFix);
}

// The event's models are unpacked at fixed addresses. A list is changed only when all its bytes are the
// disc's (so never while it is still being unpacked, and never twice), before the event starts to draw.
void vitaEventFixStep() {
    if (!g_vitaEventShadowFix || !g_relLinked[80].load(std::memory_order_relaxed) || !g_mem) return;
    static uint8_t s_tmp[kEvent15MaxList];
    for (const Event15List& l : kEvent15Lists) {
        uint8_t* const p = hostp(l.addr);
        // Cheap test first: first chunk (material 0x25, type 0x11), end mark, then the whole list.
        if (p[0] != 0x25u || p[1] != 0x11u || p[l.size] != 0x00u || p[l.size + 1u] != 0xFFu) continue;
        const uint8_t* const first = p + (l.addr == kEvent15Lists[0].addr ? 0x198u : 0x81Cu);  // first shadow
        if (first[2] != 0x40u || first[3] != 0x8Cu || first[5] != 0x41u) continue;
        if (fnv1a32(p, l.size) != l.fnv) continue;
        const int n = moveEvent15ShadowsLast(p, l.size, s_tmp);
        log("[event] 0015: %d shadows (street, trees) of the model at %08X are now drawn last\n", n, l.addr);
    }
}

}  // namespace rt
