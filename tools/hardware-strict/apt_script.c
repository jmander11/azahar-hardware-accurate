// SPDX-License-Identifier: GPL-2.0-or-later
// HLE DSP only: the dummy component is not console firmware.
#include <3ds.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

static atomic_int step;
static const u8 dummy_dsp[32];

static void expect(int phase, bool shell_open, const char* note) {
    u8 actual = 2;
    const Result rc = PTMU_GetShellState(&actual);
    const bool ok = R_SUCCEEDED(rc) && actual == shell_open &&
                    atomic_compare_exchange_strong(&step, &phase, phase + 1);
    if (!ok)
        atomic_store(&step, -1);
    char line[96];
    snprintf(line, sizeof(line), "strict-apt %s %s shell=%u", ok ? "PASS" : "FAIL", note, actual);
    svcOutputDebugString(line, strlen(line));
}

static void dsp_callback(DSP_HookType hook) {
    if (hook == DSPHOOK_ONSLEEP)
        expect(0, false, "DSP sleep");
    if (hook == DSPHOOK_ONWAKEUP)
        expect(2, true, "DSP wake");
}

static void apt_callback(APT_HookType hook, void* user) {
    (void)user;
    if (hook == APTHOOK_ONSLEEP)
        expect(1, false, "APT sleep");
    if (hook == APTHOOK_ONWAKEUP)
        expect(3, true, "APT wake");
}

int main(void) {
    bool loaded = false;
    if (R_FAILED(ptmuInit()) || R_FAILED(dspInit()) ||
        R_FAILED(DSP_LoadComponent(dummy_dsp, sizeof(dummy_dsp), 0xff, 0xff, &loaded)) || !loaded) {
        static const char failure[] = "strict-apt FAIL setup";
        svcOutputDebugString(failure, sizeof(failure) - 1);
        return 1;
    }
    aptHookCookie apt_cookie;
    dspHookCookie dsp_cookie;
    aptSetSleepAllowed(true);
    // Observe HOME input without requiring a system HOME Menu or attempting a jump.
    aptSetHomeAllowed(false);
    aptHook(&apt_cookie, apt_callback, NULL);
    dspHook(&dsp_cookie, dsp_callback);

    const u64 start = svcGetSystemTick();
    bool reported = false;
    while (aptMainLoop()) {
        if (aptCheckHomePressRejected())
            expect(4, true, "HOME rejected");
        if (!reported && svcGetSystemTick() - start > 6ULL * SYSCLOCK_ARM11) {
            const int final = atomic_load(&step);
            static const char* const verdicts[] = {"strict-apt PASS unset", "strict-apt FAIL incomplete",
                                                  "strict-apt PASS script"};
            const char* verdict = verdicts[final == 0 ? 0 : final == 5 ? 2 : 1];
            svcOutputDebugString(verdict, strlen(verdict));
            reported = true;
        }
        svcSleepThread(10000000);
    }
    dspUnhook(&dsp_cookie);
    aptUnhook(&apt_cookie);
    dspExit();
    ptmuExit();
    return atomic_load(&step) < 0;
}
