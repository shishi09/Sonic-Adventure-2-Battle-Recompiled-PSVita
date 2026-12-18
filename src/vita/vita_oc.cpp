// Wave 68: built-in 500 MHz mode (cpu_clock_mhz = 500).
//
// The game loads its own kernel plugin (ux0:app/<title>/sa2b_oc.skprx, src/vita/oc/) through taiHEN,
// then the small user bridge app0:sa2b_oc_user.suprx, which hands over the plugin's syscalls.
// - If anything fails (unsafe homebrew off, old taiHEN...), the game falls back to 444 MHz.
// - A kernel module stays loaded until reboot when the game is closed from the LiveArea; the next
//   launch then fails to load a second copy, and the bridge simply binds to the one already there.
// - PSVshell: when it is loaded and has a profile for this title, its profile owns the clock and the
//   game sets nothing (as cpu_clock_mhz = 0). Without a profile the plugin is used as usual.
// - The clock is checked once a second and set again when something else changed it (resume...).
//
// Wave 71: switched OFF (kBuiltinOc = false) at the user's request. In every run logged so far it never
// owned the clock (Wave 68: taiHEN refused it to a safe app; Wave 69: PSVshell's profile kept the clock),
// and it forced "Enable Unsafe Homebrew" and a kernel module for no gain. cpu_clock_mhz = 500 now means
// "500 when a PSVshell profile sets it, else 444". The plugin sources (src/vita/oc/) and this code stay:
// set kBuiltinOc = true, build with SA2B_BUILTIN_OC=1 (packs the plugin, unsafe eboot) to bring it back.
#include "runtime/runtime.h"
#include "vita/oc/sa2b_oc_api.h"

#include <psp2/appmgr.h>
#include <psp2/io/stat.h>
#include <psp2/kernel/modulemgr.h>
#include <psp2/power.h>
#include <taihen.h>

#include <algorithm>
#include <cstdio>

namespace rt {

namespace {
constexpr bool kBuiltinOc = false;  // Wave 71: built-in plugin off, PSVshell owns 500 MHz
Sa2bOcApi s_api{};
bool s_tried = false;
bool s_ready = false;        // plugin answers and can set 500
bool s_psvshellOwns = false; // PSVshell profile for this title: leave the clock alone
SceUID s_kmod = -1;          // kernel plugin loaded by this launch
SceUID s_umod = -1;
u32 s_reapplied = 0;

void ocInit() {
    if (s_tried) return;
    s_tried = true;
    char title[32] = {};
    if (sceAppMgrAppParamGetString(0, 12, title, sizeof(title)) < 0 || title[0] == 0) {
        std::snprintf(title, sizeof(title), "SA2BVITA1");
    }
    char path[96];
    std::snprintf(path, sizeof(path), "ux0:app/%s/sa2b_oc.skprx", title);
    s_kmod = taiLoadStartKernelModule(path, 0, nullptr, 0);
    if (s_kmod < 0) {
        log("[oc] kernel plugin not loaded by this launch (0x%08X%s): trying the copy already loaded\n", u32(s_kmod),
            u32(s_kmod) == 0x90010009u ? ", not allowed: turn on Enable Unsafe Homebrew in HENkaku Settings" : "");
    }

    Sa2bOcBootArgs boot{&s_api};
    int status = 0;
    s_umod = sceKernelLoadStartModule("app0:sa2b_oc_user.suprx", sizeof(boot), &boot, 0, nullptr, &status);
    if (s_umod < 0 || !s_api.version || s_api.version() != SA2B_OC_MAGIC) {
        log("[oc] 500 MHz mode unavailable (bridge 0x%08X, status %d): the game uses 444 MHz\n", u32(s_umod), status);
        s_api = {};
        return;
    }
    const int st = s_api.state();
    if (st <= 0 || (st & 1) == 0) {
        log("[oc] kernel plugin setup failed (state %d): the game uses 444 MHz\n", st);
        return;
    }
    if (st & 2) {
        char prof[96];
        std::snprintf(prof, sizeof(prof), "ur0:data/PSVshell/profiles/%s", title);
        SceIoStat stat{};
        s_psvshellOwns = sceIoGetstat(prof, &stat) >= 0;
        log("[oc] PSVshell is loaded, %s\n", s_psvshellOwns ? "with a profile for this title: it keeps the clock"
                                                             : "no profile for this title: the game sets the clock");
    }
    s_ready = true;
    log("[oc] 500 MHz mode ready (plugin %s, title %s)\n", s_kmod >= 0 ? "loaded" : "already loaded", title);
}
}  // namespace

// Applies the configured clock (0 = left alone). Returns false when 500 was asked and could not be set.
bool vitaSetCpuClock(int cfgMhz) {
    if (cfgMhz <= 0) return true;
    if (cfgMhz >= 500) {
        if (!kBuiltinOc) {
            static bool s_logged = false;
            const int now = scePowerGetArmClockFrequency();
            if (!s_logged) {
                s_logged = true;
                log("[oc] built-in 500 MHz mode off: %s (arm=%d MHz)\n",
                    now >= 500 ? "PSVshell keeps 500 MHz" : "no PSVshell profile at 500, the game uses 444 MHz", now);
            }
            if (now >= 500) return true;
            scePowerSetArmClockFrequency(444);
            return false;
        }
        ocInit();
        if (s_psvshellOwns) return true;
        if (s_ready && scePowerGetArmClockFrequency() >= 500) return true;
        if (s_ready && s_api.setArm(500) >= 0 && scePowerGetArmClockFrequency() >= 500) return true;
        scePowerSetArmClockFrequency(444);
        return false;
    }
    if (s_ready && scePowerGetArmClockFrequency() > 444) s_api.setArm(444);  // leave the overclock
    scePowerSetArmClockFrequency(std::clamp(cfgMhz, 111, 444));
    return true;
}

// Once a second from the main loop: the overclock is set again if something else changed the clock.
void vitaCpuClockTick(int cfgMhz) {
    if (cfgMhz < 500 || !s_ready || s_psvshellOwns) return;
    if (scePowerGetArmClockFrequency() >= 500) return;
    const bool ok = s_api.setArm(500) >= 0;
    s_reapplied++;
    if (s_reapplied <= 8u || (s_reapplied & 255u) == 0u) {
        log("[oc] clock was changed, 500 MHz set again (%s, %u times)\n", ok ? "ok" : "failed", s_reapplied);
    }
}

void vitaCpuClockShutdown() {
    if (s_ready && !s_psvshellOwns && scePowerGetArmClockFrequency() > 444) s_api.setArm(444);
    if (s_umod >= 0) sceKernelStopUnloadModule(s_umod, 0, nullptr, 0, nullptr, nullptr);
    s_api = {};
    s_ready = false;
    if (s_kmod >= 0) taiStopUnloadKernelModule(s_kmod, 0, nullptr, 0, nullptr, nullptr);
    s_kmod = -1;
}

}  // namespace rt
