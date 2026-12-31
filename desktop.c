// SPDX-License-Identifier: GPL-3.0-only
// Ported from frame-rust crates/desktop-host/src/{embed,window,host,raii,monitor}.rs,
// v3.5.0 commit 01f5067. Copyright (C) frame-rust contributors;
// modified for frame-blood (flat Win32 calls, concrete picture/video content).

// Hosting shared by the image and video commands: hidden observer, desktop attach,
// Explorer restart recovery, console handling, message loop and clean teardown.

#include "host_internal.h"
#include "manager_protocol.h"
#include <shellscalingapi.h>
#include <stdio.h>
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
#define FB_PAUSE_ACTION_PLAY 0
#define FB_PAUSE_ACTION_PAUSE 1
#define FB_PAUSE_ACTION_RELEASE 2
#define FB_RECOVERY_WINDOW_TRIES 1
#define FB_DISPLAY_TIMER_ID 3u
#define FB_LAYOUT_DEBOUNCE_MS 400u
#define FB_GUARD_TIMER_ID 5u
#define FB_GUARD_TICK_MS 1000u
#define FB_SCENE_TIMER_ID 6u
#define FB_SCENE_TICK_MS 15u
#define FB_SCENE_SHUTDOWN_WAIT_MS 500u
#define FB_TRIGGER_TIMEOUT_FIRST_MS 1000u
#define FB_TRIGGER_TIMEOUT_RECOVERY_MS 100u
#define FB_TRIGGER_TIMEOUT_GUARD_MS 100u
#define FB_RECOVERY_TRIGGER_COOLDOWN_TICKS 5
#define FB_GUARD_TRIGGER_COOLDOWN_MS 5000ull
#define FB_GUARD_MAX_CHILDREN 256

// Implemented by Blood (`@c_fn("frame_blood_select_target")`).
// Writes parent and insert-after handles into two uint64_t slots and returns the mode:
// 0 none, 1 raised desktop Progman child, 2 classic WorkerW sibling, 3 Progman fallback.
extern int32_t frame_blood_select_target(uint64_t progman, uint64_t has_no_redirection_bitmap,
                                         uint64_t progman_child_defview, uint64_t progman_child_workerw,
                                         uint64_t classic_sibling_workerw, uint64_t out_slots);
extern int32_t frame_blood_trigger_needed(uint64_t progman, uint64_t has_no_redirection_bitmap,
                                          uint64_t progman_child_defview,
                                          uint64_t progman_child_workerw,
                                          uint64_t classic_sibling_workerw);
extern int32_t frame_blood_order_out_of_place(uint64_t count, uint64_t roles);
extern int32_t frame_blood_window_cover(uint64_t data);
extern int32_t frame_blood_pause_step(uint64_t all_covered, uint64_t maximized,
                                      uint64_t session_locked, uint64_t battery_saver,
                                      uint64_t user_paused, uint64_t dt_ms, uint64_t state);
extern int32_t frame_blood_video_backend(uint64_t gif, uint64_t sound,
                                         uint64_t libmpv_available, uint64_t mf_failed);
extern int32_t frame_blood_backend_message(uint64_t sound, uint64_t out, uint64_t cap);
extern int32_t frame_blood_monitor_pause(uint64_t covered_now, uint64_t prev_covered,
                                         uint64_t clear_ms, uint64_t dt_ms, uint64_t out);

typedef struct FbFacts {
    uint64_t progman;
    uint64_t progman_child_defview;
    uint64_t progman_child_workerw;
    uint64_t classic_sibling_workerw;
    int has_no_redirection_bitmap;
} FbFacts;

static const wchar_t *const FB_CLASS = FB_WALLPAPER_CLASS_NAME;

static HINSTANCE g_hinst;
HWND g_observer;
HWND g_parent;
static UINT g_taskbar_msg;
static volatile LONG g_restart_requested;
static volatile LONG g_quit_requested;
static DWORD g_main_thread;
static HANDLE g_cleanup_done;
static int g_recovering;
static ULONGLONG g_recovery_deadline;
static int g_recovery_failed;
static uint8_t g_recovery_error[256];
static int g_recovery_trigger_cooldown;
static ULONGLONG g_last_guard_trigger_ms;
static int g_class_registered;
static int g_console_handler_installed;
static int g_dpi_done;

FbHostKind g_host_kind = FB_HOST_NONE;
static volatile LONG g_crash_reporting;
int g_content_ready;
FbTarget g_targets[FB_MAX_TARGETS];
int g_target_count;
uint32_t g_monitor_kind;
uint32_t g_monitor_index;
static int g_layout_dirty;
int g_fallback_note_printed;
int g_monitor_overflow_printed;
const uint8_t *g_image_rgba;
size_t g_image_len;
uint32_t g_image_w;
uint32_t g_image_h;
FbImageSize g_image_sizes[FB_MAX_TARGETS];
static int g_pause_enabled;
static int g_session_locked;
static int g_wts_registered;
static HANDLE g_power_notify;
uint64_t g_pause_state[3];
static ULONGLONG g_pause_last_ms;
static int g_pause_have_last;
// Manager control channel: the child observer window accepts pause, resume and
// quit only from the manager process that started it (checked by hwnd pid).
static UINT g_wm_mgr_ready;
static UINT g_wm_mgr_failed;
static UINT g_wm_mgr_pause;
static UINT g_wm_mgr_resume;
static UINT g_wm_mgr_quit;
static HWND g_manager_hwnd;
static DWORD g_manager_pid;
static int g_manager_child;
static int g_child_ready_sent;
static int g_child_failed_sent;
static int g_user_paused;
static int g_pause_tracking;
// Video playback state (UI thread only). g_video_player selects the active
// player: MF per-monitor targets, or libmpv on the single primary target.
// g_video_released is MF's long-pause released state (all target windows are
// hidden and the playback thread is stopped); g_video_releasing waits for the
// player's RELEASED event; g_video_resume_pending asks the RELEASED handler to
// resume immediately when playback became unblocked during the release.
// g_video_failed_pending carries a deferred resume error to the host loop.
// g_video_path/volume/sound/gif are owned copies of the command-line request.
// These flags are read and written on the UI thread; the MF playback thread
// only sees target snapshots and pause/release requests set through mf.c.
FbVideoPlayer g_video_player = FB_PLAYER_NONE;
int g_video_released;
static int g_video_releasing;
static int g_video_resume_pending;
static int g_video_failed_pending;
// Scene resume requested while the previous scene worker is still winding down;
// driven by FB_SCENE_TIMER_ID once fb_scene_poll_stopped reports it ended.
static int g_scene_start_pending;
static int g_scene_start_paused;
static uint8_t g_video_error[256];
static uint8_t *g_video_path;
static size_t g_video_path_len;
static uint32_t g_video_volume;
static int g_video_sound;
static int g_video_gif;
HWND g_insert_after;
static const GUID FB_GUID_POWER_SAVING_STATUS = {
    0xE00958C0, 0xC213, 0x4ACE, { 0xAC, 0x77, 0xFE, 0xCC, 0xED, 0x2E, 0xEE, 0xA5 }
};

static LONG WINAPI fb_crash_filter(EXCEPTION_POINTERS *info) {
    if (InterlockedExchange(&g_crash_reporting, 1) != 0) {
        return EXCEPTION_CONTINUE_SEARCH;
    }
    DWORD code = 0;
    void *addr = NULL;
    if (info && info->ExceptionRecord) {
        code = info->ExceptionRecord->ExceptionCode;
        addr = info->ExceptionRecord->ExceptionAddress;
    }
    char line[160];
    int n = snprintf(line, sizeof(line), "frame-blood: crashed with exception 0x%08lX at %p\n",
                     (unsigned long)code, addr);
    if (n > 0) {
        if ((size_t)n >= sizeof(line)) {
            n = (int)sizeof(line) - 1;
        }
        HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
        if (h && h != INVALID_HANDLE_VALUE) {
            DWORD wrote = 0;
            (void)WriteFile(h, line, (DWORD)n, &wrote, NULL);
        }
    }
    return EXCEPTION_CONTINUE_SEARCH;
}

void fb_install_crash_filter(void) {
    (void)SetUnhandledExceptionFilter(fb_crash_filter);
}

int32_t fb_set_manager(uint64_t hwnd) {
    g_manager_hwnd = NULL;
    g_manager_pid = 0u;
    g_manager_child = 0;
    g_child_ready_sent = 0;
    g_child_failed_sent = 0;
    g_user_paused = 0;
    if (hwnd == 0u) {
        return 1;
    }
    HWND h = (HWND)(uintptr_t)hwnd;
    DWORD pid = 0u;
    if (!IsWindow(h) || GetWindowThreadProcessId(h, &pid) == 0u || pid == 0u) {
        return 0;
    }
    UINT ready = RegisterWindowMessageW(FB_MGR_MSG_READY_NAME);
    UINT failed = RegisterWindowMessageW(FB_MGR_MSG_FAILED_NAME);
    UINT pause = RegisterWindowMessageW(FB_MGR_MSG_PAUSE_NAME);
    UINT resume = RegisterWindowMessageW(FB_MGR_MSG_RESUME_NAME);
    UINT quit = RegisterWindowMessageW(FB_MGR_MSG_QUIT_NAME);
    if (ready == 0u || failed == 0u || pause == 0u || resume == 0u || quit == 0u) {
        return 0;
    }
    g_wm_mgr_ready = ready;
    g_wm_mgr_failed = failed;
    g_wm_mgr_pause = pause;
    g_wm_mgr_resume = resume;
    g_wm_mgr_quit = quit;
    g_manager_hwnd = h;
    g_manager_pid = pid;
    g_manager_child = 1;
    return 1;
}

static void manager_report_ready(void) {
    if (!g_manager_child || g_child_ready_sent || !g_manager_hwnd || !g_observer) {
        return;
    }
    if (PostMessageW(g_manager_hwnd, g_wm_mgr_ready, (WPARAM)g_observer, 0)) {
        g_child_ready_sent = 1;
    }
}

static void manager_report_failed(void) {
    if (!g_manager_child || g_child_failed_sent || !g_manager_hwnd) {
        return;
    }
    if (g_observer && IsWindow(g_observer)) {
        if (PostMessageW(g_manager_hwnd, g_wm_mgr_failed, (WPARAM)g_observer, 0)) {
            g_child_failed_sent = 1;
        }
    }
}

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

static int own_windows(HWND *out, int cap);

static int trigger_needed_blood(const FbFacts *f) {
    return frame_blood_trigger_needed(
        f->progman, (uint64_t)(f->has_no_redirection_bitmap ? 1u : 0u),
        f->progman_child_defview, f->progman_child_workerw,
        f->classic_sibling_workerw) != 0;
}

static void send_spawn_trigger(HWND progman, WPARAM wp, LPARAM lp, UINT timeout_ms) {
    DWORD_PTR result = 0;
    (void)SendMessageTimeoutW(progman, FB_WM_SPAWN_WORKER, wp, lp,
                              SMTO_NORMAL | SMTO_ABORTIFHUNG, timeout_ms, &result);
}

// Ask Explorer for its WorkerW wallpaper layer before attaching. Raised desktops
// need the Progman child WorkerW; classic shells need the sibling WorkerW and
// keep the older (0, 0) fallback. The Blood rule decides when it is needed.
static void trigger_workerw(FbFacts *f, UINT timeout_ms, int classic_poll) {
    if (f->progman == 0 || !trigger_needed_blood(f)) {
        return;
    }
    HWND progman = (HWND)(uintptr_t)f->progman;
    g_last_guard_trigger_ms = GetTickCount64();
    send_spawn_trigger(progman, (WPARAM)FB_SPAWN_WORKER_WPARAM,
                       (LPARAM)FB_SPAWN_WORKER_LPARAM, timeout_ms);
    probe_facts(f);
    if (trigger_needed_blood(f) && !f->has_no_redirection_bitmap) {
        send_spawn_trigger(progman, (WPARAM)0, (LPARAM)0, timeout_ms);
        probe_facts(f);
        if (classic_poll) {
            for (int i = 0; i < 4; i++) {
                if (!trigger_needed_blood(f)) {
                    break;
                }
                Sleep(FB_RETRY_SLEEP_MS);
                probe_facts(f);
            }
        }
    }
}

// Probes Explorer's desktop hierarchy, asking Explorer for the WorkerW layer when
// Blood says the layer is missing (before attaching), then lets Blood's pure
// selector choose the parent and Z-order.
int resolve_target(int allow_trigger, HWND *out_parent, HWND *out_insert) {
    FbFacts f;
    probe_facts(&f);
    if (allow_trigger && f.progman != 0) {
        trigger_workerw(&f, FB_TRIGGER_TIMEOUT_FIRST_MS, 1);
    }
    return select_via_blood(&f, out_parent, out_insert);
}

static int own_matches(HWND child, const HWND *own, int own_count) {
    for (int i = 0; i < own_count; i++) {
        if (own[i] == child) {
            return 1;
        }
    }
    return 0;
}

static int classify_order_child(HWND child, HWND defview, const HWND *own, int own_count) {
    if (child == defview) {
        return 1; // DefView
    }
    if (own_matches(child, own, own_count)) {
        return 3; // Own
    }
    wchar_t cls[64];
    int len = GetClassNameW(child, cls, 64);
    if (len > 0) {
        cls[len < 64 ? len : 63] = 0;
        // Sibling frame-blood wallpaper processes share our window class and
        // belong to the same wallpaper block right behind SHELLDLL_DefView.
        if (lstrcmpW(cls, FB_CLASS) == 0) {
            return 3; // Own (our class, possibly another process)
        }
        if (lstrcmpW(cls, L"WorkerW") == 0) {
            return 2; // WorkerW
        }
    }
    return 0; // Other
}

int desktop_order_out_of_place(HWND parent, HWND defview, const HWND *own, int own_count) {
    if (!parent || !IsWindow(parent) || !defview || !IsWindow(defview) || own_count <= 0) {
        return 0;
    }
    int32_t roles[FB_GUARD_MAX_CHILDREN];
    int n = 0;
    int overflow = 0;
    for (HWND c = GetWindow(parent, GW_CHILD); c != NULL; c = GetWindow(c, GW_HWNDNEXT)) {
        if (n >= FB_GUARD_MAX_CHILDREN) {
            overflow = 1;
            break;
        }
        roles[n++] = classify_order_child(c, defview, own, own_count);
    }
    if (overflow) {
        return 1; // too many children to prove order: put ours back
    }
    if (n <= 0) {
        return 0;
    }
    return frame_blood_order_out_of_place((uint64_t)n, (uint64_t)(uintptr_t)roles) != 0;
}

void desktop_fix_order(HWND parent, HWND defview, const HWND *own, int own_count) {
    (void)parent;
    if (!defview || !IsWindow(defview)) {
        return;
    }
    for (int i = 0; i < own_count; i++) {
        if (own[i] && IsWindow(own[i])) {
            (void)SetWindowPos(own[i], defview, 0, 0, 0, 0,
                               SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
        }
    }
}

// Z-order guard and limited-rate WorkerW request, run on the 1 s guard timer,
// after display changes and once after startup. Safe for image and --no-pause.
void desktop_guard_order(void) {
    if (g_host_kind == FB_HOST_NONE || g_target_count <= 0 || g_recovering) {
        return;
    }
    if (!g_parent || !IsWindow(g_parent)) {
        return;
    }
    FbFacts f;
    probe_facts(&f);
    if (trigger_needed_blood(&f) && f.progman != 0) {
        ULONGLONG now = GetTickCount64();
        if (g_last_guard_trigger_ms == 0 ||
            now - g_last_guard_trigger_ms >= FB_GUARD_TRIGGER_COOLDOWN_MS) {
            g_last_guard_trigger_ms = now;
            trigger_workerw(&f, FB_TRIGGER_TIMEOUT_GUARD_MS, 0);
        }
    }
    if (f.progman == 0 || f.progman_child_defview == 0 ||
        (HWND)(uintptr_t)f.progman != g_parent) {
        return;
    }
    HWND own[FB_MAX_TARGETS];
    int own_n = own_windows(own, FB_MAX_TARGETS);
    if (own_n <= 0) {
        return;
    }
    HWND defview = (HWND)(uintptr_t)f.progman_child_defview;
    if (desktop_order_out_of_place(g_parent, defview, own, own_n)) {
        desktop_fix_order(g_parent, defview, own, own_n);
        g_insert_after = defview;
    }
}

static int own_windows(HWND *out, int cap) {
    int n = 0;
    for (int i = 0; i < g_target_count && n < cap; i++) {
        if (g_targets[i].active && g_targets[i].hwnd) {
            out[n++] = g_targets[i].hwnd;
        }
    }
    return n;
}

int dimensions_ok_bounds(uint32_t w, uint32_t h) {
    if (w == 0 || h == 0 || w > FB_MAX_DIMENSION || h > FB_MAX_DIMENSION) {
        return 0;
    }
    return (uint64_t)w * (uint64_t)h <= FB_MAX_PIXELS;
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

HWND primary_target_hwnd(void) {
    for (int i = 0; i < g_target_count; i++) {
        if (g_targets[i].active && g_targets[i].primary && g_targets[i].hwnd) {
            return g_targets[i].hwnd;
        }
    }
    for (int i = 0; i < g_target_count; i++) {
        if (g_targets[i].active && g_targets[i].hwnd) {
            return g_targets[i].hwnd;
        }
    }
    return NULL;
}

static int host_is_video_or_scene(void) {
    return g_host_kind == FB_HOST_VIDEO || g_host_kind == FB_HOST_SCENE;
}

static int host_player_is_threaded(void) {
    return g_video_player == FB_PLAYER_MF || g_video_player == FB_PLAYER_SCENE;
}

int host_threaded_player(void) {
    if (g_host_kind == FB_HOST_SCENE) {
        return g_video_player == FB_PLAYER_SCENE ? 1 : 0;
    }
    return g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MF ? 1 : 0;
}

int host_player_targets_applied(void) {
    if (g_video_player == FB_PLAYER_SCENE) {
        return fb_scene_targets_applied();
    }
    if (g_video_player == FB_PLAYER_MF) {
        return fb_mf_targets_applied();
    }
    return 1;
}

static uint32_t host_player_generation(void) {
    if (g_video_player == FB_PLAYER_SCENE) {
        return fb_scene_generation();
    }
    return fb_mf_generation();
}

static void host_scene_schedule_pending(void) {
    if (g_observer && IsWindow(g_observer)) {
        SetTimer(g_observer, FB_SCENE_TIMER_ID, FB_SCENE_TICK_MS, NULL);
    }
}

static void host_player_stop(void) {
    if (g_video_player == FB_PLAYER_MF) {
        fb_mf_stop();
    } else if (g_video_player == FB_PLAYER_SCENE) {
        fb_scene_request_stop();
    }
}

static int host_player_resume_direct(int start_paused, uint8_t *err, size_t err_len) {
    if (g_video_player == FB_PLAYER_SCENE) {
        if (!fb_scene_poll_stopped()) {
            // Start only after the old worker fully ended; the UI timer retries.
            g_scene_start_pending = 1;
            g_scene_start_paused = start_paused;
            host_scene_schedule_pending();
            return 1;
        }
        return fb_scene_resume(start_paused, err, err_len);
    }
    return fb_mf_resume(start_paused, err, err_len);
}

int host_video_sync_targets(void) {
    int is_scene = g_video_player == FB_PLAYER_SCENE;
    if (!is_scene && g_video_player != FB_PLAYER_MF) {
        return 0;
    }
    FbMfTargetSpec specs[FB_MAX_TARGETS];
    int count = 0;
    for (int i = 0; i < g_target_count && count < FB_MAX_TARGETS; i++) {
        FbTarget *t = &g_targets[i];
        if (!t->active || !t->hwnd) {
            continue;
        }
        memset(&specs[count], 0, sizeof(specs[count]));
        specs[count].id = t->id;
        specs[count].hwnd = t->hwnd;
        specs[count].width = t->width;
        specs[count].height = t->height;
        specs[count].present = t->present ? 1 : 0;
        count++;
    }
    if (count <= 0) {
        return 0;
    }
    if (is_scene) {
        return fb_scene_set_targets(specs, count);
    }
    return fb_mf_set_targets(specs, count);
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
    if (g_video_player == FB_PLAYER_SCENE) {
        fb_scene_request_stop();
    } else if (g_video_player == FB_PLAYER_MF) {
        fb_mf_stop();
    } else if (g_video_player == FB_PLAYER_MPV) {
        fb_mpv_detach();
    }
}

static void host_video_suspend(void) {
    if (g_video_player == FB_PLAYER_MPV) {
        (void)fb_mpv_suspend();
    } else if (host_player_is_threaded()) {
        host_player_stop();
        if (g_video_released || g_video_releasing ||
            g_pause_state[0] == FB_PAUSE_MODE_RELEASED) {
            g_video_released = 1;
            g_video_releasing = 0;
            g_video_resume_pending = 0;
        }
    }
}

static int host_video_resume(int pause_mode, uint8_t *err, size_t err_len) {
    if (g_video_player == FB_PLAYER_MPV) {
        int paused = pause_mode != FB_PAUSE_MODE_PLAYING ? 1 : 0;
        return fb_mpv_resume(primary_target_hwnd(), paused, err, err_len);
    }
    if (host_player_is_threaded()) {
        if (g_video_released) {
            return 1;
        }
        if (!host_video_sync_targets()) {
            fb_err_set(err, err_len, "no monitor targets to resume");
            return 0;
        }
        int start_paused = pause_mode != FB_PAUSE_MODE_PLAYING ? 1 : 0;
        return host_player_resume_direct(start_paused, err, err_len);
    }
    fb_err_set(err, err_len, "no video to resume");
    return 0;
}

static void host_video_set_paused(int paused) {
    if (g_video_player == FB_PLAYER_SCENE) {
        if (g_scene_start_pending) {
            g_scene_start_paused = paused ? 1 : 0;
        }
        fb_scene_set_paused(paused);
    } else if (g_video_player == FB_PLAYER_MF) {
        fb_mf_set_paused(paused);
    } else if (g_video_player == FB_PLAYER_MPV) {
        (void)fb_mpv_set_paused(paused);
    }
}

static void host_video_release_paused(void) {
    if (!host_player_is_threaded()) {
        return;
    }
    if (g_video_released || g_video_releasing) {
        return;
    }
    g_video_releasing = 1;
    int requested = g_video_player == FB_PLAYER_SCENE ? fb_scene_release_paused() : fb_mf_release_paused();
    if (!requested) {
        g_video_releasing = 0;
    }
}

static void host_video_play_from_pause(int prev_mode) {
    if (g_video_player == FB_PLAYER_MPV) {
        (void)fb_mpv_set_paused(0);
        return;
    }
    if (!host_player_is_threaded()) {
        return;
    }
    if (g_video_released) {
        g_video_released = 0;
        g_video_resume_pending = 0;
        (void)host_video_sync_targets();
        if (!host_player_resume_direct(0, g_video_error, sizeof(g_video_error))) {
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
        host_video_set_paused(0);
    }
}

static void pause_check(void) {
    if (!g_pause_tracking || !host_is_video_or_scene()) {
        return;
    }
    if (!g_pause_enabled && !g_user_paused && g_pause_state[0] == FB_PAUSE_MODE_PLAYING) {
        return;
    }
    ULONGLONG now = GetTickCount64();
    uint64_t dt = g_pause_have_last ? (uint64_t)(now - g_pause_last_ms) : 0;
    g_pause_last_ms = now;
    g_pause_have_last = 1;
    int auto_on = g_pause_enabled != 0;
    int locked = auto_on && g_session_locked != 0;
    int battery = auto_on && fb_pause_query_battery() != 0;
    HWND own[FB_MAX_TARGETS];
    int own_n = own_windows(own, FB_MAX_TARGETS);
    HMONITOR monitors[FB_MAX_TARGETS];
    uint8_t covers[FB_MAX_TARGETS];
    memset(covers, 0, sizeof(covers));
    if (auto_on && !(locked || battery)) {
        int mon_n = 0;
        for (int i = 0; i < g_target_count && mon_n < FB_MAX_TARGETS; i++) {
            if (g_targets[i].active) {
                monitors[mon_n++] = g_targets[i].hmon;
            }
        }
        // One pass collects all eligible windows for every monitor this tick.
        fb_pause_scan_covers(monitors, mon_n, own, own_n, covers);
    }
    int all_covered = auto_on && g_target_count > 0;
    int present_changed = 0;
    int monitor_i = 0;
    for (int i = 0; i < g_target_count; i++) {
        FbTarget *t = &g_targets[i];
        if (!t->active) {
            continue;
        }
        int covered_now = auto_on ? ((locked || battery) ? 1 : (covers[monitor_i] != 0 ? 1 : 0)) : 0;
        monitor_i++;
        uint64_t out[3] = { t->covered ? 1u : 0u, t->clear_ms, t->present ? 1u : 0u };
        int present = frame_blood_monitor_pause((uint64_t)(covered_now ? 1u : 0u),
                                                (uint64_t)(t->covered ? 1u : 0u),
                                                t->clear_ms, dt,
                                                (uint64_t)(uintptr_t)out);
        int new_present = present ? 1 : 0;
        if (new_present != t->present) {
            present_changed = 1;
        }
        t->covered = out[0] != 0 ? 1 : 0;
        t->clear_ms = out[1];
        t->present = new_present;
        if (!t->covered) {
            all_covered = 0;
        }
    }
    if (present_changed && host_player_is_threaded()) {
        (void)host_video_sync_targets();
    }
    uint64_t prev_mode = g_pause_state[0];
    int32_t action = frame_blood_pause_step((uint64_t)(all_covered ? 1u : 0u), 0, 0, 0,
                                            (uint64_t)(g_user_paused ? 1u : 0u), dt,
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

static void pause_tracking_start(int auto_pause) {
    g_pause_enabled = auto_pause ? 1 : 0;
    g_pause_tracking = 1;
    for (int i = 0; i < g_target_count; i++) {
        if (g_targets[i].active) {
            g_targets[i].covered = 0;
            g_targets[i].clear_ms = 0;
            g_targets[i].present = 1;
        }
    }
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
    g_pause_tracking = 0;
    g_user_paused = 0;
    for (int i = 0; i < g_target_count; i++) {
        if (g_targets[i].active) {
            g_targets[i].covered = 0;
            g_targets[i].clear_ms = 0;
            g_targets[i].present = 1;
        }
    }
    g_pause_state[0] = FB_PAUSE_MODE_PLAYING;
    g_pause_state[1] = 0;
    g_pause_state[2] = 0;
    g_pause_have_last = 0;
    g_session_locked = 0;
}

static void try_reattach_once(void);

static void schedule_layout_update(void) {
    g_layout_dirty = 1;
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_DISPLAY_TIMER_ID);
        SetTimer(g_observer, FB_DISPLAY_TIMER_ID, FB_LAYOUT_DEBOUNCE_MS, NULL);
    }
}

// Runs on the UI timer while a scene resume waits for the previous worker to end.
static void host_scene_pending_tick(void) {
    if (g_host_kind != FB_HOST_SCENE || g_video_player != FB_PLAYER_SCENE) {
        return;
    }
    int stopped = fb_scene_poll_stopped();
    if (!g_scene_start_pending) {
        if (stopped && g_observer && IsWindow(g_observer)) {
            KillTimer(g_observer, FB_SCENE_TIMER_ID);
        }
        return;
    }
    if (!stopped) {
        return;
    }
    int start_paused = g_scene_start_paused;
    g_scene_start_pending = 0;
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_SCENE_TIMER_ID);
    }
    if (!fb_scene_resume(start_paused, g_video_error, sizeof(g_video_error))) {
        g_video_failed_pending = 1;
        if (g_main_thread != 0) {
            (void)PostThreadMessageW(g_main_thread, FB_WM_VIDEO_EVENT,
                                     (WPARAM)FB_VIDEO_EVENT_HOST_ERROR, 0);
        }
    }
}

static LRESULT CALLBACK fb_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_taskbar_msg != 0 && msg == g_taskbar_msg) {
        InterlockedExchange(&g_restart_requested, 1);
        return 0;
    }
    if (g_manager_child && hwnd == g_observer && g_manager_hwnd) {
        if (msg == g_wm_mgr_pause || msg == g_wm_mgr_resume || msg == g_wm_mgr_quit) {
            HWND from = (HWND)wp;
            DWORD pid = 0u;
            if (from == g_manager_hwnd && GetWindowThreadProcessId(from, &pid) != 0u &&
                pid == g_manager_pid) {
                if (msg == g_wm_mgr_quit) {
                    InterlockedExchange(&g_quit_requested, 1);
                } else {
                    g_user_paused = (msg == g_wm_mgr_pause) ? 1 : 0;
                    pause_check();
                }
            }
            return 0;
        }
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
            if (wp == (WPARAM)FB_DISPLAY_TIMER_ID) {
                if (g_layout_dirty) {
                    g_layout_dirty = 0;
                    layout_update_tick();
                }
                return 0;
            }
            if (wp == (WPARAM)FB_PENDING_TIMER_ID) {
                layout_finish_pending_removals();
                return 0;
            }
            if (wp == (WPARAM)FB_GUARD_TIMER_ID) {
                desktop_guard_order();
                return 0;
            }
            if (wp == (WPARAM)FB_SCENE_TIMER_ID) {
                host_scene_pending_tick();
                return 0;
            }
            return DefWindowProcW(hwnd, msg, wp, lp);
        case WM_DISPLAYCHANGE:
            schedule_layout_update();
            return 0;
        case WM_DPICHANGED:
            schedule_layout_update();
            return 0;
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

int register_class(void) {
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
HWND create_top_level_window(const FbTarget *t, int visible) {
    DWORD ex = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP;
    DWORD style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    if (visible) {
        style |= WS_VISIBLE;
    }
    return CreateWindowExW(ex, FB_CLASS, L"frame-blood", style, t->left, t->top,
                           (int)t->width, (int)t->height, NULL, NULL, g_hinst, NULL);
}

// Styles, SetParent and positioning in upstream's order. Pictures stay hidden until
// their composition surface is committed; video is visible before mpv attaches.
int attach_window(HWND hwnd, const FbTarget *t, HWND parent, HWND insert_after,
                         int visible) {
    if (!hwnd || !IsWindow(hwnd) || !parent || !IsWindow(parent) || !t) {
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
    corners[0].x = t->left;
    corners[0].y = t->top;
    corners[1].x = t->left + (int32_t)t->width;
    corners[1].y = t->top + (int32_t)t->height;
    MapWindowPoints(NULL, parent, corners, 2);

    UINT flags = SWP_NOACTIVATE | (visible ? SWP_SHOWWINDOW : SWP_HIDEWINDOW);
    if (!insert_after) {
        flags |= SWP_NOZORDER;
    }
    if (!SetWindowPos(hwnd, insert_after, corners[0].x, corners[0].y,
                      (int)t->width, (int)t->height, flags)) {
        return 0;
    }
    return 1;
}

void show_window(HWND hwnd, HWND insert_after) {
    if (!hwnd || !IsWindow(hwnd)) {
        return;
    }
    UINT flags = SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW;
    if (!insert_after) {
        flags |= SWP_NOZORDER;
    }
    (void)SetWindowPos(hwnd, insert_after, 0, 0, 0, 0, flags);
}

// Single decision for whether a target window starts visible when created or
// reattached. has_content is the caller's content_ready value at that moment.
int target_visible_on_attach(const FbTarget *t, int has_content) {
    if (g_host_kind == FB_HOST_PICTURE) {
        return has_content ? 1 : 0;
    }
    if (g_host_kind == FB_HOST_VIDEO) {
        if (g_video_player == FB_PLAYER_MPV) {
            return t->primary ? 1 : 0;
        }
        if (g_video_player == FB_PLAYER_MF && has_content && !g_video_released) {
            return 1;
        }
    }
    if (g_host_kind == FB_HOST_SCENE) {
        if (g_video_player == FB_PLAYER_SCENE && has_content && !g_video_released) {
            return 1;
        }
    }
    return 0;
}

// A reparented wallpaper child does not receive broadcast messages such as TaskbarCreated,
// so this hidden top-level window receives them for the message loop.
static HWND create_observer_window(void) {
    DWORD ex = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
    return CreateWindowExW(ex, FB_CLASS, L"frame-blood-observer", WS_OVERLAPPED,
                           0, 0, 0, 0, NULL, NULL, g_hinst, NULL);
}

int create_target_window(FbTarget *t, int visible, uint8_t *err, size_t err_len) {
    if (!register_class()) {
        fb_err_set_win32(err, err_len, "RegisterClassW", GetLastError());
        return 0;
    }
    t->hwnd = create_top_level_window(t, visible);
    if (!t->hwnd) {
        fb_err_set_win32(err, err_len, "CreateWindowExW", GetLastError());
        return 0;
    }
    if (!attach_window(t->hwnd, t, g_parent, g_insert_after, visible)) {
        fb_err_set_win32(err, err_len, "SetParent/SetWindowPos", GetLastError());
        DestroyWindow(t->hwnd);
        t->hwnd = NULL;
        return 0;
    }
    return 1;
}

void destroy_target_window(FbTarget *t) {
    if (t->hwnd && IsWindow(t->hwnd)) {
        DestroyWindow(t->hwnd);
    }
    t->hwnd = NULL;
}

int picture_upload_target(FbTarget *t, uint8_t *err, size_t err_len) {
    FbImageSize *size = NULL;
    if (!image_size_get(t->width, t->height, &size, err, err_len)) {
        return 0;
    }
    if (t->picture_slot < 0 || t->picture_slot >= FB_MAX_TARGETS) {
        fb_err_set(err, err_len, "no picture slot for monitor target");
        return 0;
    }
    return fb_picture_create(t->picture_slot, t->hwnd, size->bgra, t->width, t->height,
                             err, err_len);
}

static void stop_recovery(void) {
    g_recovering = 0;
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_RESTART_TIMER_ID);
    }
}

void destroy_all_target_windows(int detach_picture) {
    // Callers stop the player first, so pending removals are safe to drop.
    layout_discard_pending();
    for (int i = 0; i < g_target_count; i++) {
        FbTarget *t = &g_targets[i];
        if (!t->active) {
            continue;
        }
        if (detach_picture) {
            fb_picture_detach(t->picture_slot);
        }
        destroy_target_window(t);
    }
    memset(g_targets, 0, sizeof(g_targets));
    g_target_count = 0;
}

static void fail_recovery(void) {
    if (g_host_kind == FB_HOST_PICTURE) {
        fb_picture_destroy_all();
    } else if (host_is_video_or_scene()) {
        host_video_detach();
    }
    destroy_all_target_windows(0);
    g_content_ready = 0;
    g_recovery_failed = 1;
    stop_recovery();
    if (g_main_thread != 0) {
        PostThreadMessageW(g_main_thread, WM_QUIT, 0, 0);
    }
}

static void show_all_targets(int show) {
    for (int i = 0; i < g_target_count; i++) {
        FbTarget *t = &g_targets[i];
        if (!t->active || !t->hwnd || !IsWindow(t->hwnd)) {
            continue;
        }
        if (show) {
            show_window(t->hwnd, g_insert_after);
        } else {
            ShowWindow(t->hwnd, SW_HIDE);
        }
    }
}

// One non-blocking recovery step per timer tick, while the message loop keeps running.
static void try_reattach_once(void) {
    if (g_recovery_trigger_cooldown > 0) {
        g_recovery_trigger_cooldown--;
    }
    FbFacts facts;
    probe_facts(&facts);
    if (facts.progman == 0 ||
        (facts.progman_child_defview == 0 && facts.classic_sibling_workerw == 0)) {
        // Wait for Explorer to create its DefView before asking for WorkerW. On classic
        // shells another program may already have moved DefView out of Progman.
        if (GetTickCount64() >= g_recovery_deadline) {
            fb_err_set(g_recovery_error, sizeof(g_recovery_error),
                       "could not reattach the wallpaper windows after Explorer restarted");
            fail_recovery();
        }
        return;
    }
    if (trigger_needed_blood(&facts) && g_recovery_trigger_cooldown == 0) {
        // Short timeout and at most one attempt every few 100 ms recovery ticks;
        // attach anyway if the layer never appears.
        trigger_workerw(&facts, FB_TRIGGER_TIMEOUT_RECOVERY_MS, 0);
        g_recovery_trigger_cooldown = FB_RECOVERY_TRIGGER_COOLDOWN_TICKS;
    }
    HWND parent = NULL;
    HWND insert = NULL;
    if (select_via_blood(&facts, &parent, &insert)) {
        g_parent = parent;
        g_insert_after = insert;
        int missing = 0;
        for (int i = 0; i < g_target_count; i++) {
            if (g_targets[i].active &&
                (!g_targets[i].hwnd || !IsWindow(g_targets[i].hwnd))) {
                missing = 1;
            }
        }
        if (missing) {
            if (g_host_kind == FB_HOST_PICTURE) {
                for (int i = 0; i < g_target_count; i++) {
                    fb_picture_detach(g_targets[i].picture_slot);
                }
            } else if (host_is_video_or_scene()) {
                host_video_suspend();
                layout_discard_pending();
            }
            g_content_ready = 0;
            int ok = 1;
            for (int i = 0; i < g_target_count; i++) {
                FbTarget *t = &g_targets[i];
                if (!t->active) {
                    continue;
                }
                int visible = target_visible_on_attach(t, 0);
                if (!t->hwnd || !IsWindow(t->hwnd)) {
                    t->hwnd = NULL;
                    if (!create_target_window(t, visible, g_recovery_error, sizeof(g_recovery_error))) {
                        ok = 0;
                        break;
                    }
                } else if (!attach_window(t->hwnd, t, parent, insert, visible)) {
                    fb_err_set_win32(g_recovery_error, sizeof(g_recovery_error),
                                     "SetParent/SetWindowPos", GetLastError());
                    ok = 0;
                    break;
                }
            }
            if (!ok) {
                fail_recovery();
                return;
            }
            if (g_host_kind == FB_HOST_PICTURE) {
                for (int i = 0; i < g_target_count; i++) {
                    if (g_targets[i].active &&
                        !picture_upload_target(&g_targets[i], g_recovery_error,
                                               sizeof(g_recovery_error))) {
                        fail_recovery();
                        return;
                    }
                }
                g_content_ready = 1;
                show_all_targets(1);
            } else if (host_is_video_or_scene()) {
                if (host_player_is_threaded()) {
                    (void)host_video_sync_targets();
                    if (g_video_released) {
                        g_content_ready = 1;
                        show_all_targets(0);
                    } else {
                        if (!host_video_resume((int)g_pause_state[0], g_recovery_error,
                                               sizeof(g_recovery_error))) {
                            fail_recovery();
                            return;
                        }
                        g_content_ready = 1;
                        // MF shows all windows on its READY event.
                        show_all_targets(0);
                    }
                } else if (g_video_player == FB_PLAYER_MPV) {
                    if (!host_video_resume((int)g_pause_state[0], g_recovery_error,
                                           sizeof(g_recovery_error))) {
                        fail_recovery();
                        return;
                    }
                    g_content_ready = 1;
                    show_all_targets(1);
                }
            }
            stop_recovery();
            return;
        }
        int ok = 1;
        for (int i = 0; i < g_target_count; i++) {
            FbTarget *t = &g_targets[i];
            if (!t->active) {
                continue;
            }
            int visible = target_visible_on_attach(t, g_content_ready);
            if (!attach_window(t->hwnd, t, parent, insert, visible)) {
                fb_err_set_win32(g_recovery_error, sizeof(g_recovery_error),
                                 "SetParent/SetWindowPos", GetLastError());
                ok = 0;
                break;
            }
        }
        if (!ok) {
            fail_recovery();
            return;
        }
        if (g_host_kind == FB_HOST_PICTURE) {
            show_all_targets(1);
        } else if (host_is_video_or_scene()) {
            int show = 1;
            if (host_player_is_threaded()) {
                show = (g_content_ready && !g_video_released) ? 1 : 0;
            }
            show_all_targets(show);
        }
        stop_recovery();
        return;
    }
    if (GetTickCount64() >= g_recovery_deadline) {
        fb_err_set(g_recovery_error, sizeof(g_recovery_error),
                   "could not reattach the wallpaper windows after Explorer restarted");
        fail_recovery();
    }
}

static void begin_recovery(void) {
    g_recovering = 1;
    g_recovery_trigger_cooldown = 0;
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
        KillTimer(g_observer, FB_DISPLAY_TIMER_ID);
        KillTimer(g_observer, FB_PENDING_TIMER_ID);
        KillTimer(g_observer, FB_GUARD_TIMER_ID);
        KillTimer(g_observer, FB_SCENE_TIMER_ID);
        DestroyWindow(g_observer);
    }
    g_observer = NULL;
    g_recovering = 0;
    g_layout_dirty = 0;
    g_scene_start_pending = 0;
    int scene_host = g_host_kind == FB_HOST_SCENE ? 1 : 0;
    if (scene_host) {
        // The scene worker may be inside a long shader compile: signal it now, restore
        // the desktop first, then wait briefly (see fb_scene_shutdown below).
        fb_scene_request_stop();
    } else if (g_host_kind == FB_HOST_PICTURE) {
        // Detach the picture surfaces before their windows go away.
        fb_picture_destroy_all();
        image_sizes_free();
    } else if (g_host_kind == FB_HOST_VIDEO) {
        // Close the player before its windows go away.
        host_video_close();
    } else {
        video_params_free();
    }
    g_insert_after = NULL;
    g_content_ready = 0;
    HWND parent = g_parent;
    destroy_all_target_windows(0);
    g_parent = NULL;
    refresh_desktop_surface(parent);
    if (g_class_registered) {
        UnregisterClassW(FB_CLASS, g_hinst);
        g_class_registered = 0;
    }
    if (scene_host) {
        if (!fb_scene_shutdown(FB_SCENE_SHUTDOWN_WAIT_MS)) {
            // The worker is still stuck: end the process without taking its locks.
            TerminateProcess(GetCurrentProcess(), 0);
        }
        g_video_player = FB_PLAYER_NONE;
        video_params_free();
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
    g_pause_tracking = 0;
    g_user_paused = 0;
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
    g_scene_start_pending = 0;
    g_scene_start_paused = 0;
    g_video_error[0] = 0;
    g_insert_after = NULL;
    g_parent = NULL;
    g_layout_dirty = 0;
    g_recovery_trigger_cooldown = 0;
    g_last_guard_trigger_ms = 0;
    g_fallback_note_printed = 0;
    g_monitor_overflow_printed = 0;
    layout_discard_pending();
    memset(g_targets, 0, sizeof(g_targets));
    g_target_count = 0;
    image_sizes_free();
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
    if (generation == 0 || generation != host_player_generation()) {
        return 0;
    }
    if (ev == FB_VIDEO_EVENT_TARGETS) {
        layout_finish_pending_removals();
        return 0;
    }
    if (ev == FB_VIDEO_EVENT_TARGET_CHECK) {
        schedule_layout_update();
        return 0;
    }
    if (ev == FB_VIDEO_EVENT_READY) {
        if (!host_player_is_threaded()) {
            return 0;
        }
        g_content_ready = 1;
        g_video_released = 0;
        show_all_targets(1);
        manager_report_ready();
        if ((g_pause_enabled || g_user_paused) && g_pause_state[0] != FB_PAUSE_MODE_PLAYING) {
            host_video_set_paused(1);
        }
        return 0;
    }
    if (ev == FB_VIDEO_EVENT_RELEASED) {
        if (!host_player_is_threaded()) {
            return 0;
        }
        g_video_releasing = 0;
        g_video_released = 1;
        g_content_ready = 0;
        host_player_stop();
        show_all_targets(0);
        if (g_pause_state[0] == FB_PAUSE_MODE_PLAYING || g_video_resume_pending) {
            g_video_resume_pending = 0;
            g_video_released = 0;
            (void)host_video_sync_targets();
            if (!host_player_resume_direct(0, err, err_len)) {
                return 1;
            }
        }
        return 0;
    }
    if (ev == FB_VIDEO_EVENT_START_FAILED) {
        if (g_video_player == FB_PLAYER_SCENE) {
            fb_scene_request_stop();
            fb_scene_get_error(err, err_len);
            if (!err || err_len == 0 || err[0] == 0) {
                fb_err_set(err, err_len, "the scene could not be started");
            }
            return 1;
        }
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
            int requested_multi = g_target_count > 1 ? 1 : 0;
            if (!fallback_to_mpv_first(requested_multi, err, err_len)) {
                g_video_player = FB_PLAYER_NONE;
                return 1;
            }
            HWND primary = primary_target_hwnd();
            show_window(primary, g_insert_after);
            if (!fb_mpv_open(primary, g_video_path, g_video_path_len, g_video_volume,
                             g_video_sound, err, err_len)) {
                g_video_player = FB_PLAYER_NONE;
                return 1;
            }
            g_content_ready = 1;
            manager_report_ready();
            if ((g_pause_enabled || g_user_paused) && g_pause_state[0] != FB_PAUSE_MODE_PLAYING) {
                (void)fb_mpv_set_paused(1);
            }
            return 0;
        }
        g_video_player = FB_PLAYER_NONE;
        set_missing_libmpv_error(err, err_len, g_video_sound);
        return 1;
    }
    if (ev == FB_VIDEO_EVENT_ERROR) {
        if (g_video_player == FB_PLAYER_SCENE) {
            fb_scene_get_error(err, err_len);
            if (!err || err_len == 0 || err[0] == 0) {
                fb_err_set(err, err_len, "scene rendering failed");
            }
            return 1;
        }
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
    for (;;) {
        BOOL got = GetMessageW(&msg, NULL, 0, 0);
        if (got == 0) {
            break;
        }
        if (got == -1) {
            fb_err_set(err, err_len, "the window message loop failed");
            return 1;
        }
        if (g_host_kind == FB_HOST_VIDEO && msg.message == FB_WM_MPV_WAKE) {
            if (g_video_player == FB_PLAYER_MPV && fb_mpv_drain(err, err_len) != 0) {
                return 1;
            }
        } else if (host_is_video_or_scene() && msg.message == FB_WM_VIDEO_EVENT) {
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

static int host_setup_common(FbHostKind kind, uint8_t *err, size_t err_len) {
    fb_install_crash_filter();
    enable_per_monitor_dpi();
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

int32_t fb_run_image(const uint8_t *pixels, size_t pixels_len, uint32_t w, uint32_t h,
                     uint32_t monitor_kind, uint32_t monitor_index,
                     uint8_t *err, size_t err_len) {
    reset_run_state(err, err_len);
    if (!pixels || pixels_len == 0) {
        fb_err_set(err, err_len, "missing image pixels");
        return -1;
    }
    if (!dimensions_ok_bounds(w, h)) {
        fb_err_set(err, err_len, "invalid image dimensions");
        return -1;
    }
    uint64_t pixel_count = (uint64_t)w * (uint64_t)h;
    if (pixel_count > (uint64_t)(SIZE_MAX / 4) || pixels_len < (size_t)(pixel_count * 4)) {
        fb_err_set(err, err_len, "pixel buffer is smaller than the image");
        return -1;
    }
    g_image_rgba = pixels;
    g_image_len = pixels_len;
    g_image_w = w;
    g_image_h = h;
    g_monitor_kind = monitor_kind;
    g_monitor_index = monitor_index;
    if (!host_setup_common(FB_HOST_PICTURE, err, err_len)) {
        cleanup_all();
        return -1;
    }
    // Selection runs before resolve_target (no desktop access or windows on
    // invalid --monitor); the layout resolves the desktop after selection.
    if (!enumerate_select_and_apply(1, err, err_len)) {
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
    if (!SetConsoleCtrlHandler(fb_console_ctrl, TRUE)) {
        fb_err_set_win32(err, err_len, "SetConsoleCtrlHandler", GetLastError());
        cleanup_all();
        return -1;
    }
    g_console_handler_installed = 1;
    (void)SetTimer(g_observer, FB_GUARD_TIMER_ID, FB_GUARD_TICK_MS, NULL);
    show_all_targets(1);
    desktop_guard_order();
    manager_report_ready();

    int failed = run_host_loop(err, err_len);
    if (failed && (!err || err_len == 0 || err[0] == 0)) {
        fb_err_set(err, err_len, "image playback failed");
    }
    if (failed || g_recovery_failed) {
        manager_report_failed();
    }
    cleanup_all();
    if (g_recovery_failed) {
        fb_err_set(err, err_len, (const char *)g_recovery_error);
        return -1;
    }
    return failed ? -1 : 0;
}

int32_t fb_run_video(const uint8_t *path, size_t path_len, uint32_t volume, uint32_t sound,
                     uint32_t gif, uint32_t pause, uint32_t monitor_kind, uint32_t monitor_index,
                     uint8_t *err, size_t err_len) {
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
    g_monitor_kind = monitor_kind;
    g_monitor_index = monitor_index;
    g_video_player = backend == 1 ? FB_PLAYER_MF : FB_PLAYER_MPV;
    if (!host_setup_common(FB_HOST_VIDEO, err, err_len)) {
        cleanup_all();
        return -1;
    }
    // Selection runs before resolve_target (no desktop access or windows on
    // invalid --monitor); the layout resolves the desktop after selection.
    if (!enumerate_select_and_apply(1, err, err_len)) {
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
    (void)SetTimer(g_observer, FB_GUARD_TIMER_ID, FB_GUARD_TICK_MS, NULL);
    desktop_guard_order();
    if (backend == 1) {
        if (!fb_mf_open_start(g_video_path, g_video_path_len, g_video_volume, g_video_sound,
                              err, err_len)) {
            manager_report_failed();
            cleanup_all();
            return -1;
        }
    } else {
        HWND primary = primary_target_hwnd();
        if (!fb_mpv_open(primary, g_video_path, g_video_path_len, g_video_volume,
                         g_video_sound, err, err_len)) {
            manager_report_failed();
            cleanup_all();
            return -1;
        }
        g_content_ready = 1;
        show_all_targets(1);
        manager_report_ready();
    }
    if (pause != 0) {
        pause_tracking_start(1);
        pause_check();
    } else if (g_manager_child) {
        pause_tracking_start(0);
        pause_check();
    }

    int failed = run_host_loop(err, err_len);
    if (failed && (!err || err_len == 0 || err[0] == 0)) {
        fb_err_set(err, err_len, "video playback failed");
    }
    if (failed || g_recovery_failed) {
        manager_report_failed();
    }
    cleanup_all();
    if (g_recovery_failed) {
        fb_err_set(err, err_len, (const char *)g_recovery_error);
        return -1;
    }
    return failed ? -1 : 0;
}

int32_t fb_run_scene(uint32_t pause, uint32_t monitor_kind, uint32_t monitor_index,
                     uint8_t *err, size_t err_len) {
    reset_run_state(err, err_len);
    g_video_player = FB_PLAYER_SCENE;
    g_monitor_kind = monitor_kind;
    g_monitor_index = monitor_index;
    if (!host_setup_common(FB_HOST_SCENE, err, err_len)) {
        cleanup_all();
        return -1;
    }
    if (!enumerate_select_and_apply(1, err, err_len)) {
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
    (void)SetTimer(g_observer, FB_GUARD_TIMER_ID, FB_GUARD_TICK_MS, NULL);
    desktop_guard_order();
    if (!fb_scene_open_start(err, err_len)) {
        manager_report_failed();
        cleanup_all();
        return -1;
    }
    if (pause != 0) {
        pause_tracking_start(1);
        pause_check();
    } else if (g_manager_child) {
        pause_tracking_start(0);
        pause_check();
    }
    int failed = run_host_loop(err, err_len);
    if (failed && (!err || err_len == 0 || err[0] == 0)) {
        fb_err_set(err, err_len, "scene rendering failed");
    }
    if (failed || g_recovery_failed) {
        manager_report_failed();
    }
    cleanup_all();
    if (g_recovery_failed) {
        fb_err_set(err, err_len, (const char *)g_recovery_error);
        return -1;
    }
    return failed ? -1 : 0;
}
