// SPDX-License-Identifier: GPL-3.0-only
// Per-monitor cover detection for automatic pause. C collects the facts and
// Blood's pause.blood owns the tolerances and policy.

#include "fb_internal.h"
#include <dwmapi.h>
#include <string.h>

#define FB_PAUSE_DESKTOP_CAP 16

extern int32_t frame_blood_window_cover(uint64_t data);

static int wstr_eq_ascii(const wchar_t *w, const char *a) {
    size_t i = 0;
    while (a[i] != 0) {
        if (w[i] != (wchar_t)(unsigned char)a[i]) {
            return 0;
        }
        i++;
    }
    return w[i] == 0;
}

static int is_shell_or_desktop_class(const wchar_t *cls) {
    static const char *const names[] = {
        "Progman", "WorkerW", "SHELLDLL_DefView", "Shell_TrayWnd",
        "Shell_SecondaryTrayWnd", "DummyDWMListenerWindow", "EdgeUiInputTopWndClass",
        "MultitaskingViewFrame", "Windows.UI.Core.CoreWindow", "XamlExplorerHostIslandWindow",
        "Xaml_WindowedPopupClass", "TopLevelWindowForOverflowXamlIsland", "ForegroundStaging",
        "SysDragImage", "Shell_InputSwitchTopLevelWindow", "ApplicationManager_DesktopShellWindow",
        "Windows.UI.Input.InputSite.WindowClass", "TaskListThumbnailWnd", "NativeHWNDHost", "Ghost"
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        if (wstr_eq_ascii(cls, names[i])) {
            return 1;
        }
    }
    return 0;
}

static int is_overlay_tool_style(LONG_PTR ex) {
    return (ex & (LONG_PTR)(WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_TRANSPARENT)) != 0;
}

static int is_cloaked(HWND hwnd) {
    DWORD cloaked = 0;
    HRESULT hr = DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked));
    return SUCCEEDED(hr) && cloaked != 0;
}

static int collect_desktop_windows(HWND *out, int cap) {
    int n = 0;
    HWND shell = GetShellWindow();
    if (shell && n < cap) {
        out[n++] = shell;
    }
    HWND after = NULL;
    for (;;) {
        HWND worker = FindWindowExW(NULL, after, L"WorkerW", NULL);
        if (!worker) {
            break;
        }
        if (FindWindowExW(worker, NULL, L"SHELLDLL_DefView", NULL) && n < cap) {
            out[n++] = worker;
        }
        after = worker;
    }
    return n;
}

typedef struct FbPauseScan {
    const HWND *own;
    int own_count;
    HWND desktop[FB_PAUSE_DESKTOP_CAP];
    int desktop_count;
    MONITORINFO info;
    int32_t cover;
} FbPauseScan;

static BOOL CALLBACK fb_pause_enum_proc(HWND hwnd, LPARAM lp) {
    FbPauseScan *ctx = (FbPauseScan *)(uintptr_t)lp;
    if (!hwnd) {
        return TRUE;
    }
    for (int i = 0; i < ctx->own_count; i++) {
        if (ctx->own[i] == hwnd) {
            return TRUE;
        }
    }
    for (int i = 0; i < ctx->desktop_count; i++) {
        if (ctx->desktop[i] == hwnd) {
            return IsWindowVisible(hwnd) ? FALSE : TRUE;
        }
    }
    if (!IsWindowVisible(hwnd) || IsIconic(hwnd)) {
        return TRUE;
    }
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    if ((style & WS_DISABLED) != 0 || GetWindow(hwnd, GW_OWNER) != NULL ||
        is_overlay_tool_style(ex) || is_cloaked(hwnd)) {
        return TRUE;
    }
    wchar_t cls[128];
    int len = GetClassNameW(hwnd, cls, 128);
    if (len > 0) {
        cls[len < 128 ? len : 127] = 0;
        if (is_shell_or_desktop_class(cls)) {
            return TRUE;
        }
    }
    if ((ex & WS_EX_LAYERED) != 0) {
        BYTE alpha = 255;
        DWORD flags = 0;
        if (GetLayeredWindowAttributes(hwnd, NULL, &alpha, &flags) && (flags & LWA_ALPHA) != 0 &&
            alpha < 16) {
            return TRUE;
        }
    }
    RECT rect;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rect, sizeof(rect)))) {
        if (!GetWindowRect(hwnd, &rect)) {
            return TRUE;
        }
    }
    int32_t data[14];
    data[0] = ctx->info.rcMonitor.left;
    data[1] = ctx->info.rcMonitor.top;
    data[2] = ctx->info.rcMonitor.right;
    data[3] = ctx->info.rcMonitor.bottom;
    data[4] = ctx->info.rcWork.left;
    data[5] = ctx->info.rcWork.top;
    data[6] = ctx->info.rcWork.right;
    data[7] = ctx->info.rcWork.bottom;
    data[8] = rect.left;
    data[9] = rect.top;
    data[10] = rect.right;
    data[11] = rect.bottom;
    data[12] = IsZoomed(hwnd) ? 1 : 0;
    data[13] = (style & WS_CAPTION) == WS_CAPTION ? 1 : 0;
    int32_t cover = frame_blood_window_cover((uint64_t)(uintptr_t)data);
    if (cover > 0) {
        // A full-screen covering window outranks a work-area only window.
        if (cover > ctx->cover) {
            ctx->cover = cover;
        }
    }
    return TRUE;
}

int fb_pause_scan_cover(HMONITOR monitor, const HWND *own, int own_count) {
    if (!monitor) {
        return 0;
    }
    FbPauseScan ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.own = own;
    ctx.own_count = own_count;
    ctx.info.cbSize = sizeof(ctx.info);
    if (!GetMonitorInfoW(monitor, &ctx.info)) {
        return 0;
    }
    ctx.desktop_count = collect_desktop_windows(ctx.desktop, FB_PAUSE_DESKTOP_CAP);
    (void)EnumWindows(fb_pause_enum_proc, (LPARAM)(uintptr_t)&ctx);
    return ctx.cover;
}

int fb_pause_query_battery(void) {
    SYSTEM_POWER_STATUS status;
    memset(&status, 0, sizeof(status));
    if (!GetSystemPowerStatus(&status)) {
        return 0;
    }
    return status.SystemStatusFlag == 1 ? 1 : 0;
}
