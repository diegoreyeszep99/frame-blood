// SPDX-License-Identifier: GPL-3.0-only
// Internal C interfaces between hosting, picture surface, libmpv player and probes.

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
#define FB_WM_MPV_WAKE (WM_APP + 1)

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

// picture.c: one DirectComposition still surface.
int fb_picture_create(HWND hwnd, const uint8_t *rgba, uint32_t w, uint32_t h,
                      uint8_t *err, size_t err_len);
int fb_picture_recreate(HWND hwnd, uint8_t *err, size_t err_len);
void fb_picture_detach(void);
void fb_picture_destroy(void);

// mpv.c: libmpv loaded from the executable directory, one player attached through wid.
int fb_video_check_dll(uint8_t *err, size_t err_len);
int fb_video_open(HWND hwnd, const uint8_t *path, size_t path_len,
                  uint32_t volume, int sound, uint8_t *err, size_t err_len);
int fb_video_recreate(HWND hwnd, uint8_t *err, size_t err_len);
void fb_video_detach(void);
void fb_video_close(void);
int fb_video_drain(uint8_t *err, size_t err_len);
int fb_video_get_flag(const char *name, int *out);
int fb_video_get_i64(const char *name, int64_t *out);
int fb_video_get_double(const char *name, double *out);
int fb_video_set_paused(int paused);
int fb_video_suspend(void);
int fb_video_resume(HWND hwnd, int paused, uint8_t *err, size_t err_len);
int fb_video_use_dll(const wchar_t *path, uint8_t *err, size_t err_len);

// probe.c: hidden-window pause probe with the real libmpv-2.dll.
int32_t fb_test_pause(const uint8_t *path, size_t path_len,
                      uint8_t *report, size_t report_len,
                      uint8_t *err, size_t err_len);

// Internal loader used by production and the missing-DLL probe.
HMODULE fb_load_dll_module(const wchar_t *path, uint8_t *err, size_t err_len);

#endif
