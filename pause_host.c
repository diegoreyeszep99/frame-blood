// SPDX-License-Identifier: GPL-3.0-only
// Per-monitor cover detection for automatic pause. C collects opaque eligible
// window rectangles once per tick in one EnumWindows pass and Blood's pause.blood
// owns the tolerance, union coverage and policy.

#include "fb_internal.h"
#include <dwmapi.h>
#include <string.h>

#define FB_PAUSE_DESKTOP_CAP 16
// Keep in sync with MAX_COVER_WINDOWS in pause.blood.
#define FB_PAUSE_MAX_WINDOWS 64
#define FB_PAUSE_RECORD_WORDS 6

extern int32_t frame_blood_union_cover(uint64_t count, uint64_t records, uint64_t data);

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

// Conservative opacity test: only a fully opaque plain rectangle may hide what
// is behind it. Layered windows with alpha or color key, unknown layered
// composition, and windows with a window region are rejected.
static int is_not_fully_opaque(HWND hwnd, LONG_PTR ex) {
    RECT rgn_box;
    if (GetWindowRgnBox(hwnd, &rgn_box) != ERROR) {
        return 1;
    }
    if ((ex & WS_EX_LAYERED) != 0) {
        COLORREF key = 0;
        BYTE alpha = 255;
        DWORD flags = 0;
        if (!GetLayeredWindowAttributes(hwnd, &key, &alpha, &flags)) {
            return 1;
        }
        if ((flags & LWA_COLORKEY) != 0) {
            return 1;
        }
        if ((flags & (LWA_COLORKEY | LWA_ALPHA)) == 0) {
            return 1;
        }
        if ((flags & LWA_ALPHA) != 0 && alpha != 255) {
            return 1;
        }
    }
    return 0;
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

typedef struct FbPauseCollect {
    const HWND *own;
    int own_count;
    HWND desktop[FB_PAUSE_DESKTOP_CAP];
    int desktop_count;
    int32_t windows[FB_PAUSE_MAX_WINDOWS * FB_PAUSE_RECORD_WORDS];
    int stored;
    int eligible;
} FbPauseCollect;

static BOOL CALLBACK fb_pause_enum_proc(HWND hwnd, LPARAM lp) {
    FbPauseCollect *ctx = (FbPauseCollect *)(uintptr_t)lp;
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
    if (is_not_fully_opaque(hwnd, ex)) {
        return TRUE;
    }
    RECT rect;
    if (FAILED(DwmGetWindowAttribute(hwnd, DWMWA_EXTENDED_FRAME_BOUNDS, &rect, sizeof(rect)))) {
        if (!GetWindowRect(hwnd, &rect)) {
            return TRUE;
        }
    }
    ctx->eligible++;
    if (ctx->stored < FB_PAUSE_MAX_WINDOWS) {
        int32_t *p = ctx->windows + ctx->stored * FB_PAUSE_RECORD_WORDS;
        p[0] = rect.left;
        p[1] = rect.top;
        p[2] = rect.right;
        p[3] = rect.bottom;
        p[4] = IsZoomed(hwnd) ? 1 : 0;
        p[5] = (style & WS_CAPTION) == WS_CAPTION ? 1 : 0;
        ctx->stored++;
    }
    return TRUE;
}

void fb_pause_scan_covers(const HMONITOR *monitors, int monitor_count,
                          const HWND *own, int own_count, uint8_t *covered_out) {
    if (!monitors || !covered_out || monitor_count <= 0) {
        return;
    }
    for (int i = 0; i < monitor_count; i++) {
        covered_out[i] = 0;
    }
    FbPauseCollect ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.own = own;
    ctx.own_count = own_count;
    ctx.desktop_count = collect_desktop_windows(ctx.desktop, FB_PAUSE_DESKTOP_CAP);
    (void)EnumWindows(fb_pause_enum_proc, (LPARAM)(uintptr_t)&ctx);

    for (int i = 0; i < monitor_count; i++) {
        if (!monitors[i]) {
            continue;
        }
        MONITORINFO info;
        memset(&info, 0, sizeof(info));
        info.cbSize = sizeof(info);
        if (!GetMonitorInfoW(monitors[i], &info)) {
            continue;
        }
        int32_t data[8];
        data[0] = info.rcMonitor.left;
        data[1] = info.rcMonitor.top;
        data[2] = info.rcMonitor.right;
        data[3] = info.rcMonitor.bottom;
        data[4] = info.rcWork.left;
        data[5] = info.rcWork.top;
        data[6] = info.rcWork.right;
        data[7] = info.rcWork.bottom;
        int32_t cover = frame_blood_union_cover(
            (uint64_t)ctx.eligible, (uint64_t)(uintptr_t)ctx.windows,
            (uint64_t)(uintptr_t)data);
        covered_out[i] = cover > 0 ? 1 : 0;
    }
}

int fb_pause_query_battery(void) {
    SYSTEM_POWER_STATUS status;
    memset(&status, 0, sizeof(status));
    if (!GetSystemPowerStatus(&status)) {
        return 0;
    }
    return status.SystemStatusFlag == 1 ? 1 : 0;
}
