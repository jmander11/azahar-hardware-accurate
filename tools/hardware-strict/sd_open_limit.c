// Copyright 2026 Azahar Emulator Project
// Licensed under GPLv3 or any later version
// Refer to the LICENSE.txt file included.

// Build as a libctru .3dsx. Use a disposable SD image.
#include <3ds.h>
#include <stdio.h>
#include <string.h>

static const u32 exhausted = 0xD860466C;
static const char* fixture = "/strict-sd-open-limit.tmp";

static Result close_file_only(Handle file) {
    u32* ipc = getThreadCommandBuffer();
    ipc[0] = IPC_MakeHeader(0x0808, 0, 0);
    Result rc = svcSendSyncRequest(file);
    return R_FAILED(rc) ? rc : (Result)ipc[1];
}

static int probe(void) {
    FS_Archive archive;
    Handle files[3], retry;
    const FS_Path empty = fsMakePath(PATH_EMPTY, "");
    const FS_Path path = fsMakePath(PATH_ASCII, fixture);
    if (R_FAILED(FSUSER_OpenArchive(&archive, ARCHIVE_SDMC, empty)) ||
        R_FAILED(FSUSER_CreateFile(archive, path, 0, 1)))
        return 1;

    // A failed backend open must not reserve a slot.
    if (R_SUCCEEDED(FSUSER_OpenFile(&retry, archive,
                                    fsMakePath(PATH_ASCII, "/strict-sd-missing.tmp"),
                                    FS_OPEN_READ, 0)))
        return 2;
    for (unsigned i = 0; i < 3; ++i) {
        if (R_FAILED(FSUSER_OpenFile(&files[i], archive, path, FS_OPEN_READ, 0)))
            return 3;
    }
    Result open = FSUSER_OpenFile(&retry, archive, path, FS_OPEN_READ, 0);
    if (R_SUCCEEDED(open)) {
        FSFILE_Close(retry);
        for (unsigned i = 0; i < 3; ++i)
            FSFILE_Close(files[i]);
        FSUSER_DeleteFile(archive, path);
        FSUSER_CloseArchive(archive);
        return 0; // Unset control; no rejection.
    }
    if ((u32)open != exhausted)
        return 4;
    open = FSUSER_OpenFileDirectly(&retry, ARCHIVE_SDMC, empty, path, FS_OPEN_READ, 0);
    if ((u32)open != exhausted)
        return 5;

    // Close via FS without first closing the session handle, then retry the other command.
    if (R_FAILED(close_file_only(files[0])) ||
        R_FAILED(FSUSER_OpenFileDirectly(&retry, ARCHIVE_SDMC, empty, path, FS_OPEN_READ, 0)))
        return 6;
    // Repeated FS Close must not release a second slot. The direct open shares the same cap.
    close_file_only(files[0]);
    Handle extra;
    open = FSUSER_OpenFile(&extra, archive, path, FS_OPEN_READ, 0);
    if ((u32)open != exhausted)
        return 7;
    // Drop a live session without FSFILE_Close; normal session destruction must reclaim it.
    if (R_FAILED(svcCloseHandle(files[1])) ||
        R_FAILED(FSUSER_OpenFile(&extra, archive, path, FS_OPEN_READ, 0)))
        return 8;
    FSFILE_Close(extra);
    FSFILE_Close(retry);
    FSFILE_Close(files[2]);
    svcCloseHandle(files[0]);
    FSUSER_DeleteFile(archive, path);
    FSUSER_CloseArchive(archive);
    return 9;
}

int main(void) {
    const int result = probe();
    char message[80];
    snprintf(message, sizeof(message), "strict-sd-open-limit %s (%d)",
             result == 9 ? "PASS strict" : result == 0 ? "PASS unset" : "FAIL", result);
    svcOutputDebugString(message, strlen(message));
    while (aptMainLoop())
        svcSleepThread(10000000);
    return result != 0 && result != 9;
}
