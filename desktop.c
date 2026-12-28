// SPDX-License-Identifier: GPL-3.0-only
// Ported from frame-rust crates/desktop-host/src/{embed,window,host,raii,monitor}.rs,
// v3.5.0 commit 01f5067. Copyright (C) frame-rust contributors;
// modified for frame-blood (flat Win32 calls, concrete picture/video content).

// Hosting shared by the image and video commands: hidden observer, desktop attach,
// Explorer restart recovery, console handling, message loop and clean teardown.

#include "fb_internal.h"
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
#define FB_PAUSE_MODE_PLAYING 0u
#define FB_PAUSE_MODE_PAUSED 1u
#define FB_PAUSE_MODE_RELEASED 2u
#define FB_PAUSE_ACTION_PLAY 0
#define FB_PAUSE_ACTION_PAUSE 1
#define FB_PAUSE_ACTION_RELEASE 2
#define FB_RECOVERY_WINDOW_TRIES 1
#define FB_DISPLAY_TIMER_ID 3u
#define FB_LAYOUT_DEBOUNCE_MS 400u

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

typedef struct FbMonitorFact {
    uint64_t id;
    int32_t left;
    int32_t top;
    uint32_t width;
    uint32_t height;
    uint32_t dpi;
    uint32_t primary;
} FbMonitorFact;

typedef struct FbMonInfo {
    FbMonitorFact fact;
    HMONITOR hmon;
} FbMonInfo;

typedef struct MonEnumCtx {
    FbMonInfo *out;
    int cap;
    int count;
} MonEnumCtx;

typedef struct FbImageSize {
    uint32_t w;
    uint32_t h;
    uint8_t *bgra;
    size_t len;
    int used;
} FbImageSize;

typedef struct FbTarget {
    int active;
    uint64_t id;
    HMONITOR hmon;
    int32_t left;
    int32_t top;
    uint32_t width;
    uint32_t height;
    uint32_t dpi;
    int primary;
    HWND hwnd;
    int picture_slot;
    int covered;
    uint64_t clear_ms;
    int present;
} FbTarget;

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
extern int32_t frame_blood_monitor_select(uint64_t count, uint64_t facts, uint64_t kind,
                                          uint64_t index, uint64_t out, uint64_t out_cap,
                                          uint64_t msg, uint64_t msg_cap);
extern int32_t frame_blood_monitor_diff(uint64_t old_count, uint64_t old_facts,
                                        uint64_t new_count, uint64_t new_facts,
                                        uint64_t out_removed, uint64_t out_changed,
                                        uint64_t out_added, uint64_t out_counts);
extern int32_t frame_blood_monitor_pause(uint64_t covered_now, uint64_t prev_covered,
                                         uint64_t clear_ms, uint64_t dt_ms, uint64_t out);
extern int64_t frame_blood_image_scale(uint64_t src_ptr, uint64_t src_len,
                                       uint64_t src_w, uint64_t src_h,
                                       uint64_t dst_w, uint64_t dst_h,
                                       uint64_t out_ptr, uint64_t out_cap);

typedef struct FbFacts {
    uint64_t progman;
    uint64_t progman_child_defview;
    uint64_t progman_child_workerw;
    uint64_t classic_sibling_workerw;
    int has_no_redirection_bitmap;
} FbFacts;

static const wchar_t *const FB_CLASS = L"FrameBloodWallpaper";

static HINSTANCE g_hinst;
static HWND g_observer;
static HWND g_parent;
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
static FbTarget g_targets[FB_MAX_TARGETS];
static int g_target_count;
static uint32_t g_monitor_kind;
static uint32_t g_monitor_index;
static int g_layout_dirty;
static int g_fallback_note_printed;
static const uint8_t *g_image_rgba;
static size_t g_image_len;
static uint32_t g_image_w;
static uint32_t g_image_h;
static FbImageSize g_image_sizes[FB_MAX_TARGETS];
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

static uint64_t monitor_name_id(const wchar_t *name) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; name[i] != 0; i++) {
        uint16_t v = (uint16_t)name[i];
        h ^= (uint64_t)(v & 0xFFu);
        h *= 1099511628211ull;
        h ^= (uint64_t)((v >> 8) & 0xFFu);
        h *= 1099511628211ull;
    }
    return h == 0 ? 1 : h;
}

static BOOL CALLBACK fb_monitor_enum_proc(HMONITOR hmon, HDC hdc, LPRECT rect, LPARAM lp) {
    (void)hdc;
    (void)rect;
    MonEnumCtx *ctx = (MonEnumCtx *)(uintptr_t)lp;
    if (ctx->count >= ctx->cap) {
        return FALSE;
    }
    MONITORINFOEXW mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi)) {
        return TRUE;
    }
    int32_t w = mi.rcMonitor.right - mi.rcMonitor.left;
    int32_t h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (w <= 0 || h <= 0 || (uint32_t)w > FB_MAX_DIMENSION || (uint32_t)h > FB_MAX_DIMENSION ||
        (uint64_t)w * (uint64_t)h > FB_MAX_PIXELS) {
        return TRUE;
    }
    FbMonInfo *info = &ctx->out[ctx->count];
    memset(info, 0, sizeof(*info));
    info->hmon = hmon;
    info->fact.id = monitor_name_id(mi.szDevice);
    info->fact.left = mi.rcMonitor.left;
    info->fact.top = mi.rcMonitor.top;
    info->fact.width = (uint32_t)w;
    info->fact.height = (uint32_t)h;
    info->fact.dpi = 96;
    UINT dx = 96, dy = 96;
    if (SUCCEEDED(GetDpiForMonitor(hmon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
        info->fact.dpi = dx;
    }
    info->fact.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) ? 1u : 0u;
    ctx->count++;
    return TRUE;
}

static int enumerate_monitors(FbMonInfo *out, int cap) {
    MonEnumCtx ctx;
    ctx.out = out;
    ctx.cap = cap;
    ctx.count = 0;
    if (!EnumDisplayMonitors(NULL, NULL, fb_monitor_enum_proc, (LPARAM)(uintptr_t)&ctx)) {
        return ctx.count;
    }
    return ctx.count;
}

static void pack_monitor_facts(const FbMonitorFact *facts, int count, int32_t *out) {
    for (int i = 0; i < count; i++) {
        const FbMonitorFact *f = &facts[i];
        int32_t *p = out + i * 10;
        p[0] = (int32_t)(f->id & 0xFFFFu);
        p[1] = (int32_t)((f->id >> 16) & 0xFFFFu);
        p[2] = (int32_t)((f->id >> 32) & 0xFFFFu);
        p[3] = (int32_t)((f->id >> 48) & 0xFFFFu);
        p[4] = f->left;
        p[5] = f->top;
        p[6] = (int32_t)f->width;
        p[7] = (int32_t)f->height;
        p[8] = (int32_t)f->dpi;
        p[9] = (int32_t)f->primary;
    }
}

// Returns selected input indices in stable order, or a negative error code
// after writing the Blood-formatted error message into msg.
static int select_monitors_blood(const FbMonInfo *mons, int count, uint32_t kind, uint32_t index,
                                 uint64_t *selected, int selected_cap,
                                 uint8_t *msg, size_t msg_cap) {
    if (count <= 0) {
        fb_err_set(msg, msg_cap, "no monitors found");
        return -1;
    }
    FbMonitorFact facts[FB_MAX_TARGETS];
    int n = count > FB_MAX_TARGETS ? FB_MAX_TARGETS : count;
    for (int i = 0; i < n; i++) {
        facts[i] = mons[i].fact;
    }
    int32_t packed[FB_MAX_TARGETS * 10];
    pack_monitor_facts(facts, n, packed);
    if (msg && msg_cap > 0) {
        msg[0] = 0;
    }
    return frame_blood_monitor_select((uint64_t)n, (uint64_t)(uintptr_t)packed,
                                      (uint64_t)kind, (uint64_t)index,
                                      (uint64_t)(uintptr_t)selected, (uint64_t)selected_cap,
                                      (uint64_t)(uintptr_t)msg, (uint64_t)msg_cap);
}

static void targets_to_facts(FbMonitorFact *out, int *count) {
    int n = 0;
    for (int i = 0; i < g_target_count && i < FB_MAX_TARGETS; i++) {
        FbTarget *t = &g_targets[i];
        if (!t->active) {
            continue;
        }
        out[n].id = t->id;
        out[n].left = t->left;
        out[n].top = t->top;
        out[n].width = t->width;
        out[n].height = t->height;
        out[n].dpi = t->dpi;
        out[n].primary = (uint32_t)(t->primary ? 1 : 0);
        n++;
    }
    *count = n;
}

static int layout_diff_blood(const FbMonitorFact *old_f, int old_count,
                             const FbMonitorFact *new_f, int new_count,
                             uint64_t *removed, int *removed_count,
                             uint64_t *changed, int *changed_count,
                             uint64_t *added, int *added_count) {
    int32_t old_packed[FB_MAX_TARGETS * 10];
    int32_t new_packed[FB_MAX_TARGETS * 10];
    pack_monitor_facts(old_f, old_count, old_packed);
    pack_monitor_facts(new_f, new_count, new_packed);
    uint64_t counts[3] = { 0, 0, 0 };
    if (!frame_blood_monitor_diff((uint64_t)old_count, (uint64_t)(uintptr_t)old_packed,
                                  (uint64_t)new_count, (uint64_t)(uintptr_t)new_packed,
                                  (uint64_t)(uintptr_t)removed, (uint64_t)(uintptr_t)changed,
                                  (uint64_t)(uintptr_t)added, (uint64_t)(uintptr_t)counts)) {
        return 0;
    }
    *removed_count = (int)counts[0];
    *changed_count = (int)counts[1];
    *added_count = (int)counts[2];
    return 1;
}

static int dimensions_ok_bounds(uint32_t w, uint32_t h);

static FbImageSize *image_size_find(uint32_t w, uint32_t h) {
    for (int i = 0; i < FB_MAX_TARGETS; i++) {
        if (g_image_sizes[i].used && g_image_sizes[i].w == w && g_image_sizes[i].h == h) {
            return &g_image_sizes[i];
        }
    }
    return NULL;
}

static void image_sizes_prune(void) {
    for (int i = 0; i < FB_MAX_TARGETS; i++) {
        FbImageSize *s = &g_image_sizes[i];
        if (!s->used) {
            continue;
        }
        int needed = 0;
        for (int j = 0; j < g_target_count; j++) {
            FbTarget *t = &g_targets[j];
            if (t->active && t->width == s->w && t->height == s->h) {
                needed = 1;
                break;
            }
        }
        if (!needed) {
            if (s->bgra) {
                HeapFree(GetProcessHeap(), 0, s->bgra);
            }
            memset(s, 0, sizeof(*s));
        }
    }
}

static int image_size_get(uint32_t w, uint32_t h, FbImageSize **out,
                          uint8_t *err, size_t err_len) {
    FbImageSize *found = image_size_find(w, h);
    if (found) {
        *out = found;
        return 1;
    }
    if (!dimensions_ok_bounds(w, h)) {
        fb_err_set(err, err_len, "monitor dimensions exceed the image limit");
        return 0;
    }
    FbImageSize *slot = NULL;
    for (int i = 0; i < FB_MAX_TARGETS; i++) {
        if (!g_image_sizes[i].used) {
            slot = &g_image_sizes[i];
            break;
        }
    }
    if (!slot) {
        fb_err_set(err, err_len, "too many distinct monitor sizes");
        return 0;
    }
    size_t bytes = (size_t)w * (size_t)h * 4;
    uint8_t *bgra = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, bytes);
    if (!bgra) {
        fb_err_set(err, err_len, "could not allocate the scaled image");
        return 0;
    }
    int64_t scaled = frame_blood_image_scale(
        (uint64_t)(uintptr_t)g_image_rgba, (uint64_t)g_image_len,
        (uint64_t)g_image_w, (uint64_t)g_image_h, (uint64_t)w, (uint64_t)h,
        (uint64_t)(uintptr_t)bgra, (uint64_t)bytes);
    if (scaled != (int64_t)bytes) {
        HeapFree(GetProcessHeap(), 0, bgra);
        fb_err_set(err, err_len, "could not scale the image for the monitor size");
        return 0;
    }
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
        uint8_t r = bgra[i * 4 + 0];
        bgra[i * 4 + 0] = bgra[i * 4 + 2];
        bgra[i * 4 + 2] = r;
        bgra[i * 4 + 3] = 255;
    }
    slot->w = w;
    slot->h = h;
    slot->bgra = bgra;
    slot->len = bytes;
    slot->used = 1;
    *out = slot;
    return 1;
}

static FbTarget *target_by_id(uint64_t id) {
    for (int i = 0; i < g_target_count; i++) {
        if (g_targets[i].active && g_targets[i].id == id) {
            return &g_targets[i];
        }
    }
    return NULL;
}

static int free_picture_slot(void) {
    int used[FB_MAX_TARGETS];
    memset(used, 0, sizeof(used));
    for (int i = 0; i < g_target_count; i++) {
        if (g_targets[i].active && g_targets[i].picture_slot >= 0 &&
            g_targets[i].picture_slot < FB_MAX_TARGETS) {
            used[g_targets[i].picture_slot] = 1;
        }
    }
    for (int i = 0; i < FB_MAX_TARGETS; i++) {
        if (!used[i]) {
            return i;
        }
    }
    return -1;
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

static int dimensions_ok_bounds(uint32_t w, uint32_t h) {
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

static HWND primary_target_hwnd(void) {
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

static int host_video_sync_targets(void) {
    if (g_video_player != FB_PLAYER_MF) {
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

static int host_video_resume(int pause_mode, uint8_t *err, size_t err_len) {
    if (g_video_player == FB_PLAYER_MPV) {
        int paused = pause_mode != FB_PAUSE_MODE_PLAYING ? 1 : 0;
        return fb_mpv_resume(primary_target_hwnd(), paused, err, err_len);
    }
    if (g_video_player == FB_PLAYER_MF) {
        if (g_video_released) {
            return 1;
        }
        if (!host_video_sync_targets()) {
            fb_err_set(err, err_len, "no monitor targets to resume");
            return 0;
        }
        int start_paused = pause_mode != FB_PAUSE_MODE_PLAYING ? 1 : 0;
        return fb_mf_resume(start_paused, err, err_len);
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
        (void)host_video_sync_targets();
        if (!fb_mf_resume(0, g_video_error, sizeof(g_video_error))) {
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
    int battery = fb_pause_query_battery() != 0;
    HWND own[FB_MAX_TARGETS];
    int own_n = own_windows(own, FB_MAX_TARGETS);
    int all_covered = g_target_count > 0;
    int present_changed = 0;
    for (int i = 0; i < g_target_count; i++) {
        FbTarget *t = &g_targets[i];
        if (!t->active) {
            continue;
        }
        int covered_now = (locked || battery) ? 1 : 0;
        if (!covered_now) {
            covered_now = fb_pause_scan_cover(t->hmon, own, own_n) > 0 ? 1 : 0;
        }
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
    if (present_changed && g_video_player == FB_PLAYER_MF) {
        (void)host_video_sync_targets();
    }
    uint64_t prev_mode = g_pause_state[0];
    int32_t action = frame_blood_pause_step((uint64_t)(all_covered ? 1u : 0u), 0, 0, 0, dt,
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
static void layout_update_tick(void);

static void schedule_layout_update(void) {
    g_layout_dirty = 1;
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_DISPLAY_TIMER_ID);
        SetTimer(g_observer, FB_DISPLAY_TIMER_ID, FB_LAYOUT_DEBOUNCE_MS, NULL);
    }
}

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
            if (wp == (WPARAM)FB_DISPLAY_TIMER_ID) {
                if (g_layout_dirty) {
                    g_layout_dirty = 0;
                    layout_update_tick();
                }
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
static HWND create_top_level_window(const FbTarget *t, int visible) {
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
static int attach_window(HWND hwnd, const FbTarget *t, HWND parent, HWND insert_after,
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

static int find_old_target(FbTarget *old, int old_count, uint64_t id) {
    for (int i = 0; i < old_count; i++) {
        if (old[i].active && old[i].id == id) {
            return i;
        }
    }
    return -1;
}

static int create_target_window(FbTarget *t, int visible, uint8_t *err, size_t err_len) {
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

static void destroy_target_window(FbTarget *t) {
    if (t->hwnd && IsWindow(t->hwnd)) {
        DestroyWindow(t->hwnd);
    }
    t->hwnd = NULL;
}

static int picture_upload_target(FbTarget *t, uint8_t *err, size_t err_len) {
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

static int apply_selected_layout(const FbMonInfo *mons, int mon_count, const uint64_t *selected,
                                 int sel_count, int initial, uint8_t *err, size_t err_len) {
    if (sel_count <= 0 || sel_count > FB_MAX_TARGETS) {
        fb_err_set(err, err_len, "no monitors selected");
        return 0;
    }
    FbTarget old_targets[FB_MAX_TARGETS];
    int old_count = g_target_count;
    memcpy(old_targets, g_targets, sizeof(old_targets));
    FbMonitorFact old_facts[FB_MAX_TARGETS];
    FbMonitorFact new_facts[FB_MAX_TARGETS];
    int old_fact_count = 0;
    if (!initial) {
        targets_to_facts(old_facts, &old_fact_count);
    }
    for (int i = 0; i < sel_count; i++) {
        const FbMonitorFact *f = &mons[selected[i]].fact;
        new_facts[i] = *f;
    }
    uint64_t diff_removed[FB_MAX_TARGETS];
    uint64_t diff_changed[FB_MAX_TARGETS];
    uint64_t diff_added[FB_MAX_TARGETS];
    int n_removed = 0, n_changed = 0, n_added = 0;
    if (!initial && old_fact_count > 0) {
        if (!layout_diff_blood(old_facts, old_fact_count, new_facts, sel_count,
                               diff_removed, &n_removed, diff_changed, &n_changed,
                               diff_added, &n_added)) {
            fb_err_set(err, err_len, "could not diff the monitor layout");
            return 0;
        }
    }
    FbTarget next[FB_MAX_TARGETS];
    memset(next, 0, sizeof(next));
    int is_new[FB_MAX_TARGETS];
    int size_changed[FB_MAX_TARGETS];
    int rect_changed[FB_MAX_TARGETS];
    int picture_used[FB_MAX_TARGETS];
    memset(picture_used, 0, sizeof(picture_used));
    for (int i = 0; i < sel_count; i++) {
        uint64_t id = new_facts[i].id;
        int oi = find_old_target(old_targets, old_count, id);
        FbMonitorFact m = new_facts[i];
        if (oi >= 0) {
            next[i] = old_targets[oi];
            next[i].active = 1;
            int old_w = (int)next[i].width;
            int old_h = (int)next[i].height;
            int old_left = next[i].left;
            int old_top = next[i].top;
            uint32_t old_dpi = next[i].dpi;
            next[i].hmon = mons[selected[i]].hmon;
            next[i].id = m.id;
            next[i].left = m.left;
            next[i].top = m.top;
            next[i].width = m.width;
            next[i].height = m.height;
            next[i].dpi = m.dpi;
            next[i].primary = m.primary != 0;
            is_new[i] = 0;
            size_changed[i] = (old_w != (int)m.width || old_h != (int)m.height) ? 1 : 0;
            rect_changed[i] = (old_left != m.left || old_top != m.top ||
                               old_w != (int)m.width || old_h != (int)m.height ||
                               old_dpi != m.dpi) ? 1 : 0;
            if (next[i].picture_slot >= 0 && next[i].picture_slot < FB_MAX_TARGETS) {
                picture_used[next[i].picture_slot] = 1;
            }
        } else {
            memset(&next[i], 0, sizeof(next[i]));
            next[i].active = 1;
            next[i].hmon = mons[selected[i]].hmon;
            next[i].id = m.id;
            next[i].left = m.left;
            next[i].top = m.top;
            next[i].width = m.width;
            next[i].height = m.height;
            next[i].dpi = m.dpi;
            next[i].primary = m.primary != 0;
            next[i].picture_slot = -1;
            next[i].present = 1;
            is_new[i] = 1;
            size_changed[i] = 1;
            rect_changed[i] = 1;
        }
    }
    // Release surfaces of removed targets before a new target can reuse their slot.
    if (g_host_kind == FB_HOST_PICTURE) {
        for (int j = 0; j < old_count; j++) {
            FbTarget *ot = &old_targets[j];
            if (!ot->active) {
                continue;
            }
            if (find_old_target(next, sel_count, ot->id) < 0) {
                fb_picture_detach(ot->picture_slot);
            }
        }
    }
    // Allocate free picture slots to new targets without disturbing kept slots.
    for (int i = 0; i < sel_count; i++) {
        if (next[i].picture_slot >= 0) {
            continue;
        }
        int slot = -1;
        for (int s = 0; s < FB_MAX_TARGETS; s++) {
            if (!picture_used[s]) {
                slot = s;
                break;
            }
        }
        if (slot < 0) {
            fb_err_set(err, err_len, "too many monitor targets for pictures");
            return 0;
        }
        picture_used[slot] = 1;
        next[i].picture_slot = slot;
    }

    int mpv_suspended = 0;
    int layout_changes_video_window = 0;
    if (!initial) {
        for (int i = 0; i < sel_count; i++) {
            if (is_new[i] || rect_changed[i]) {
                layout_changes_video_window = 1;
            }
        }
        if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MPV &&
            layout_changes_video_window) {
            (void)fb_mpv_suspend();
            mpv_suspended = 1;
        }
    }

    int created[FB_MAX_TARGETS];
    memset(created, 0, sizeof(created));
    for (int i = 0; i < sel_count; i++) {
        int hwnd_ok = next[i].hwnd && IsWindow(next[i].hwnd) ? 1 : 0;
        if (!hwnd_ok) {
            int visible = 0;
            if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MPV &&
                next[i].primary) {
                visible = 1;
            }
            if (!create_target_window(&next[i], visible, err, err_len)) {
                for (int k = 0; k < i; k++) {
                    if (created[k]) {
                        destroy_target_window(&next[k]);
                    }
                }
                return 0;
            }
            created[i] = 1;
        } else if (rect_changed[i]) {
            int visible = 0;
            if (g_host_kind == FB_HOST_VIDEO) {
                if (g_video_player == FB_PLAYER_MPV && next[i].primary) {
                    visible = 1;
                } else if (g_video_player == FB_PLAYER_MF && g_content_ready && !g_video_released) {
                    visible = 1;
                }
            } else if (g_host_kind == FB_HOST_PICTURE && g_content_ready) {
                visible = 1;
            }
            if (!attach_window(next[i].hwnd, &next[i], g_parent, g_insert_after, visible)) {
                fb_err_set_win32(err, err_len, "SetParent/SetWindowPos", GetLastError());
                return 0;
            }
        }
    }

    if (g_host_kind == FB_HOST_PICTURE) {
        for (int i = 0; i < sel_count; i++) {
            if (initial || is_new[i] || size_changed[i]) {
                if (!picture_upload_target(&next[i], err, err_len)) {
                    for (int k = 0; k < sel_count; k++) {
                        if (created[k]) {
                            destroy_target_window(&next[k]);
                        }
                    }
                    return 0;
                }
            }
        }
    }

    // Commit the new target list before the video player is pointed at it.
    memcpy(g_targets, next, sizeof(g_targets));
    g_target_count = sel_count;

    // Destroy targets removed by the diff and free their picture slots.
    for (int j = 0; j < old_count; j++) {
        FbTarget *ot = &old_targets[j];
        if (!ot->active) {
            continue;
        }
        if (find_old_target(g_targets, sel_count, ot->id) >= 0) {
            continue;
        }
        if (!(g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MF)) {
            destroy_target_window(ot);
        }
    }
    if (g_host_kind == FB_HOST_PICTURE) {
        image_sizes_prune();
    }

    if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MF) {
        if (!host_video_sync_targets()) {
            fb_err_set(err, err_len, "could not update the Media Foundation targets");
            return 0;
        }
        if (!initial && g_content_ready) {
            (void)fb_mf_wait_targets(1000);
        }
        for (int j = 0; j < old_count; j++) {
            FbTarget *ot = &old_targets[j];
            if (!ot->active) {
                continue;
            }
            if (find_old_target(g_targets, sel_count, ot->id) >= 0) {
                continue;
            }
            destroy_target_window(ot);
        }
    }
    if (mpv_suspended) {
        int paused = g_pause_state[0] != FB_PAUSE_MODE_PLAYING ? 1 : 0;
        if (!fb_mpv_resume(primary_target_hwnd(), paused, err, err_len)) {
            return 0;
        }
    }

    if (!initial) {
        int show = 1;
        if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MF) {
            show = (g_content_ready && !g_video_released) ? 1 : 0;
        }
        if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MPV) {
            show = 1;
        }
        if (show) {
            for (int i = 0; i < g_target_count; i++) {
                if (g_targets[i].active && g_targets[i].hwnd) {
                    show_window(g_targets[i].hwnd, g_insert_after);
                }
            }
        } else if (g_host_kind == FB_HOST_VIDEO && g_video_released) {
            for (int i = 0; i < g_target_count; i++) {
                if (g_targets[i].active && g_targets[i].hwnd) {
                    ShowWindow(g_targets[i].hwnd, SW_HIDE);
                }
            }
        }
    }
    return 1;
}

static int validate_monitor_selection(uint8_t *err, size_t err_len) {
    FbMonInfo mons[FB_MAX_TARGETS];
    int mon_count = enumerate_monitors(mons, FB_MAX_TARGETS);
    if (mon_count <= 0) {
        fb_err_set(err, err_len, "no monitors found");
        return 0;
    }
    uint64_t selected[FB_MAX_TARGETS];
    uint8_t sel_msg[512];
    memset(sel_msg, 0, sizeof(sel_msg));
    int sel_count = select_monitors_blood(mons, mon_count, g_monitor_kind, g_monitor_index,
                                          selected, FB_MAX_TARGETS, sel_msg, sizeof(sel_msg));
    if (sel_count <= 0) {
        fb_err_set(err, err_len, (const char *)sel_msg);
        return 0;
    }
    return 1;
}

static int enumerate_select_and_apply(int initial, uint8_t *err, size_t err_len) {
    FbMonInfo mons[FB_MAX_TARGETS];
    int mon_count = enumerate_monitors(mons, FB_MAX_TARGETS);
    if (mon_count <= 0) {
        if (initial) {
            fb_err_set(err, err_len, "no monitors found");
            return 0;
        }
        return 1; // transient loss of all monitors (sleep): keep the old layout
    }
    uint64_t selected[FB_MAX_TARGETS];
    uint8_t sel_msg[512];
    memset(sel_msg, 0, sizeof(sel_msg));
    int sel_count = select_monitors_blood(mons, mon_count, g_monitor_kind, g_monitor_index,
                                          selected, FB_MAX_TARGETS, sel_msg, sizeof(sel_msg));
    if (sel_count <= 0) {
        if (initial) {
            fb_err_set(err, err_len, (const char *)sel_msg);
            return 0;
        }
        return 1;
    }
    if (!initial && g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MPV) {
        // libmpv stays on the primary monitor; pick it from all monitors.
        if (sel_count > 1 && !g_fallback_note_printed) {
            (void)fprintf(stderr, "frame-blood: libmpv fallback runs on the primary monitor only\n");
            fflush(stderr);
            g_fallback_note_printed = 1;
        }
        int primary_idx = -1;
        for (int i = 0; i < mon_count; i++) {
            if (mons[i].fact.primary) {
                primary_idx = i;
                break;
            }
        }
        if (primary_idx >= 0) {
            selected[0] = (uint64_t)primary_idx;
            sel_count = 1;
        }
    } else if (initial && g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MPV) {
        if (sel_count > 1 && !g_fallback_note_printed) {
            (void)fprintf(stderr, "frame-blood: libmpv fallback runs on the primary monitor only\n");
            fflush(stderr);
            g_fallback_note_printed = 1;
        }
        int primary_idx = -1;
        for (int i = 0; i < mon_count; i++) {
            if (mons[i].fact.primary) {
                primary_idx = i;
                break;
            }
        }
        if (primary_idx >= 0) {
            selected[0] = (uint64_t)primary_idx;
            sel_count = 1;
        }
    }
    return apply_selected_layout(mons, mon_count, selected, sel_count, initial, err, err_len);
}

static void layout_update_tick(void) {
    if (g_host_kind == FB_HOST_NONE || g_target_count <= 0) {
        return;
    }
    if (!g_parent || !IsWindow(g_parent)) {
        HWND p = NULL, ins = NULL;
        if (!resolve_target(0, &p, &ins)) {
            return;
        }
        g_parent = p;
        g_insert_after = ins;
    }
    uint8_t err[256];
    memset(err, 0, sizeof(err));
    (void)enumerate_select_and_apply(0, err, sizeof(err));
}

static void stop_recovery(void) {
    g_recovering = 0;
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_RESTART_TIMER_ID);
    }
}

static void image_sizes_free(void) {
    for (int i = 0; i < FB_MAX_TARGETS; i++) {
        if (g_image_sizes[i].bgra) {
            HeapFree(GetProcessHeap(), 0, g_image_sizes[i].bgra);
        }
        memset(&g_image_sizes[i], 0, sizeof(g_image_sizes[i]));
    }
    g_image_rgba = NULL;
    g_image_len = 0;
    g_image_w = 0;
    g_image_h = 0;
}

static void destroy_all_target_windows(int detach_picture) {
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
    } else if (g_host_kind == FB_HOST_VIDEO) {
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
    HWND parent = NULL;
    HWND insert = NULL;
    // Recovery only probes; it never sends 0x052C or sleeps, so it stays fast.
    if (resolve_target(0, &parent, &insert)) {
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
            } else if (g_host_kind == FB_HOST_VIDEO) {
                host_video_suspend();
            }
            g_content_ready = 0;
            int ok = 1;
            for (int i = 0; i < g_target_count; i++) {
                FbTarget *t = &g_targets[i];
                if (!t->active) {
                    continue;
                }
                int visible = 0;
                if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MPV && t->primary) {
                    visible = 1;
                }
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
            } else if (g_host_kind == FB_HOST_VIDEO) {
                if (g_video_player == FB_PLAYER_MF) {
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
            int visible = 0;
            if (g_host_kind == FB_HOST_PICTURE) {
                visible = g_content_ready ? 1 : 0;
            } else if (g_host_kind == FB_HOST_VIDEO) {
                if (g_video_player == FB_PLAYER_MPV) {
                    visible = 1;
                } else if (g_video_player == FB_PLAYER_MF && g_content_ready && !g_video_released) {
                    visible = 1;
                }
            }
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
        } else if (g_host_kind == FB_HOST_VIDEO) {
            int show = 1;
            if (g_video_player == FB_PLAYER_MF) {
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
        DestroyWindow(g_observer);
    }
    g_observer = NULL;
    g_recovering = 0;
    g_layout_dirty = 0;
    // Destroy the player / detach the surfaces before their windows go away.
    if (g_host_kind == FB_HOST_PICTURE) {
        fb_picture_destroy_all();
        image_sizes_free();
    } else if (g_host_kind == FB_HOST_VIDEO) {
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
    g_parent = NULL;
    g_layout_dirty = 0;
    g_fallback_note_printed = 0;
    memset(g_targets, 0, sizeof(g_targets));
    g_target_count = 0;
    image_sizes_free();
    video_params_free();
}

static int fallback_to_mpv_primary(int requested_multi, uint8_t *err, size_t err_len) {
    FbMonInfo mons[FB_MAX_TARGETS];
    int mon_count = enumerate_monitors(mons, FB_MAX_TARGETS);
    int primary_idx = -1;
    for (int i = 0; i < mon_count; i++) {
        if (mons[i].fact.primary) {
            primary_idx = i;
            break;
        }
    }
    if (primary_idx < 0 && mon_count > 0) {
        primary_idx = 0;
    }
    if (primary_idx < 0) {
        fb_err_set(err, err_len, "no monitor for the libmpv fallback");
        return 0;
    }
    if (requested_multi && !g_fallback_note_printed) {
        (void)fprintf(stderr, "frame-blood: libmpv fallback runs on the primary monitor only\n");
        fflush(stderr);
        g_fallback_note_printed = 1;
    }
    destroy_all_target_windows(0);
    FbTarget t;
    memset(&t, 0, sizeof(t));
    t.active = 1;
    t.hmon = mons[primary_idx].hmon;
    t.id = mons[primary_idx].fact.id;
    t.left = mons[primary_idx].fact.left;
    t.top = mons[primary_idx].fact.top;
    t.width = mons[primary_idx].fact.width;
    t.height = mons[primary_idx].fact.height;
    t.dpi = mons[primary_idx].fact.dpi;
    t.primary = mons[primary_idx].fact.primary != 0;
    t.picture_slot = -1;
    t.present = 1;
    g_targets[0] = t;
    g_target_count = 1;
    g_video_player = FB_PLAYER_MPV;
    if (!create_target_window(&g_targets[0], 1, err, err_len)) {
        g_target_count = 0;
        g_video_player = FB_PLAYER_NONE;
        return 0;
    }
    return 1;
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
        show_all_targets(1);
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
        show_all_targets(0);
        if (g_pause_state[0] == FB_PAUSE_MODE_PLAYING || g_video_resume_pending) {
            g_video_resume_pending = 0;
            g_video_released = 0;
            (void)host_video_sync_targets();
            if (!fb_mf_resume(0, err, err_len)) {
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
            int requested_multi = g_target_count > 1 ? 1 : 0;
            if (!fallback_to_mpv_primary(requested_multi, err, err_len)) {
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

static int host_setup_common(FbHostKind kind, uint8_t *err, size_t err_len) {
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
    if (!validate_monitor_selection(err, err_len)) {
        return -1;
    }
    if (!host_setup_common(FB_HOST_PICTURE, err, err_len)) {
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
    g_parent = parent;
    g_insert_after = insert_after;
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
    show_all_targets(1);

    int failed = run_host_loop(err, err_len);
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
    if (!validate_monitor_selection(err, err_len)) {
        cleanup_all();
        return -1;
    }
    if (!host_setup_common(FB_HOST_VIDEO, err, err_len)) {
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
    g_parent = parent;
    g_insert_after = insert_after;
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
    if (backend == 1) {
        if (!fb_mf_open_start(g_video_path, g_video_path_len, err, err_len)) {
            cleanup_all();
            return -1;
        }
    } else {
        HWND primary = primary_target_hwnd();
        if (!fb_mpv_open(primary, g_video_path, g_video_path_len, g_video_volume,
                         g_video_sound, err, err_len)) {
            cleanup_all();
            return -1;
        }
        g_content_ready = 1;
        show_all_targets(1);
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
