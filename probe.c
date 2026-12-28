// SPDX-License-Identifier: GPL-3.0-only
// Test-only entry points kept out of the production hosting path: they exercise
// composition and libmpv playback on a hidden, unparented top-level window of our
// own. Success here never proves visibility on the user's desktop.

#include "fb_internal.h"
#include <psapi.h>
#include <string.h>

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
    int ok = fb_picture_create(hwnd, pixels, w, h, err, err_len);
    fb_picture_destroy();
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

    if (!fb_mf_open_start(hwnd, path, path_len, 2560, 1440, err, err_len)) {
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
    if (!fb_mf_resume(hwnd, 0, err, err_len)) {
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
    if (!fb_mf_resume(hwnd, 1, err, err_len)) {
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
    if (fb_mf_open_start(hwnd, path, path_len, 640, 360, err, err_len)) {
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
    if (!fb_mf_open_start(hwnd, path, path_len, 2560, 1440, err, err_len)) {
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
    if (!fb_mf_resume(hwnd, 0, play_err, sizeof(play_err))) {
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
    if (!fb_mf_open_start(hwnd, temp_utf8, temp_len, 640, 360, err, err_len)) {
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
    if (!fb_mf_open_start(hwnd, path, path_len, 2560, 1440, err, err_len)) {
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
    if (!fb_mf_resume(hwnd, 0, err, err_len)) {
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
