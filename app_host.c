// SPDX-License-Identifier: GPL-3.0-only
// App-shell host helpers: console attach/detach for the GUI-subsystem executable
// and startup error reporting.

#include <windows.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <io.h>

static int handle_valid(HANDLE h) {
    return h != NULL && h != INVALID_HANDLE_VALUE;
}

// AttachConsole replaces the standard handles even when they were redirected,
// so a redirected stream is duplicated first (not inheritable, so children do
// not hold the user's file) and restored afterwards for both the Win32 handle
// and the CRT descriptor. Absent streams bind to CONOUT$.
static void restore_redirected(DWORD which, int crt_fd, HANDLE original) {
    HANDLE copy = NULL;
    if (!DuplicateHandle(GetCurrentProcess(), original, GetCurrentProcess(), &copy, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
        (void)SetStdHandle(which, original);
        return;
    }
    (void)SetHandleInformation(original, HANDLE_FLAG_INHERIT, 0);
    HANDLE for_win32 = NULL;
    if (DuplicateHandle(GetCurrentProcess(), copy, GetCurrentProcess(), &for_win32, 0, FALSE,
                        DUPLICATE_SAME_ACCESS)) {
        (void)SetStdHandle(which, for_win32);
    } else {
        (void)SetStdHandle(which, copy);
        copy = NULL;
    }
    if (copy) {
        int fd = _open_osfhandle((intptr_t)copy, _O_TEXT);
        if (fd >= 0) {
            (void)_dup2(fd, crt_fd);
            (void)_close(fd);
        } else {
            CloseHandle(copy);
        }
    }
}

static void bind_console_stream(DWORD which, FILE *stream) {
    FILE *f = NULL;
    if (freopen_s(&f, "CONOUT$", "w", stream) != 0) {
        f = NULL;
    }
    if (f) {
        HANDLE h = CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                               NULL, OPEN_EXISTING, 0, NULL);
        if (handle_valid(h)) {
            (void)SetStdHandle(which, h);
        }
    }
}

int32_t fb_console_attach(void) {
    HANDLE out0 = GetStdHandle(STD_OUTPUT_HANDLE);
    HANDLE err0 = GetStdHandle(STD_ERROR_HANDLE);
    int out_absent = !handle_valid(out0);
    int err_absent = !handle_valid(err0);
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
        return GetConsoleWindow() != NULL ? 1 : 0;
    }
    if (out_absent) {
        bind_console_stream(STD_OUTPUT_HANDLE, stdout);
    } else {
        restore_redirected(STD_OUTPUT_HANDLE, 1, out0);
    }
    if (err_absent) {
        bind_console_stream(STD_ERROR_HANDLE, stderr);
    } else {
        restore_redirected(STD_ERROR_HANDLE, 2, err0);
    }
    return GetConsoleWindow() != NULL ? 1 : 0;
}

int32_t fb_console_has(void) {
    return GetConsoleWindow() != NULL ? 1 : 0;
}

void fb_console_detach(void) {
    (void)FreeConsole();
}

static wchar_t *app_utf8_to_wide(const uint8_t *src, size_t len) {
    if (!src) {
        return NULL;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, NULL, 0);
    if (need <= 0) {
        return NULL;
    }
    wchar_t *out = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, ((size_t)need + 1u) * sizeof(wchar_t));
    if (!out) {
        return NULL;
    }
    MultiByteToWideChar(CP_UTF8, 0, (const char *)src, (int)len, out, need);
    out[need] = 0;
    return out;
}

void fb_app_error_box(const uint8_t *title, size_t title_len, const uint8_t *text, size_t text_len) {
    wchar_t *wt = app_utf8_to_wide(title, title_len);
    wchar_t *wm = app_utf8_to_wide(text, text_len);
    MessageBoxW(NULL, wm ? wm : L"frame-blood failed to start", wt ? wt : L"frame-blood",
                MB_OK | MB_ICONERROR);
    if (wt) HeapFree(GetProcessHeap(), 0, wt);
    if (wm) HeapFree(GetProcessHeap(), 0, wm);
}
