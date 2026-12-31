// SPDX-License-Identifier: GPL-3.0-only
// Internal C interfaces between hosting, picture surface, Media Foundation and libmpv players and probes.

#ifndef FB_INTERNAL_H
#define FB_INTERNAL_H

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <stdint.h>
#include <stddef.h>

// Keep in sync with MAX_DIMENSION and MAX_PIXELS in fit.blood.
// 16384 is also the D3D11 2D texture limit (D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION).
#define FB_MAX_DIMENSION 16384u
#define FB_MAX_PIXELS 67108864ull
#define FB_MAX_TARGETS 8
#define FB_WALLPAPER_CLASS_NAME L"FrameBloodWallpaper"
#define FB_WM_MPV_WAKE (WM_APP + 1)
#define FB_WM_VIDEO_EVENT (WM_APP + 2)
#define FB_VIDEO_EVENT_READY 1
#define FB_VIDEO_EVENT_START_FAILED 2
#define FB_VIDEO_EVENT_ERROR 3
#define FB_VIDEO_EVENT_RELEASED 4
#define FB_VIDEO_EVENT_HOST_ERROR 5
#define FB_VIDEO_EVENT_TARGETS 6
#define FB_VIDEO_EVENT_TARGET_CHECK 7

static inline void fb_err_clear(uint8_t *err, size_t cap) {
    if (err && cap > 0) {
        err[0] = 0;
    }
}

static inline void fb_err_append(uint8_t *err, size_t cap, size_t *at, const char *text) {
    if (!err || cap == 0) {
        return;
    }
    size_t i = *at;
    const char *p = text;
    while (*p != 0 && i + 1 < cap) {
        err[i++] = (uint8_t)*p++;
    }
    err[i] = 0;
    *at = i;
}

static inline void fb_err_append_u32(uint8_t *err, size_t cap, size_t *at, unsigned long value) {
    char digits[16];
    int n = 0;
    do {
        digits[n++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value != 0 && n < 16);
    for (int i = n - 1; i >= 0; i--) {
        char one[2] = { digits[i], 0 };
        fb_err_append(err, cap, at, one);
    }
}

static inline void fb_err_append_i32(uint8_t *err, size_t cap, size_t *at, int32_t value) {
    if (value < 0) {
        fb_err_append(err, cap, at, "-");
        fb_err_append_u32(err, cap, at, (unsigned long)(-(int64_t)value));
    } else {
        fb_err_append_u32(err, cap, at, (unsigned long)value);
    }
}

static inline void fb_err_append_hex32(uint8_t *err, size_t cap, size_t *at, uint32_t value) {
    static const char hex[] = "0123456789ABCDEF";
    char text[11];
    text[0] = '0';
    text[1] = 'x';
    for (int i = 0; i < 8; i++) {
        text[2 + i] = hex[(value >> (28 - i * 4)) & 0xFu];
    }
    text[10] = 0;
    fb_err_append(err, cap, at, text);
}

static inline void fb_err_set(uint8_t *err, size_t cap, const char *text) {
    size_t at = 0;
    fb_err_clear(err, cap);
    fb_err_append(err, cap, &at, text);
}

static inline void fb_err_set_win32(uint8_t *err, size_t cap, const char *text, unsigned long code) {
    size_t at = 0;
    fb_err_clear(err, cap);
    fb_err_append(err, cap, &at, text);
    fb_err_append(err, cap, &at, " (Win32 error ");
    fb_err_append_u32(err, cap, &at, code);
    fb_err_append(err, cap, &at, ")");
}

static inline void fb_err_set_hresult(uint8_t *err, size_t cap, const char *call, HRESULT hr) {
    size_t at = 0;
    fb_err_clear(err, cap);
    fb_err_append(err, cap, &at, call);
    fb_err_append(err, cap, &at, " failed (HRESULT ");
    fb_err_append_hex32(err, cap, &at, (uint32_t)hr);
    fb_err_append(err, cap, &at, ")");
}

// Blood (`@c_fn("frame_blood_cover_crop")`): cover crop rectangle in source pixels; shared
// by the Media Foundation video processor (mf.c) and the scene blit (scene_render.c).
int32_t frame_blood_cover_crop(uint64_t src_w, uint64_t src_h, uint64_t dst_w, uint64_t dst_h,
                               uint64_t out);

// pause_host.c: one-pass multi-monitor cover scan and system power facts.
void fb_pause_scan_covers(const HMONITOR *monitors, int monitor_count,
                          const HWND *own, int own_count, uint8_t *covered_out);
int fb_pause_query_battery(void);

// desktop.c: crash reporter installed by the wallpaper child hosts.
void fb_install_crash_filter(void);

// desktop.c: Explorer desktop z-order guard helpers (also exercised by probes).
int desktop_order_out_of_place(HWND parent, HWND defview, const HWND *own, int own_count);
void desktop_fix_order(HWND parent, HWND defview, const HWND *own, int own_count);
void desktop_guard_order(void);

// picture.c: one DirectComposition still surface per target slot, uploaded from BGRA.
int fb_picture_create(int slot, HWND hwnd, const uint8_t *bgra, uint32_t w, uint32_t h,
                      uint8_t *err, size_t err_len);
void fb_picture_detach(int slot);
void fb_picture_destroy_all(void);

// mpv.c: libmpv loaded from the executable directory, one player attached through wid.
int fb_mpv_dll_present(void);
int fb_mpv_open(HWND hwnd, const uint8_t *path, size_t path_len,
                uint32_t volume, int sound, uint8_t *err, size_t err_len);
void fb_mpv_detach(void);
void fb_mpv_close(void);
int fb_mpv_drain(uint8_t *err, size_t err_len);
int fb_mpv_get_flag(const char *name, int *out);
int fb_mpv_get_i64(const char *name, int64_t *out);
int fb_mpv_get_double(const char *name, double *out);
int fb_mpv_set_paused(int paused);
int fb_mpv_suspend(void);
int fb_mpv_resume(HWND hwnd, int paused, uint8_t *err, size_t err_len);
int fb_mpv_use_dll(const wchar_t *path, uint8_t *err, size_t err_len);

// mf.c: Media Foundation playback thread with a D3D11 video processor and
// two-buffer composition swapchain. UI thread owns the window and messages.
int fb_mf_dlls_ready(void);
void fb_mf_test_dlls_missing(int32_t on);
typedef struct FbMfStats {
    int ready;
    int running;
    int released;
    int paused;
    int wraps;
    int hw;
    int device_lost;
    uint64_t frames;
    uint64_t late;
    double first_pts;
    double last_pts;
    double saved_pos;
} FbMfStats;

typedef struct FbMfTargetSpec {
    uint64_t id;
    HWND hwnd;
    uint32_t width;
    uint32_t height;
    int present;
} FbMfTargetSpec;

typedef struct FbMfTargetStats {
    uint64_t id;
    uint64_t frames;
    double last_pts;
    int active;
    int present;
    uint32_t out_w;
    uint32_t out_h;
    int32_t src_x;
    int32_t src_y;
    int32_t src_w;
    int32_t src_h;
} FbMfTargetStats;

int fb_mf_set_targets(const FbMfTargetSpec *specs, int count);
int fb_mf_wait_targets(uint32_t timeout_ms);
int fb_mf_targets_applied(void);
void fb_mf_test_fail_target(uint64_t id, uint32_t count);
void fb_mf_test_hold_targets(uint32_t ms);
int fb_mf_open_start(const uint8_t *path, size_t path_len, uint32_t volume, int sound,
                     uint8_t *err, size_t err_len);
int fb_mf_resume(int start_paused, uint8_t *err, size_t err_len);
void fb_mf_set_paused(int paused);
int fb_mf_release_paused(void);
void fb_mf_stop(void);
void fb_mf_close(void);
uint32_t fb_mf_generation(void);
void fb_mf_test_set_saved_position(double pos);
double fb_mf_saved_position(void);
void fb_mf_get_stats(FbMfStats *out);
int fb_mf_get_target_stats(uint64_t id, FbMfTargetStats *out);
void fb_mf_get_error(uint8_t *err, size_t err_len);

// scene_render.c: D3D11 scene renderer worker (pass list from scene_plan.blood).
// Stop is asynchronous: request, poll until the old worker ended, start the next one.
int fb_scene_open_start(uint8_t *err, size_t err_len);
int fb_scene_resume(int start_paused, uint8_t *err, size_t err_len);
int fb_scene_set_targets(const FbMfTargetSpec *specs, int count);
int fb_scene_targets_applied(void);
void fb_scene_set_paused(int paused);
int fb_scene_release_paused(void);
void fb_scene_request_stop(void);
int fb_scene_poll_stopped(void);
int fb_scene_shutdown(int wait_ms);
uint32_t fb_scene_generation(void);
void fb_scene_get_error(uint8_t *err, size_t err_len);
int32_t fb_scene_steam_root(uint8_t *out, size_t out_len);
int32_t fb_scene_render_offscreen(const uint8_t *plan, size_t plan_len, uint32_t time_bits,
                                  uint32_t step_fps, uint8_t *pixels, size_t pixels_len,
                                  uint8_t *err, size_t err_len);
int32_t fb_scene_store_plan(const uint8_t *plan, size_t plan_len);
int32_t fb_scene_test_temp_dir(const uint8_t *path, size_t path_len);
int32_t fb_run_scene(uint32_t pause, uint32_t monitor_kind, uint32_t monitor_index,
                     uint8_t *err, size_t err_len);

// audio.c: WASAPI shared-mode renderer owned by the Media Foundation playback thread.
// Opening or feeding failures mark the renderer dead and degrade playback to silence.
typedef struct FbAudio FbAudio;

typedef struct FbAudioFormat {
    uint32_t rate;
    uint32_t channels;
} FbAudioFormat;

FbAudio *fb_audio_open(uint32_t volume, FbAudioFormat *fmt, uint8_t *err, size_t err_len);
void fb_audio_close(FbAudio *a);
int fb_audio_alive(const FbAudio *a);
const char *fb_audio_error(const FbAudio *a);
HANDLE fb_audio_event(const FbAudio *a);
uint32_t fb_audio_feed(FbAudio *a, const uint8_t *pcm, uint32_t frames, uint32_t src_channels,
                       double first_wall);
int fb_audio_start_pending(const FbAudio *a, double *at_wall);
int fb_audio_start_due(FbAudio *a, double now);
void fb_audio_flush(FbAudio *a);

// probe.c: hidden-window probes with the real files.
int32_t fb_test_pause(const uint8_t *path, size_t path_len,
                      uint8_t *report, size_t report_len,
                      uint8_t *err, size_t err_len);
int32_t fb_test_mf(const uint8_t *path, size_t path_len,
                   uint8_t *report, size_t report_len,
                   uint8_t *err, size_t err_len);
int32_t fb_test_mf_file(const uint8_t *path, size_t path_len, uint32_t gif_flag,
                        uint8_t *report, size_t report_len,
                        uint8_t *err, size_t err_len);
int32_t fb_test_mf_resume_past_end(const uint8_t *path, size_t path_len,
                                   uint8_t *report, size_t report_len,
                                   uint8_t *err, size_t err_len);
int32_t fb_test_mf_no_frames(const uint8_t *path, size_t path_len,
                             uint8_t *report, size_t report_len,
                             uint8_t *err, size_t err_len);
int32_t fb_test_mf_stale(const uint8_t *path, size_t path_len,
                         uint8_t *report, size_t report_len,
                         uint8_t *err, size_t err_len);
int32_t fb_test_mf_multi(const uint8_t *path, size_t path_len,
                         uint8_t *report, size_t report_len,
                         uint8_t *err, size_t err_len);
int32_t fb_test_callbacks(uint8_t *report, size_t report_len,
                          uint8_t *err, size_t err_len);
int32_t fb_test_two_mpv_sound(const uint8_t *path, size_t path_len,
                              uint8_t *report, size_t report_len,
                              uint8_t *err, size_t err_len);
int32_t fb_test_crash_report(uint8_t *report, size_t report_len,
                             uint8_t *err, size_t err_len);

// Internal loader used by production and the missing-DLL probe.
HMODULE fb_load_dll_module(const wchar_t *path, uint8_t *err, size_t err_len);

#endif
