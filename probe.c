// SPDX-License-Identifier: GPL-3.0-only
// Test-only entry points kept out of the production hosting path: they exercise
// composition and libmpv playback on a hidden, unparented top-level window of our
// own. Success here never proves visibility on the user's desktop.

#include "host_internal.h"
#include "manager_protocol.h"
#include <objbase.h>
#include <psapi.h>
#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

static HWND probe_create_window(const wchar_t *cls, DWORD extra_ex, uint32_t w, uint32_t h,
                                uint8_t *err, size_t err_len) {
    HINSTANCE hinst = GetModuleHandleW(NULL);
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = hinst;
    wc.lpszClassName = cls;
    if (!RegisterClassW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        fb_err_set_win32(err, err_len, "RegisterClassW", GetLastError());
        return NULL;
    }
    DWORD ex = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | extra_ex;
    DWORD style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    HWND hwnd = CreateWindowExW(ex, cls, L"frame-blood-probe", style, 0, 0, (int)w, (int)h,
                                NULL, NULL, hinst, NULL);
    if (!hwnd) {
        fb_err_set_win32(err, err_len, "CreateWindowExW", GetLastError());
        UnregisterClassW(cls, hinst);
        return NULL;
    }
    return hwnd;
}

static void probe_destroy_window(HWND hwnd, const wchar_t *cls) {
    if (hwnd) {
        DestroyWindow(hwnd);
    }
    UnregisterClassW(cls, GetModuleHandleW(NULL));
}

int32_t fb_test_composition(const uint8_t *pixels, size_t pixels_len, uint32_t w, uint32_t h,
                            uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    if (!pixels || pixels_len == 0) {
        fb_err_set(err, err_len, "missing image pixels");
        return -1;
    }
    if (w == 0 || h == 0 || w > FB_MAX_DIMENSION || h > FB_MAX_DIMENSION) {
        fb_err_set(err, err_len, "invalid image dimensions");
        return -1;
    }
    uint64_t count = (uint64_t)w * (uint64_t)h;
    if (count > FB_MAX_PIXELS || count > (uint64_t)(SIZE_MAX / 4) ||
        pixels_len < (size_t)(count * 4)) {
        fb_err_set(err, err_len, "pixel buffer is smaller than the image");
        return -1;
    }
    const wchar_t *cls = L"FrameBloodProbeComp";
    HWND hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, w, h, err, err_len);
    if (!hwnd) {
        return -1;
    }
    int ok = fb_picture_create(0, hwnd, pixels, w, h, err, err_len);
    fb_picture_destroy_all();
    probe_destroy_window(hwnd, cls);
    return ok ? 0 : -1;
}

int32_t fb_test_missing_dll(uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    wchar_t path[32768];
    DWORD len = GetModuleFileNameW(NULL, path, 32768);
    if (len == 0 || len >= 32768) {
        fb_err_set_win32(err, err_len, "GetModuleFileNameW", GetLastError());
        return -1;
    }
    DWORD cut = len;
    while (cut > 0 && path[cut - 1] != L'\\' && path[cut - 1] != L'/') {
        cut--;
    }
    const wchar_t *tail = L"__missing_frame_blood__\\libmpv-2.dll";
    size_t tail_chars = sizeof(L"__missing_frame_blood__\\libmpv-2.dll") / sizeof(wchar_t);
    if ((size_t)cut + tail_chars > 32768u) {
        fb_err_set(err, err_len, "probe path is too long");
        return -1;
    }
    for (size_t i = 0; i < tail_chars; i++) {
        path[(size_t)cut + i] = tail[i];
    }
    HMODULE module = fb_load_dll_module(path, err, err_len);
    if (!module) {
        return -1;
    }
    FreeLibrary(module);
    fb_err_set(err, err_len, "libmpv-2.dll was unexpectedly present next to the test binary");
    return -1;
}

int32_t fb_test_video(const uint8_t *path, size_t path_len, uint32_t run_ms,
                      uint8_t *report, size_t report_len, uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "missing test video path");
        return -1;
    }
    if (run_ms == 0 || run_ms > 60000) {
        fb_err_set(err, err_len, "invalid test duration");
        return -1;
    }
    const wchar_t *cls = L"FrameBloodProbeVideo";
    HWND hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, 160, 90, err, err_len);
    if (!hwnd) {
        return -1;
    }
    if (!fb_mpv_open(hwnd, path, path_len, 50, 0, err, err_len)) {
        probe_destroy_window(hwnd, cls);
        return -1;
    }

    uint64_t start = GetTickCount64();
    int frame_seen = 0;
    int wraps = 0;
    int have_prev = 0;
    int failed = 0;
    double prev_pos = 0.0;
    while (GetTickCount64() - start < (uint64_t)run_ms) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message == FB_WM_MPV_WAKE) {
                if (fb_mpv_drain(err, err_len) != 0) {
                    failed = 1;
                    break;
                }
            } else {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (failed) {
            break;
        }
        if (fb_mpv_drain(err, err_len) != 0) {
            failed = 1;
            break;
        }
        int configured = 0;
        int64_t width = 0;
        if (fb_mpv_get_flag("vo-configured", &configured) == 0 && configured &&
            fb_mpv_get_i64("video-params/w", &width) == 0 && width > 0) {
            frame_seen = 1;
        }
        double position = 0.0;
        if (fb_mpv_get_double("time-pos", &position) == 0) {
            if (have_prev && position + 0.05 < prev_pos) {
                wraps++;
            }
            prev_pos = position;
            have_prev = 1;
        }
        Sleep(10);
    }
    if (!failed && fb_mpv_drain(err, err_len) != 0) {
        failed = 1;
    }

    int configured = 0;
    int eof = 0;
    int64_t video_w = 0;
    int64_t video_h = 0;
    double duration = 0.0;
    (void)fb_mpv_get_flag("vo-configured", &configured);
    (void)fb_mpv_get_flag("eof-reached", &eof);
    (void)fb_mpv_get_i64("video-params/w", &video_w);
    (void)fb_mpv_get_i64("video-params/h", &video_h);
    (void)fb_mpv_get_double("duration", &duration);

    int ok = !failed && frame_seen && configured && video_w > 0 && video_h > 0 &&
             !eof && wraps >= 1 && duration > 0.0;
    if (!failed && !ok) {
        size_t at = 0;
        fb_err_clear(err, err_len);
        fb_err_append(err, err_len, &at, "video probe failed: frame_seen=");
        fb_err_append(err, err_len, &at, frame_seen ? "yes" : "no");
        fb_err_append(err, err_len, &at, " vo_configured=");
        fb_err_append(err, err_len, &at, configured ? "yes" : "no");
        fb_err_append(err, err_len, &at, " eof=");
        fb_err_append(err, err_len, &at, eof ? "yes" : "no");
        fb_err_append(err, err_len, &at, " wraps=");
        fb_err_append_u32(err, err_len, &at, (unsigned long)wraps);
        fb_err_append(err, err_len, &at, " duration_ms=");
        fb_err_append_u32(err, err_len, &at, (unsigned long)(duration * 1000.0 + 0.5));
    }
    if (ok && report && report_len > 0) {
        size_t at = 0;
        fb_err_append(report, report_len, &at, "decoded=yes width=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)video_w);
        fb_err_append(report, report_len, &at, " height=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)video_h);
        fb_err_append(report, report_len, &at, " duration_ms=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)(duration * 1000.0 + 0.5));
        fb_err_append(report, report_len, &at, " wraps=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)wraps);
    }
    fb_mpv_close();
    probe_destroy_window(hwnd, cls);
    return ok ? 0 : -1;
}

static int probe_pause_load_dll(uint8_t *err, size_t err_len) {
    wchar_t path[32768];
    DWORD n = GetFullPathNameW(L"libmpv-2.dll", 32768, path, NULL);
    if (n == 0 || n >= 32768 || GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        DWORD len = GetModuleFileNameW(NULL, path, 32768);
        if (len == 0 || len >= 32768) {
            fb_err_set_win32(err, err_len, "GetModuleFileNameW", GetLastError());
            return 0;
        }
        DWORD cut = len;
        while (cut > 0 && path[cut - 1] != L'\\' && path[cut - 1] != L'/') {
            cut--;
        }
        const wchar_t *name = L"libmpv-2.dll";
        size_t chars = sizeof(L"libmpv-2.dll") / sizeof(wchar_t);
        if ((size_t)cut + chars > 32768u) {
            fb_err_set(err, err_len, "the libmpv-2.dll path is too long");
            return 0;
        }
        for (size_t i = 0; i < chars; i++) {
            path[(size_t)cut + i] = name[i];
        }
    }
    return fb_mpv_use_dll(path, err, err_len);
}

static size_t probe_private_bytes(void) {
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof(pmc));
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc))) {
        return 0;
    }
    return (size_t)pmc.PrivateUsage;
}

static int probe_pump_events(uint8_t *err, size_t err_len) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == FB_WM_MPV_WAKE) {
            if (fb_mpv_drain(err, err_len) != 0) {
                return 0;
            }
        } else {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return fb_mpv_drain(err, err_len) == 0;
}

static int probe_pump_ms(uint32_t ms, uint8_t *err, size_t err_len) {
    uint64_t start = GetTickCount64();
    while (GetTickCount64() - start < (uint64_t)ms) {
        if (!probe_pump_events(err, err_len)) {
            return 0;
        }
        Sleep(2);
    }
    return 1;
}

static int probe_first_frame_ready(void) {
    int configured = 0;
    int64_t width = 0;
    if (fb_mpv_get_flag("vo-configured", &configured) != 0 || !configured) {
        return 0;
    }
    return fb_mpv_get_i64("video-params/w", &width) == 0 && width > 0;
}

static int probe_wait_first_frame(uint32_t timeout_ms, uint64_t *elapsed_ms,
                                  uint8_t *err, size_t err_len) {
    uint64_t start = GetTickCount64();
    for (;;) {
        if (!probe_pump_events(err, err_len)) {
            return 0;
        }
        if (probe_first_frame_ready()) {
            if (elapsed_ms) {
                *elapsed_ms = GetTickCount64() - start;
            }
            return 1;
        }
        if (GetTickCount64() - start >= (uint64_t)timeout_ms) {
            fb_err_set(err, err_len, "timed out waiting for the first video frame");
            return 0;
        }
        Sleep(1);
    }
}

static void probe_report_append_ms(uint8_t *report, size_t report_len, size_t *at, const char *label, double secs) {
    fb_err_append(report, report_len, at, label);
    fb_err_append_u32(report, report_len, at, (unsigned long)(secs * 1000.0 + 0.5));
}

typedef struct ProbeVideoEvents {
    int ready_count;
    int start_failed_count;
    int error_count;
    int released_count;
    int stale_ignored;
} ProbeVideoEvents;

static int probe_pump_video(ProbeVideoEvents *ev, uint8_t *err, size_t err_len) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        if (msg.message == FB_WM_MPV_WAKE) {
            if (fb_mpv_drain(err, err_len) != 0) {
                return 0;
            }
        } else if (msg.message == FB_WM_VIDEO_EVENT) {
            UINT event = (UINT)msg.wParam;
            if (event != FB_VIDEO_EVENT_HOST_ERROR) {
                uint32_t generation = (uint32_t)msg.lParam;
                if (generation == 0 || generation != fb_mf_generation()) {
                    if (ev) {
                        ev->stale_ignored++;
                    }
                    continue;
                }
                if (ev) {
                    if (event == FB_VIDEO_EVENT_READY) {
                        ev->ready_count++;
                    } else if (event == FB_VIDEO_EVENT_START_FAILED) {
                        ev->start_failed_count++;
                    } else if (event == FB_VIDEO_EVENT_ERROR) {
                        ev->error_count++;
                    } else if (event == FB_VIDEO_EVENT_RELEASED) {
                        ev->released_count++;
                    }
                }
            }
        } else {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return fb_mpv_drain(err, err_len) == 0;
}

static int probe_pump_video_ms(uint32_t ms, ProbeVideoEvents *ev, uint8_t *err, size_t err_len) {
    uint64_t start = GetTickCount64();
    while (GetTickCount64() - start < (uint64_t)ms) {
        if (!probe_pump_video(ev, err, err_len)) {
            return 0;
        }
        Sleep(1);
    }
    return 1;
}

static int probe_mf_set_single(HWND hwnd, uint32_t w, uint32_t h) {
    FbMfTargetSpec spec;
    memset(&spec, 0, sizeof(spec));
    spec.id = 1;
    spec.hwnd = hwnd;
    spec.width = w;
    spec.height = h;
    spec.present = 1;
    return fb_mf_set_targets(&spec, 1);
}

static int probe_mf_start_single(HWND hwnd, const uint8_t *path, size_t path_len,
                                 uint32_t w, uint32_t h, uint8_t *err, size_t err_len) {
    if (!probe_mf_set_single(hwnd, w, h)) {
        fb_err_set(err, err_len, "could not set the Media Foundation target");
        return 0;
    }
    return fb_mf_open_start(path, path_len, err, err_len);
}

static int probe_mf_resume_single(HWND hwnd, uint32_t w, uint32_t h, int paused,
                                  uint8_t *err, size_t err_len) {
    if (!probe_mf_set_single(hwnd, w, h)) {
        fb_err_set(err, err_len, "could not set the Media Foundation target");
        return 0;
    }
    return fb_mf_resume(paused, err, err_len);
}

static void probe_append_kv_u32(uint8_t *report, size_t report_len, size_t *at,
                                const char *key, unsigned long value) {
    fb_err_append(report, report_len, at, key);
    fb_err_append_u32(report, report_len, at, value);
}

int32_t fb_test_mf(const uint8_t *path, size_t path_len,
                   uint8_t *report, size_t report_len,
                   uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "missing test video path");
        return -1;
    }
    const wchar_t *cls = L"FrameBloodProbeMf";
    HWND hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, 2560, 1440, err, err_len);
    if (!hwnd) {
        return -1;
    }
    ProbeVideoEvents ev;
    memset(&ev, 0, sizeof(ev));
    int opened = 0;
    int ok = 0;
    uint64_t ready_ms = 0;
    uint64_t release_ms = 0;
    uint64_t resume_ms = 0;
    uint64_t stop_ms = 0;
    size_t release_kb = 0;
    double saved_pts = 0.0;
    double resume_pts = 0.0;
    uint64_t frames = 0;
    uint64_t wraps = 0;
    int recovered = 0;

    if (!probe_mf_start_single(hwnd, path, path_len, 2560, 1440, err, err_len)) {
        goto done;
    }
    opened = 1;
    uint64_t t0 = GetTickCount64();
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        if (ev.ready_count > 0) {
            ready_ms = GetTickCount64() - t0;
            break;
        }
        if (ev.start_failed_count > 0) {
            fb_mf_get_error(err, err_len);
            if (!err || err_len == 0 || err[0] == 0) {
                fb_err_set(err, err_len, "Media Foundation failed to start");
            }
            goto done;
        }
        if (GetTickCount64() - t0 >= 8000) {
            fb_err_set(err, err_len, "timed out waiting for the first Media Foundation frame");
            goto done;
        }
        Sleep(1);
    }

    // Wait for one loop wrap so the end-of-stream loop restart is exercised.
    t0 = GetTickCount64();
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        FbMfStats st;
        fb_mf_get_stats(&st);
        frames = st.frames;
        wraps = (uint64_t)(st.wraps < 0 ? 0 : st.wraps);
        if (st.wraps >= 1) {
            break;
        }
        if (ev.error_count > 0 || ev.start_failed_count > 0) {
            fb_mf_get_error(err, err_len);
            goto done;
        }
        if (GetTickCount64() - t0 >= 25000) {
            fb_err_set(err, err_len, "video did not loop within 25 seconds");
            goto done;
        }
        Sleep(2);
    }

    // Pause stops decoding immediately while the last frame stays presented.
    fb_mf_set_paused(1);
    if (!probe_pump_video_ms(200, &ev, err, err_len)) {
        goto done;
    }
    FbMfStats paused1;
    fb_mf_get_stats(&paused1);
    if (!probe_pump_video_ms(450, &ev, err, err_len)) {
        goto done;
    }
    FbMfStats paused2;
    fb_mf_get_stats(&paused2);
    if (paused1.frames != paused2.frames || paused1.last_pts != paused2.last_pts) {
        fb_err_set(err, err_len, "video advanced while paused");
        goto done;
    }

    // Resume advances again.
    fb_mf_set_paused(0);
    t0 = GetTickCount64();
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        FbMfStats st;
        fb_mf_get_stats(&st);
        if (st.frames > paused2.frames) {
            resume_ms = GetTickCount64() - t0;
            break;
        }
        if (ev.error_count > 0 || ev.start_failed_count > 0) {
            fb_mf_get_error(err, err_len);
            goto done;
        }
        if (GetTickCount64() - t0 >= 3000) {
            fb_err_set(err, err_len, "video did not advance after resume");
            goto done;
        }
        Sleep(1);
    }

    // Pause, release the reader/device, then resume at the saved position.
    fb_mf_set_paused(1);
    if (!probe_pump_video_ms(200, &ev, err, err_len)) {
        goto done;
    }
    FbMfStats before_release;
    fb_mf_get_stats(&before_release);
    saved_pts = before_release.last_pts;
    int released_target = ev.released_count + 1;
    t0 = GetTickCount64();
    if (!fb_mf_release_paused()) {
        fb_err_set(err, err_len, "could not request the paused Media Foundation release");
        goto done;
    }
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        if (ev.released_count >= released_target) {
            release_ms = GetTickCount64() - t0;
            break;
        }
        if (ev.error_count > 0 || ev.start_failed_count > 0) {
            fb_mf_get_error(err, err_len);
            goto done;
        }
        if (GetTickCount64() - t0 >= 4000) {
            fb_err_set(err, err_len, "timed out waiting for Media Foundation release");
            goto done;
        }
        Sleep(1);
    }
    FbMfStats released_stats;
    fb_mf_get_stats(&released_stats);
    if (!released_stats.released || released_stats.running) {
        fb_err_set(err, err_len, "Media Foundation did not release its playback objects");
        goto done;
    }
    saved_pts = fb_mf_saved_position();
    release_kb = probe_private_bytes() / 1024;

    // Released recovery: the window is destroyed and recreated while released,
    // then the player resumes at the saved position on the new window.
    probe_destroy_window(hwnd, cls);
    hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, 2560, 1440, err, err_len);
    if (!hwnd) {
        goto done;
    }
    int ready_target = ev.ready_count + 1;
    t0 = GetTickCount64();
    if (!probe_mf_resume_single(hwnd, 2560, 1440, 0, err, err_len)) {
        goto done;
    }
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        if (ev.ready_count >= ready_target) {
            resume_ms = GetTickCount64() - t0;
            break;
        }
        if (ev.error_count > 0 || ev.start_failed_count > 0) {
            fb_mf_get_error(err, err_len);
            goto done;
        }
        if (GetTickCount64() - t0 >= 6000) {
            fb_err_set(err, err_len, "timed out waiting for Media Foundation to resume");
            goto done;
        }
        Sleep(1);
    }
    FbMfStats resumed_stats;
    fb_mf_get_stats(&resumed_stats);
    resume_pts = resumed_stats.first_pts;
    double delta = resume_pts - saved_pts;
    if (delta < 0.0) {
        delta = -delta;
    }
    if (delta > 0.05) {
        size_t at = 0;
        fb_err_clear(err, err_len);
        fb_err_append(err, err_len, &at, "resumed at a different position: saved_ms=");
        fb_err_append_u32(err, err_len, &at, (unsigned long)(saved_pts * 1000.0 + 0.5));
        fb_err_append(err, err_len, &at, " resumed_ms=");
        fb_err_append_u32(err, err_len, &at, (unsigned long)(resume_pts * 1000.0 + 0.5));
        goto done;
    }

    // Paused recovery: pause, stop (as on window destruction), recreate the
    // window and resume paused; the first frame returns at the saved position
    // and stays frozen until unpaused.
    fb_mf_set_paused(1);
    if (!probe_pump_video_ms(200, &ev, err, err_len)) {
        goto done;
    }
    FbMfStats before_suspend;
    fb_mf_get_stats(&before_suspend);
    double suspend_pts = before_suspend.last_pts;
    fb_mf_stop();
    probe_destroy_window(hwnd, cls);
    hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, 2560, 1440, err, err_len);
    if (!hwnd) {
        goto done;
    }
    int ready_paused_target = ev.ready_count + 1;
    if (!probe_mf_resume_single(hwnd, 2560, 1440, 1, err, err_len)) {
        goto done;
    }
    t0 = GetTickCount64();
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        if (ev.ready_count >= ready_paused_target) {
            break;
        }
        if (ev.error_count > 0 || ev.start_failed_count > 0) {
            fb_mf_get_error(err, err_len);
            goto done;
        }
        if (GetTickCount64() - t0 >= 6000) {
            fb_err_set(err, err_len, "timed out waiting for paused Media Foundation recovery");
            goto done;
        }
        Sleep(1);
    }
    FbMfStats paused_recovered;
    fb_mf_get_stats(&paused_recovered);
    double recovered_delta = paused_recovered.first_pts - suspend_pts;
    if (recovered_delta < 0.0) {
        recovered_delta = -recovered_delta;
    }
    if (recovered_delta > 0.05) {
        fb_err_set(err, err_len, "paused recovery resumed at a different position");
        goto done;
    }
    if (!probe_pump_video_ms(300, &ev, err, err_len)) {
        goto done;
    }
    FbMfStats paused_recovered2;
    fb_mf_get_stats(&paused_recovered2);
    if (paused_recovered2.frames != paused_recovered.frames) {
        fb_err_set(err, err_len, "paused recovery advanced while paused");
        goto done;
    }
    fb_mf_set_paused(0);
    t0 = GetTickCount64();
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        FbMfStats st;
        fb_mf_get_stats(&st);
        if (st.frames > paused_recovered2.frames) {
            break;
        }
        if (GetTickCount64() - t0 >= 3000) {
            fb_err_set(err, err_len, "video did not advance after paused recovery");
            goto done;
        }
        Sleep(1);
    }
    recovered = 1;

    // Stopping while decoding is bounded and joins the playback thread.
    if (!probe_pump_video_ms(250, &ev, err, err_len)) {
        goto done;
    }
    t0 = GetTickCount64();
    fb_mf_stop();
    stop_ms = GetTickCount64() - t0;
    FbMfStats stopped_stats;
    fb_mf_get_stats(&stopped_stats);
    if (stopped_stats.running || stop_ms > 4000) {
        fb_err_set(err, err_len, "Media Foundation stop did not join in bounded time");
        goto done;
    }
    frames = stopped_stats.frames;
    wraps = (uint64_t)(stopped_stats.wraps < 0 ? 0 : stopped_stats.wraps);

    if (report && report_len > 0) {
        size_t at = 0;
        fb_err_append(report, report_len, &at, "mf=ok");
        probe_append_kv_u32(report, report_len, &at, " ready_ms=", (unsigned long)ready_ms);
        probe_append_kv_u32(report, report_len, &at, " loop_frames=", (unsigned long)frames);
        probe_append_kv_u32(report, report_len, &at, " wraps=", (unsigned long)wraps);
        probe_append_kv_u32(report, report_len, &at, " release_ms=", (unsigned long)release_ms);
        probe_append_kv_u32(report, report_len, &at, " release_kb=", (unsigned long)release_kb);
        probe_append_kv_u32(report, report_len, &at, " resume_ms=", (unsigned long)resume_ms);
        probe_append_kv_u32(report, report_len, &at, " stop_ms=", (unsigned long)stop_ms);
        fb_err_append(report, report_len, &at, recovered ? " recovery=yes" : " recovery=no");
    }
    ok = 1;

done:
    if (opened) {
        fb_mf_close();
    }
    if (hwnd) {
        probe_destroy_window(hwnd, cls);
    }
    return ok ? 0 : -1;
}

extern int32_t frame_blood_video_backend(uint64_t gif, uint64_t sound,
                                         uint64_t libmpv_available, uint64_t mf_failed);
extern int32_t frame_blood_backend_message(uint64_t sound, uint64_t out, uint64_t cap);

int32_t fb_test_mf_file(const uint8_t *path, size_t path_len, uint32_t gif_flag,
                        uint8_t *report, size_t report_len,
                        uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "missing test video path");
        return -1;
    }
    const wchar_t *cls = L"FrameBloodProbeMfFile";
    HWND hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, 640, 360, err, err_len);
    if (!hwnd) {
        return -1;
    }
    int mf_started = 0;
    int mf_failed = 0;
    int mf_frames = 0;
    ProbeVideoEvents ev;
    memset(&ev, 0, sizeof(ev));
    uint8_t mf_err[256];
    memset(mf_err, 0, sizeof(mf_err));
    if (probe_mf_start_single(hwnd, path, path_len, 640, 360, err, err_len)) {
        uint64_t t0 = GetTickCount64();
        for (;;) {
            if (!probe_pump_video(&ev, err, err_len)) {
                break;
            }
            FbMfStats st;
            fb_mf_get_stats(&st);
            if (ev.ready_count > 0) {
                mf_started = 1;
                if (probe_pump_video_ms(300, &ev, err, err_len)) {
                    fb_mf_get_stats(&st);
                    mf_frames = (int)st.frames;
                }
                break;
            }
            if (ev.start_failed_count > 0 || ev.error_count > 0) {
                mf_failed = 1;
                fb_mf_get_error(mf_err, sizeof(mf_err));
                break;
            }
            if (GetTickCount64() - t0 >= 4000) {
                mf_failed = 1;
                fb_err_set(mf_err, sizeof(mf_err), "Media Foundation startup timed out");
                break;
            }
            Sleep(1);
        }
        fb_mf_close();
    } else {
        mf_failed = 1;
        size_t n = 0;
        while (n + 1 < sizeof(mf_err) && err && err[n] != 0) {
            mf_err[n] = err[n];
            n++;
        }
        mf_err[n] = 0;
    }

    // The test binary lives outside the repository root, so try the current
    // directory first (the same helper the libmpv pause probe uses).
    uint8_t dll_err[256];
    (void)probe_pause_load_dll(dll_err, sizeof(dll_err));
    uint8_t mpv_err[256];
    memset(mpv_err, 0, sizeof(mpv_err));
    int mpv_present = fb_mpv_dll_present();
    int mpv_opened = 0;
    int mpv_played = 0;
    if (!mf_started && mpv_present) {
        if (fb_mpv_open(hwnd, path, path_len, 50, 0, mpv_err, sizeof(mpv_err))) {
            mpv_opened = 1;
            uint64_t t0 = GetTickCount64();
            while (GetTickCount64() - t0 < 3000) {
                if (!probe_pump_video(&ev, mpv_err, sizeof(mpv_err))) {
                    break;
                }
                int configured = 0;
                int64_t width = 0;
                if (fb_mpv_get_flag("vo-configured", &configured) == 0 && configured &&
                    fb_mpv_get_i64("video-params/w", &width) == 0 && width > 0) {
                    mpv_played = 1;
                    break;
                }
                double pos = 0.0;
                if (fb_mpv_get_double("time-pos", &pos) == 0 && pos >= 0.0) {
                    mpv_played = 1;
                    break;
                }
                Sleep(5);
            }
        }
        fb_mpv_close();
    }

    int backend_start = frame_blood_video_backend(gif_flag ? 1u : 0u, 0u,
                                                 mpv_present ? 1u : 0u, 0u);
    int backend_fallback = frame_blood_video_backend(gif_flag ? 1u : 0u, 0u,
                                                    mpv_present ? 1u : 0u, 1u);
    int backend_no_dll = frame_blood_video_backend(gif_flag ? 1u : 0u, 0u, 0u, 1u);
    uint8_t msg[160];
    memset(msg, 0, sizeof(msg));
    int msg_rc = frame_blood_backend_message(0, (uint64_t)(uintptr_t)msg, sizeof(msg));
    int message_ok = msg_rc != 0 && strstr((const char *)msg, "needs libmpv") != NULL &&
                     strstr((const char *)msg, "README.md") != NULL;
    if (report && report_len > 0) {
        size_t at = 0;
        fb_err_append(report, report_len, &at, "file=clean");
        fb_err_append(report, report_len, &at, mf_started ? " mf=played" : " mf=failed");
        fb_err_append(report, report_len, &at, " mf_frames=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)mf_frames);
        fb_err_append(report, report_len, &at, mf_err[0] ? " mf_err=yes" : " mf_err=no");
        fb_err_append(report, report_len, &at, " mpv_present=");
        fb_err_append(report, report_len, &at, mpv_present ? "yes" : "no");
        fb_err_append(report, report_len, &at, mpv_opened ? " mpv_opened=yes" : " mpv_opened=no");
        fb_err_append(report, report_len, &at, mpv_played ? " mpv_played=yes" : " mpv_played=no");
        fb_err_append(report, report_len, &at, " backend_start=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)backend_start);
        fb_err_append(report, report_len, &at, " backend_fallback=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)backend_fallback);
        fb_err_append(report, report_len, &at, " backend_no_dll=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)backend_no_dll);
        fb_err_append(report, report_len, &at, " mf_failed_clean=");
        fb_err_append(report, report_len, &at, (mf_failed || mf_started) ? "yes" : "no");
        fb_err_append(report, report_len, &at, message_ok ? " message=ok" : " message=bad");
    }
    probe_destroy_window(hwnd, cls);
    return 0;
}

static int probe_utf8_to_wide_path(const uint8_t *path, size_t len, wchar_t *out, size_t cap) {
    if (!path || len == 0 || len > 32760) {
        return 0;
    }
    int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path, (int)len,
                                out, (int)cap);
    if (n <= 0 || (size_t)n >= cap) {
        return 0;
    }
    out[n] = 0;
    return 1;
}

static uint8_t *probe_read_whole_file(const wchar_t *path, size_t *out_len) {
    HANDLE h = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        return NULL;
    }
    LARGE_INTEGER sz;
    if (!GetFileSizeEx(h, &sz) || sz.QuadPart <= 0 || sz.QuadPart > 268435456) {
        CloseHandle(h);
        return NULL;
    }
    size_t len = (size_t)sz.QuadPart;
    uint8_t *buf = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, len);
    if (!buf) {
        CloseHandle(h);
        return NULL;
    }
    size_t at = 0;
    while (at < len) {
        DWORD chunk = (DWORD)((len - at) > 1048576u ? 1048576u : (len - at));
        DWORD got = 0;
        if (!ReadFile(h, buf + at, chunk, &got, NULL) || got == 0) {
            HeapFree(GetProcessHeap(), 0, buf);
            CloseHandle(h);
            return NULL;
        }
        at += got;
    }
    CloseHandle(h);
    *out_len = len;
    return buf;
}

static uint32_t probe_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static int probe_find_stsz(const uint8_t *buf, size_t start, size_t end,
                           size_t *out_off, size_t *out_hdr) {
    size_t i = start;
    while (i + 8 <= end) {
        uint64_t sz = probe_be32(buf + i);
        size_t hdr = 8;
        if (sz == 1) {
            if (i + 16 > end) {
                return 0;
            }
            sz = ((uint64_t)probe_be32(buf + i + 8) << 32) | probe_be32(buf + i + 12);
            hdr = 16;
        } else if (sz == 0) {
            sz = end - i;
        }
        if (sz < hdr || i + sz > end) {
            return 0;
        }
        if (memcmp(buf + i + 4, "stsz", 4) == 0) {
            *out_off = i;
            *out_hdr = hdr;
            return 1;
        }
        static const char *const containers[] = { "moov", "trak", "mdia", "minf", "stbl" };
        for (size_t c = 0; c < sizeof(containers) / sizeof(containers[0]); c++) {
            if (memcmp(buf + i + 4, containers[c], 4) == 0) {
                if (probe_find_stsz(buf, i + hdr, i + (size_t)sz, out_off, out_hdr)) {
                    return 1;
                }
                break;
            }
        }
        i += (size_t)sz;
    }
    return 0;
}

static int probe_make_no_frames_mp4(const uint8_t *clip_path, size_t clip_len,
                                    wchar_t *temp_wide, size_t temp_cap,
                                    uint8_t *temp_utf8, size_t temp_utf8_cap,
                                    size_t *temp_utf8_len, uint8_t *err, size_t err_len) {
    wchar_t clip_wide[32768];
    if (!probe_utf8_to_wide_path(clip_path, clip_len, clip_wide, 32768)) {
        fb_err_set(err, err_len, "invalid clip path for the no-frames fixture");
        return 0;
    }
    size_t len = 0;
    uint8_t *buf = probe_read_whole_file(clip_wide, &len);
    if (!buf) {
        fb_err_set(err, err_len, "could not read the clip to build the no-frames fixture");
        return 0;
    }
    size_t off = 0, hdr = 0;
    if (!probe_find_stsz(buf, 0, len, &off, &hdr) || off + hdr + 12 > len) {
        HeapFree(GetProcessHeap(), 0, buf);
        fb_err_set(err, err_len, "the clip is not an MP4 with an stsz table");
        return 0;
    }
    for (int i = 0; i < 4; i++) {
        buf[off + hdr + 4 + i] = 0;
        buf[off + hdr + 8 + i] = 0;
    }
    wchar_t dir[32768];
    DWORD dlen = GetTempPathW(32768, dir);
    if (dlen == 0 || dlen >= 32768) {
        HeapFree(GetProcessHeap(), 0, buf);
        fb_err_set_win32(err, err_len, "GetTempPathW", GetLastError());
        return 0;
    }
    size_t at = dlen;
    while (at > 0 && dir[at - 1] == L'\\') {
        dir[--at] = 0;
    }
    const wchar_t *prefix = L"\\frame_blood_noframes_";
    size_t plen = sizeof(L"\\frame_blood_noframes_") / sizeof(wchar_t) - 1;
    if (at + plen + 32 > 32768 || at + plen + 32 > temp_cap) {
        HeapFree(GetProcessHeap(), 0, buf);
        fb_err_set(err, err_len, "temporary path is too long");
        return 0;
    }
    for (size_t i = 0; i < plen; i++) {
        dir[at + i] = prefix[i];
    }
    at += plen;
    DWORD pid = GetCurrentProcessId();
    wchar_t digits[16];
    int nd = 0;
    do {
        digits[nd++] = (wchar_t)(L'0' + (pid % 10));
        pid /= 10;
    } while (pid != 0 && nd < 16);
    while (nd > 0) {
        dir[at++] = digits[--nd];
    }
    const wchar_t *suffix = L".mp4";
    for (size_t i = 0; i < 5; i++) {
        dir[at + i] = suffix[i];
    }
    at += 4;
    dir[at] = 0;
    for (size_t i = 0; i <= at && i < temp_cap; i++) {
        temp_wide[i] = dir[i];
    }
    HANDLE h = CreateFileW(temp_wide, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY, NULL);
    if (h == INVALID_HANDLE_VALUE) {
        HeapFree(GetProcessHeap(), 0, buf);
        fb_err_set_win32(err, err_len, "CreateFileW(no-frames)", GetLastError());
        return 0;
    }
    size_t written = 0;
    while (written < len) {
        DWORD chunk = (DWORD)((len - written) > 1048576u ? 1048576u : (len - written));
        DWORD put = 0;
        if (!WriteFile(h, buf + written, chunk, &put, NULL) || put == 0) {
            CloseHandle(h);
            DeleteFileW(temp_wide);
            HeapFree(GetProcessHeap(), 0, buf);
            fb_err_set_win32(err, err_len, "WriteFile(no-frames)", GetLastError());
            return 0;
        }
        written += put;
    }
    CloseHandle(h);
    HeapFree(GetProcessHeap(), 0, buf);
    int un = WideCharToMultiByte(CP_UTF8, 0, temp_wide, -1, (char *)temp_utf8,
                                 (int)temp_utf8_cap, NULL, NULL);
    if (un <= 1) {
        DeleteFileW(temp_wide);
        fb_err_set(err, err_len, "could not convert the no-frames temporary path");
        return 0;
    }
    *temp_utf8_len = (size_t)(un - 1);
    return 1;
}

int32_t fb_test_mf_resume_past_end(const uint8_t *path, size_t path_len,
                                   uint8_t *report, size_t report_len,
                                   uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    const wchar_t *cls = L"FrameBloodProbeMfPastEnd";
    HWND hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, 2560, 1440, err, err_len);
    if (!hwnd) {
        return -1;
    }
    ProbeVideoEvents ev;
    memset(&ev, 0, sizeof(ev));
    int opened = 0;
    int ok = 0;
    if (!probe_mf_start_single(hwnd, path, path_len, 2560, 1440, err, err_len)) {
        goto done;
    }
    opened = 1;
    uint64_t t0 = GetTickCount64();
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        if (ev.ready_count > 0) {
            break;
        }
        if (ev.start_failed_count > 0 || ev.error_count > 0) {
            fb_mf_get_error(err, err_len);
            goto done;
        }
        if (GetTickCount64() - t0 >= 8000) {
            fb_err_set(err, err_len, "timed out waiting for the initial Media Foundation frame");
            goto done;
        }
        Sleep(1);
    }
    if (!probe_pump_video_ms(150, &ev, err, err_len)) {
        goto done;
    }
    fb_mf_stop();
    fb_mf_test_set_saved_position(100000.0);
    int ready_target = ev.ready_count + 1;
    int failed_target = ev.start_failed_count + 1;
    int error_target = ev.error_count + 1;
    uint8_t play_err[256];
    memset(play_err, 0, sizeof(play_err));
    t0 = GetTickCount64();
    if (!probe_mf_resume_single(hwnd, 2560, 1440, 0, play_err, sizeof(play_err))) {
        fb_err_set(err, err_len, (const char *)play_err);
        goto done;
    }
    int outcome = 0; // 1 played, 2 failed
    for (;;) {
        if (!probe_pump_video(&ev, play_err, sizeof(play_err))) {
            break;
        }
        if (ev.ready_count >= ready_target) {
            outcome = 1;
            break;
        }
        if (ev.start_failed_count >= failed_target || ev.error_count >= error_target) {
            outcome = 2;
            break;
        }
        if (GetTickCount64() - t0 >= 5000) {
            fb_err_set(err, err_len, "resume past end did not settle within 5 seconds");
            goto done;
        }
        Sleep(1);
    }
    uint64_t elapsed = GetTickCount64() - t0;
    if (outcome == 1) {
        uint64_t t1 = GetTickCount64();
        FbMfStats st;
        for (;;) {
            fb_mf_get_stats(&st);
            if (st.frames > 0) {
                break;
            }
            if (GetTickCount64() - t1 >= 3000) {
                fb_err_set(err, err_len, "resume past end reported ready but produced no frames");
                goto done;
            }
            Sleep(2);
        }
        if (report && report_len > 0) {
            size_t at = 0;
            fb_err_append(report, report_len, &at, "past_end=played elapsed_ms=");
            fb_err_append_u32(report, report_len, &at, (unsigned long)elapsed);
            fb_err_append(report, report_len, &at, " first_pts_ms=");
            fb_err_append_u32(report, report_len, &at, (unsigned long)(st.first_pts * 1000.0 + 0.5));
            fb_err_append(report, report_len, &at, " past_end_ok=yes");
        }
    } else if (outcome == 2) {
        uint8_t e[256];
        memset(e, 0, sizeof(e));
        fb_mf_get_error(e, sizeof(e));
        if (report && report_len > 0) {
            size_t at = 0;
            fb_err_append(report, report_len, &at, "past_end=failed elapsed_ms=");
            fb_err_append_u32(report, report_len, &at, (unsigned long)elapsed);
            fb_err_append(report, report_len, &at, e[0] ? " err_present=yes" : " err_present=no");
            fb_err_append(report, report_len, &at, " past_end_ok=yes");
        }
    } else {
        fb_err_set(err, err_len, "resume past end got an unexpected wait result");
        goto done;
    }
    ok = 1;

done:
    if (opened) {
        fb_mf_close();
    }
    probe_destroy_window(hwnd, cls);
    return ok ? 0 : -1;
}

int32_t fb_test_mf_no_frames(const uint8_t *path, size_t path_len,
                             uint8_t *report, size_t report_len,
                             uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    wchar_t temp_wide[32768];
    uint8_t temp_utf8[32768];
    size_t temp_len = 0;
    memset(temp_wide, 0, sizeof(temp_wide));
    if (!probe_make_no_frames_mp4(path, path_len, temp_wide, 32768,
                                  temp_utf8, sizeof(temp_utf8), &temp_len, err, err_len)) {
        return -1;
    }
    const wchar_t *cls = L"FrameBloodProbeMfNoFrames";
    HWND hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, 640, 360, err, err_len);
    if (!hwnd) {
        DeleteFileW(temp_wide);
        return -1;
    }
    ProbeVideoEvents ev;
    memset(&ev, 0, sizeof(ev));
    int opened = 0;
    int ok = 0;
    uint8_t thread_err[256];
    memset(thread_err, 0, sizeof(thread_err));
    uint64_t t0 = GetTickCount64();
    if (!probe_mf_start_single(hwnd, temp_utf8, temp_len, 640, 360, err, err_len)) {
        goto done;
    }
    opened = 1;
    for (;;) {
        if (!probe_pump_video(&ev, thread_err, sizeof(thread_err))) {
            break;
        }
        if (ev.start_failed_count > 0) {
            break;
        }
        if (ev.ready_count > 0 || ev.error_count > 0) {
            fb_err_set(err, err_len, "a no-frame file unexpectedly started or raised a runtime error");
            goto done;
        }
        if (GetTickCount64() - t0 >= 5000) {
            fb_err_set(err, err_len, "a no-frame file did not fail within 5 seconds");
            goto done;
        }
        Sleep(1);
    }
    if (ev.start_failed_count == 0) {
        fb_err_set(err, err_len, "a no-frame file did not post a start failure");
        goto done;
    }
    uint64_t elapsed = GetTickCount64() - t0;
    uint8_t mf_err[256];
    memset(mf_err, 0, sizeof(mf_err));
    fb_mf_get_error(mf_err, sizeof(mf_err));
    if (report && report_len > 0) {
        size_t at = 0;
        fb_err_append(report, report_len, &at, "noframes=failed elapsed_ms=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)elapsed);
        fb_err_append(report, report_len, &at, mf_err[0] ? " err_present=yes" : " err_present=no");
        fb_err_append(report, report_len, &at, " fallback_ready=");
        fb_err_append(report, report_len, &at,
                      frame_blood_video_backend(0u, 0u, fb_mpv_dll_present() ? 1u : 0u, 1u) == 2
                          ? "yes" : "no");
    }
    ok = mf_err[0] != 0;

done:
    if (opened) {
        fb_mf_close();
    }
    probe_destroy_window(hwnd, cls);
    DeleteFileW(temp_wide);
    return ok ? 0 : -1;
}

int32_t fb_test_mf_stale(const uint8_t *path, size_t path_len,
                         uint8_t *report, size_t report_len,
                         uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    const wchar_t *cls = L"FrameBloodProbeMfStale";
    HWND hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, 2560, 1440, err, err_len);
    if (!hwnd) {
        return -1;
    }
    ProbeVideoEvents ev;
    memset(&ev, 0, sizeof(ev));
    int opened = 0;
    int ok = 0;
    if (!probe_mf_start_single(hwnd, path, path_len, 2560, 1440, err, err_len)) {
        goto done;
    }
    opened = 1;
    uint64_t t0 = GetTickCount64();
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        if (ev.ready_count > 0) {
            break;
        }
        if (ev.start_failed_count > 0 || ev.error_count > 0) {
            fb_mf_get_error(err, err_len);
            goto done;
        }
        if (GetTickCount64() - t0 >= 8000) {
            fb_err_set(err, err_len, "timed out waiting for Media Foundation ready");
            goto done;
        }
        Sleep(1);
    }
    if (!probe_pump_video_ms(150, &ev, err, err_len)) {
        goto done;
    }
    fb_mf_set_paused(1);
    if (!probe_pump_video_ms(150, &ev, err, err_len)) {
        goto done;
    }
    uint32_t old_generation = fb_mf_generation();
    if (old_generation == 0) {
        fb_err_set(err, err_len, "Media Foundation did not expose a positive generation");
        goto done;
    }
    int failed_before = ev.start_failed_count;
    int error_before = ev.error_count;
    int released_before = ev.released_count;
    if (!fb_mf_release_paused()) {
        fb_err_set(err, err_len, "could not request the paused release for the stale test");
        goto done;
    }
    // Let the old thread post its RELEASED without consuming messages yet.
    t0 = GetTickCount64();
    for (;;) {
        FbMfStats st;
        fb_mf_get_stats(&st);
        if (st.released && !st.running) {
            break;
        }
        if (GetTickCount64() - t0 >= 3000) {
            fb_err_set(err, err_len, "old playback thread did not release before the stale test");
            goto done;
        }
        Sleep(5);
    }
    Sleep(20);
    fb_mf_stop();
    DWORD tid = GetCurrentThreadId();
    (void)PostThreadMessageW(tid, FB_WM_VIDEO_EVENT, FB_VIDEO_EVENT_START_FAILED,
                             (LPARAM)old_generation);
    (void)PostThreadMessageW(tid, FB_WM_VIDEO_EVENT, FB_VIDEO_EVENT_ERROR,
                             (LPARAM)old_generation);
    (void)PostThreadMessageW(tid, FB_WM_VIDEO_EVENT, FB_VIDEO_EVENT_RELEASED,
                             (LPARAM)old_generation);
    int ready_target = ev.ready_count + 1;
    t0 = GetTickCount64();
    if (!probe_mf_resume_single(hwnd, 2560, 1440, 0, err, err_len)) {
        goto done;
    }
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        if (ev.ready_count >= ready_target) {
            break;
        }
        if (ev.start_failed_count > failed_before || ev.error_count > error_before) {
            fb_err_set(err, err_len, "a stale Media Foundation event affected the new thread");
            goto done;
        }
        if (GetTickCount64() - t0 >= 6000) {
            fb_err_set(err, err_len, "new Media Foundation thread did not become ready");
            goto done;
        }
        Sleep(1);
    }
    if (ev.start_failed_count != failed_before || ev.error_count != error_before ||
        ev.released_count != released_before) {
        fb_err_set(err, err_len, "stale Media Foundation events were not all ignored");
        goto done;
    }
    if (ev.stale_ignored < 3) {
        fb_err_set(err, err_len, "the stale events were not observed in the queue");
        goto done;
    }
    if (!probe_pump_video_ms(150, &ev, err, err_len)) {
        goto done;
    }
    FbMfStats st;
    fb_mf_get_stats(&st);
    if (st.frames == 0) {
        fb_err_set(err, err_len, "the restarted Media Foundation thread produced no frames");
        goto done;
    }
    if (report && report_len > 0) {
        size_t at = 0;
        fb_err_append(report, report_len, &at, "stale=ok stale_ignored=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)ev.stale_ignored);
        fb_err_append(report, report_len, &at, " resumed_frames=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)st.frames);
    }
    ok = 1;

done:
    if (opened) {
        fb_mf_close();
    }
    probe_destroy_window(hwnd, cls);
    return ok ? 0 : -1;
}

static int probe_mf_wait_ready(ProbeVideoEvents *ev, int ready_target, int failed_target,
                               int error_target, uint32_t timeout_ms,
                               uint8_t *err, size_t err_len) {
    uint64_t t0 = GetTickCount64();
    for (;;) {
        if (!probe_pump_video(ev, err, err_len)) {
            return 0;
        }
        if (ev->ready_count >= ready_target) {
            return 1;
        }
        if (ev->start_failed_count >= failed_target || ev->error_count >= error_target) {
            fb_mf_get_error(err, err_len);
            return 0;
        }
        if (GetTickCount64() - t0 >= (uint64_t)timeout_ms) {
            fb_err_set(err, err_len, "timed out waiting for Media Foundation ready");
            return 0;
        }
        Sleep(1);
    }
}

static int probe_mf_target_frames(uint64_t id, FbMfTargetStats *out) {
    return fb_mf_get_target_stats(id, out);
}

int32_t fb_test_mf_multi(const uint8_t *path, size_t path_len,
                         uint8_t *report, size_t report_len,
                         uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    const wchar_t *cls1 = L"FrameBloodProbeMfMulti1";
    const wchar_t *cls2 = L"FrameBloodProbeMfMulti2";
    const wchar_t *cls3 = L"FrameBloodProbeMfMulti3";
    HWND hwnd1 = probe_create_window(cls1, WS_EX_NOREDIRECTIONBITMAP, 2560, 1440, err, err_len);
    if (!hwnd1) {
        return -1;
    }
    HWND hwnd2 = probe_create_window(cls2, WS_EX_NOREDIRECTIONBITMAP, 1600, 1200, err, err_len);
    if (!hwnd2) {
        probe_destroy_window(hwnd1, cls1);
        return -1;
    }
    HWND hwnd3 = probe_create_window(cls3, WS_EX_NOREDIRECTIONBITMAP, 1920, 1080, err, err_len);
    if (!hwnd3) {
        probe_destroy_window(hwnd1, cls1);
        probe_destroy_window(hwnd2, cls2);
        return -1;
    }
    ProbeVideoEvents ev;
    memset(&ev, 0, sizeof(ev));
    FbMfTargetSpec specs[2];
    int opened = 0;
    int ok = 0;
    int crop1_ok = 0, crop2_ok = 0;
    int local_failure_ok = 0, pending_ok = 0;
    int covered_ok = 0, rejoin_ok = 0, released_ok = 0, resumed_ok = 0;
    int added_ok = 0, removed_ok = 0, stops_ok = 0;
    uint64_t f1 = 0, f2 = 0, f3 = 0;
    uint64_t t0 = 0;

    memset(specs, 0, sizeof(specs));
    specs[0].id = 1;
    specs[0].hwnd = hwnd1;
    specs[0].width = 2560;
    specs[0].height = 1440;
    specs[0].present = 1;
    specs[1].id = 2;
    specs[1].hwnd = hwnd2;
    specs[1].width = 1600;
    specs[1].height = 1200;
    specs[1].present = 1;
    if (!fb_mf_set_targets(specs, 2)) {
        fb_err_set(err, err_len, "could not set two Media Foundation targets");
        goto done;
    }
    if (!fb_mf_open_start(path, path_len, err, err_len)) {
        goto done;
    }
    opened = 1;
    if (!probe_mf_wait_ready(&ev, 1, 1, 1, 8000, err, err_len)) {
        goto done;
    }
    // Let both targets present a few frames and verify independent crops.
    if (!probe_pump_video_ms(350, &ev, err, err_len)) {
        goto done;
    }
    FbMfTargetStats st1, st2, st3;
    memset(&st1, 0, sizeof(st1));
    memset(&st2, 0, sizeof(st2));
    if (!probe_mf_target_frames(1, &st1) || !probe_mf_target_frames(2, &st2)) {
        fb_err_set(err, err_len, "both Media Foundation targets were not published");
        goto done;
    }
    crop1_ok = st1.src_x == 0 && st1.src_y == 0 && st1.src_w == 2560 && st1.src_h == 1440;
    crop2_ok = st2.src_x == 320 && st2.src_y == 0 && st2.src_w == 1920 && st2.src_h == 1440;
    if (!crop1_ok || !crop2_ok) {
        fb_err_set(err, err_len, "per-monitor cover crop was wrong");
        goto done;
    }
    f1 = st1.frames;
    f2 = st2.frames;
    if (!probe_pump_video_ms(350, &ev, err, err_len)) {
        goto done;
    }
    if (!probe_mf_target_frames(1, &st1) || !probe_mf_target_frames(2, &st2)) {
        goto done;
    }
    if (st1.frames <= f1 || st2.frames <= f2) {
        fb_err_set(err, err_len, "both targets did not advance from one decoder");
        goto done;
    }

    // Inject one output failure: target 2 drops locally while target 1 advances.
    uint64_t f1_before_fail = st1.frames;
    fb_mf_test_fail_target(2, 1);
    if (!probe_pump_video_ms(300, &ev, err, err_len)) {
        goto done;
    }
    memset(&st1, 0, sizeof(st1));
    memset(&st2, 0, sizeof(st2));
    if (!probe_mf_target_frames(1, &st1) || st1.frames <= f1_before_fail ||
        probe_mf_target_frames(2, &st2)) {
        fb_err_set(err, err_len, "one failed output stopped the surviving output");
        goto done;
    }
    uint64_t f1_before_retry = st1.frames;
    if (!fb_mf_set_targets(specs, 2) || !fb_mf_wait_targets(1000)) {
        fb_err_set(err, err_len, "failed output retry target update did not apply");
        goto done;
    }
    t0 = GetTickCount64();
    for (;;) {
        memset(&st1, 0, sizeof(st1));
        memset(&st2, 0, sizeof(st2));
        if (probe_mf_target_frames(1, &st1) && probe_mf_target_frames(2, &st2) &&
            st1.frames > f1_before_retry && st2.frames > 0) {
            break;
        }
        if (GetTickCount64() - t0 >= 3000) {
            fb_err_set(err, err_len, "failed output did not recover on retry");
            goto done;
        }
        if (!probe_pump_video_ms(20, &ev, err, err_len)) {
            goto done;
        }
    }
    local_failure_ok = 1;

    // One covered target stops presenting while the other keeps playing.
    specs[0].present = 0;
    specs[1].present = 1;
    if (!fb_mf_set_targets(specs, 2) || !fb_mf_wait_targets(1000)) {
        fb_err_set(err, err_len, "covered target update did not apply");
        goto done;
    }
    if (!probe_pump_video_ms(200, &ev, err, err_len)) {
        goto done;
    }
    memset(&st1, 0, sizeof(st1));
    memset(&st2, 0, sizeof(st2));
    if (!probe_mf_target_frames(1, &st1) || !probe_mf_target_frames(2, &st2)) {
        goto done;
    }
    uint64_t stopped_f1 = st1.frames;
    uint64_t playing_f2 = st2.frames;
    if (!probe_pump_video_ms(450, &ev, err, err_len)) {
        goto done;
    }
    if (!probe_mf_target_frames(1, &st1) || !probe_mf_target_frames(2, &st2)) {
        goto done;
    }
    covered_ok = st1.frames == stopped_f1 && st2.frames > playing_f2;
    if (!covered_ok) {
        fb_err_set(err, err_len, "covered target presented or playing target stopped");
        goto done;
    }
    // Uncover it: it rejoins at the current frame.
    specs[0].present = 1;
    specs[1].present = 1;
    if (!fb_mf_set_targets(specs, 2) || !fb_mf_wait_targets(1000)) {
        fb_err_set(err, err_len, "rejoin target update did not apply");
        goto done;
    }
    uint64_t rejoin_before = st1.frames;
    if (!probe_pump_video_ms(400, &ev, err, err_len)) {
        goto done;
    }
    if (!probe_mf_target_frames(1, &st1) || !probe_mf_target_frames(2, &st2)) {
        goto done;
    }
    double rejoin_delta = st1.last_pts - st2.last_pts;
    if (rejoin_delta < 0.0) rejoin_delta = -rejoin_delta;
    rejoin_ok = st1.frames > rejoin_before && rejoin_delta <= 0.12;
    if (!rejoin_ok) {
        fb_err_set(err, err_len, "uncovered target did not rejoin at the current frame");
        goto done;
    }

    // Both paused, released, then resumed on the same monitor set.
    specs[0].present = 0;
    specs[1].present = 0;
    if (!fb_mf_set_targets(specs, 2)) {
        goto done;
    }
    fb_mf_set_paused(1);
    if (!probe_pump_video_ms(250, &ev, err, err_len)) {
        goto done;
    }
    memset(&st1, 0, sizeof(st1));
    if (!probe_mf_target_frames(1, &st1)) {
        goto done;
    }
    uint64_t paused_f1 = st1.frames;
    if (!probe_pump_video_ms(350, &ev, err, err_len)) {
        goto done;
    }
    if (!probe_mf_target_frames(1, &st1) || st1.frames != paused_f1) {
        fb_err_set(err, err_len, "targets advanced while all covered and paused");
        goto done;
    }
    int released_target = ev.released_count + 1;
    if (!fb_mf_release_paused()) {
        fb_err_set(err, err_len, "could not release paused Media Foundation player");
        goto done;
    }
    t0 = GetTickCount64();
    for (;;) {
        if (!probe_pump_video(&ev, err, err_len)) {
            goto done;
        }
        if (ev.released_count >= released_target) {
            break;
        }
        if (GetTickCount64() - t0 >= 4000) {
            fb_err_set(err, err_len, "timed out waiting for multi-target release");
            goto done;
        }
        Sleep(1);
    }
    FbMfStats gst;
    fb_mf_get_stats(&gst);
    released_ok = gst.released && !gst.running;
    if (!released_ok) {
        fb_err_set(err, err_len, "multi-target release left the player running");
        goto done;
    }
    specs[0].present = 1;
    specs[1].present = 1;
    (void)fb_mf_set_targets(specs, 2);
    int ready_target = ev.ready_count + 1;
    int failed_target = ev.start_failed_count + 1;
    int error_target = ev.error_count + 1;
    if (!fb_mf_resume(0, err, err_len)) {
        goto done;
    }
    if (!probe_mf_wait_ready(&ev, ready_target, failed_target, error_target, 6000, err, err_len)) {
        goto done;
    }
    t0 = GetTickCount64();
    for (;;) {
        memset(&st1, 0, sizeof(st1));
        memset(&st2, 0, sizeof(st2));
        if (probe_mf_target_frames(1, &st1) && probe_mf_target_frames(2, &st2) &&
            st1.frames > 0 && st2.frames > 0) {
            break;
        }
        if (GetTickCount64() - t0 >= 3000) {
            fb_err_set(err, err_len, "resumed targets produced no frames");
            goto done;
        }
        if (!probe_pump_video_ms(20, &ev, err, err_len)) {
            goto done;
        }
    }
    resumed_ok = 1;

    // Remove one target and add another during playback on the same decoder.
    // Hold the playback thread longer than the old 1 s UI wait and verify the
    // pending window survives until playback confirms the new target epoch.
    fb_mf_get_stats(&gst);
    uint64_t frames_before_change = gst.frames;
    if (!probe_mf_target_frames(2, &st2)) {
        goto done;
    }
    uint64_t id2_before = st2.frames;
    FbMfTargetSpec next_specs[2];
    memset(next_specs, 0, sizeof(next_specs));
    next_specs[0].id = 2;
    next_specs[0].hwnd = hwnd2;
    next_specs[0].width = 1600;
    next_specs[0].height = 1200;
    next_specs[0].present = 1;
    next_specs[1].id = 3;
    next_specs[1].hwnd = hwnd3;
    next_specs[1].width = 1920;
    next_specs[1].height = 1080;
    next_specs[1].present = 1;
    fb_mf_test_hold_targets(2200);
    FbTarget removed_target;
    memset(&removed_target, 0, sizeof(removed_target));
    removed_target.active = 1;
    removed_target.id = 1;
    removed_target.hwnd = hwnd1;
    removed_target.width = 2560;
    removed_target.height = 1440;
    removed_target.present = 1;
    layout_defer_removal(&removed_target);
    if (!fb_mf_set_targets(next_specs, 2)) {
        fb_err_set(err, err_len, "target remove/add update failed");
        goto done;
    }
    layout_finish_pending_removals();
    uint64_t hold_start = GetTickCount64();
    for (;;) {
        if (!probe_pump_video_ms(25, &ev, err, err_len)) {
            goto done;
        }
        if (GetTickCount64() - hold_start >= 1100) {
            break;
        }
    }
    if (!IsWindow(hwnd1)) {
        fb_err_set(err, err_len, "held target removal destroyed the pending window");
        goto done;
    }
    if (IsWindowVisible(hwnd1)) {
        fb_err_set(err, err_len, "held target removal left the pending window visible");
        goto done;
    }
    if (layout_pending_count() <= 0) {
        fb_err_set(err, err_len, "held target removal did not keep pending state");
        goto done;
    }
    if (fb_mf_targets_applied()) {
        fb_err_set(err, err_len, "held target update applied before the hold ended");
        goto done;
    }
    t0 = GetTickCount64();
    while (!fb_mf_targets_applied()) {
        if (!probe_pump_video_ms(20, &ev, err, err_len)) {
            goto done;
        }
        if (GetTickCount64() - t0 >= 5000) {
            fb_err_set(err, err_len, "held target update never applied");
            goto done;
        }
    }
    layout_finish_pending_removals();
    if (layout_pending_count() != 0 || IsWindow(hwnd1)) {
        fb_err_set(err, err_len, "pending removal did not finish after playback confirmation");
        goto done;
    }
    pending_ok = 1;
    t0 = GetTickCount64();
    for (;;) {
        memset(&st3, 0, sizeof(st3));
        memset(&st2, 0, sizeof(st2));
        if (probe_mf_target_frames(3, &st3) && probe_mf_target_frames(2, &st2) &&
            st3.frames > 0 && st2.frames > id2_before) {
            break;
        }
        if (GetTickCount64() - t0 >= 3000) {
            fb_err_set(err, err_len, "added target or surviving target did not advance");
            goto done;
        }
        if (!probe_pump_video_ms(20, &ev, err, err_len)) {
            goto done;
        }
    }
    added_ok = st3.src_x == 0 && st3.src_y == 0 && st3.src_w == 2560 && st3.src_h == 1440;
    removed_ok = !probe_mf_target_frames(1, &st1);
    fb_mf_get_stats(&gst);
    if (gst.frames <= frames_before_change) {
        removed_ok = 0;
    }
    if (!added_ok || !removed_ok) {
        fb_err_set(err, err_len, "target remove/add check failed");
        goto done;
    }
    f3 = st3.frames;
    probe_destroy_window(hwnd1, cls1);
    hwnd1 = NULL;

    // Stop in each state: playing, one covered, paused, released.
    int stops_good = 1;
    t0 = GetTickCount64();
    fb_mf_stop();
    if (GetTickCount64() - t0 > 4000) {
        stops_good = 0;
    }
    // Playing stop done; restart for one-covered stop.
    if (stops_good) {
        ready_target = ev.ready_count + 1;
        failed_target = ev.start_failed_count + 1;
        error_target = ev.error_count + 1;
        if (!fb_mf_resume(0, err, err_len) ||
            !probe_mf_wait_ready(&ev, ready_target, failed_target, error_target, 6000, err, err_len)) {
            stops_good = 0;
        }
    }
    if (stops_good) {
        next_specs[0].present = 1;
        next_specs[1].present = 0;
        (void)fb_mf_set_targets(next_specs, 2);
        (void)fb_mf_wait_targets(1000);
        (void)probe_pump_video_ms(120, &ev, err, err_len);
        t0 = GetTickCount64();
        fb_mf_stop();
        if (GetTickCount64() - t0 > 4000) {
            stops_good = 0;
        }
    }
    if (stops_good) {
        ready_target = ev.ready_count + 1;
        failed_target = ev.start_failed_count + 1;
        error_target = ev.error_count + 1;
        if (!fb_mf_resume(0, err, err_len) ||
            !probe_mf_wait_ready(&ev, ready_target, failed_target, error_target, 6000, err, err_len)) {
            stops_good = 0;
        }
    }
    if (stops_good) {
        fb_mf_set_paused(1);
        (void)probe_pump_video_ms(150, &ev, err, err_len);
        t0 = GetTickCount64();
        fb_mf_stop();
        if (GetTickCount64() - t0 > 4000) {
            stops_good = 0;
        }
    }
    if (stops_good) {
        ready_target = ev.ready_count + 1;
        failed_target = ev.start_failed_count + 1;
        error_target = ev.error_count + 1;
        if (!fb_mf_resume(0, err, err_len) ||
            !probe_mf_wait_ready(&ev, ready_target, failed_target, error_target, 6000, err, err_len)) {
            stops_good = 0;
        }
    }
    if (stops_good) {
        fb_mf_set_paused(1);
        (void)probe_pump_video_ms(120, &ev, err, err_len);
        int rel_target = ev.released_count + 1;
        if (!fb_mf_release_paused()) {
            stops_good = 0;
        } else {
            uint64_t rt = GetTickCount64();
            for (;;) {
                if (!probe_pump_video(&ev, err, err_len)) {
                    stops_good = 0;
                    break;
                }
                if (ev.released_count >= rel_target) {
                    break;
                }
                if (GetTickCount64() - rt >= 4000) {
                    stops_good = 0;
                    break;
                }
                Sleep(1);
            }
        }
        if (stops_good) {
            t0 = GetTickCount64();
            fb_mf_stop();
            if (GetTickCount64() - t0 > 4000) {
                stops_good = 0;
            }
        }
    }
    stops_ok = stops_good ? 1 : 0;
    if (!stops_ok) {
        fb_err_set(err, err_len, "stop in one of the multi-target states failed");
        goto done;
    }
    if (report && report_len > 0) {
        size_t at = 0;
        fb_err_append(report, report_len, &at, "multi=ok");
        probe_append_kv_u32(report, report_len, &at, " f1=", (unsigned long)f1);
        probe_append_kv_u32(report, report_len, &at, " f2=", (unsigned long)f2);
        probe_append_kv_u32(report, report_len, &at, " f3=", (unsigned long)f3);
        fb_err_append(report, report_len, &at, crop1_ok ? " crop1=yes" : " crop1=no");
        fb_err_append(report, report_len, &at, crop2_ok ? " crop2=yes" : " crop2=no");
        fb_err_append(report, report_len, &at, local_failure_ok ? " failure=local" : " failure=no");
        fb_err_append(report, report_len, &at, pending_ok ? " pending=yes" : " pending=no");
        fb_err_append(report, report_len, &at, covered_ok ? " covered=yes" : " covered=no");
        fb_err_append(report, report_len, &at, rejoin_ok ? " rejoin=yes" : " rejoin=no");
        fb_err_append(report, report_len, &at, released_ok ? " released=yes" : " released=no");
        fb_err_append(report, report_len, &at, resumed_ok ? " resumed=yes" : " resumed=no");
        fb_err_append(report, report_len, &at, added_ok ? " added=yes" : " added=no");
        fb_err_append(report, report_len, &at, removed_ok ? " removed=yes" : " removed=no");
        fb_err_append(report, report_len, &at, " stops=ok");
    }
    ok = 1;

done:
    if (opened) {
        fb_mf_close();
    }
    layout_discard_pending();
    if (hwnd1) {
        probe_destroy_window(hwnd1, cls1);
    }
    if (hwnd2) {
        probe_destroy_window(hwnd2, cls2);
    }
    if (hwnd3) {
        probe_destroy_window(hwnd3, cls3);
    }
    return ok ? 0 : -1;
}

extern int32_t frame_blood_monitor_select(uint64_t count, uint64_t facts, uint64_t kind,
                                          uint64_t index, uint64_t out, uint64_t out_cap,
                                          uint64_t msg, uint64_t msg_cap);
extern int32_t frame_blood_monitor_diff(uint64_t old_count, uint64_t old_facts,
                                        uint64_t new_count, uint64_t new_facts,
                                        uint64_t out_removed, uint64_t out_changed,
                                        uint64_t out_added, uint64_t out_counts);
extern int32_t frame_blood_monitor_pause(uint64_t covered_now, uint64_t prev_covered,
                                         uint64_t clear_ms, uint64_t dt_ms, uint64_t out);
extern int32_t frame_blood_primary_monitor_index(uint64_t count, uint64_t facts);
extern int32_t frame_blood_cover_crop(uint64_t src_w, uint64_t src_h, uint64_t dst_w,
                                      uint64_t dst_h, uint64_t out);
extern int32_t frame_blood_trigger_needed(uint64_t progman, uint64_t has_no_redirection,
                                          uint64_t defview, uint64_t child_workerw,
                                          uint64_t sibling_workerw);
extern int32_t frame_blood_order_out_of_place(uint64_t count, uint64_t roles);
extern int32_t frame_blood_union_cover(uint64_t count, uint64_t records, uint64_t data);
extern int64_t frame_blood_image_scale(uint64_t src_ptr, uint64_t src_len,
                                       uint64_t src_w, uint64_t src_h,
                                       uint64_t dst_w, uint64_t dst_h,
                                       uint64_t out_ptr, uint64_t out_cap);

static void probe_pack_fact(int32_t *p, uint64_t id, int32_t left, int32_t top,
                            uint32_t w, uint32_t h, uint32_t dpi, uint32_t primary) {
    p[0] = (int32_t)(id & 0xFFFFu);
    p[1] = (int32_t)((id >> 16) & 0xFFFFu);
    p[2] = (int32_t)((id >> 32) & 0xFFFFu);
    p[3] = (int32_t)((id >> 48) & 0xFFFFu);
    p[4] = left;
    p[5] = top;
    p[6] = (int32_t)w;
    p[7] = (int32_t)h;
    p[8] = (int32_t)dpi;
    p[9] = (int32_t)primary;
}

static HWND probe_guard_child(const wchar_t *cls, HWND parent) {
    HINSTANCE hinst = GetModuleHandleW(NULL);
    WNDCLASSW wc;
    memset(&wc, 0, sizeof(wc));
    wc.lpfnWndProc = DefWindowProcW;
    wc.hInstance = hinst;
    wc.lpszClassName = cls;
    (void)RegisterClassW(&wc);
    return CreateWindowExW(0, cls, L"frame-blood-probe-child", WS_CHILD, 0, 0, 10, 10,
                           parent, NULL, hinst, NULL);
}

static void probe_guard_arrange(HWND parent, HWND *order, int n) {
    for (int i = n - 1; i >= 0; i--) {
        (void)SetWindowPos(order[i], HWND_TOP, 0, 0, 0, 0,
                           SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
    }
    (void)parent;
}

static int probe_guard_roles(HWND parent, HWND defview, const HWND *own, int own_n,
                             int *roles, int cap) {
    int n = 0;
    for (HWND c = GetWindow(parent, GW_CHILD); c != NULL; c = GetWindow(c, GW_HWNDNEXT)) {
        if (n >= cap) {
            return -1;
        }
        int role = 0;
        if (c == defview) {
            role = 1;
        } else {
            for (int i = 0; i < own_n; i++) {
                if (own[i] == c) {
                    role = 3;
                }
            }
            if (role == 0) {
                wchar_t cls[32];
                int len = GetClassNameW(c, cls, 32);
                if (len > 0) {
                    cls[len < 32 ? len : 31] = 0;
                    if (lstrcmpW(cls, L"WorkerW") == 0) {
                        role = 2;
                    }
                }
            }
        }
        roles[n++] = role;
    }
    return n;
}

static int probe_test_order_guard(uint8_t *err, size_t err_len) {
    const wchar_t *pcls = L"FrameBloodProbeGuardParent";
    const wchar_t *dcls = L"SHELLDLL_DefView";
    const wchar_t *wcls = L"WorkerW";
    const wchar_t *ocls = L"FrameBloodProbeGuardOwn";
    HWND parent = probe_create_window(pcls, 0, 64, 64, err, err_len);
    if (!parent) {
        return 0;
    }
    HWND defview = probe_guard_child(dcls, parent);
    HWND own1 = probe_guard_child(ocls, parent);
    HWND own2 = probe_guard_child(ocls, parent);
    if (!defview || !own1 || !own2) {
        if (!err || err_len == 0 || err[0] == 0) {
            fb_err_set_win32(err, err_len, "guard child CreateWindowExW", GetLastError());
        }
        DestroyWindow(parent);
        return 0;
    }
    HWND own[2] = { own1, own2 };
    int ok = 0;
    int roles[8];

    // State 1: DefView, Own, Own (no WorkerW): order is in place.
    HWND state1[3] = { defview, own1, own2 };
    probe_guard_arrange(parent, state1, 3);
    if (desktop_order_out_of_place(parent, defview, own, 2)) {
        fb_err_set(err, err_len, "guard flagged the right-behind-DefView state");
        goto done;
    }

    // State 2: DefView, WorkerW, Own, Own: WorkerW is in front of ours.
    HWND worker = probe_guard_child(wcls, parent);
    if (!worker) {
        fb_err_set_win32(err, err_len, "guard worker CreateWindowExW", GetLastError());
        goto done;
    }
    HWND bad[4] = { defview, worker, own1, own2 };
    probe_guard_arrange(parent, bad, 4);
    if (!desktop_order_out_of_place(parent, defview, own, 2)) {
        fb_err_set(err, err_len, "guard missed WorkerW in front of our windows");
        goto done;
    }
    desktop_fix_order(parent, defview, own, 2);
    if (desktop_order_out_of_place(parent, defview, own, 2)) {
        fb_err_set(err, err_len, "guard did not restore our windows behind DefView");
        goto done;
    }
    int roles_n = probe_guard_roles(parent, defview, own, 2, roles, 8);
    if (roles_n != 4 || roles[0] != 1 || roles[3] != 2) {
        fb_err_set(err, err_len, "guard restore left the wrong child order");
        goto done;
    }

    // State 3: DefView, Own, Own, WorkerW: back in place.
    HWND good[4] = { defview, own1, own2, worker };
    probe_guard_arrange(parent, good, 4);
    if (desktop_order_out_of_place(parent, defview, own, 2)) {
        fb_err_set(err, err_len, "guard flagged the repaired state");
        goto done;
    }

    // Sibling wallpaper process: same window class, different process. It must
    // count as part of the own block so two guards never fight, in either order.
    HWND sibling = probe_guard_child(FB_WALLPAPER_CLASS_NAME, parent);
    if (!sibling) {
        fb_err_set_win32(err, err_len, "sibling class CreateWindowExW", GetLastError());
        goto done;
    }
    HWND sibling_order[4] = { defview, own1, sibling, worker };
    probe_guard_arrange(parent, sibling_order, 4);
    if (desktop_order_out_of_place(parent, defview, own, 1)) {
        fb_err_set(err, err_len, "guard treated a sibling wallpaper window as foreign");
        goto done;
    }
    HWND sibling_front[4] = { defview, sibling, own1, worker };
    probe_guard_arrange(parent, sibling_front, 4);
    if (desktop_order_out_of_place(parent, defview, own, 1)) {
        fb_err_set(err, err_len, "guard flagged a sibling in front of our window");
        goto done;
    }
    // WorkerW in front of both: one process moves only its own window.
    HWND both_bad[4] = { defview, worker, own1, sibling };
    probe_guard_arrange(parent, both_bad, 4);
    if (!desktop_order_out_of_place(parent, defview, own, 1)) {
        fb_err_set(err, err_len, "guard missed WorkerW in front of our window and a sibling");
        goto done;
    }
    desktop_fix_order(parent, defview, own, 1);
    if (GetWindow(defview, GW_HWNDNEXT) != own1 || GetWindow(worker, GW_HWNDNEXT) != sibling) {
        fb_err_set(err, err_len, "guard moved a sibling wallpaper window");
        goto done;
    }
    HWND own_sibling[1] = { sibling };
    desktop_fix_order(parent, defview, own_sibling, 1);
    if (desktop_order_out_of_place(parent, defview, own, 1) ||
        desktop_order_out_of_place(parent, defview, own_sibling, 1)) {
        fb_err_set(err, err_len, "sibling guard fight did not settle");
        goto done;
    }
    ok = 1;
done:
    DestroyWindow(parent);
    return ok;
}

int32_t fb_test_callbacks(uint8_t *report, size_t report_len, uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    int32_t facts[20];
    memset(facts, 0, sizeof(facts));
    probe_pack_fact(&facts[0], 0x0001000200030004ull, 0, 0, 2560, 1440, 96, 1);
    probe_pack_fact(&facts[10], 0x123456789ull, -2560, 0, 1920, 1080, 120, 0);
    uint64_t out[FB_MAX_TARGETS];
    uint8_t msg[512];
    memset(out, 0, sizeof(out));
    memset(msg, 0, sizeof(msg));
    int n = frame_blood_monitor_select(2, (uint64_t)(uintptr_t)facts, 0, 0,
                                       (uint64_t)(uintptr_t)out, FB_MAX_TARGETS,
                                       (uint64_t)(uintptr_t)msg, sizeof(msg));
    if (n != 2 || out[0] != 1 || out[1] != 0) {
        fb_err_set(err, err_len, "monitor selection callback order was wrong");
        return -1;
    }
    int bad = frame_blood_monitor_select(2, (uint64_t)(uintptr_t)facts, 2, 3,
                                         (uint64_t)(uintptr_t)out, FB_MAX_TARGETS,
                                         (uint64_t)(uintptr_t)msg, sizeof(msg));
    if (bad != -2 || strstr((char *)msg, "invalid --monitor 3") == NULL ||
        strstr((char *)msg, "-2560,0") == NULL || strstr((char *)msg, "(primary)") == NULL) {
        fb_err_set(err, err_len, "invalid monitor callback did not list monitors");
        return -1;
    }
    int one = frame_blood_monitor_select(2, (uint64_t)(uintptr_t)facts, 1, 0,
                                         (uint64_t)(uintptr_t)out, FB_MAX_TARGETS,
                                         (uint64_t)(uintptr_t)msg, sizeof(msg));
    if (one != 1 || out[0] != 0) {
        fb_err_set(err, err_len, "primary monitor callback was wrong");
        return -1;
    }
    int listed = frame_blood_monitor_select(2, (uint64_t)(uintptr_t)facts, 3, 3u,
                                            (uint64_t)(uintptr_t)out, FB_MAX_TARGETS,
                                            (uint64_t)(uintptr_t)msg, sizeof(msg));
    if (listed != 2 || out[0] != 1 || out[1] != 0) {
        fb_err_set(err, err_len, "monitor list callback selection was wrong");
        return -1;
    }
    int bad_list = frame_blood_monitor_select(2, (uint64_t)(uintptr_t)facts, 3, 4u,
                                              (uint64_t)(uintptr_t)out, FB_MAX_TARGETS,
                                              (uint64_t)(uintptr_t)msg, sizeof(msg));
    if (bad_list != -2 || strstr((char *)msg, "invalid --monitor 3") == NULL) {
        fb_err_set(err, err_len, "monitor list callback did not reject a missing monitor");
        return -1;
    }
    if (frame_blood_primary_monitor_index(2, (uint64_t)(uintptr_t)facts) != 0) {
        fb_err_set(err, err_len, "primary monitor index callback was wrong");
        return -1;
    }
    int32_t no_primary[20];
    memset(no_primary, 0, sizeof(no_primary));
    probe_pack_fact(&no_primary[0], 0x0001000200030004ull, 0, 0, 2560, 1440, 96, 0);
    probe_pack_fact(&no_primary[10], 0x123456789ull, -2560, 0, 1920, 1080, 120, 0);
    if (frame_blood_primary_monitor_index(2, (uint64_t)(uintptr_t)no_primary) != 1) {
        fb_err_set(err, err_len, "primary monitor fallback callback was wrong");
        return -1;
    }
    uint64_t crop[4] = { 99, 99, 99, 99 };
    if (frame_blood_cover_crop(2560, 1440, 1600, 1200, (uint64_t)(uintptr_t)crop) != 1 ||
        crop[0] != 320 || crop[1] != 0 || crop[2] != 1920 || crop[3] != 1440) {
        fb_err_set(err, err_len, "video cover crop callback was wrong");
        return -1;
    }
    if (frame_blood_trigger_needed(0x100, 1, 0x200, 0, 0) != 1 ||
        frame_blood_trigger_needed(0x100, 1, 0x200, 0x300, 0) != 0 ||
        frame_blood_trigger_needed(0x100, 0, 0x200, 0, 0) != 1 ||
        frame_blood_trigger_needed(0x100, 0, 0x200, 0, 0x400) != 0) {
        fb_err_set(err, err_len, "trigger-needed callback was wrong");
        return -1;
    }
    int32_t order_bad[4] = { 1, 2, 3, 3 }; // DefView, WorkerW, Own, Own
    int32_t order_good[4] = { 1, 3, 3, 2 }; // DefView, Own, Own, WorkerW
    if (frame_blood_order_out_of_place(4, (uint64_t)(uintptr_t)order_bad) != 1 ||
        frame_blood_order_out_of_place(4, (uint64_t)(uintptr_t)order_good) != 0) {
        fb_err_set(err, err_len, "order-guard callback was wrong");
        return -1;
    }
    int32_t cover_records[12];
    memset(cover_records, 0, sizeof(cover_records));
    cover_records[0] = 0;
    cover_records[1] = 0;
    cover_records[2] = 600;
    cover_records[3] = 560;
    cover_records[6] = 600;
    cover_records[7] = 0;
    cover_records[8] = 1200;
    cover_records[9] = 560;
    int32_t cover_area[8] = { 0, 0, 1200, 600, 0, 0, 1200, 560 };
    if (frame_blood_union_cover(2, (uint64_t)(uintptr_t)cover_records,
                                (uint64_t)(uintptr_t)cover_area) != 1 ||
        frame_blood_union_cover(1, (uint64_t)(uintptr_t)cover_records,
                                (uint64_t)(uintptr_t)cover_area) != 0) {
        fb_err_set(err, err_len, "union-cover callback was wrong");
        return -1;
    }
    if (!probe_test_order_guard(err, err_len)) {
        return -1;
    }

    int32_t new_facts[20];
    memset(new_facts, 0, sizeof(new_facts));
    probe_pack_fact(&new_facts[0], 0x0001000200030004ull, 0, 0, 3840, 2160, 144, 1);
    probe_pack_fact(&new_facts[10], 99, 2560, 0, 2560, 1440, 96, 0);
    uint64_t removed[FB_MAX_TARGETS], changed[FB_MAX_TARGETS], added[FB_MAX_TARGETS];
    uint64_t counts[3] = { 9, 9, 9 };
    if (!frame_blood_monitor_diff(2, (uint64_t)(uintptr_t)facts,
                                  2, (uint64_t)(uintptr_t)new_facts,
                                  (uint64_t)(uintptr_t)removed,
                                  (uint64_t)(uintptr_t)changed,
                                  (uint64_t)(uintptr_t)added,
                                  (uint64_t)(uintptr_t)counts)) {
        fb_err_set(err, err_len, "monitor diff callback failed");
        return -1;
    }
    if (counts[0] != 1 || counts[1] != 1 || counts[2] != 1 ||
        removed[0] != 0x123456789ull || changed[0] != 0x0001000200030004ull || added[0] != 99) {
        fb_err_set(err, err_len, "monitor diff callback returned the wrong sets");
        return -1;
    }

    uint64_t pause_out[3];
    memset(pause_out, 0, sizeof(pause_out));
    if (frame_blood_monitor_pause(1, 0, 0, 1000, (uint64_t)(uintptr_t)pause_out) != 0 ||
        pause_out[0] != 1 || pause_out[2] != 0) {
        fb_err_set(err, err_len, "covered monitor pause callback was wrong");
        return -1;
    }
    if (frame_blood_monitor_pause(0, 1, 0, 1000, (uint64_t)(uintptr_t)pause_out) != 0 ||
        pause_out[0] != 1 || pause_out[1] != 1000) {
        fb_err_set(err, err_len, "monitor pause clear hysteresis was wrong");
        return -1;
    }
    if (frame_blood_monitor_pause(0, 1, 1000, 600, (uint64_t)(uintptr_t)pause_out) != 1 ||
        pause_out[0] != 0 || pause_out[1] != 0 || pause_out[2] != 1) {
        fb_err_set(err, err_len, "monitor pause resume callback was wrong");
        return -1;
    }

    uint8_t src[16] = { 10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255, 10, 20, 30, 255 };
    uint8_t dst[8];
    memset(dst, 0, sizeof(dst));
    int64_t scaled = frame_blood_image_scale((uint64_t)(uintptr_t)src, sizeof(src), 2, 2, 2, 1,
                                             (uint64_t)(uintptr_t)dst, sizeof(dst));
    if (scaled != 8) {
        fb_err_set(err, err_len, "image scale callback returned the wrong length");
        return -1;
    }
    for (int i = 0; i < 8; i += 4) {
        if (dst[i] != 10 || dst[i + 1] != 20 || dst[i + 2] != 30 || dst[i + 3] != 255) {
            fb_err_set(err, err_len, "image scale callback produced the wrong pixels");
            return -1;
        }
    }
    if (report && report_len > 0) {
        size_t at = 0;
        fb_err_append(report, report_len, &at, "callbacks=ok");
    }
    return 0;
}

int32_t fb_test_pause(const uint8_t *path, size_t path_len,
                      uint8_t *report, size_t report_len,
                      uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "missing test video path");
        return -1;
    }
    size_t mem_baseline = probe_private_bytes();
    if (!probe_pause_load_dll(err, err_len)) {
        return -1;
    }
    const wchar_t *cls = L"FrameBloodProbePause";
    HWND hwnd = probe_create_window(cls, WS_EX_NOREDIRECTIONBITMAP, 160, 90, err, err_len);
    if (!hwnd) {
        return -1;
    }
    int opened = 0;
    int ok = 0;
    uint64_t first_ms = 0;
    uint64_t resume_ms = 0;
    size_t mem_playing = 0;
    size_t mem_paused = 0;
    size_t mem_resumed = 0;
    double p1 = 0.0;
    double p2 = 0.0;
    double q1 = 0.0;
    double q2 = 0.0;
    double r1 = 0.0;
    double r2 = 0.0;
    double saved = 0.0;

    if (!fb_mpv_open(hwnd, path, path_len, 50, 0, err, err_len)) {
        goto done;
    }
    opened = 1;
    if (!probe_wait_first_frame(8000, &first_ms, err, err_len)) {
        goto done;
    }
    if (!probe_pump_ms(300, err, err_len)) {
        goto done;
    }
    if (fb_mpv_get_double("time-pos", &p1) != 0) {
        fb_err_set(err, err_len, "video position unavailable while playing");
        goto done;
    }
    if (!probe_pump_ms(400, err, err_len)) {
        goto done;
    }
    if (fb_mpv_get_double("time-pos", &p2) != 0 || !(p2 > p1 + 0.15)) {
        fb_err_set(err, err_len, "video position did not advance while playing");
        goto done;
    }
    mem_playing = probe_private_bytes();
    if (fb_mpv_set_paused(1) != 0) {
        fb_err_set(err, err_len, "could not pause libmpv");
        goto done;
    }
    if (!probe_pump_ms(150, err, err_len)) {
        goto done;
    }
    if (fb_mpv_get_double("time-pos", &q1) != 0) {
        fb_err_set(err, err_len, "video position unavailable while paused");
        goto done;
    }
    if (!probe_pump_ms(600, err, err_len)) {
        goto done;
    }
    if (fb_mpv_get_double("time-pos", &q2) != 0) {
        fb_err_set(err, err_len, "video position unavailable after pause");
        goto done;
    }
    {
        double moved = q2 - q1;
        if (moved < 0.0) {
            moved = -moved;
        }
        if (moved > 0.08) {
            size_t at = 0;
            fb_err_clear(err, err_len);
            fb_err_append(err, err_len, &at, "video position moved while paused: ");
            probe_report_append_ms(err, err_len, &at, "delta_ms=", moved);
            goto done;
        }
    }
    saved = q2;
    mem_paused = probe_private_bytes();
    {
        uint64_t start = GetTickCount64();
        int advanced = 0;
        if (fb_mpv_set_paused(0) != 0) {
            fb_err_set(err, err_len, "could not resume libmpv");
            goto done;
        }
        while (GetTickCount64() - start < 3000) {
            if (!probe_pump_events(err, err_len)) {
                goto done;
            }
            double now = 0.0;
            if (fb_mpv_get_double("time-pos", &now) == 0 && now > saved + 0.02) {
                resume_ms = GetTickCount64() - start;
                advanced = 1;
                break;
            }
            Sleep(1);
        }
        if (!advanced) {
            fb_err_set(err, err_len, "video did not advance after resume");
            goto done;
        }
    }
    if (fb_mpv_get_double("time-pos", &r1) != 0) {
        fb_err_set(err, err_len, "video position unavailable after resume");
        goto done;
    }
    if (r1 < saved - 0.3 || r1 > saved + 1.5) {
        size_t at = 0;
        fb_err_clear(err, err_len);
        fb_err_append(err, err_len, &at, "resumed at a different position: ");
        probe_report_append_ms(err, err_len, &at, "saved_ms=", saved);
        probe_report_append_ms(err, err_len, &at, " resumed_ms=", r1);
        goto done;
    }
    if (!probe_pump_ms(300, err, err_len)) {
        goto done;
    }
    if (fb_mpv_get_double("time-pos", &r2) != 0 || !(r2 > r1 + 0.1)) {
        fb_err_set(err, err_len, "video position did not advance after resume");
        goto done;
    }
    mem_resumed = probe_private_bytes();
    if (fb_mpv_set_paused(1) != 0) {
        fb_err_set(err, err_len, "could not pause libmpv before teardown");
        goto done;
    }
    fb_mpv_close();
    opened = 0;
    probe_destroy_window(hwnd, cls);
    hwnd = NULL;

    if (report && report_len > 0) {
        size_t at = 0;
        fb_err_append(report, report_len, &at, "first_ms=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)first_ms);
        fb_err_append(report, report_len, &at, " baseline_kb=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)(mem_baseline / 1024));
        fb_err_append(report, report_len, &at, " playing_kb=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)(mem_playing / 1024));
        fb_err_append(report, report_len, &at, " paused_kb=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)(mem_paused / 1024));
        fb_err_append(report, report_len, &at, " resumed_kb=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)(mem_resumed / 1024));
        fb_err_append(report, report_len, &at, " resume_ms=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)resume_ms);
        fb_err_append(report, report_len, &at, " saved_ms=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)(saved * 1000.0 + 0.5));
        fb_err_append(report, report_len, &at, " resumed_pos_ms=");
        fb_err_append_u32(report, report_len, &at, (unsigned long)(r1 * 1000.0 + 0.5));
        fb_err_append(report, report_len, &at, " teardown=paused");
    }
    ok = 1;

done:
    if (opened) {
        fb_mpv_close();
    }
    if (hwnd) {
        probe_destroy_window(hwnd, cls);
    }
    return ok ? 0 : -1;
}

// ---------------------------------------------------------------------------
// Manager stub child and killed-manager probe. The stub is selected by
// `--fb-stub <mode>` before Blood main runs, so the normal test harness (or
// frame_blood.exe) doubles as the stand-in child without touching the desktop.

static HWND g_stub_hwnd;
static HWND g_stub_mgr_hwnd;
static DWORD g_stub_mgr_pid;
static UINT g_stub_msg_ready;
static UINT g_stub_msg_failed;
static UINT g_stub_msg_pause;
static UINT g_stub_msg_resume;
static UINT g_stub_msg_quit;
static int g_stub_ignore_quit;

static void stub_eprint(const char *text) {
    HANDLE h = GetStdHandle(STD_ERROR_HANDLE);
    if (h && h != INVALID_HANDLE_VALUE) {
        DWORD wrote = 0;
        (void)WriteFile(h, text, (DWORD)strlen(text), &wrote, NULL);
    }
}

static LRESULT CALLBACK stub_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    (void)lp;
    if (msg == g_stub_msg_pause || msg == g_stub_msg_resume || msg == g_stub_msg_quit) {
        HWND from = (HWND)wp;
        DWORD pid = 0;
        if (g_stub_mgr_hwnd && from == g_stub_mgr_hwnd &&
            GetWindowThreadProcessId(from, &pid) != 0 && pid == g_stub_mgr_pid) {
            if (msg == g_stub_msg_quit) {
                if (!g_stub_ignore_quit) {
                    PostQuitMessage(0);
                }
            } else if (msg == g_stub_msg_pause) {
                stub_eprint("stub paused\n");
            } else {
                stub_eprint("stub resumed\n");
            }
        }
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static HWND stub_create_window(void) {
    HINSTANCE hinst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = stub_wnd_proc;
    wc.hInstance = hinst;
    wc.lpszClassName = L"FrameBloodStubChild";
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return NULL;
    }
    return CreateWindowExW(WS_EX_TOOLWINDOW, wc.lpszClassName, L"frame-blood stub",
                           WS_OVERLAPPED, 0, 0, 0, 0, NULL, NULL, hinst, NULL);
}

static void stub_pump_messages(void) {
    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

static int stub_write_pidfile(const wchar_t *path, DWORD pid) {
    HANDLE f = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, NULL, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        return 0;
    }
    char digits[32];
    int n = 0;
    DWORD v = pid;
    char rev[16];
    int rn = 0;
    do {
        rev[rn++] = (char)('0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && rn < 16);
    for (int i = rn - 1; i >= 0; i--) {
        digits[n++] = rev[i];
    }
    digits[n++] = '\n';
    DWORD wrote = 0;
    BOOL ok = WriteFile(f, digits, (DWORD)n, &wrote, NULL);
    CloseHandle(f);
    return ok ? 1 : 0;
}

static int stub_holder(int argc, LPWSTR *argv, const wchar_t *pidfile) {
    wchar_t self[4096];
    DWORD sn = GetModuleFileNameW(NULL, self, 4096);
    if (sn == 0 || sn >= 4096) {
        return 2;
    }
    wchar_t cmd[8192];
    swprintf(cmd, 8192, L"\"%ls\" --fb-stub ready", self);
    cmd[8191] = 0;
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job) {
        return 2;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
    memset(&limits, 0, sizeof(limits));
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        CloseHandle(job);
        return 2;
    }
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
        CloseHandle(job);
        return 2;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        CloseHandle(job);
        return 2;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    if (pidfile) {
        (void)stub_write_pidfile(pidfile, pi.dwProcessId);
    }
    (void)WaitForSingleObject(pi.hProcess, INFINITE);
    CloseHandle(pi.hProcess);
    CloseHandle(job);
    (void)argc;
    return 0;
}

static int foreign_library_main(void);

static void stub_eprint_err(const char *text) {
    stub_eprint("frame-blood: ");
    stub_eprint(text);
    stub_eprint("\n");
}

static int stub_mpv_sound(const wchar_t *clip) {
    uint8_t err[512];
    fb_err_clear(err, sizeof(err));
    if (!clip || clip[0] == 0) {
        stub_eprint_err("missing clip for mpvsound stub");
        return 2;
    }
    char path[4096];
    int pn = WideCharToMultiByte(CP_UTF8, 0, clip, -1, path, (int)sizeof(path), NULL, NULL);
    if (pn <= 1) {
        stub_eprint_err("invalid clip for mpvsound stub");
        return 2;
    }
    if (!probe_pause_load_dll(err, sizeof(err))) {
        stub_eprint_err((const char *)err);
        return 1;
    }
    const wchar_t *cls = L"FrameBloodProbeMpvSound";
    HWND hwnd = probe_create_window(cls, 0, 320, 180, err, sizeof(err));
    if (!hwnd) {
        stub_eprint_err((const char *)err);
        return 1;
    }
    if (!fb_mpv_open(hwnd, (const uint8_t *)path, (size_t)(pn - 1), 50u, 1, err, sizeof(err))) {
        stub_eprint_err((const char *)err);
        probe_destroy_window(hwnd, cls);
        return 1;
    }
    ULONGLONG start = GetTickCount64();
    int failed = 0;
    while (GetTickCount64() - start < 2500u) {
        MSG msg;
        while (PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
            if (msg.message != FB_WM_MPV_WAKE) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        if (fb_mpv_drain(err, sizeof(err)) != 0) {
            failed = 1;
            break;
        }
        Sleep(10);
    }
    if (failed) {
        stub_eprint_err((const char *)err);
    } else {
        double pos = 0.0;
        int64_t channels = 0;
        (void)fb_mpv_get_double("time-pos", &pos);
        (void)fb_mpv_get_i64("audio-params/channel-count", &channels);
        char ok_line[160];
        snprintf(ok_line, sizeof(ok_line), "mpvsound ok pos_ms=%d channels=%d\n",
                 (int)(pos * 1000.0 + 0.5), (int)channels);
        stub_eprint(ok_line);
    }
    fb_mpv_close();
    probe_destroy_window(hwnd, cls);
    return failed ? 1 : 0;
}

static int stub_main(int argc, LPWSTR *argv, int mode_idx) {
    const wchar_t *mode = argv[mode_idx];
    const wchar_t *pidfile = NULL;
    const wchar_t *monitor = L"";
    const wchar_t *stub_clip = NULL;
    int has_volume = 0;
    uint64_t manager_hwnd = 0u;
    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], FB_MGR_HWND_ARG) == 0 && i + 1 < argc) {
            manager_hwnd = (uint64_t)wcstoull(argv[i + 1], NULL, 10);
        } else if (wcscmp(argv[i], L"--monitor") == 0 && i + 1 < argc) {
            monitor = argv[i + 1];
        } else if (wcscmp(argv[i], L"--volume") == 0) {
            has_volume = 1;
        } else if (wcscmp(argv[i], L"--stub-clip") == 0 && i + 1 < argc) {
            stub_clip = argv[i + 1];
        } else if (wcscmp(argv[i], L"--stub-pidfile") == 0 && i + 1 < argc) {
            pidfile = argv[i + 1];
        }
    }
    if (wcscmp(mode, L"mpvsound") == 0) {
        return stub_mpv_sound(stub_clip);
    }
    if (wcsncmp(mode, L"silent:", 7) == 0) {
        return _wtoi(mode + 7);
    }
    if (wcscmp(mode, L"crashfilter") == 0) {
        fb_install_crash_filter();
        RaiseException(0xC0000005u, 0u, 0u, NULL);
        return 99;
    }
    if (wcscmp(mode, L"libwin") == 0) {
        return foreign_library_main();
    }
    if (wcscmp(mode, L"holder") == 0) {
        return stub_holder(argc, argv, pidfile);
    }
    g_stub_msg_ready = RegisterWindowMessageW(FB_MGR_MSG_READY_NAME);
    g_stub_msg_failed = RegisterWindowMessageW(FB_MGR_MSG_FAILED_NAME);
    g_stub_msg_pause = RegisterWindowMessageW(FB_MGR_MSG_PAUSE_NAME);
    g_stub_msg_resume = RegisterWindowMessageW(FB_MGR_MSG_RESUME_NAME);
    g_stub_msg_quit = RegisterWindowMessageW(FB_MGR_MSG_QUIT_NAME);
    if (manager_hwnd != 0u) {
        g_stub_mgr_hwnd = (HWND)(uintptr_t)manager_hwnd;
        DWORD pid = 0;
        if (g_stub_mgr_hwnd && GetWindowThreadProcessId(g_stub_mgr_hwnd, &pid) != 0) {
            g_stub_mgr_pid = pid;
        }
    }
    g_stub_hwnd = stub_create_window();
    int fail_now = 0;
    if (wcscmp(mode, L"fail") == 0) {
        fail_now = 1;
    } else if (wcsncmp(mode, L"failmon:", 8) == 0 && wcscmp(monitor, mode + 8) == 0) {
        fail_now = 1;
    }
    if (fail_now) {
        stub_eprint("frame-blood: stub failure\n");
        if (g_stub_hwnd && g_stub_mgr_hwnd) {
            PostMessageW(g_stub_mgr_hwnd, g_stub_msg_failed, (WPARAM)g_stub_hwnd, 0);
        }
        Sleep(80);
        return 1;
    }
    if (wcsncmp(mode, L"crash", 5) == 0) {
        if (g_stub_hwnd && g_stub_mgr_hwnd) {
            PostMessageW(g_stub_mgr_hwnd, g_stub_msg_ready, (WPARAM)g_stub_hwnd, 0);
        }
        Sleep(120);
        return 3;
    }
    if (wcsncmp(mode, L"ignorequit", 10) == 0) {
        g_stub_ignore_quit = 1;
    }
    if (wcsncmp(mode, L"delay:", 6) == 0) {
        int ms = _wtoi(mode + 6);
        if (ms > 0) {
            Sleep((DWORD)ms);
        }
    }
    if (wcsncmp(mode, L"delaymon:", 9) == 0) {
        wchar_t target[16];
        int ms = 0;
        if (swscanf(mode + 9, L"%15[^:]:%d", target, &ms) == 2 && ms > 0 &&
            wcscmp(monitor, target) == 0) {
            Sleep((DWORD)ms);
        }
    }
    char mbuf[64];
    mbuf[0] = 0;
    WideCharToMultiByte(CP_UTF8, 0, monitor, -1, mbuf, (int)sizeof(mbuf), NULL, NULL);
    char ready_line[160];
    snprintf(ready_line, sizeof(ready_line), "stub ready monitor=%s sound=%d\n", mbuf,
             has_volume ? 1 : 0);
    stub_eprint(ready_line);
    if (g_stub_hwnd && g_stub_mgr_hwnd) {
        PostMessageW(g_stub_mgr_hwnd, g_stub_msg_ready, (WPARAM)g_stub_hwnd, 0);
    }
    if (g_stub_hwnd) {
        stub_pump_messages();
    } else {
        Sleep(100000);
    }
    return 0;
}

#if defined(__clang__) || defined(__GNUC__)
__attribute__((constructor))
static void fb_stub_ctor(void) {
    int argc = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) {
        return;
    }
    int mode_idx = -1;
    for (int i = 1; i < argc; i++) {
        if (wcscmp(argv[i], FB_MGR_STUB_ARG) == 0) {
            if (i + 1 < argc) {
                mode_idx = i + 1;
            }
            break;
        }
    }
    if (mode_idx < 0) {
        LocalFree(argv);
        return;
    }
    int code = stub_main(argc, argv, mode_idx);
    LocalFree(argv);
    ExitProcess((UINT)code);
}
#endif

static int probe_pid_alive(DWORD pid) {
    if (pid == 0u) {
        return 0;
    }
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!h) {
        return 0;
    }
    DWORD code = 0;
    BOOL ok = GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return (ok && code == STILL_ACTIVE) ? 1 : 0;
}

int32_t fb_test_manager_killed(const uint8_t *pidfile, size_t pidfile_len) {
    if (!pidfile || pidfile_len == 0 || pidfile_len > 1024) {
        return 0;
    }
    int need = MultiByteToWideChar(CP_UTF8, 0, (const char *)pidfile, (int)pidfile_len, NULL, 0);
    if (need <= 0) {
        return 0;
    }
    wchar_t wpid[1100];
    MultiByteToWideChar(CP_UTF8, 0, (const char *)pidfile, (int)pidfile_len, wpid, need);
    wpid[need] = 0;
    wchar_t self[4096];
    DWORD sn = GetModuleFileNameW(NULL, self, 4096);
    if (sn == 0 || sn >= 4096) {
        return 0;
    }
    wchar_t cmd[8192];
    swprintf(cmd, 8192, L"\"%ls\" --fb-stub holder --stub-pidfile \"%ls\"", self, wpid);
    cmd[8191] = 0;
    STARTUPINFOW si;
    PROCESS_INFORMATION pi;
    memset(&si, 0, sizeof(si));
    memset(&pi, 0, sizeof(pi));
    si.cb = sizeof(si);
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, 0, NULL, NULL, &si, &pi)) {
        return 0;
    }
    CloseHandle(pi.hThread);
    DWORD child_pid = 0;
    for (int tries = 0; tries < 100 && child_pid == 0; tries++) {
        Sleep(50);
        HANDLE f = CreateFileW(wpid, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL,
                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            char buf[32];
            DWORD got = 0;
            if (ReadFile(f, buf, sizeof(buf) - 1, &got, NULL) && got > 0) {
                buf[got] = 0;
                child_pid = (DWORD)strtoul(buf, NULL, 10);
            }
            CloseHandle(f);
        }
    }
    int result = 0;
    if (child_pid != 0 && probe_pid_alive(child_pid)) {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
        for (int i = 0; i < 60; i++) {
            if (!probe_pid_alive(child_pid)) {
                result = 1;
                break;
            }
            Sleep(50);
        }
        if (!result) {
            HANDLE ch = OpenProcess(PROCESS_TERMINATE, FALSE, child_pid);
            if (ch) {
                TerminateProcess(ch, 1);
                CloseHandle(ch);
            }
        }
    } else {
        TerminateProcess(pi.hProcess, 1);
        WaitForSingleObject(pi.hProcess, 2000);
    }
    CloseHandle(pi.hProcess);
    return result;
}



// Two hidden-window mpv sound children started at once: reproduces the live
// silent death when two wallpaper children open audio devices together.
static int probe_spawn_capture(const wchar_t *cmd, PROCESS_INFORMATION *pi, HANDLE *read_out) {
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE r = NULL, w = NULL;
    if (!CreatePipe(&r, &w, &sa, 0)) {
        return 0;
    }
    if (!SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0)) {
        CloseHandle(r);
        CloseHandle(w);
        return 0;
    }
    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = NULL;
    si.hStdOutput = w;
    si.hStdError = w;
    wchar_t buf[8192];
    size_t n = wcslen(cmd);
    if (n >= 8192u) {
        CloseHandle(r);
        CloseHandle(w);
        return 0;
    }
    memcpy(buf, cmd, (n + 1u) * sizeof(wchar_t));
    memset(pi, 0, sizeof(*pi));
    BOOL ok = CreateProcessW(NULL, buf, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, pi);
    CloseHandle(w);
    if (!ok) {
        CloseHandle(r);
        return 0;
    }
    *read_out = r;
    return 1;
}

static void probe_read_pipe(HANDLE r, char *out, int cap) {
    int n = 0;
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(r, NULL, 0, NULL, &avail, NULL) || avail == 0u) {
            break;
        }
        DWORD want = avail;
        if ((int)want > cap - 1 - n) {
            want = (DWORD)(cap - 1 - n);
        }
        if (want == 0u) {
            break;
        }
        DWORD got = 0;
        if (!ReadFile(r, out + n, want, &got, NULL) || got == 0u) {
            break;
        }
        n += (int)got;
        if (n >= cap - 1) {
            break;
        }
    }
    out[n] = 0;
    for (int i = 0; i < n; i++) {
        if (out[i] == '\r' || out[i] == '\n' || out[i] == '\t') {
            out[i] = ' ';
        }
    }
}

int32_t fb_test_two_mpv_sound(const uint8_t *path, size_t path_len,
                              uint8_t *report, size_t report_len,
                              uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    if (!path || path_len == 0 || path_len > 1024u) {
        fb_err_set(err, err_len, "missing clip for the two-mpv probe");
        return -1;
    }
    wchar_t wclip[1100];
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path,
                                   (int)path_len, NULL, 0);
    if (need <= 0 || need >= 1100) {
        fb_err_set(err, err_len, "invalid clip path for the two-mpv probe");
        return -1;
    }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path, (int)path_len, wclip, need);
    wclip[need] = 0;
    wchar_t self[4096];
    DWORD sn = GetModuleFileNameW(NULL, self, 4096);
    if (sn == 0 || sn >= 4096) {
        fb_err_set(err, err_len, "could not resolve the test executable");
        return -1;
    }
    wchar_t cmd[8192];
    swprintf(cmd, 8192, L"\"%ls\" --fb-stub mpvsound --stub-clip \"%ls\"", self, wclip);
    cmd[8191] = 0;
    PROCESS_INFORMATION p1, p2;
    HANDLE r1 = NULL, r2 = NULL;
    if (!probe_spawn_capture(cmd, &p1, &r1)) {
        fb_err_set_win32(err, err_len, "CreateProcess(mpvsound 1)", GetLastError());
        return -1;
    }
    if (!probe_spawn_capture(cmd, &p2, &r2)) {
        TerminateProcess(p1.hProcess, 1);
        WaitForSingleObject(p1.hProcess, 500);
        CloseHandle(r1);
        CloseHandle(p1.hThread);
        CloseHandle(p1.hProcess);
        fb_err_set_win32(err, err_len, "CreateProcess(mpvsound 2)", GetLastError());
        return -1;
    }
    HANDLE hs[2] = { p1.hProcess, p2.hProcess };
    (void)WaitForMultipleObjects(2, hs, TRUE, 3500u);
    int alive1 = WaitForSingleObject(p1.hProcess, 0u) == WAIT_TIMEOUT ? 1 : 0;
    int alive2 = WaitForSingleObject(p2.hProcess, 0u) == WAIT_TIMEOUT ? 1 : 0;
    DWORD c1 = 0, c2 = 0;
    (void)GetExitCodeProcess(p1.hProcess, &c1);
    (void)GetExitCodeProcess(p2.hProcess, &c2);
    if (alive1) {
        TerminateProcess(p1.hProcess, 0xDEADu);
    }
    if (alive2) {
        TerminateProcess(p2.hProcess, 0xDEADu);
    }
    (void)WaitForSingleObject(p1.hProcess, 500);
    (void)WaitForSingleObject(p2.hProcess, 500);
    char l1[512], l2[512];
    probe_read_pipe(r1, l1, (int)sizeof(l1));
    probe_read_pipe(r2, l2, (int)sizeof(l2));
    CloseHandle(r1);
    CloseHandle(r2);
    CloseHandle(p1.hThread);
    CloseHandle(p1.hProcess);
    CloseHandle(p2.hThread);
    CloseHandle(p2.hProcess);
    int both_ok = !alive1 && !alive2 && c1 == 0u && c2 == 0u;
    char rep[1400];
    snprintf(rep, sizeof(rep),
             "two_mpv=%s p1_alive=%d p1_exit=%lu p1_log=%s | p2_alive=%d p2_exit=%lu p2_log=%s",
             both_ok ? "ok" : "failed", alive1, (unsigned long)c1, l1, alive2, (unsigned long)c2, l2);
    if (report && report_len > 0) {
        size_t n = strlen(rep);
        if (n >= report_len) {
            n = report_len - 1;
        }
        memcpy(report, rep, n);
        report[n] = 0;
    }
    return both_ok ? 0 : -1;
}

int32_t fb_test_crash_report(uint8_t *report, size_t report_len,
                             uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    fb_err_clear(report, report_len);
    wchar_t self[4096];
    DWORD sn = GetModuleFileNameW(NULL, self, 4096);
    if (sn == 0 || sn >= 4096) {
        fb_err_set(err, err_len, "could not resolve the test executable");
        return -1;
    }
    wchar_t cmd[8192];
    swprintf(cmd, 8192, L"\"%ls\" --fb-stub crashfilter", self);
    cmd[8191] = 0;
    PROCESS_INFORMATION pi;
    HANDLE r = NULL;
    if (!probe_spawn_capture(cmd, &pi, &r)) {
        fb_err_set_win32(err, err_len, "CreateProcess(crashfilter)", GetLastError());
        return -1;
    }
    (void)WaitForSingleObject(pi.hProcess, 2500u);
    int alive = WaitForSingleObject(pi.hProcess, 0u) == WAIT_TIMEOUT ? 1 : 0;
    DWORD code = 0;
    (void)GetExitCodeProcess(pi.hProcess, &code);
    if (alive) {
        TerminateProcess(pi.hProcess, 0xDEADu);
        (void)WaitForSingleObject(pi.hProcess, 500u);
    }
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    char log[512];
    probe_read_pipe(r, log, (int)sizeof(log));
    CloseHandle(r);
    int ok = !alive && code != 0u && strstr(log, "crashed with exception") != NULL;
    char rep[700];
    snprintf(rep, sizeof(rep), "crash_report=%s alive=%d exit=%lu log=%s",
             ok ? "ok" : "failed", alive, (unsigned long)code, log);
    if (report && report_len > 0) {
        size_t n = strlen(rep);
        if (n >= report_len) {
            n = report_len - 1;
        }
        memcpy(report, rep, n);
        report[n] = 0;
    }
    return ok ? 0 : -1;
}

// ---------------------------------------------------------------------------
// Library tests: a hidden window on a thread that does not pump messages (hung
// target for SendMessageTimeout), and a hidden library window for single-window focus.
static HANDLE g_hung_thread;
static HANDLE g_hung_ready;
static HANDLE g_hung_stop;
static HWND g_hung_hwnd;

static LRESULT CALLBACK fb_hung_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static DWORD WINAPI fb_hung_thread_proc(LPVOID arg) {
    (void)arg;
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = fb_hung_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"FrameBloodHungTestWnd";
    (void)RegisterClassExW(&wc);
    HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"frame-blood hung test", WS_OVERLAPPED,
                                0, 0, 10, 10, NULL, NULL, wc.hInstance, NULL);
    g_hung_hwnd = hwnd;
    SetEvent(g_hung_ready);
    WaitForSingleObject(g_hung_stop, INFINITE);
    if (hwnd) {
        DestroyWindow(hwnd);
    }
    UnregisterClassW(wc.lpszClassName, wc.hInstance);
    return 0;
}

uint64_t fb_test_hung_window(void) {
    if (g_hung_hwnd) {
        return (uint64_t)(uintptr_t)g_hung_hwnd;
    }
    g_hung_ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_hung_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_hung_ready || !g_hung_stop) {
        return 0;
    }
    g_hung_thread = CreateThread(NULL, 0, fb_hung_thread_proc, NULL, 0, NULL);
    if (!g_hung_thread) {
        return 0;
    }
    (void)WaitForSingleObject(g_hung_ready, 2000u);
    return (uint64_t)(uintptr_t)g_hung_hwnd;
}

void fb_test_hung_window_close(void) {
    if (g_hung_thread) {
        SetEvent(g_hung_stop);
        (void)WaitForSingleObject(g_hung_thread, 2000u);
        CloseHandle(g_hung_thread);
        g_hung_thread = NULL;
    }
    if (g_hung_ready) {
        CloseHandle(g_hung_ready);
        g_hung_ready = NULL;
    }
    if (g_hung_stop) {
        CloseHandle(g_hung_stop);
        g_hung_stop = NULL;
    }
    g_hung_hwnd = NULL;
}

static HWND g_test_lib_hwnd;
static int g_test_lib_class;

static LRESULT CALLBACK fb_test_lib_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(hwnd, msg, wp, lp);
}

uint64_t fb_test_library_window(void) {
    if (g_test_lib_hwnd) {
        return (uint64_t)(uintptr_t)g_test_lib_hwnd;
    }
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = fb_test_lib_wnd_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"BloodUiWindowClass";
    ATOM a = RegisterClassExW(&wc);
    if (a != 0) {
        g_test_lib_class = 1;
    } else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return 0;
    }
    g_test_lib_hwnd = CreateWindowExW(0, wc.lpszClassName, L"frame-blood", WS_OVERLAPPED,
                                      0, 0, 320, 200, NULL, NULL, inst, NULL);
    return (uint64_t)(uintptr_t)g_test_lib_hwnd;
}

void fb_test_library_window_close(void) {
    if (g_test_lib_hwnd) {
        DestroyWindow(g_test_lib_hwnd);
        g_test_lib_hwnd = NULL;
    }
    if (g_test_lib_class) {
        UnregisterClassW(L"BloodUiWindowClass", GetModuleHandleW(NULL));
        g_test_lib_class = 0;
    }
}

// ---------------------------------------------------------------------------
// Fake picker thread for the async-picker test: a separate STA thread disables/
// re-enables the hidden owner window (cross-thread EnableWindow) and sends
// SendMessageTimeout pings to the owner while the picker is pending.
static HANDLE g_fake_pick_thread;
static HANDLE g_fake_pick_stop;
static HANDLE g_fake_pick_enabled;
static volatile LONG g_fake_pick_enable_done;
static volatile LONG g_fake_pick_pings;

static DWORD WINAPI fb_fake_pick_thread_proc(LPVOID arg) {
    HWND owner = (HWND)(uintptr_t)arg;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    EnableWindow(owner, FALSE);
    InterlockedExchange(&g_fake_pick_enable_done, 1);
    SetEvent(g_fake_pick_enabled);
    for (;;) {
        if (WaitForSingleObject(g_fake_pick_stop, 0u) == WAIT_OBJECT_0) {
            break;
        }
        DWORD_PTR result = 0;
        if (SendMessageTimeoutW(owner, WM_NULL, 0u, 0u, SMTO_ABORTIFHUNG, 200u, &result) != 0) {
            (void)InterlockedIncrement(&g_fake_pick_pings);
        }
    }
    EnableWindow(owner, TRUE);
    if (SUCCEEDED(hr)) {
        CoUninitialize();
    }
    return 0;
}

int32_t fb_test_fake_picker_begin(uint64_t owner_hwnd) {
    if (g_fake_pick_thread) {
        return 0;
    }
    InterlockedExchange(&g_fake_pick_enable_done, 0);
    InterlockedExchange(&g_fake_pick_pings, 0);
    g_fake_pick_stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_fake_pick_enabled = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_fake_pick_stop || !g_fake_pick_enabled) {
        return 0;
    }
    g_fake_pick_thread = CreateThread(NULL, 0, fb_fake_pick_thread_proc, (LPVOID)(uintptr_t)owner_hwnd, 0, NULL);
    if (!g_fake_pick_thread) {
        return 0;
    }
    return 1;
}

int32_t fb_test_fake_picker_enable_done(void) {
    return (int32_t)InterlockedCompareExchange(&g_fake_pick_enable_done, 0, 0);
}

int32_t fb_test_fake_picker_pings(void) {
    return (int32_t)InterlockedCompareExchange(&g_fake_pick_pings, 0, 0);
}

void fb_test_fake_picker_end(void) {
    if (g_fake_pick_thread) {
        SetEvent(g_fake_pick_stop);
        for (;;) {
            if (WaitForSingleObject(g_fake_pick_thread, 10u) == WAIT_OBJECT_0) {
                break;
            }
            MSG msg;
            while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }
        }
        CloseHandle(g_fake_pick_thread);
        g_fake_pick_thread = NULL;
    }
    if (g_fake_pick_stop) {
        CloseHandle(g_fake_pick_stop);
        g_fake_pick_stop = NULL;
    }
    if (g_fake_pick_enabled) {
        CloseHandle(g_fake_pick_enabled);
        g_fake_pick_enabled = NULL;
    }
}

void fb_test_pump_messages(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// ---------------------------------------------------------------------------
// Visible off-screen library-class window of our own process and a foreign-process
// window of the same class/title for owner-resolution tests. Neither is on screen.
static HWND g_test_lib_visible;
static int g_test_lib_visible_class;

static LRESULT CALLBACK fb_test_lib_visible_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    return DefWindowProcW(hwnd, msg, wp, lp);
}

uint64_t fb_test_library_window_visible(void) {
    if (g_test_lib_visible) {
        return (uint64_t)(uintptr_t)g_test_lib_visible;
    }
    HINSTANCE inst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = fb_test_lib_visible_wnd_proc;
    wc.hInstance = inst;
    wc.lpszClassName = L"BloodUiWindowClass";
    ATOM a = RegisterClassExW(&wc);
    if (a != 0) {
        g_test_lib_visible_class = 1;
    } else if (GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return 0;
    }
    g_test_lib_visible = CreateWindowExW(WS_EX_TOOLWINDOW, L"BloodUiWindowClass", L"frame-blood",
                                         WS_POPUP | WS_VISIBLE, -30000, -30000, 60, 40, NULL, NULL,
                                         inst, NULL);
    return (uint64_t)(uintptr_t)g_test_lib_visible;
}

void fb_test_library_window_visible_close(void) {
    if (g_test_lib_visible) {
        DestroyWindow(g_test_lib_visible);
        g_test_lib_visible = NULL;
    }
    if (g_test_lib_visible_class) {
        UnregisterClassW(L"BloodUiWindowClass", GetModuleHandleW(NULL));
        g_test_lib_visible_class = 0;
    }
}

static LRESULT CALLBACK fb_foreign_lib_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_CLOSE) {
        DestroyWindow(hwnd);
        return 0;
    }
    if (msg == WM_DESTROY) {
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

static int foreign_library_main(void) {
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = fb_foreign_lib_wnd_proc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"BloodUiWindowClass";
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return 1;
    }
    HWND hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, L"BloodUiWindowClass", L"frame-blood",
                                WS_POPUP | WS_VISIBLE, -30000, -30000, 60, 40, NULL, NULL,
                                wc.hInstance, NULL);
    if (!hwnd) {
        return 1;
    }
    MSG msg;
    while (GetMessageW(&msg, NULL, 0u, 0u) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

static HANDLE g_foreign_proc;
static DWORD g_foreign_pid;
static HWND g_foreign_hwnd;

static BOOL CALLBACK fb_foreign_window_find(HWND hwnd, LPARAM lp) {
    (void)lp;
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, 64) == 0 || wcscmp(cls, L"BloodUiWindowClass") != 0) {
        return TRUE;
    }
    DWORD pid = 0u;
    if (GetWindowThreadProcessId(hwnd, &pid) == 0u || pid != g_foreign_pid) {
        return TRUE;
    }
    g_foreign_hwnd = hwnd;
    return FALSE;
}

int32_t fb_test_foreign_library_window_start(void) {
    if (g_foreign_proc) {
        return g_foreign_hwnd ? 1 : 0;
    }
    wchar_t self[4096];
    DWORD n = GetModuleFileNameW(NULL, self, (DWORD)(sizeof(self) / sizeof(self[0])));
    if (n == 0u || n >= (DWORD)(sizeof(self) / sizeof(self[0]))) {
        return 0;
    }
    wchar_t cmd[4600];
    swprintf(cmd, 4600u, L"\"%ls\" --fb-stub libwin", self);
    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    if (!CreateProcessW(NULL, cmd, NULL, NULL, FALSE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
        return 0;
    }
    CloseHandle(pi.hThread);
    g_foreign_proc = pi.hProcess;
    g_foreign_pid = pi.dwProcessId;
    g_foreign_hwnd = NULL;
    for (int i = 0; i < 300 && !g_foreign_hwnd; i++) {
        EnumWindows(fb_foreign_window_find, 0);
        if (!g_foreign_hwnd) {
            Sleep(10);
        }
    }
    if (!g_foreign_hwnd) {
        TerminateProcess(g_foreign_proc, 1);
        WaitForSingleObject(g_foreign_proc, 1000u);
        CloseHandle(g_foreign_proc);
        g_foreign_proc = NULL;
        return 0;
    }
    return 1;
}

void fb_test_foreign_library_window_stop(void) {
    if (g_foreign_hwnd) {
        (void)PostMessageW(g_foreign_hwnd, WM_CLOSE, 0u, 0u);
    }
    if (g_foreign_proc) {
        if (WaitForSingleObject(g_foreign_proc, 2000u) != WAIT_OBJECT_0) {
            TerminateProcess(g_foreign_proc, 1);
            (void)WaitForSingleObject(g_foreign_proc, 1000u);
        }
        CloseHandle(g_foreign_proc);
        g_foreign_proc = NULL;
    }
    g_foreign_hwnd = NULL;
    g_foreign_pid = 0u;
}
