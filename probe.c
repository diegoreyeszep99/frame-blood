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
    if (!fb_video_open(hwnd, path, path_len, 50, 0, err, err_len)) {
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
                if (fb_video_drain(err, err_len) != 0) {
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
        if (fb_video_drain(err, err_len) != 0) {
            failed = 1;
            break;
        }
        int configured = 0;
        int64_t width = 0;
        if (fb_video_get_flag("vo-configured", &configured) == 0 && configured &&
            fb_video_get_i64("video-params/w", &width) == 0 && width > 0) {
            frame_seen = 1;
        }
        double position = 0.0;
        if (fb_video_get_double("time-pos", &position) == 0) {
            if (have_prev && position + 0.05 < prev_pos) {
                wraps++;
            }
            prev_pos = position;
            have_prev = 1;
        }
        Sleep(10);
    }
    if (!failed && fb_video_drain(err, err_len) != 0) {
        failed = 1;
    }

    int configured = 0;
    int eof = 0;
    int64_t video_w = 0;
    int64_t video_h = 0;
    double duration = 0.0;
    (void)fb_video_get_flag("vo-configured", &configured);
    (void)fb_video_get_flag("eof-reached", &eof);
    (void)fb_video_get_i64("video-params/w", &video_w);
    (void)fb_video_get_i64("video-params/h", &video_h);
    (void)fb_video_get_double("duration", &duration);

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
    fb_video_close();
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
    return fb_video_use_dll(path, err, err_len);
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
            if (fb_video_drain(err, err_len) != 0) {
                return 0;
            }
        } else {
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
    }
    return fb_video_drain(err, err_len) == 0;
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
    if (fb_video_get_flag("vo-configured", &configured) != 0 || !configured) {
        return 0;
    }
    return fb_video_get_i64("video-params/w", &width) == 0 && width > 0;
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

    if (!fb_video_open(hwnd, path, path_len, 50, 0, err, err_len)) {
        goto done;
    }
    opened = 1;
    if (!probe_wait_first_frame(8000, &first_ms, err, err_len)) {
        goto done;
    }
    if (!probe_pump_ms(300, err, err_len)) {
        goto done;
    }
    if (fb_video_get_double("time-pos", &p1) != 0) {
        fb_err_set(err, err_len, "video position unavailable while playing");
        goto done;
    }
    if (!probe_pump_ms(400, err, err_len)) {
        goto done;
    }
    if (fb_video_get_double("time-pos", &p2) != 0 || !(p2 > p1 + 0.15)) {
        fb_err_set(err, err_len, "video position did not advance while playing");
        goto done;
    }
    mem_playing = probe_private_bytes();
    if (fb_video_set_paused(1) != 0) {
        fb_err_set(err, err_len, "could not pause libmpv");
        goto done;
    }
    if (!probe_pump_ms(150, err, err_len)) {
        goto done;
    }
    if (fb_video_get_double("time-pos", &q1) != 0) {
        fb_err_set(err, err_len, "video position unavailable while paused");
        goto done;
    }
    if (!probe_pump_ms(600, err, err_len)) {
        goto done;
    }
    if (fb_video_get_double("time-pos", &q2) != 0) {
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
        if (fb_video_set_paused(0) != 0) {
            fb_err_set(err, err_len, "could not resume libmpv");
            goto done;
        }
        while (GetTickCount64() - start < 3000) {
            if (!probe_pump_events(err, err_len)) {
                goto done;
            }
            double now = 0.0;
            if (fb_video_get_double("time-pos", &now) == 0 && now > saved + 0.02) {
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
    if (fb_video_get_double("time-pos", &r1) != 0) {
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
    if (fb_video_get_double("time-pos", &r2) != 0 || !(r2 > r1 + 0.1)) {
        fb_err_set(err, err_len, "video position did not advance after resume");
        goto done;
    }
    mem_resumed = probe_private_bytes();
    if (fb_video_set_paused(1) != 0) {
        fb_err_set(err, err_len, "could not pause libmpv before teardown");
        goto done;
    }
    fb_video_close();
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
        fb_video_close();
    }
    if (hwnd) {
        probe_destroy_window(hwnd, cls);
    }
    return ok ? 0 : -1;
}
