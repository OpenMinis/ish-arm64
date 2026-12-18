// Minis's file deletion guard: the named pipe transport of
// kernel/minis_guard.c. Lives in libpx because it needs the real Windows
// headers, which the renamed POSIX names of compat.h hide from fakefs.
#include <windows.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "guard_pipe.h"

uint64_t px_guard_now_ms(void) {
    return GetTickCount64();
}

// Waits for an overlapped operation, polling the guest task's abort state.
// 1 done, 0 failed, -2 aborted, -3 timed out.
static int gp_wait(HANDLE pipe, OVERLAPPED *ov, DWORD *got, uint64_t deadline, bool (*should_abort)(void)) {
    for (;;) {
        DWORD w = WaitForSingleObject(ov->hEvent, 250);
        if (w == WAIT_OBJECT_0)
            return GetOverlappedResult(pipe, ov, got, FALSE) ? 1 : 0;
        if (w != WAIT_TIMEOUT)
            return 0;
        if (should_abort()) {
            CancelIoEx(pipe, ov);
            GetOverlappedResult(pipe, ov, got, TRUE);
            return -2;
        }
        if (px_guard_now_ms() >= deadline) {
            CancelIoEx(pipe, ov);
            GetOverlappedResult(pipe, ov, got, TRUE);
            return -3;
        }
    }
}

int px_guard_ask(const char *pipe_name, const char *line, char *answer, size_t cap, unsigned limit_ms,
                 bool (*should_abort)(void)) {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int tries = 0; tries < 20; tries++) {
        pipe = CreateFileA(pipe_name, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (pipe != INVALID_HANDLE_VALUE)
            break;
        if (GetLastError() != ERROR_PIPE_BUSY)
            return -1;
        if (should_abort())
            return -2;
        WaitNamedPipeA(pipe_name, 250);
    }
    if (pipe == INVALID_HANDLE_VALUE)
        return -1;
    OVERLAPPED ov = {0};
    ov.hEvent = CreateEventA(NULL, TRUE, FALSE, NULL);
    uint64_t deadline = px_guard_now_ms() + limit_ms;
    int result = -1;
    DWORD got = 0, len = (DWORD) strlen(line);
    if (!WriteFile(pipe, line, len, NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
        goto out;
    int w = gp_wait(pipe, &ov, &got, deadline, should_abort);
    if (w != 1 || got != len) {
        result = w == -2 ? -2 : -1;
        goto out;
    }
    size_t at = 0;
    while (at + 1 < cap) {
        ResetEvent(ov.hEvent);
        got = 0;
        if (!ReadFile(pipe, answer + at, (DWORD) (cap - 1 - at), NULL, &ov) && GetLastError() != ERROR_IO_PENDING)
            break;
        w = gp_wait(pipe, &ov, &got, deadline, should_abort);
        if (w == -2) {
            result = -2;
            goto out;
        }
        if (w != 1)
            break;
        at += got;
        answer[at] = '\0';
        if (memchr(answer, '\n', at) != NULL) {
            result = 0;
            break;
        }
        if (got == 0)
            break;
    }
out:
    CloseHandle(ov.hEvent);
    CloseHandle(pipe);
    return result;
}

