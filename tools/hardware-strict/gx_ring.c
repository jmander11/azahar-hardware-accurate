// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Emulator-only diagnostic. Keep the shared ring stopped; execute no GX commands.
#include <3ds.h>
#include <stdio.h>
#include <string.h>

static Result request(Handle gsp) {
    Result rc = svcSendSyncRequest(gsp);
    return R_FAILED(rc) ? rc : (Result)getThreadCommandBuffer()[1];
}

static int probe(void) {
    Handle gsp, event;
    if (R_FAILED(srvGetServiceHandle(&gsp, "gsp::Gpu")) ||
        R_FAILED(svcCreateEvent(&event, RESET_ONESHOT)))
        return 1;

    u32* ipc = getThreadCommandBuffer();
    ipc[0] = IPC_MakeHeader(0x13, 1, 2); // RegisterInterruptRelayQueue
    ipc[1] = 1;
    ipc[2] = IPC_Desc_SharedHandles(1);
    ipc[3] = event;
    if (R_FAILED(request(gsp)))
        return 2;
    const u32 slot = ipc[2] & 255;
    const Handle shared = ipc[4];
    if (slot >= 4)
        return 3;

    void* map = mappableAlloc(0x1000);
    if (!map || R_FAILED(svcMapMemoryBlock(shared, (u32)map, MEMPERM_READWRITE, MEMPERM_DONTCARE)))
        return 4;
    ipc[0] = IPC_MakeHeader(0x16, 1, 2); // AcquireRight
    ipc[1] = 0;
    ipc[2] = IPC_Desc_SharedHandles(1);
    ipc[3] = CUR_PROCESS_HANDLE;
    if (R_FAILED(request(gsp)))
        return 5;

    volatile u32* header = (u32*)((u8*)map + 0x800 + slot * 0x200);
    const u32 counts[] = {15, 16, 33};
    for (unsigned i = 0; i < sizeof(counts) / sizeof(counts[0]); ++i) {
        const u32 stopped = (1u << 24) | (1u << 16) | (counts[i] << 8);
        *header = stopped;
        ipc[0] = IPC_MakeHeader(0xC, 0, 0);
        if (R_FAILED(request(gsp)) || *header != stopped)
            return 6;
    }
    *header = 0;
    ipc[0] = IPC_MakeHeader(0x17, 0, 0); // ReleaseRight
    request(gsp);
    ipc[0] = IPC_MakeHeader(0x14, 0, 0); // UnregisterInterruptRelayQueue
    request(gsp);
    svcUnmapMemoryBlock(shared, (u32)map);
    mappableFree(map);
    svcCloseHandle(shared);
    svcCloseHandle(event);
    svcCloseHandle(gsp);
    return 0;
}

int main(void) {
    const int result = probe();
    char message[64];
    snprintf(message, sizeof(message), "strict-gx-ring %s (%d)", result ? "FAIL" : "PASS", result);
    svcOutputDebugString(message, strlen(message));
    while (aptMainLoop())
        svcSleepThread(10000000);
    return result;
}
