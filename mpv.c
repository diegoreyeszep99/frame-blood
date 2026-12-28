// SPDX-License-Identifier: GPL-3.0-only
// Ported from frame-rust crates/video/src/{mpv_ffi,player}.rs (v3.5.0 commit 01f5067)
// and docs/research/libmpv-windows-design.md.
// Copyright (C) frame-rust contributors; modified for frame-blood.
//
// Loads libmpv-2.dll from the executable's own directory on demand and keeps one
// player attached to our wallpaper window through wid. All functions are called on
// the UI thread; the wakeup callback only posts a message and never calls libmpv.

#include "fb_internal.h"
#include <stdio.h>
#include <string.h>

#ifndef LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR
#define LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR 0x00000100u
#endif
#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800u
#endif

#define FB_DLL_SEARCH_FLAGS (LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32)

#define FB_MPV_FORMAT_FLAG 3
#define FB_MPV_FORMAT_INT64 4
#define FB_MPV_FORMAT_DOUBLE 5

#define FB_MPV_EVENT_NONE 0
#define FB_MPV_EVENT_END_FILE 7
#define FB_MPV_EVENT_FILE_LOADED 8
#define FB_MPV_END_FILE_REASON_ERROR 4
#define FB_MPV_END_FILE_REASON_REDIRECT 5

typedef struct FbMpvEvent {
    int32_t event_id;
    int32_t error;
    uint64_t reply_userdata;
    void *data;
} FbMpvEvent;

typedef struct FbMpvEventEndFile {
    int32_t reason;
    int32_t error;
    int64_t playlist_entry_id;
    int64_t playlist_insert_id;
    int32_t playlist_insert_num_entries;
} FbMpvEventEndFile;

typedef unsigned long (*FbMpvApiVersionFn)(void);
typedef void *(*FbMpvCreateFn)(void);
typedef int (*FbMpvInitializeFn)(void *);
typedef void (*FbMpvTerminateDestroyFn)(void *);
typedef int (*FbMpvSetOptionStringFn)(void *, const char *, const char *);
typedef int (*FbMpvSetOptionFn)(void *, const char *, int, void *);
typedef int (*FbMpvSetPropertyFn)(void *, const char *, int, void *);
typedef int (*FbMpvGetPropertyFn)(void *, const char *, int, void *);
typedef int (*FbMpvCommandFn)(void *, const char **);
typedef FbMpvEvent *(*FbMpvWaitEventFn)(void *, double);
typedef const char *(*FbMpvErrorStringFn)(int);
typedef void (*FbMpvFreeFn)(void *);
typedef void (*FbMpvWakeupCallback)(void *);
typedef void (*FbMpvSetWakeupFn)(void *, FbMpvWakeupCallback, void *);

typedef struct FbMpvApi {
    FbMpvApiVersionFn client_api_version;
    FbMpvCreateFn create;
    FbMpvInitializeFn initialize;
    FbMpvTerminateDestroyFn terminate_destroy;
    FbMpvSetOptionStringFn set_option_string;
    FbMpvSetOptionFn set_option;
    FbMpvSetPropertyFn set_property;
    FbMpvGetPropertyFn get_property;
    FbMpvCommandFn command;
    FbMpvWaitEventFn wait_event;
    FbMpvErrorStringFn error_string;
    FbMpvFreeFn free_fn;
    FbMpvSetWakeupFn set_wakeup_callback;
} FbMpvApi;

typedef struct FbVideoState {
    void *handle;
    char *path;
    size_t path_len;
    uint32_t volume;
    int sound;
    int file_loaded;
} FbVideoState;

static FbMpvApi g_mpv;
static HMODULE g_mpv_module;
static int g_mpv_ready;
static FbVideoState g_video;
static DWORD g_ui_thread;
static double g_resume_pos;
static double g_pending_seek;
static wchar_t g_mpv_override[32768];

HMODULE fb_load_dll_module(const wchar_t *path, uint8_t *err, size_t err_len) {
    HMODULE module = LoadLibraryExW(path, NULL, FB_DLL_SEARCH_FLAGS);
    if (!module) {
        fb_err_set(err, err_len,
                   "cannot load libmpv-2.dll from the executable directory; "
                   "see README.md for where to get it and its SHA-256");
    }
    return module;
}

static void append_mpv_code(uint8_t *err, size_t cap, size_t *at, int rc) {
    if (g_mpv.error_string) {
        const char *message = g_mpv.error_string(rc);
        if (message && *message) {
            fb_err_append(err, cap, at, ": ");
            fb_err_append(err, cap, at, message);
        }
    }
    fb_err_append(err, cap, at, " (mpv error ");
    fb_err_append_i32(err, cap, at, rc);
    fb_err_append(err, cap, at, ")");
}

static void set_call_failure(uint8_t *err, size_t cap, const char *call, int rc) {
    size_t at = 0;
    fb_err_clear(err, cap);
    fb_err_append(err, cap, &at, call);
    fb_err_append(err, cap, &at, " failed");
    append_mpv_code(err, cap, &at, rc);
}

static void set_option_failure(uint8_t *err, size_t cap, const char *name, int rc) {
    size_t at = 0;
    fb_err_clear(err, cap);
    fb_err_append(err, cap, &at, "mpv option '");
    fb_err_append(err, cap, &at, name);
    fb_err_append(err, cap, &at, "' failed");
    append_mpv_code(err, cap, &at, rc);
}

static int mpv_build_dll_path(wchar_t *path, uint8_t *err, size_t err_len) {
    if (g_mpv_override[0] != 0) {
        size_t n = 0;
        while (g_mpv_override[n] != 0 && n + 1 < 32768u) {
            path[n] = g_mpv_override[n];
            n++;
        }
        path[n] = 0;
        return 1;
    }
    DWORD len = GetModuleFileNameW(NULL, path, 32768);
    if (len == 0 || len >= 32768) {
        fb_err_set_win32(err, err_len, "GetModuleFileNameW", GetLastError());
        return 0;
    }
    DWORD cut = len;
    while (cut > 0 && path[cut - 1] != L'\\' && path[cut - 1] != L'/') {
        cut--;
    }
    const wchar_t *dll_name = L"libmpv-2.dll";
    size_t name_chars = sizeof(L"libmpv-2.dll") / sizeof(wchar_t);
    if ((size_t)cut + name_chars > 32768u) {
        fb_err_set(err, err_len, "the libmpv-2.dll path is too long");
        return 0;
    }
    for (size_t i = 0; i < name_chars; i++) {
        path[(size_t)cut + i] = dll_name[i];
    }
    return 1;
}

// Presence check without loading: Media Foundation must not load libmpv when
// it can play the file.
int fb_mpv_dll_present(void) {
    if (g_mpv_ready || g_mpv_module) {
        return 1;
    }
    wchar_t path[32768];
    if (!mpv_build_dll_path(path, NULL, 0)) {
        return 0;
    }
    return GetFileAttributesW(path) != INVALID_FILE_ATTRIBUTES ? 1 : 0;
}

static int fb_mpv_check_dll(uint8_t *err, size_t err_len) {
    if (g_mpv_ready) {
        return 1;
    }
    if (!g_mpv_module) {
        wchar_t path[32768];
        if (!mpv_build_dll_path(path, err, err_len)) {
            return 0;
        }
        g_mpv_module = fb_load_dll_module(path, err, err_len);
        if (!g_mpv_module) {
            return 0;
        }
    }

    HMODULE module = g_mpv_module;
    const char *missing = NULL;
#define FB_LOAD_PROC(field, type, name) \
    do { \
        g_mpv.field = (type)GetProcAddress(module, name); \
        if (!g_mpv.field) { \
            missing = name; \
            goto missing_symbol; \
        } \
    } while (0)

    FB_LOAD_PROC(client_api_version, FbMpvApiVersionFn, "mpv_client_api_version");
    FB_LOAD_PROC(create, FbMpvCreateFn, "mpv_create");
    FB_LOAD_PROC(initialize, FbMpvInitializeFn, "mpv_initialize");
    FB_LOAD_PROC(terminate_destroy, FbMpvTerminateDestroyFn, "mpv_terminate_destroy");
    FB_LOAD_PROC(set_option_string, FbMpvSetOptionStringFn, "mpv_set_option_string");
    FB_LOAD_PROC(set_option, FbMpvSetOptionFn, "mpv_set_option");
    FB_LOAD_PROC(set_property, FbMpvSetPropertyFn, "mpv_set_property");
    FB_LOAD_PROC(get_property, FbMpvGetPropertyFn, "mpv_get_property");
    FB_LOAD_PROC(command, FbMpvCommandFn, "mpv_command");
    FB_LOAD_PROC(wait_event, FbMpvWaitEventFn, "mpv_wait_event");
    FB_LOAD_PROC(error_string, FbMpvErrorStringFn, "mpv_error_string");
    FB_LOAD_PROC(free_fn, FbMpvFreeFn, "mpv_free");
    FB_LOAD_PROC(set_wakeup_callback, FbMpvSetWakeupFn, "mpv_set_wakeup_callback");
#undef FB_LOAD_PROC

    {
        unsigned long version = g_mpv.client_api_version();
        unsigned long major = version >> 16;
        unsigned long minor = version & 0xFFFFu;
        if (major != 2) {
            size_t at = 0;
            fb_err_clear(err, err_len);
            fb_err_append(err, err_len, &at, "unsupported libmpv-2.dll API version ");
            fb_err_append_u32(err, err_len, &at, major);
            fb_err_append(err, err_len, &at, ".");
            fb_err_append_u32(err, err_len, &at, minor);
            fb_err_append(err, err_len, &at, " (need 2.x); see README.md");
            FreeLibrary(module);
            g_mpv_module = NULL;
            memset(&g_mpv, 0, sizeof(g_mpv));
            return 0;
        }
    }
    g_mpv_ready = 1;
    return 1;

missing_symbol: {
    size_t at = 0;
    fb_err_clear(err, err_len);
    fb_err_append(err, err_len, &at, "libmpv-2.dll is missing required symbol '");
    fb_err_append(err, err_len, &at, missing ? missing : "?");
    fb_err_append(err, err_len, &at, "'; see README.md");
    FreeLibrary(module);
    g_mpv_module = NULL;
    memset(&g_mpv, 0, sizeof(g_mpv));
    return 0;
}
}

// No libmpv calls are allowed in this callback; it only wakes the UI message loop.
static void fb_mpv_wakeup(void *userdata) {
    (void)userdata;
    DWORD tid = g_ui_thread;
    if (tid != 0) {
        (void)PostThreadMessageW(tid, FB_WM_MPV_WAKE, 0, 0);
    }
}

static int set_required_option(void *handle, const char *name, const char *value,
                               uint8_t *err, size_t err_len) {
    int rc = g_mpv.set_option_string(handle, name, value);
    if (rc < 0) {
        set_option_failure(err, err_len, name, rc);
        return 0;
    }
    return 1;
}

static void set_optional_option(void *handle, const char *name, const char *value) {
    (void)g_mpv.set_option_string(handle, name, value);
}

typedef struct FbOption {
    const char *name;
    const char *value;
} FbOption;

// Untrusted file hardening: no user config, scripts, ytdl, OSC/OSD, terminal,
// input, subtitle/cover-art autoload, or non-file protocols.
static const FbOption FB_SECURITY_OPTIONS[] = {
    { "config", "no" },
    { "load-scripts", "no" },
    { "ytdl", "no" },
    { "osc", "no" },
    { "osd-level", "0" },
    { "terminal", "no" },
    { "input-terminal", "no" },
    { "input-default-bindings", "no" },
    { "input-vo-keyboard", "no" },
    { "input-cursor", "no" },
    { "cursor-autohide", "no" },
    { "sub", "no" },
    { "sub-auto", "no" },
    { "audio-display", "no" },
    { "cover-art-auto", "no" },
    { "audio-file-auto", "no" },
    { "access-references", "no" },
    { "ordered-chapters", "no" },
    { "demuxer-lavf-o", "protocol_whitelist=file" },
    { "stream-lavf-o", "protocol_whitelist=file" },
};

// Proven upstream playback backend (GpuNextD3d11Copy: d3d11va-zero-copy=no avoids
// decoder padding lines; d3d11-flip and fill scaling as upstream).
static const FbOption FB_PLAYBACK_OPTIONS[] = {
    { "keep-open", "yes" },
    { "image-display-duration", "inf" },
    { "idle", "yes" },
    { "stop-screensaver", "no" },
    { "loop-file", "inf" },
    { "keepaspect", "yes" },
    { "panscan", "1.0" },
    { "video-unscaled", "no" },
    { "vo", "gpu-next" },
    { "gpu-api", "d3d11" },
    { "hwdec", "d3d11va" },
    { "d3d11va-zero-copy", "no" },
    { "d3d11-flip", "yes" },
    { "hwdec-codecs", "all" },
    // Measured on t3_1440p60.mp4 (2560x1440 60 fps), 3 x 40 s hidden-window runs:
    // hwdec-extra-frames=0 + swapchain-depth=1 cut VRAM 228 -> 181 MB and private/WS
    // by ~11-17 / ~8-16 MB at 40 s vs the old options, with 0 dropped frames and looping intact.
    { "hwdec-extra-frames", "0" },
    { "swapchain-depth", "1" },
};

static const FbOption FB_TUNING_OPTIONS[] = {
    { "interpolation", "no" },
    { "cache", "no" },
    { "demuxer-max-bytes", "8MiB" },
    { "demuxer-max-back-bytes", "2MiB" },
    { "hr-seek", "no" },
    { "deband", "no" },
    { "scale", "bilinear" },
    { "cscale", "bilinear" },
    { "dscale", "bilinear" },
    { "dither-depth", "no" },
};

static int start_player(HWND hwnd, double start_pos, int start_paused, uint8_t *err, size_t err_len) {
    if (!g_mpv_ready) {
        fb_err_set(err, err_len, "libmpv is not loaded");
        return 0;
    }
    void *handle = g_mpv.create();
    if (!handle) {
        fb_err_set(err, err_len, "mpv_create failed");
        return 0;
    }
    int ok = 0;
    int wake_set = 0;
    int64_t wid = (int64_t)(intptr_t)hwnd;
    int rc = g_mpv.set_option(handle, "wid", FB_MPV_FORMAT_INT64, &wid);
    if (rc < 0) {
        set_option_failure(err, err_len, "wid", rc);
        goto done;
    }
    for (size_t i = 0; i < sizeof(FB_SECURITY_OPTIONS) / sizeof(FB_SECURITY_OPTIONS[0]); i++) {
        if (!set_required_option(handle, FB_SECURITY_OPTIONS[i].name,
                                 FB_SECURITY_OPTIONS[i].value, err, err_len)) {
            goto done;
        }
    }
    for (size_t i = 0; i < sizeof(FB_PLAYBACK_OPTIONS) / sizeof(FB_PLAYBACK_OPTIONS[0]); i++) {
        if (!set_required_option(handle, FB_PLAYBACK_OPTIONS[i].name,
                                 FB_PLAYBACK_OPTIONS[i].value, err, err_len)) {
            goto done;
        }
    }
    for (size_t i = 0; i < sizeof(FB_TUNING_OPTIONS) / sizeof(FB_TUNING_OPTIONS[0]); i++) {
        set_optional_option(handle, FB_TUNING_OPTIONS[i].name, FB_TUNING_OPTIONS[i].value);
    }
    if (!set_required_option(handle, "mute", g_video.sound ? "no" : "yes", err, err_len)) {
        goto done;
    }
    g_pending_seek = start_pos > 0.0 ? start_pos : 0.0;
    if (start_paused) {
        if (!set_required_option(handle, "pause", "yes", err, err_len)) {
            goto done;
        }
    }
    rc = g_mpv.initialize(handle);
    if (rc < 0) {
        set_call_failure(err, err_len, "mpv_initialize", rc);
        goto done;
    }
    double volume = (double)g_video.volume;
    rc = g_mpv.set_property(handle, "volume", FB_MPV_FORMAT_DOUBLE, &volume);
    if (rc < 0) {
        set_call_failure(err, err_len, "mpv_set_property(volume)", rc);
        goto done;
    }
    g_ui_thread = GetCurrentThreadId();
    g_mpv.set_wakeup_callback(handle, fb_mpv_wakeup, NULL);
    wake_set = 1;
    g_video.handle = handle;
    const char *argv[4];
    argv[0] = "loadfile";
    argv[1] = g_video.path;
    argv[2] = "replace";
    argv[3] = NULL;
    rc = g_mpv.command(handle, argv);
    if (rc < 0) {
        set_call_failure(err, err_len, "mpv_command(loadfile)", rc);
        g_video.handle = NULL;
        goto done;
    }
    g_video.file_loaded = 0;
    ok = 1;

done:
    if (!ok && handle) {
        if (wake_set) {
            g_mpv.set_wakeup_callback(handle, NULL, NULL);
        }
        g_mpv.terminate_destroy(handle);
        if (g_video.handle == handle) {
            g_video.handle = NULL;
        }
        g_ui_thread = 0;
    }
    return ok;
}

int fb_mpv_open(HWND hwnd, const uint8_t *path, size_t path_len, uint32_t volume, int sound,
                  uint8_t *err, size_t err_len) {
    fb_mpv_close();
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "missing video path");
        return 0;
    }
    if (path_len > 32760) {
        fb_err_set(err, err_len, "video path is too long");
        return 0;
    }
    for (size_t i = 0; i < path_len; i++) {
        if (path[i] == 0) {
            fb_err_set(err, err_len, "video path contains a NUL byte");
            return 0;
        }
    }
    if (volume > 100) {
        fb_err_set(err, err_len, "invalid volume");
        return 0;
    }
    if (!fb_mpv_check_dll(err, err_len)) {
        return 0;
    }
    char *copy = (char *)HeapAlloc(GetProcessHeap(), 0, path_len + 1);
    if (!copy) {
        fb_err_set(err, err_len, "could not allocate the video path");
        return 0;
    }
    for (size_t i = 0; i < path_len; i++) {
        copy[i] = (char)path[i];
    }
    copy[path_len] = 0;
    g_video.path = copy;
    g_video.path_len = path_len;
    g_video.volume = volume;
    g_video.sound = sound ? 1 : 0;
    if (!start_player(hwnd, 0.0, 0, err, err_len)) {
        fb_mpv_close();
        return 0;
    }
    return 1;
}

void fb_mpv_detach(void) {
    if (g_video.handle) {
        void *handle = g_video.handle;
        g_video.handle = NULL;
        if (g_mpv_ready) {
            g_mpv.set_wakeup_callback(handle, NULL, NULL);
            g_mpv.terminate_destroy(handle);
        }
    }
    g_video.file_loaded = 0;
    g_ui_thread = 0;
}

void fb_mpv_close(void) {
    fb_mpv_detach();
    if (g_video.path) {
        HeapFree(GetProcessHeap(), 0, g_video.path);
        g_video.path = NULL;
    }
    g_video.path_len = 0;
    g_video.volume = 0;
    g_video.sound = 0;
    g_resume_pos = 0.0;
    g_pending_seek = 0.0;
}

int fb_mpv_drain(uint8_t *err, size_t err_len) {
    if (!g_mpv_ready || !g_video.handle) {
        return 0;
    }
    for (;;) {
        FbMpvEvent *ev = g_mpv.wait_event(g_video.handle, 0.0);
        if (!ev || ev->event_id == FB_MPV_EVENT_NONE) {
            break;
        }
        if (ev->event_id == FB_MPV_EVENT_FILE_LOADED) {
            g_video.file_loaded = 1;
            if (g_pending_seek > 0.0) {
                char seek_buf[64];
                snprintf(seek_buf, sizeof(seek_buf), "%.3f", g_pending_seek);
                g_pending_seek = 0.0;
                const char *argv[4];
                argv[0] = "seek";
                argv[1] = seek_buf;
                argv[2] = "absolute+exact";
                argv[3] = NULL;
                (void)g_mpv.command(g_video.handle, argv);
            }
        } else if (ev->event_id == FB_MPV_EVENT_END_FILE) {
            if (!ev->data) {
                fb_err_set(err, err_len, "video playback failed: missing end-file details");
                return -1;
            }
            FbMpvEventEndFile *end = (FbMpvEventEndFile *)ev->data;
            if (end->reason == FB_MPV_END_FILE_REASON_ERROR) {
                size_t at = 0;
                fb_err_clear(err, err_len);
                fb_err_append(err, err_len, &at, "video playback failed");
                append_mpv_code(err, err_len, &at, end->error);
                return -1;
            }
            if (end->reason == FB_MPV_END_FILE_REASON_REDIRECT) {
                fb_err_set(err, err_len,
                           "video playback failed: playlist redirect is not allowed");
                return -1;
            }
        }
    }
    return 0;
}

int fb_mpv_get_flag(const char *name, int *out) {
    if (!g_mpv_ready || !g_video.handle || !name || !out) {
        return -1;
    }
    int value = 0;
    if (g_mpv.get_property(g_video.handle, name, FB_MPV_FORMAT_FLAG, &value) < 0) {
        return -1;
    }
    *out = value != 0;
    return 0;
}

int fb_mpv_get_i64(const char *name, int64_t *out) {
    if (!g_mpv_ready || !g_video.handle || !name || !out) {
        return -1;
    }
    int64_t value = 0;
    if (g_mpv.get_property(g_video.handle, name, FB_MPV_FORMAT_INT64, &value) < 0) {
        return -1;
    }
    *out = value;
    return 0;
}

int fb_mpv_get_double(const char *name, double *out) {
    if (!g_mpv_ready || !g_video.handle || !name || !out) {
        return -1;
    }
    double value = 0.0;
    if (g_mpv.get_property(g_video.handle, name, FB_MPV_FORMAT_DOUBLE, &value) < 0) {
        return -1;
    }
    *out = value;
    return 0;
}

// Pause support: freeze the running player without unloading it. Releasing
// libmpv leaked ~120 MB per cycle on Windows, so the player stays loaded.
int fb_mpv_set_paused(int paused) {
    if (!g_mpv_ready || !g_video.handle) {
        return -1;
    }
    int flag = paused ? 1 : 0;
    return g_mpv.set_property(g_video.handle, "pause", FB_MPV_FORMAT_FLAG, &flag) < 0 ? -1 : 0;
}

// Explorer recovery: remember the position before detaching the old player,
// then build a new one at that position (paused when the host was paused).
int fb_mpv_suspend(void) {
    if (!g_video.handle) {
        return 0;
    }
    double pos = 0.0;
    if (fb_mpv_get_double("time-pos", &pos) == 0 && pos >= 0.0) {
        g_resume_pos = pos;
    }
    fb_mpv_detach();
    return 1;
}

int fb_mpv_resume(HWND hwnd, int paused, uint8_t *err, size_t err_len) {
    if (!g_video.path) {
        fb_err_set(err, err_len, "no video to resume");
        return 0;
    }
    if (g_video.handle) {
        return fb_mpv_set_paused(paused) == 0;
    }
    if (!fb_mpv_check_dll(err, err_len)) {
        return 0;
    }
    return start_player(hwnd, g_resume_pos, paused, err, err_len);
}

int fb_mpv_use_dll(const wchar_t *path, uint8_t *err, size_t err_len) {
    if (!path || path[0] == 0) {
        fb_err_set(err, err_len, "missing test libmpv path");
        return 0;
    }
    if (g_mpv_ready) {
        return 1;
    }
    size_t n = 0;
    while (path[n] != 0 && n + 1 < 32768u) {
        g_mpv_override[n] = path[n];
        n++;
    }
    g_mpv_override[n] = 0;
    return fb_mpv_check_dll(err, err_len);
}
