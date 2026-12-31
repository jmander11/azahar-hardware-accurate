// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Raw SVC probe for Azahar only: verify r0 changes but no counter value is manufactured.
#include <3ds.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    register u32 r0 asm("r0") = 0x12345678;
    register u32 r1 asm("r1") = PERFCOUNTEROP_GET_VALUE;
    register u32 r2 asm("r2") = PERFCOUNTERREG_CORE_CYCLE_COUNTER;
    register u32 r3 asm("r3") = 0xABCDEF01;
    asm volatile("svc 0x3e" : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3) :: "memory", "cc");
    const bool ok = (r0 == 0xF8C007F4 || r0 == 0x12345678) &&
                    r1 == PERFCOUNTEROP_GET_VALUE && r2 == PERFCOUNTERREG_CORE_CYCLE_COUNTER;
    char line[96];
    snprintf(line, sizeof(line), "strict-pmu %s r0=%08lX r1=%lu r2=%lu",
             ok ? "PASS" : "FAIL", (unsigned long)r0, (unsigned long)r1, (unsigned long)r2);
    svcOutputDebugString(line, strlen(line));
    while (aptMainLoop())
        svcSleepThread(10000000);
    return !ok;
}
