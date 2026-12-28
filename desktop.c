// SPDX-License-Identifier: GPL-3.0-only
// Ported from frame-rust crates/desktop-host/src/{embed,window,host,raii,monitor}.rs,
// v3.5.0 commit 01f5067. Copyright (C) frame-rust contributors;
// modified for frame-blood (flat Win32 calls, concrete picture/video content).

// Hosting shared by the image and video commands: hidden observer, desktop attach,
// Explorer restart recovery, console handling, message loop and clean teardown.

#include "fb_internal.h"
#include <dwmapi.h>
#include <string.h>
#include <wtsapi32.h>

#ifndef WM_WTSSESSION_CHANGE
#define WM_WTSSESSION_CHANGE 0x02B1u
#endif
#ifndef PBT_POWERSETTINGCHANGE
#define PBT_POWERSETTINGCHANGE 0x8013u
#endif
#ifndef PBT_APMPOWERSTATUSCHANGE
#define PBT_APMPOWERSTATUSCHANGE 0x000Au
#endif

// 0x052C with wParam 0xD and lParam 0x1 is Explorer's undocumented trigger
// that spawns the wallpaper WorkerW layer; (0,0) is the older-shell fallback.
#define FB_WM_SPAWN_WORKER 0x052Cu
#define FB_SPAWN_WORKER_WPARAM 0xDu
#define FB_SPAWN_WORKER_LPARAM 0x1u
// Recovery runs from a timer so the message pump keeps sharing input with Explorer.
#define FB_RESTART_TIMEOUT_MS 60000ull
#define FB_RESTART_TICK_MS 100u
#define FB_RESTART_TIMER_ID 1u
#define FB_RETRY_SLEEP_MS 40u
#define FB_PAUSE_TIMER_ID 2u
#define FB_PAUSE_TICK_MS 1000u
#define FB_WTS_SESSION_LOCK 7u
#define FB_WTS_SESSION_UNLOCK 8u
#define FB_WTS_NOTIFY_THIS_SESSION 0u
#define FB_PAUSE_MODE_PLAYING 0u
#define FB_PAUSE_MODE_PAUSED 1u
#define FB_PAUSE_MODE_RELEASED 2u
#define FB_PAUSE_ACTION_PLAY 0
#define FB_PAUSE_ACTION_PAUSE 1
#define FB_PAUSE_ACTION_RELEASE 2
#define FB_PAUSE_DESKTOP_CAP 16

typedef enum FbHostKind {
    FB_HOST_NONE = 0,
    FB_HOST_PICTURE,
    FB_HOST_VIDEO,
} FbHostKind;

typedef enum FbVideoPlayer {
    FB_PLAYER_NONE = 0,
    FB_PLAYER_MF,
    FB_PLAYER_MPV,
} FbVideoPlayer;

// Implemented by Blood (`@c_fn("frame_blood_select_target")`).
// Writes parent and insert-after handles into two uint64_t slots and returns the mode:
// 0 none, 1 raised desktop Progman child, 2 classic WorkerW sibling, 3 Progman fallback.
extern int32_t frame_blood_select_target(uint64_t progman, uint64_t has_no_redirection_bitmap,
                                         uint64_t progman_child_defview, uint64_t progman_child_workerw,
                                         uint64_t classic_sibling_workerw, uint64_t out_slots);
extern int32_t frame_blood_window_cover(uint64_t data);
extern int32_t frame_blood_pause_step(uint64_t fullscreen, uint64_t maximized,
                                      uint64_t session_locked, uint64_t battery_saver,
                                      uint64_t dt_ms, uint64_t state);
extern int32_t frame_blood_video_backend(uint64_t gif, uint64_t sound,
                                         uint64_t libmpv_available, uint64_t mf_failed);
extern int32_t frame_blood_backend_message(uint64_t sound, uint64_t out, uint64_t cap);

typedef struct FbFacts {
    uint64_t progman;
    uint64_t progman_child_defview;
    uint64_t progman_child_workerw;
    uint64_t classic_sibling_workerw;
    int has_no_redirection_bitmap;
} FbFacts;

static const wchar_t *const FB_CLASS = L"FrameBloodWallpaper";

static HINSTANCE g_hinst;
static HWND g_hwnd;
static HWND g_observer;
static HWND g_parent;
static int32_t g_mon_left;
static int32_t g_mon_top;
static uint32_t g_mon_w;
static uint32_t g_mon_h;
static UINT g_taskbar_msg;
static volatile LONG g_restart_requested;
static volatile LONG g_quit_requested;
static DWORD g_main_thread;
static HANDLE g_cleanup_done;
static int g_recovering;
static ULONGLONG g_recovery_deadline;
static int g_recovery_failed;
static uint8_t g_recovery_error[256];
static int g_class_registered;
static int g_console_handler_installed;
static int g_dpi_done;
static FbHostKind g_host_kind = FB_HOST_NONE;
static int g_content_ready;
static HMONITOR g_monitor;
static int g_pause_enabled;
static int g_session_locked;
static int g_wts_registered;
static HANDLE g_power_notify;
static uint64_t g_pause_state[3];
static ULONGLONG g_pause_last_ms;
static int g_pause_have_last;
static FbVideoPlayer g_video_player = FB_PLAYER_NONE;
static int g_video_released;
static int g_video_releasing;
static int g_video_resume_pending;
static int g_video_failed_pending;
static uint8_t g_video_error[256];
static uint8_t *g_video_path;
static size_t g_video_path_len;
static uint32_t g_video_volume;
static int g_video_sound;
static int g_video_gif;
static HWND g_insert_after;
static const GUID FB_GUID_POWER_SAVING_STATUS = {
    0xE00958C0, 0xC213, 0x4ACE, { 0xAC, 0x77, 0xFE, 0xCC, 0xED, 0x2E, 0xEE, 0xA5 }
};

static void enable_per_monitor_dpi(void) {
    if (g_dpi_done) {
        return;
    }
    g_dpi_done = 1;
    typedef BOOL (WINAPI *SetDpiContextFn)(void *);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    SetDpiContextFn set_ctx = NULL;
    if (user32) {
        set_ctx = (SetDpiContextFn)(void *)GetProcAddress(user32, "SetProcessDpiAwarenessContext");
    }
    if (set_ctx) {
        // DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2 is the pseudo-handle -4.
        (void)set_ctx((void *)(intptr_t)-4);
    } else {
        SetProcessDPIAware();
    }
}

static void probe_facts(FbFacts *f) {
    memset(f, 0, sizeof(*f));
    HWND progman = FindWindowW(L"Progman", NULL);
    if (progman) {
        f->progman = (uint64_t)(uintptr_t)progman;
        LONG_PTR ex = GetWindowLongPtrW(progman, GWL_EXSTYLE);
        f->has_no_redirection_bitmap =
            ((uintptr_t)ex & (uintptr_t)WS_EX_NOREDIRECTIONBITMAP) != 0 ? 1 : 0;
        HWND dv = FindWindowExW(progman, NULL, L"SHELLDLL_DefView", NULL);
        f->progman_child_defview = (uint64_t)(uintptr_t)dv;
        HWND cw = FindWindowExW(progman, NULL, L"WorkerW", NULL);
        f->progman_child_workerw = (uint64_t)(uintptr_t)cw;
    }

    HWND sibling = NULL;
    for (HWND h = GetTopWindow(NULL); h != NULL; h = GetWindow(h, GW_HWNDNEXT)) {
        HWND dv = FindWindowExW(h, NULL, L"SHELLDLL_DefView", NULL);
        if (dv) {
            HWND w = FindWindowExW(NULL, h, L"WorkerW", NULL);
            if (w) {
                sibling = w;
            }
            break;
        }
    }
    f->classic_sibling_workerw = (uint64_t)(uintptr_t)sibling;
}

static int select_via_blood(const FbFacts *f, HWND *out_parent, HWND *out_insert) {
    uint64_t slots[2] = { 0, 0 };
    int32_t mode = frame_blood_select_target(
        f->progman, (uint64_t)f->has_no_redirection_bitmap ? 1u : 0u,
        f->progman_child_defview, f->progman_child_workerw,
        f->classic_sibling_workerw, (uint64_t)(uintptr_t)slots);
    if (mode <= 0 || slots[0] == 0) {
        return 0;
    }
    *out_parent = (HWND)(uintptr_t)slots[0];
    *out_insert = (HWND)(uintptr_t)slots[1];
    return 1;
}

// Probes Explorer's desktop hierarchy, asking Explorer for the WorkerW layer only when needed,
// then lets Blood's pure selector choose the parent and Z-order.
static int resolve_target(int allow_trigger, HWND *out_parent, HWND *out_insert) {
    FbFacts f;
    probe_facts(&f);
    if (allow_trigger && f.progman != 0) {
        // 24H2 raised desktops already have the right hierarchy; classic shells need 0x052C.
        if (!(f.has_no_redirection_bitmap && f.progman_child_defview != 0) &&
            f.classic_sibling_workerw == 0) {
            HWND progman = (HWND)(uintptr_t)f.progman;
            DWORD_PTR result = 0;
            // Ask Explorer to spawn the wallpaper WorkerW layer: wParam 0xD, lParam 0x1.
            SendMessageTimeoutW(progman, FB_WM_SPAWN_WORKER, (WPARAM)FB_SPAWN_WORKER_WPARAM,
                                (LPARAM)FB_SPAWN_WORKER_LPARAM,
                                SMTO_NORMAL | SMTO_ABORTIFHUNG, 1000, &result);
            probe_facts(&f);
            if (f.progman_child_workerw == 0 && f.classic_sibling_workerw == 0 &&
                !f.has_no_redirection_bitmap) {
                // Older shells expect the (0, 0) fallback trigger.
                SendMessageTimeoutW(progman, FB_WM_SPAWN_WORKER, (WPARAM)0, (LPARAM)0,
                                    SMTO_NORMAL | SMTO_ABORTIFHUNG, 1000, &result);
                for (int i = 0; i < 4; i++) {
                    probe_facts(&f);
                    if (f.progman_child_workerw != 0 || f.classic_sibling_workerw != 0 ||
                        f.has_no_redirection_bitmap) {
                        break;
                    }
                    Sleep(FB_RETRY_SLEEP_MS);
                }
            }
        }
    }
    return select_via_blood(&f, out_parent, out_insert);
}

// Automatic pause detection: C collects observed facts (shell/power state and
// candidate windows on this monitor) and Blood owns the geometry and policy.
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
    HWND desktop[FB_PAUSE_DESKTOP_CAP];
    int desktop_count;
    MONITORINFO info;
    int32_t cover;
} FbPauseScan;

static BOOL CALLBACK fb_pause_enum_proc(HWND hwnd, LPARAM lp) {
    FbPauseScan *ctx = (FbPauseScan *)(uintptr_t)lp;
    if (!hwnd || hwnd == g_hwnd || hwnd == g_observer) {
        return TRUE;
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
    if (MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST) != g_monitor) {
        return TRUE;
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
        ctx->cover = cover;
        return FALSE;
    }
    return TRUE;
}

static int query_battery_saver(void) {
    SYSTEM_POWER_STATUS status;
    memset(&status, 0, sizeof(status));
    if (!GetSystemPowerStatus(&status)) {
        return 0;
    }
    return status.SystemStatusFlag == 1 ? 1 : 0;
}

static int32_t scan_cover(void) {
    if (!g_monitor) {
        return 0;
    }
    FbPauseScan ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.info.cbSize = sizeof(ctx.info);
    if (!GetMonitorInfoW(g_monitor, &ctx.info)) {
        return 0;
    }
    ctx.desktop_count = collect_desktop_windows(ctx.desktop, FB_PAUSE_DESKTOP_CAP);
    (void)EnumWindows(fb_pause_enum_proc, (LPARAM)(uintptr_t)&ctx);
    return ctx.cover;
}

static void set_missing_libmpv_error(uint8_t *err, size_t err_len, int sound) {
    fb_err_clear(err, err_len);
    if (!err || err_len == 0) {
        return;
    }
    if (frame_blood_backend_message(sound ? 1u : 0u, (uint64_t)(uintptr_t)err,
                                    (uint64_t)err_len) == 0) {
        fb_err_set(err, err_len, "this video format needs libmpv: see README.md");
    }
}

static void video_params_free(void) {
    if (g_video_path) {
        HeapFree(GetProcessHeap(), 0, g_video_path);
        g_video_path = NULL;
    }
    g_video_path_len = 0;
    g_video_volume = 0;
    g_video_sound = 0;
    g_video_gif = 0;
}

static void host_video_close(void) {
    if (g_video_player == FB_PLAYER_MF) {
        fb_mf_close();
    } else if (g_video_player == FB_PLAYER_MPV) {
        fb_mpv_close();
    }
    g_video_player = FB_PLAYER_NONE;
    g_video_released = 0;
    g_video_releasing = 0;
    g_video_resume_pending = 0;
    g_video_failed_pending = 0;
    g_video_error[0] = 0;
    video_params_free();
}

static void host_video_detach(void) {
    if (g_video_player == FB_PLAYER_MF) {
        fb_mf_stop();
    } else if (g_video_player == FB_PLAYER_MPV) {
        fb_mpv_detach();
    }
}

static void host_video_suspend(void) {
    if (g_video_player == FB_PLAYER_MPV) {
        (void)fb_mpv_suspend();
    } else if (g_video_player == FB_PLAYER_MF) {
        fb_mf_stop();
        if (g_video_released || g_video_releasing ||
            g_pause_state[0] == FB_PAUSE_MODE_RELEASED) {
            g_video_released = 1;
            g_video_releasing = 0;
            g_video_resume_pending = 0;
        }
    }
}

static int host_video_resume(HWND hwnd, int pause_mode, uint8_t *err, size_t err_len) {
    if (g_video_player == FB_PLAYER_MPV) {
        int paused = pause_mode != FB_PAUSE_MODE_PLAYING ? 1 : 0;
        return fb_mpv_resume(hwnd, paused, err, err_len);
    }
    if (g_video_player == FB_PLAYER_MF) {
        if (g_video_released) {
            return 1;
        }
        int start_paused = pause_mode != FB_PAUSE_MODE_PLAYING ? 1 : 0;
        return fb_mf_resume(hwnd, start_paused, err, err_len);
    }
    fb_err_set(err, err_len, "no video to resume");
    return 0;
}

static void host_video_set_paused(int paused) {
    if (g_video_player == FB_PLAYER_MF) {
        fb_mf_set_paused(paused);
    } else if (g_video_player == FB_PLAYER_MPV) {
        (void)fb_mpv_set_paused(paused);
    }
}

static void host_video_release_paused(void) {
    if (g_video_player != FB_PLAYER_MF) {
        return;
    }
    if (g_video_released || g_video_releasing) {
        return;
    }
    g_video_releasing = 1;
    if (!fb_mf_release_paused()) {
        g_video_releasing = 0;
    }
}

static void host_video_play_from_pause(int prev_mode) {
    if (g_video_player == FB_PLAYER_MPV) {
        (void)fb_mpv_set_paused(0);
        return;
    }
    if (g_video_player != FB_PLAYER_MF) {
        return;
    }
    if (g_video_released) {
        g_video_released = 0;
        g_video_resume_pending = 0;
        if (!fb_mf_resume(g_hwnd, 0, g_video_error, sizeof(g_video_error))) {
            g_video_failed_pending = 1;
            if (g_main_thread != 0) {
                (void)PostThreadMessageW(g_main_thread, FB_WM_VIDEO_EVENT,
                                         (WPARAM)FB_VIDEO_EVENT_HOST_ERROR, 0);
            }
        }
        return;
    }
    if (g_video_releasing) {
        g_video_resume_pending = 1;
        return;
    }
    if (prev_mode == FB_PAUSE_MODE_PAUSED) {
        fb_mf_set_paused(0);
    }
}

static void pause_check(void) {
    if (!g_pause_enabled || g_host_kind != FB_HOST_VIDEO) {
        return;
    }
    ULONGLONG now = GetTickCount64();
    uint64_t dt = g_pause_have_last ? (uint64_t)(now - g_pause_last_ms) : 0;
    g_pause_last_ms = now;
    g_pause_have_last = 1;
    int locked = g_session_locked != 0;
    int battery = query_battery_saver() != 0;
    int fullscreen = 0;
    int maximized = 0;
    if (!locked && !battery) {
        int32_t cover = scan_cover();
        if (cover == 2) {
            fullscreen = 1;
        } else if (cover == 1) {
            maximized = 1;
        }
    }
    uint64_t prev_mode = g_pause_state[0];
    int32_t action = frame_blood_pause_step(
        (uint64_t)fullscreen, (uint64_t)maximized, (uint64_t)locked, (uint64_t)battery, dt,
        (uint64_t)(uintptr_t)g_pause_state);
    uint64_t new_mode = g_pause_state[0];
    if (action == FB_PAUSE_ACTION_PLAY && prev_mode != FB_PAUSE_MODE_PLAYING &&
        new_mode == FB_PAUSE_MODE_PLAYING) {
        host_video_play_from_pause((int)prev_mode);
    } else if (action == FB_PAUSE_ACTION_PAUSE && prev_mode == FB_PAUSE_MODE_PLAYING &&
               new_mode == FB_PAUSE_MODE_PAUSED) {
        host_video_set_paused(1);
    } else if (action == FB_PAUSE_ACTION_RELEASE && prev_mode == FB_PAUSE_MODE_PAUSED &&
               new_mode == FB_PAUSE_MODE_RELEASED) {
        host_video_release_paused();
    }
}

static void pause_start(void) {
    g_pause_enabled = 1;
    g_pause_state[0] = FB_PAUSE_MODE_PLAYING;
    g_pause_state[1] = 0;
    g_pause_state[2] = 0;
    g_pause_last_ms = GetTickCount64();
    g_pause_have_last = 1;
    g_session_locked = 0;
    if (!g_observer || !IsWindow(g_observer)) {
        return;
    }
    g_wts_registered = WTSRegisterSessionNotification(g_observer, FB_WTS_NOTIFY_THIS_SESSION) ? 1 : 0;
    g_power_notify = (HANDLE)RegisterPowerSettingNotification(
        (HANDLE)g_observer, &FB_GUID_POWER_SAVING_STATUS, DEVICE_NOTIFY_WINDOW_HANDLE);
    (void)SetTimer(g_observer, FB_PAUSE_TIMER_ID, FB_PAUSE_TICK_MS, NULL);
}

static void pause_stop(void) {
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_PAUSE_TIMER_ID);
        if (g_wts_registered) {
            (void)WTSUnRegisterSessionNotification(g_observer);
        }
    }
    g_wts_registered = 0;
    if (g_power_notify) {
        (void)UnregisterPowerSettingNotification((HPOWERNOTIFY)g_power_notify);
        g_power_notify = NULL;
    }
    g_pause_enabled = 0;
    g_pause_state[0] = FB_PAUSE_MODE_PLAYING;
    g_pause_state[1] = 0;
    g_pause_state[2] = 0;
    g_pause_have_last = 0;
    g_session_locked = 0;
}

static void try_reattach_once(void);

static LRESULT CALLBACK fb_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbar_msg != 0 && msg == g_taskbar_msg) {
        InterlockedExchange(&g_restart_requested, 1);
        return 0;
    }
    switch (msg) {
        case WM_TIMER:
            if (wp == (WPARAM)FB_RESTART_TIMER_ID) {
                if (g_recovering) {
                    try_reattach_once();
                }
                return 0;
            }
            if (wp == (WPARAM)FB_PAUSE_TIMER_ID) {
                pause_check();
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_WTSSESSION_CHANGE:
            if (wp == (WPARAM)FB_WTS_SESSION_LOCK) {
                g_session_locked = 1;
                pause_check();
            } else if (wp == (WPARAM)FB_WTS_SESSION_UNLOCK) {
                g_session_locked = 0;
                pause_check();
            }
            return 0;
        case WM_POWERBROADCAST:
            if (wp == (WPARAM)PBT_POWERSETTINGCHANGE || wp == (WPARAM)PBT_APMPOWERSTATUSCHANGE) {
                pause_check();
            }
            return TRUE;
        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATEANDEAT;
        case WM_NCHITTEST:
            return HTTRANSPARENT;
        case WM_WINDOWPOSCHANGING: {
            WINDOWPOS *pos = (WINDOWPOS *)lp;
            if (pos) {
                pos->flags |= SWP_NOACTIVATE;
            }
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_PAINT:
            // Content is presented by DirectComposition; only clear the update region.
            ValidateRect(hwnd, NULL);
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static int register_class(void) {
    if (g_class_registered) {
        return 1;
    }
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = fb_wnd_proc;
    wc.hInstance = g_hinst;
    wc.lpszClassName = FB_CLASS;
    if (!RegisterClassW(&wc)) {
        return 0;
    }
    g_class_registered = 1;
    return 1;
}

// Created top-level first (hidden for pictures, visible for video) and only then
// reparented: creating a WS_CHILD window directly under the desktop parent fails on
// Windows 11 24H2. The video window must already be visible when mpv attaches.
static HWND create_top_level_window(int visible) {
    DWORD ex = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP;
    DWORD style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    if (visible) {
        style |= WS_VISIBLE;
    }
    return CreateWindowExW(ex, FB_CLASS, L"frame-blood", style, g_mon_left, g_mon_top,
                           (int)g_mon_w, (int)g_mon_h, NULL, NULL, g_hinst, NULL);
}

// Styles, SetParent and positioning in upstream's order. Pictures stay hidden until
// their composition surface is committed; video is visible before mpv attaches.
static int attach_window(HWND hwnd, HWND parent, HWND insert_after, int visible) {
    if (!hwnd || !IsWindow(hwnd) || !parent || !IsWindow(parent)) {
        return 0;
    }
    LONG_PTR style = GetWindowLongPtrW(hwnd, GWL_STYLE);
    style = (style & ~(LONG_PTR)(WS_POPUP | WS_CAPTION | WS_THICKFRAME)) | (LONG_PTR)WS_CHILD;
    SetWindowLongPtrW(hwnd, GWL_STYLE, style);

    LONG_PTR ex = GetWindowLongPtrW(hwnd, GWL_EXSTYLE);
    ex |= (LONG_PTR)(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT |
                     WS_EX_NOREDIRECTIONBITMAP);
    SetWindowLongPtrW(hwnd, GWL_EXSTYLE, ex);

    SetLastError(0);
    HWND previous = SetParent(hwnd, parent);
    if (!previous && GetLastError() != 0) {
        return 0;
    }
    g_parent = parent;

    POINT corners[2];
    corners[0].x = g_mon_left;
    corners[0].y = g_mon_top;
    corners[1].x = g_mon_left + (int32_t)g_mon_w;
    corners[1].y = g_mon_top + (int32_t)g_mon_h;
    MapWindowPoints(NULL, parent, corners, 2);

    UINT flags = SWP_NOACTIVATE | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
    if (!insert_after) {
        flags |= SWP_NOZORDER;
    }
    if (!SetWindowPos(hwnd, insert_after, corners[0].x, corners[0].y,
                      (int)g_mon_w, (int)g_mon_h, flags)) {
        return 0;
    }
    return 1;
}

static void show_window(HWND hwnd, HWND insert_after) {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW;
    if (!insert_after) {
        flags |= SWP_NOZORDER;
    }
    (void)SetWindowPos(hwnd, insert_after, 0, 0, 0, 0, flags);
}

// A reparented wallpaper child does not receive broadcast messages such as TaskbarCreated,
// so this hidden top-level window receives them for the message loop.
static HWND create_observer_window(void) {
    DWORD ex = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    return CreateWindowExW(ex, FB_CLASS, L"frame-blood-observer", WS_OVERLAPPED,
                           0, 0, 0, 0, NULL, NULL, g_hinst, NULL);
}

static void stop_recovery(void) {
    g_recovering = 0;
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_RESTART_TIMER_ID);
    }
}

static void fail_recovery(void) {
    if (g_host_kind == FB_HOST_PICTURE) {
        fb_picture_detach();
    } else if (g_host_kind == FB_HOST_VIDEO) {
        host_video_detach();
    }
    if (g_hwnd && IsWindow(g_hwnd)) {
        DestroyWindow(g_hwnd);
    }
    g_hwnd = NULL;
    g_content_ready = 0;
    g_recovery_failed = 1;
    stop_recovery();
    if (g_main_thread != 0) {
        PostThreadMessageW(g_main_thread, WM_QUIT, 0, 0);
    }
}

// One non-blocking recovery step per timer tick, while the message loop keeps running.
static void try_reattach_once(void) {
    HWND parent = NULL;
    HWND insert = NULL;
    // Recovery only probes; it never sends 0x052C or sleeps, so it stays fast.
    if (resolve_target(0, &parent, &insert)) {
        g_insert_after = insert;
        int existed = (g_hwnd && IsWindow(g_hwnd)) ? 1 : 0;
        if (!existed) {
            if (g_host_kind == FB_HOST_PICTURE) {
                fb_picture_detach();
            } else if (g_host_kind == FB_HOST_VIDEO) {
                host_video_suspend();
            }
            g_content_ready = 0;
            g_hwnd = NULL;
            if (register_class()) {
                g_hwnd = create_top_level_window(0);
            }
        }
        int visible = 0;
        if (g_host_kind == FB_HOST_VIDEO) {
            if (g_video_player == FB_PLAYER_MPV) {
                visible = 1;
            } else if (g_video_player == FB_PLAYER_MF && existed && g_content_ready &&
                       !g_video_released) {
                visible = 1;
            }
        }
        if (g_hwnd && attach_window(g_hwnd, parent, insert, visible)) {
            if (!g_content_ready) {
                int ok = 0;
                if (g_host_kind == FB_HOST_PICTURE) {
                    ok = fb_picture_recreate(g_hwnd, g_recovery_error, sizeof(g_recovery_error));
                } else if (g_host_kind == FB_HOST_VIDEO) {
                    ok = host_video_resume(g_hwnd, (int)g_pause_state[0], g_recovery_error,
                                           sizeof(g_recovery_error));
                }
                if (!ok) {
                    fail_recovery();
                    return;
                }
                g_content_ready = 1;
            }
            int show = 0;
            if (g_host_kind == FB_HOST_PICTURE) {
                show = 1;
            } else if (g_host_kind == FB_HOST_VIDEO) {
                if (g_video_player == FB_PLAYER_MPV && !g_video_released) {
                    show = 1;
                } else if (g_video_player == FB_PLAYER_MF && existed && g_content_ready &&
                           !g_video_released) {
                    show = 1;
                }
            }
            if (show) {
                show_window(g_hwnd, insert);
            } else if (g_host_kind == FB_HOST_VIDEO && g_video_released) {
                ShowWindow(g_hwnd, SW_HIDE);
            }
            stop_recovery();
            return;
        }
    }
    if (GetTickCount64() >= g_recovery_deadline) {
        fb_err_set(g_recovery_error, sizeof(g_recovery_error),
                   "could not reattach the wallpaper window after Explorer restarted");
        fail_recovery();
    }
}

static void begin_recovery(void) {
    g_recovering = 1;
    g_recovery_deadline = GetTickCount64() + FB_RESTART_TIMEOUT_MS;
    try_reattach_once();
    if (g_recovering && g_observer && IsWindow(g_observer)) {
        SetTimer(g_observer, FB_RESTART_TIMER_ID, FB_RESTART_TICK_MS, NULL);
    }
}

static BOOL WINAPI fb_console_ctrl(DWORD ctrl_type) {
    switch (ctrl_type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT: {
            InterlockedExchange(&g_quit_requested, 1);
            DWORD tid = g_main_thread;
            if (tid != 0) {
                PostThreadMessageW(tid, WM_QUIT, 0, 0);
            }
            if (ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_LOGOFF_EVENT ||
                ctrl_type == CTRL_SHUTDOWN_EVENT) {
                if (g_cleanup_done) {
                    WaitForSingleObject(g_cleanup_done, 4000);
                }
            }
            return TRUE;
        }
        default:
            return FALSE;
    }
}

static void refresh_desktop_surface(HWND parent) {
    if (!parent || !IsWindow(parent)) {
        return;
    }
    InvalidateRect(parent, NULL, TRUE);
    RedrawWindow(parent, NULL, NULL,
                 RDW_INVALIDATE | RDW_ERASE | RDW_FRAME | RDW_ALLCHILDREN | RDW_UPDATENOW);
}

static void cleanup_all(void) {
    if (g_console_handler_installed) {
        SetConsoleCtrlHandler(fb_console_ctrl, FALSE);
        g_console_handler_installed = 0;
    }
    pause_stop();
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_RESTART_TIMER_ID);
        DestroyWindow(g_observer);
    }
    g_observer = NULL;
    g_recovering = 0;
    // Destroy the player / detach the surface before its window goes away.
    if (g_host_kind == FB_HOST_PICTURE) {
        fb_picture_destroy();
    } else if (g_host_kind == FB_HOST_VIDEO) {
        host_video_close();
    } else {
        video_params_free();
    }
    g_insert_after = NULL;
    g_content_ready = 0;
    HWND parent = g_parent;
    if (g_hwnd && IsWindow(g_hwnd)) {
        DestroyWindow(g_hwnd);
    }
    g_hwnd = NULL;
    refresh_desktop_surface(parent);
    if (g_class_registered) {
        UnregisterClassW(FB_CLASS, g_hinst);
        g_class_registered = 0;
    }
    if (g_cleanup_done) {
        SetEvent(g_cleanup_done);
        g_cleanup_done = NULL;
    }
    g_host_kind = FB_HOST_NONE;
}

static void reset_run_state(uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    g_recovery_failed = 0;
    g_recovering = 0;
    g_recovery_error[0] = 0;
    g_quit_requested = 0;
    g_restart_requested = 0;
    g_pause_enabled = 0;
    g_pause_state[0] = FB_PAUSE_MODE_PLAYING;
    g_pause_state[1] = 0;
    g_pause_state[2] = 0;
    g_pause_have_last = 0;
    g_session_locked = 0;
    g_video_player = FB_PLAYER_NONE;
    g_video_released = 0;
    g_video_releasing = 0;
    g_video_resume_pending = 0;
    g_video_failed_pending = 0;
    g_video_error[0] = 0;
    g_insert_after = NULL;
    video_params_free();
}

static int host_video_event(UINT ev, uint32_t generation, uint8_t *err, size_t err_len) {
    if (ev == FB_VIDEO_EVENT_HOST_ERROR) {
        if (g_video_failed_pending) {
            g_video_failed_pending = 0;
            fb_err_set(err, err_len, (const char *)g_video_error);
            return 1;
        }
        return 0;
    }
    if (generation == 0 || generation != fb_mf_generation()) {
        return 0;
    }
    if (ev == FB_VIDEO_EVENT_READY) {
        if (g_video_player != FB_PLAYER_MF) {
            return 0;
        }
        g_content_ready = 1;
        g_video_released = 0;
        if (g_hwnd && IsWindow(g_hwnd)) {
            show_window(g_hwnd, g_insert_after);
        }
        if (g_pause_enabled && g_pause_state[0] != FB_PAUSE_MODE_PLAYING) {
            fb_mf_set_paused(1);
        }
        return 0;
    }
    if (ev == FB_VIDEO_EVENT_RELEASED) {
        if (g_video_player != FB_PLAYER_MF) {
            return 0;
        }
        g_video_releasing = 0;
        g_video_released = 1;
        g_content_ready = 0;
        fb_mf_stop();
        if (g_hwnd && IsWindow(g_hwnd)) {
            ShowWindow(g_hwnd, SW_HIDE);
        }
        if (g_pause_state[0] == FB_PAUSE_MODE_PLAYING || g_video_resume_pending) {
            g_video_resume_pending = 0;
            g_video_released = 0;
            if (!fb_mf_resume(g_hwnd, 0, err, err_len)) {
                return 1;
            }
        }
        return 0;
    }
    if (ev == FB_VIDEO_EVENT_START_FAILED) {
        if (g_video_player != FB_PLAYER_MF) {
            return 0;
        }
        fb_mf_close();
        g_video_releasing = 0;
        g_video_released = 0;
        g_video_resume_pending = 0;
        int backend = frame_blood_video_backend(g_video_gif ? 1u : 0u,
                                               g_video_sound ? 1u : 0u,
                                               fb_mpv_dll_present() ? 1u : 0u, 1);
        if (backend == 2) {
            g_video_player = FB_PLAYER_MPV;
            if (g_hwnd && IsWindow(g_hwnd)) {
                show_window(g_hwnd, g_insert_after);
            }
            if (!fb_mpv_open(g_hwnd, g_video_path, g_video_path_len, g_video_volume,
                             g_video_sound, err, err_len)) {
                g_video_player = FB_PLAYER_NONE;
                return 1;
            }
            g_content_ready = 1;
            if (g_pause_enabled && g_pause_state[0] != FB_PAUSE_MODE_PLAYING) {
                (void)fb_mpv_set_paused(1);
            }
            return 0;
        }
        g_video_player = FB_PLAYER_NONE;
        set_missing_libmpv_error(err, err_len, g_video_sound);
        return 1;
    }
    if (ev == FB_VIDEO_EVENT_ERROR) {
        if (g_video_player != FB_PLAYER_MF) {
            return 0;
        }
        fb_mf_get_error(err, err_len);
        if (!err || err_len == 0 || err[0] == 0) {
            fb_err_set(err, err_len, "video playback failed");
        }
        return 1;
    }
    return 0;
}

static int run_host_loop(uint8_t *err, size_t err_len) {
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        if (g_host_kind == FB_HOST_VIDEO && msg.message == FB_WM_MPV_WAKE) {
            if (g_video_player == FB_PLAYER_MPV && fb_mpv_drain(err, err_len) != 0) {
                return 1;
            }
        } else if (g_host_kind == FB_HOST_VIDEO && msg.message == FB_WM_VIDEO_EVENT) {
            if (host_video_event((UINT)msg.wParam, (uint32_t)msg.lParam, err, err_len) != 0) {
                return 1;
            }
        } else {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        if (InterlockedExchange(&g_restart_requested, 0) != 0) {
            begin_recovery();
        }
        if (InterlockedCompareExchange(&g_quit_requested, 0, 0) != 0) {
            break;
        }
    }
    return g_recovery_failed ? 1 : 0;
}

int32_t fb_primary_monitor(int32_t *out) {
    if (!out) {
        return -1;
    }
    enable_per_monitor_dpi();
    POINT origin;
    origin.x = 0;
    origin.y = 0;
    HMONITOR monitor = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    if (!monitor) {
        return -2;
    }
    MONITORINFO info;
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return -3;
    }
    int32_t width = info.rcMonitor.right - info.rcMonitor.left;
    int32_t height = info.rcMonitor.bottom - info.rcMonitor.top;
    if (width <= 0 || height <= 0) {
        return -4;
    }
    out[0] = info.rcMonitor.left;
    out[1] = info.rcMonitor.top;
    out[2] = width;
    out[3] = height;
    return 0;
}

static int host_setup_common(int32_t mon_left, int32_t mon_top, uint32_t mon_w, uint32_t mon_h,
                             FbHostKind kind, uint8_t *err, size_t err_len) {
    enable_per_monitor_dpi();
    g_mon_left = mon_left;
    g_mon_top = mon_top;
    g_mon_w = mon_w;
    g_mon_h = mon_h;
    RECT mon_rect;
    mon_rect.left = mon_left;
    mon_rect.top = mon_top;
    mon_rect.right = mon_left + (LONG)mon_w;
    mon_rect.bottom = mon_top + (LONG)mon_h;
    g_monitor = MonitorFromRect(&mon_rect, MONITOR_DEFAULTTONEAREST);
    g_host_kind = kind;
    g_content_ready = 0;
    g_main_thread = GetCurrentThreadId();
    g_hinst = GetModuleHandleW(NULL);
    if (!g_hinst) {
        fb_err_set_win32(err, err_len, "GetModuleHandleW", GetLastError());
        return 0;
    }
    g_taskbar_msg = RegisterWindowMessageW(L"TaskbarCreated");
    if (!register_class()) {
        fb_err_set_win32(err, err_len, "RegisterClassW", GetLastError());
        return 0;
    }
    g_cleanup_done = CreateEventW(NULL, TRUE, FALSE, NULL);
    return 1;
}

int32_t fb_run(const uint8_t *pixels, size_t pixels_len, uint32_t w, uint32_t h,
               int32_t mon_left, int32_t mon_top, uint32_t mon_w, uint32_t mon_h,
               uint8_t *err, size_t err_len) {
    reset_run_state(err, err_len);
    if (!pixels || pixels_len == 0) {
        fb_err_set(err, err_len, "missing image pixels");
        return -1;
    }
    if (w == 0 || h == 0 || w > FB_MAX_DIMENSION || h > FB_MAX_DIMENSION ||
        mon_w == 0 || mon_h == 0 || mon_w > FB_MAX_DIMENSION || mon_h > FB_MAX_DIMENSION) {
        fb_err_set(err, err_len, "invalid image or monitor dimensions");
        return -1;
    }
    uint64_t pixel_count = (uint64_t)w * (uint64_t)h;
    uint64_t mon_count = (uint64_t)mon_w * (uint64_t)mon_h;
    if (pixel_count > FB_MAX_PIXELS || mon_count > FB_MAX_PIXELS) {
        fb_err_set(err, err_len, "image or monitor dimensions exceed the pixel limit");
        return -1;
    }
    if (w != mon_w || h != mon_h) {
        fb_err_set(err, err_len, "scaled image does not match the monitor size");
        return -1;
    }
    if (pixel_count > (uint64_t)(SIZE_MAX / 4) || pixels_len < (size_t)(pixel_count * 4)) {
        fb_err_set(err, err_len, "pixel buffer is smaller than the image");
        return -1;
    }
    if (!host_setup_common(mon_left, mon_top, mon_w, mon_h, FB_HOST_PICTURE, err, err_len)) {
        cleanup_all();
        return -1;
    }
    HWND parent = NULL;
    HWND insert_after = NULL;
    if (!resolve_target(1, &parent, &insert_after)) {
        fb_err_set(err, err_len, "could not find the Explorer desktop window");
        cleanup_all();
        return -1;
    }
    g_hwnd = create_top_level_window(0);
    if (!g_hwnd) {
        fb_err_set_win32(err, err_len, "CreateWindowExW", GetLastError());
        cleanup_all();
        return -1;
    }
    if (!attach_window(g_hwnd, parent, insert_after, 0)) {
        fb_err_set_win32(err, err_len, "SetParent/SetWindowPos", GetLastError());
        cleanup_all();
        return -1;
    }
    if (!fb_picture_create(g_hwnd, pixels, w, h, err, err_len)) {
        cleanup_all();
        return -1;
    }
    g_content_ready = 1;
    g_observer = create_observer_window();
    if (!g_observer) {
        fb_err_set_win32(err, err_len, "CreateWindowExW(observer)", GetLastError());
        cleanup_all();
        return -1;
    }
    // Installed after the window exists so the thread has a message queue that
    // the console handler can post WM_QUIT to.
    if (!SetConsoleCtrlHandler(fb_console_ctrl, TRUE)) {
        fb_err_set_win32(err, err_len, "SetConsoleCtrlHandler", GetLastError());
        cleanup_all();
        return -1;
    }
    g_console_handler_installed = 1;
    show_window(g_hwnd, insert_after);

    int failed = run_host_loop(err, err_len);
    cleanup_all();
    if (g_recovery_failed) {
        fb_err_set(err, err_len, (const char *)g_recovery_error);
        return -1;
    }
    return failed ? -1 : 0;
}

int32_t fb_run_video(const uint8_t *path, size_t path_len, uint32_t volume, uint32_t sound,
                     uint32_t gif, uint32_t pause, int32_t mon_left, int32_t mon_top,
                     uint32_t mon_w, uint32_t mon_h, uint8_t *err, size_t err_len) {
    reset_run_state(err, err_len);
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "missing video path");
        return -1;
    }
    if (path_len > 32760) {
        fb_err_set(err, err_len, "video path is too long");
        return -1;
    }
    for (size_t i = 0; i < path_len; i++) {
        if (path[i] == 0) {
            fb_err_set(err, err_len, "video path contains a NUL byte");
            return -1;
        }
    }
    if (volume > 100) {
        fb_err_set(err, err_len, "invalid volume");
        return -1;
    }
    if (mon_w == 0 || mon_h == 0 || mon_w > FB_MAX_DIMENSION || mon_h > FB_MAX_DIMENSION) {
        fb_err_set(err, err_len, "invalid monitor dimensions");
        return -1;
    }
    if ((uint64_t)mon_w * (uint64_t)mon_h > FB_MAX_PIXELS) {
        fb_err_set(err, err_len, "monitor dimensions exceed the pixel limit");
        return -1;
    }
    int sound_flag = sound != 0 ? 1 : 0;
    int gif_flag = gif != 0 ? 1 : 0;
    int backend = frame_blood_video_backend((uint64_t)(gif_flag ? 1u : 0u),
                                            (uint64_t)(sound_flag ? 1u : 0u),
                                            fb_mpv_dll_present() ? 1u : 0u, 0u);
    if (backend == 0) {
        set_missing_libmpv_error(err, err_len, sound_flag);
        return -1;
    }
    uint8_t *path_copy = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, path_len + 1);
    if (!path_copy) {
        fb_err_set(err, err_len, "could not allocate the video path");
        return -1;
    }
    for (size_t i = 0; i < path_len; i++) {
        path_copy[i] = path[i];
    }
    path_copy[path_len] = 0;
    g_video_path = path_copy;
    g_video_path_len = path_len;
    g_video_volume = volume;
    g_video_sound = sound_flag;
    g_video_gif = gif_flag;
    if (!host_setup_common(mon_left, mon_top, mon_w, mon_h, FB_HOST_VIDEO, err, err_len)) {
        cleanup_all();
        return -1;
    }
    HWND parent = NULL;
    HWND insert_after = NULL;
    if (!resolve_target(1, &parent, &insert_after)) {
        fb_err_set(err, err_len, "could not find the Explorer desktop window");
        cleanup_all();
        return -1;
    }
    g_insert_after = insert_after;
    int window_visible = backend == 2 ? 1 : 0;
    g_hwnd = create_top_level_window(window_visible);
    if (!g_hwnd) {
        fb_err_set_win32(err, err_len, "CreateWindowExW", GetLastError());
        cleanup_all();
        return -1;
    }
    if (!attach_window(g_hwnd, parent, insert_after, window_visible)) {
        fb_err_set_win32(err, err_len, "SetParent/SetWindowPos", GetLastError());
        cleanup_all();
        return -1;
    }
    g_observer = create_observer_window();
    if (!g_observer) {
        fb_err_set_win32(err, err_len, "CreateWindowExW(observer)", GetLastError());
        cleanup_all();
        return -1;
    }
    if (!SetConsoleCtrlHandler(fb_console_ctrl, TRUE)) {
        fb_err_set_win32(err, err_len, "SetConsoleCtrlHandler", GetLastError());
        cleanup_all();
        return -1;
    }
    g_console_handler_installed = 1;
    if (backend == 1) {
        g_video_player = FB_PLAYER_MF;
        if (!fb_mf_open_start(g_hwnd, g_video_path, g_video_path_len, mon_w, mon_h,
                              err, err_len)) {
            cleanup_all();
            return -1;
        }
    } else {
        g_video_player = FB_PLAYER_MPV;
        if (!fb_mpv_open(g_hwnd, g_video_path, g_video_path_len, g_video_volume,
                         g_video_sound, err, err_len)) {
            cleanup_all();
            return -1;
        }
        g_content_ready = 1;
        show_window(g_hwnd, insert_after);
    }
    if (pause != 0) {
        pause_start();
        pause_check();
    }

    int failed = run_host_loop(err, err_len);
    cleanup_all();
    if (g_recovery_failed) {
        fb_err_set(err, err_len, (const char *)g_recovery_error);
        return -1;
    }
    return failed ? -1 : 0;
}
