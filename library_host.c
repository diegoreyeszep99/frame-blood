// SPDX-License-Identifier: GPL-3.0-only
// Native pieces for the library window: Media Foundation video thumbnails,
// the native multi-select file picker, and small process probes for tests.
// No window, swapchain, D3D device or manager state is created here.

#include "fb_internal.h"
#include <objbase.h>
#include <shobjidl.h>
#include <shlwapi.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mfobjects.h>
#include <propidl.h>
#include <psapi.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wincodec.h>

#define LH_MAX_READS 150u
#define LH_PICK_LIMIT 500u
// Project previews are untrusted picture files: at most 4096 x 4096 pixels.
#define LH_PREVIEW_MAX_PIXELS 16777216ull

void fb_library_free(uint64_t handle);

// Manual interface ids: plain C has no __uuidof.
static const GUID LH_IID_IFileOpenDialog = {
    0xd57c7288, 0xd4ad, 0x4768, { 0xbe, 0x02, 0x9d, 0x96, 0x95, 0x32, 0xd9, 0x60 }
};
static const GUID LH_CLSID_FileOpenDialog = {
    0xDC1C5A9C, 0xE88A, 0x4dde, { 0xA5, 0xA1, 0x60, 0xF8, 0x2A, 0x20, 0xAE, 0xF7 }
};
static const GUID LH_IID_IMF2DBuffer = {
    0x7DC9D5F9, 0x9ED9, 0x44ec, { 0x9B, 0xBF, 0x06, 0x00, 0xBB, 0x58, 0x9F, 0xBB }
};
static const GUID LH_GUID_NULL = { 0, 0, 0, { 0, 0, 0, 0, 0, 0, 0, 0 } };

// Existing pure cover-fit rectangle used by the video wallpaper path.
extern int32_t frame_blood_cover_crop(uint64_t src_w, uint64_t src_h, uint64_t dst_w,
                                      uint64_t dst_h, uint64_t out);

#define LH_REL(p) \
    do { \
        if (p) { \
            (p)->lpVtbl->Release(p); \
            (p) = NULL; \
        } \
    } while (0)

static void lh_err_hr(uint8_t *err, size_t cap, const char *text, HRESULT hr) {
    if (!err || cap == 0) {
        return;
    }
    size_t at = 0;
    fb_err_clear(err, cap);
    fb_err_append(err, cap, &at, text);
    fb_err_append(err, cap, &at, " (HRESULT ");
    fb_err_append_hex32(err, cap, &at, (uint32_t)hr);
    fb_err_append(err, cap, &at, ")");
}

static void lh_read_color(IMFMediaType *type, UINT32 *matrix, UINT32 *range,
                          int *have_matrix, int *have_range) {
    *have_matrix = 0;
    *have_range = 0;
    if (!type) {
        return;
    }
    UINT32 value = 0;
    if (SUCCEEDED(type->lpVtbl->GetUINT32(type, &MF_MT_YUV_MATRIX, &value))) {
        *matrix = value;
        *have_matrix = 1;
    }
    if (SUCCEEDED(type->lpVtbl->GetUINT32(type, &MF_MT_VIDEO_NOMINAL_RANGE, &value))) {
        *range = value;
        *have_range = 1;
    }
}

static wchar_t *lh_utf8_to_wide(const uint8_t *src, size_t len) {
    if (!src || len == 0 || len > 0x7FFFFFFFu || memchr(src, 0, len) != NULL) {
        return NULL;
    }
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src,
                                   (int)len, NULL, 0);
    if (need <= 0) {
        return NULL;
    }
    wchar_t *out = (wchar_t *)malloc(((size_t)need + 1u) * sizeof(wchar_t));
    if (!out) {
        return NULL;
    }
    int got = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src,
                                  (int)len, out, need);
    if (got <= 0) {
        free(out);
        return NULL;
    }
    out[got] = 0;
    return out;
}

// ---------------------------------------------------------------------------
// Video thumbnails

typedef struct ThumbState {
    int com_owned;
    int mf_started;
    wchar_t *wpath;
    IStream *file;
    IMFByteStream *bs;
    IMFAttributes *attrs;
    IMFSourceReader *reader;
    IMFMediaType *out_type;
    IMFMediaType *cur_type;
    IMFSample *sample;
    IMFMediaBuffer *buffer;
    IMF2DBuffer *buf2d;
    int locked2d;
    int locked1d;
    BYTE *scan0;
    LONG pitch;
} ThumbState;

static void thumb_state_close(ThumbState *s) {
    if (s->locked2d && s->buf2d) {
        (void)s->buf2d->lpVtbl->Unlock2D(s->buf2d);
        s->locked2d = 0;
    }
    if (s->locked1d && s->buffer) {
        (void)s->buffer->lpVtbl->Unlock(s->buffer);
        s->locked1d = 0;
    }
    LH_REL(s->buf2d);
    LH_REL(s->buffer);
    LH_REL(s->sample);
    LH_REL(s->cur_type);
    LH_REL(s->out_type);
    LH_REL(s->reader);
    LH_REL(s->attrs);
    LH_REL(s->bs);
    LH_REL(s->file);
    free(s->wpath);
    s->wpath = NULL;
    if (s->mf_started) {
        MFShutdown();
        s->mf_started = 0;
    }
    if (s->com_owned) {
        CoUninitialize();
        s->com_owned = 0;
    }
}

static uint8_t clamp_round(double v) {
    int n = (int)(v + 0.5);
    if (n < 0) {
        n = 0;
    }
    if (n > 255) {
        n = 255;
    }
    return (uint8_t)n;
}

// YUY2 from Media Foundation is packed Y0 U Y1 V; convert with the stream's
// matrix and range into straight RGBA.
static void lh_yuv_to_rgb(uint8_t yv, uint8_t uv, uint8_t vv, int bt709, int full_range,
                          uint8_t *rgb) {
    double y, cb, cr;
    if (full_range) {
        y = (double)yv / 255.0;
        cb = ((double)uv - 128.0) / 255.0;
        cr = ((double)vv - 128.0) / 255.0;
    } else {
        y = ((double)yv - 16.0) / 219.0;
        cb = ((double)uv - 128.0) / 224.0;
        cr = ((double)vv - 128.0) / 224.0;
    }
    double r, g, b;
    if (bt709) {
        r = y + 1.5748 * cr;
        g = y - 0.1873 * cb - 0.4681 * cr;
        b = y + 1.8556 * cb;
    } else {
        r = y + 1.402 * cr;
        g = y - 0.344136 * cb - 0.714136 * cr;
        b = y + 1.772 * cb;
    }
    rgb[0] = clamp_round(r * 255.0);
    rgb[1] = clamp_round(g * 255.0);
    rgb[2] = clamp_round(b * 255.0);
}

static void lh_yuy2_sample(const uint8_t *base, int64_t pitch, uint32_t x, uint32_t y,
                           int bt709, int full_range, uint8_t *rgb) {
    const uint8_t *row = base + (int64_t)y * pitch;
    const uint8_t *pair = row + (uint64_t)(x / 2u) * 4u;
    uint8_t yy = (x & 1u) != 0 ? pair[2] : pair[0];
    lh_yuv_to_rgb(yy, pair[1], pair[3], bt709, full_range, rgb);
}

static void thumb_scale_rgba(const uint8_t *base, int64_t pitch, uint32_t cx, uint32_t cy,
                             uint32_t cw, uint32_t ch, uint32_t dw, uint32_t dh,
                             int bt709, int full_range, uint8_t *out) {
    if (cw >= dw && ch >= dh) {
        for (uint32_t dy = 0; dy < dh; dy++) {
            uint64_t y0 = (uint64_t)cy + ((uint64_t)dy * (uint64_t)ch) / (uint64_t)dh;
            uint64_t y1 = (uint64_t)cy + ((uint64_t)(dy + 1u) * (uint64_t)ch) / (uint64_t)dh;
            if (y1 <= y0) {
                y1 = y0 + 1u;
            }
            for (uint32_t dx = 0; dx < dw; dx++) {
                uint64_t x0 = (uint64_t)cx + ((uint64_t)dx * (uint64_t)cw) / (uint64_t)dw;
                uint64_t x1 = (uint64_t)cx + ((uint64_t)(dx + 1u) * (uint64_t)cw) / (uint64_t)dw;
                if (x1 <= x0) {
                    x1 = x0 + 1u;
                }
                uint64_t sr = 0, sg = 0, sb = 0;
                for (uint64_t y = y0; y < y1; y++) {
                    for (uint64_t x = x0; x < x1; x++) {
                        uint8_t rgb[3];
                        lh_yuy2_sample(base, pitch, (uint32_t)x, (uint32_t)y, bt709, full_range,
                                       rgb);
                        sr += rgb[0];
                        sg += rgb[1];
                        sb += rgb[2];
                    }
                }
                uint64_t n = (y1 - y0) * (x1 - x0);
                uint8_t *o = out + ((uint64_t)dy * (uint64_t)dw + (uint64_t)dx) * 4u;
                o[0] = (uint8_t)((sr + n / 2u) / n);
                o[1] = (uint8_t)((sg + n / 2u) / n);
                o[2] = (uint8_t)((sb + n / 2u) / n);
                o[3] = 255;
            }
        }
        return;
    }
    for (uint32_t dy = 0; dy < dh; dy++) {
        double sy = ((double)dy + 0.5) * (double)ch / (double)dh - 0.5;
        if (sy < 0.0) {
            sy = 0.0;
        }
        if (sy > (double)(ch - 1u)) {
            sy = (double)(ch - 1u);
        }
        uint32_t y0 = (uint32_t)sy;
        uint32_t y1 = y0 + 1u < ch ? y0 + 1u : y0;
        double fy = sy - (double)y0;
        for (uint32_t dx = 0; dx < dw; dx++) {
            double sx = ((double)dx + 0.5) * (double)cw / (double)dw - 0.5;
            if (sx < 0.0) {
                sx = 0.0;
            }
            if (sx > (double)(cw - 1u)) {
                sx = (double)(cw - 1u);
            }
            uint32_t x0 = (uint32_t)sx;
            uint32_t x1 = x0 + 1u < cw ? x0 + 1u : x0;
            double fx = sx - (double)x0;
            uint8_t c00[3], c10[3], c01[3], c11[3];
            lh_yuy2_sample(base, pitch, cx + x0, cy + y0, bt709, full_range, c00);
            lh_yuy2_sample(base, pitch, cx + x1, cy + y0, bt709, full_range, c10);
            lh_yuy2_sample(base, pitch, cx + x0, cy + y1, bt709, full_range, c01);
            lh_yuy2_sample(base, pitch, cx + x1, cy + y1, bt709, full_range, c11);
            double w00 = (1.0 - fx) * (1.0 - fy);
            double w10 = fx * (1.0 - fy);
            double w01 = (1.0 - fx) * fy;
            double w11 = fx * fy;
            uint8_t *o = out + ((uint64_t)dy * (uint64_t)dw + (uint64_t)dx) * 4u;
            for (int ch = 0; ch < 3; ch++) {
                o[ch] = clamp_round(w00 * c00[ch] + w10 * c10[ch] + w01 * c01[ch] +
                                    w11 * c11[ch]);
            }
            o[3] = 255;
        }
    }
}

// Decodes one early frame with a source reader in system memory. The caller
// must keep the thread's COM state compatible: CoInitializeEx(MTA) is tried
// and RPC_E_CHANGED_MODE (an existing STA) is accepted.
static int32_t thumb_frame_impl(const uint8_t *path, size_t path_len, uint32_t dst_w, uint32_t dst_h,
                                  uint8_t *out, size_t out_cap, uint8_t *err, size_t err_len,
                                  const volatile int *cancel) {
    fb_err_clear(err, err_len);
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "invalid video path");
        return 1;
    }
    if (!out || dst_w == 0 || dst_h == 0 || dst_w > FB_MAX_DIMENSION || dst_h > FB_MAX_DIMENSION ||
        (uint64_t)dst_w * (uint64_t)dst_h > FB_MAX_PIXELS) {
        fb_err_set(err, err_len, "invalid thumbnail size");
        return 1;
    }
    uint64_t need = (uint64_t)dst_w * (uint64_t)dst_h * 4u;
    if ((uint64_t)out_cap < need) {
        fb_err_set(err, err_len, "thumbnail buffer is too small");
        return 1;
    }

    ThumbState s;
    memset(&s, 0, sizeof(s));
    int32_t rc = 1;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        s.com_owned = 1;
    } else if (hr != RPC_E_CHANGED_MODE) {
        lh_err_hr(err, err_len, "the video reader could not initialize COM", hr);
        return 1;
    }
    if (!fb_mf_dlls_ready()) {
        fb_err_set(err, err_len, "Media Foundation did not start");
        goto done;
    }
    hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "Media Foundation could not start", hr);
        goto done;
    }
    s.mf_started = 1;

    s.wpath = lh_utf8_to_wide(path, path_len);
    if (!s.wpath) {
        fb_err_set(err, err_len, "invalid video path");
        goto done;
    }
    hr = SHCreateStreamOnFileEx(s.wpath, STGM_READ | STGM_SHARE_DENY_WRITE,
                                FILE_ATTRIBUTE_NORMAL, FALSE, NULL, &s.file);
    if (FAILED(hr)) {
        if (hr == HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND) ||
            hr == HRESULT_FROM_WIN32(ERROR_PATH_NOT_FOUND)) {
            fb_err_set(err, err_len, "video file not found");
        } else {
            lh_err_hr(err, err_len, "cannot open the video file", hr);
        }
        goto done;
    }
    // Wrap the local file in a byte stream so Media Foundation cannot resolve
    // external references or paths from the container.
    hr = MFCreateMFByteStreamOnStream(s.file, &s.bs);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "cannot open the video file", hr);
        goto done;
    }
    hr = MFCreateAttributes(&s.attrs, 4);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the video reader could not be prepared", hr);
        goto done;
    }
    hr = s.attrs->lpVtbl->SetUINT32(s.attrs, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    if (SUCCEEDED(hr)) {
        hr = s.attrs->lpVtbl->SetUINT32(s.attrs, &MF_SOURCE_READER_DISABLE_DXVA, TRUE);
    }
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the video reader could not be prepared", hr);
        goto done;
    }
    hr = MFCreateSourceReaderFromByteStream(s.bs, s.attrs, &s.reader);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the video file is unsupported or corrupt", hr);
        goto done;
    }
    (void)s.reader->lpVtbl->SetStreamSelection(s.reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    hr = s.reader->lpVtbl->SetStreamSelection(s.reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the video file has no video stream", hr);
        goto done;
    }
    hr = MFCreateMediaType(&s.out_type);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the video reader could not be prepared", hr);
        goto done;
    }
    hr = s.out_type->lpVtbl->SetGUID(s.out_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    if (SUCCEEDED(hr)) {
        hr = s.out_type->lpVtbl->SetGUID(s.out_type, &MF_MT_SUBTYPE, &MFVideoFormat_YUY2);
    }
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the video reader could not be prepared", hr);
        goto done;
    }
    hr = s.reader->lpVtbl->SetCurrentMediaType(s.reader,
                                               (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                               NULL, s.out_type);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the video file is unsupported or corrupt", hr);
        goto done;
    }
    hr = s.reader->lpVtbl->GetCurrentMediaType(s.reader,
                                               (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                               &s.cur_type);
    if (FAILED(hr) || !s.cur_type) {
        lh_err_hr(err, err_len, "the video file is unsupported or corrupt", hr);
        goto done;
    }
    GUID subtype;
    memset(&subtype, 0, sizeof(subtype));
    if (FAILED(s.cur_type->lpVtbl->GetGUID(s.cur_type, &MF_MT_SUBTYPE, &subtype)) ||
        !IsEqualGUID(&subtype, &MFVideoFormat_YUY2)) {
        fb_err_set(err, err_len, "the video frame could not be converted to RGBA");
        goto done;
    }
    UINT64 packed_size = 0;
    if (FAILED(s.cur_type->lpVtbl->GetUINT64(s.cur_type, &MF_MT_FRAME_SIZE, &packed_size))) {
        fb_err_set(err, err_len, "the video has invalid dimensions");
        goto done;
    }
    uint32_t src_w = (uint32_t)(packed_size >> 32);
    uint32_t src_h = (uint32_t)(packed_size & 0xFFFFFFFFu);
    if (src_w == 0 || src_h == 0 || src_w > FB_MAX_DIMENSION || src_h > FB_MAX_DIMENSION ||
        (uint64_t)src_w * (uint64_t)src_h > FB_MAX_PIXELS) {
        fb_err_set(err, err_len, "the video has invalid dimensions");
        goto done;
    }
    LONG min_row_bytes = (LONG)(((src_w + 1u) / 2u) * 4u);
    UINT32 stride_attr = 0;
    int have_stride = SUCCEEDED(s.cur_type->lpVtbl->GetUINT32(
        s.cur_type, &MF_MT_DEFAULT_STRIDE, &stride_attr)) ? 1 : 0;
    LONG default_pitch = have_stride ? (LONG)(int32_t)stride_attr : min_row_bytes;
    if (default_pitch == 0) {
        default_pitch = min_row_bytes;
    }

    UINT32 matrix = 0, range = 0;
    int have_matrix = 0, have_range = 0;
    IMFMediaType *native = NULL;
    if (SUCCEEDED(s.reader->lpVtbl->GetNativeMediaType(
            s.reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native)) && native) {
        lh_read_color(native, &matrix, &range, &have_matrix, &have_range);
        LH_REL(native);
    }
    if (!have_matrix || !have_range) {
        UINT32 m2 = 0, r2 = 0;
        int hm2 = 0, hr2 = 0;
        lh_read_color(s.cur_type, &m2, &r2, &hm2, &hr2);
        if (!have_matrix && hm2) {
            matrix = m2;
            have_matrix = 1;
        }
        if (!have_range) {
            range = r2;
            have_range = hr2;
        }
    }
    int bt709 = src_h >= 720 ? 1 : 0;
    if (have_matrix) {
        if (matrix == MFVideoTransferMatrix_BT709) {
            bt709 = 1;
        } else if (matrix == MFVideoTransferMatrix_BT601 ||
                   matrix == MFVideoTransferMatrix_SMPTE240M) {
            bt709 = 0;
        }
    }
    int full_range = 0;
    if (have_range) {
        if (range == MFNominalRange_0_255) {
            full_range = 1;
        } else if (range == MFNominalRange_16_235) {
            full_range = 0;
        }
    }

    double duration = 0.0;
    PROPVARIANT pv;
    memset(&pv, 0, sizeof(pv));
    if (SUCCEEDED(s.reader->lpVtbl->GetPresentationAttribute(
            s.reader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &pv))) {
        if (pv.vt == VT_UI8) {
            duration = (double)pv.uhVal.QuadPart / 1e7;
        } else if (pv.vt == VT_I8) {
            duration = (double)pv.hVal.QuadPart / 1e7;
        }
    }
    PropVariantClear(&pv);

    double target = duration > 1.0 ? 1.0 : 0.0;
    if (target > 0.0) {
        PROPVARIANT var;
        memset(&var, 0, sizeof(var));
        var.vt = VT_I8;
        var.hVal.QuadPart = (LONGLONG)(target * 1e7);
        hr = s.reader->lpVtbl->SetCurrentPosition(s.reader, &LH_GUID_NULL, &var);
        if (FAILED(hr)) {
            target = 0.0;
        }
    }

    int retried_start = 0;
    int have_sample = 0;
    for (uint32_t reads = 0; reads < LH_MAX_READS && !have_sample; reads++) {
        if (cancel && *cancel) {
            fb_err_set(err, err_len, "cancelled");
            goto done;
        }
        DWORD actual = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = NULL;
        hr = s.reader->lpVtbl->ReadSample(s.reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM,
                                          0, &actual, &flags, &ts, &sample);
        if (FAILED(hr)) {
            LH_REL(sample);
            lh_err_hr(err, err_len, "the video file is unsupported or corrupt", hr);
            goto done;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            LH_REL(sample);
            if (target > 0.0 && !retried_start) {
                PROPVARIANT var;
                memset(&var, 0, sizeof(var));
                var.vt = VT_I8;
                var.hVal.QuadPart = 0;
                hr = s.reader->lpVtbl->SetCurrentPosition(s.reader, &LH_GUID_NULL, &var);
                if (FAILED(hr)) {
                    lh_err_hr(err, err_len, "the video file is unsupported or corrupt", hr);
                    goto done;
                }
                target = 0.0;
                retried_start = 1;
                continue;
            }
            break;
        }
        if (!sample) {
            continue;
        }
        double pts = (double)ts / 1e7;
        if (target > 0.0 && pts + 0.05 < target && reads + 1u < LH_MAX_READS) {
            LH_REL(sample);
            continue;
        }
        s.sample = sample;
        have_sample = 1;
    }
    if (!have_sample || !s.sample) {
        fb_err_set(err, err_len, "the video has no readable frames");
        goto done;
    }

    hr = s.sample->lpVtbl->ConvertToContiguousBuffer(s.sample, &s.buffer);
    if (FAILED(hr) || !s.buffer) {
        lh_err_hr(err, err_len, "the video frame could not be read", hr);
        goto done;
    }
    hr = s.buffer->lpVtbl->QueryInterface(s.buffer, &LH_IID_IMF2DBuffer, (void **)&s.buf2d);
    if (SUCCEEDED(hr) && s.buf2d) {
        hr = s.buf2d->lpVtbl->Lock2D(s.buf2d, &s.scan0, &s.pitch);
        if (FAILED(hr) || !s.scan0) {
            LH_REL(s.buf2d);
            lh_err_hr(err, err_len, "the video frame could not be read", hr);
            goto done;
        }
        s.locked2d = 1;
    } else {
        s.buf2d = NULL;
        BYTE *ptr = NULL;
        DWORD cap = 0;
        DWORD len = 0;
        hr = s.buffer->lpVtbl->Lock(s.buffer, &ptr, &cap, &len);
        if (FAILED(hr) || !ptr) {
            lh_err_hr(err, err_len, "the video frame could not be read", hr);
            goto done;
        }
        s.locked1d = 1;
        s.pitch = default_pitch;
        int64_t fallback_pitch = (int64_t)s.pitch;
        int64_t fallback_apitch = fallback_pitch < 0 ? -fallback_pitch : fallback_pitch;
        uint64_t min_bytes = (uint64_t)fallback_apitch * (uint64_t)(src_h - 1u) +
                             (uint64_t)min_row_bytes;
        if (fallback_apitch < (int64_t)min_row_bytes || (uint64_t)len < min_bytes) {
            fb_err_set(err, err_len, "the video frame is truncated");
            goto done;
        }
        if (fallback_pitch < 0) {
            s.scan0 = ptr + (int64_t)(-fallback_pitch) * (int64_t)(src_h - 1u);
        } else {
            s.scan0 = ptr;
        }
    }

    int64_t pitch = (int64_t)s.pitch;
    int64_t apitch = pitch < 0 ? -pitch : pitch;
    if (apitch < (int64_t)min_row_bytes || apitch > (int64_t)min_row_bytes + 65536) {
        fb_err_set(err, err_len, "the video frame stride is invalid");
        goto done;
    }

    uint64_t crop[4] = { 0, 0, 0, 0 };
    if (!frame_blood_cover_crop((uint64_t)src_w, (uint64_t)src_h, (uint64_t)dst_w,
                                (uint64_t)dst_h, (uint64_t)(uintptr_t)crop) ||
        crop[2] == 0 || crop[3] == 0 ||
        crop[0] + crop[2] > (uint64_t)src_w || crop[1] + crop[3] > (uint64_t)src_h) {
        fb_err_set(err, err_len, "the thumbnail crop could not be calculated");
        goto done;
    }
    thumb_scale_rgba(s.scan0, pitch, (uint32_t)crop[0], (uint32_t)crop[1],
                     (uint32_t)crop[2], (uint32_t)crop[3], dst_w, dst_h, bt709, full_range,
                     out);
    rc = 0;

done:
    thumb_state_close(&s);
    return rc;
}

// ---------------------------------------------------------------------------
// Thumbnail disk cache and internal child process.

#define LH_THUMB_HEADER_SIZE 16u
#define LH_THUMB_VERSION 1u
#define LH_THUMB_TIMEOUT_MS 30000u
#define LH_THUMB_CACHE_LIMIT (128ull * 1024ull * 1024ull)
#define LH_PATH_CAP 1024u
#define LH_WBUF_CAP 32768u

static wchar_t g_thumb_test_cache[LH_PATH_CAP];
static int g_thumb_test_cache_set;
static uint64_t g_thumb_test_limit;
static wchar_t g_thumb_test_localappdata[LH_PATH_CAP];
static int g_thumb_test_localappdata_set;
static wchar_t g_thumb_test_child_mode[64];
static volatile LONG g_thumb_temp_seq;
static volatile LONG g_thumb_test_spawn_count;
static volatile LONG g_thumb_test_last_pid;

static int lh_wcopy(wchar_t *dst, size_t cap, const wchar_t *src) {
    size_t n = wcslen(src);
    if (n >= cap) {
        return 0;
    }
    memcpy(dst, src, (n + 1u) * sizeof(wchar_t));
    return 1;
}

static int lh_wpath_join(wchar_t *dst, size_t cap, const wchar_t *dir, const wchar_t *leaf) {
    size_t a = wcslen(dir);
    size_t b = wcslen(leaf);
    if (a + 1u + b >= cap) {
        return 0;
    }
    memcpy(dst, dir, a * sizeof(wchar_t));
    dst[a] = L'\\';
    memcpy(dst + a + 1u, leaf, (b + 1u) * sizeof(wchar_t));
    return 1;
}

static int64_t lh_wide_to_utf8_out(const wchar_t *src, uint8_t *out, size_t cap) {
    if (!src || !out || cap == 0) {
        return -1;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, src, -1, NULL, 0, NULL, NULL);
    if (need <= 1) {
        return -1;
    }
    int got = WideCharToMultiByte(CP_UTF8, 0, src, -1, (char *)out, (int)cap, NULL, NULL);
    if (got <= 1) {
        return -1;
    }
    return (int64_t)(got - 1);
}

static int lh_thumb_localappdata_ok(const wchar_t *path) {
    if (!path) {
        return 0;
    }
    if (!((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z'))) {
        return 0;
    }
    if (path[1] != L':') {
        return 0;
    }
    return path[2] == L'\\' || path[2] == L'/';
}

static int lh_thumb_cache_dir(wchar_t *out, size_t cap) {
    if (g_thumb_test_cache_set) {
        return lh_wcopy(out, cap, g_thumb_test_cache);
    }
    wchar_t local[LH_PATH_CAP];
    if (g_thumb_test_localappdata_set) {
        if (!lh_wcopy(local, LH_PATH_CAP, g_thumb_test_localappdata)) {
            return 0;
        }
    } else {
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", local, (DWORD)cap);
        if (n == 0 || n >= cap) {
            return 0;
        }
    }
    if (!lh_thumb_localappdata_ok(local)) {
        return 0;
    }
    static const wchar_t tail[] = L"\\frame-blood\\thumbs";
    size_t len = wcslen(local);
    size_t tlen = wcslen(tail);
    if (len + tlen >= cap) {
        return 0;
    }
    memcpy(out, local, len * sizeof(wchar_t));
    memcpy(out + len, tail, (tlen + 1u) * sizeof(wchar_t));
    return 1;
}

static int lh_thumb_ensure_dir(const wchar_t *dir) {
    size_t len = wcslen(dir);
    if (len == 0 || len >= LH_PATH_CAP) {
        return 0;
    }
    wchar_t buf[LH_PATH_CAP];
    memcpy(buf, dir, (len + 1u) * sizeof(wchar_t));
    for (size_t i = 3u; i <= len; i++) {
        if (i == len || buf[i] == L'\\' || buf[i] == L'/') {
            wchar_t saved = buf[i];
            buf[i] = 0;
            if (!CreateDirectoryW(buf, NULL) && GetLastError() != ERROR_ALREADY_EXISTS) {
                buf[i] = saved;
                return 0;
            }
            buf[i] = saved;
        }
    }
    DWORD attrs = GetFileAttributesW(dir);
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) &&
                   !(attrs & FILE_ATTRIBUTE_REPARSE_POINT)
               ? 1
               : 0;
}

static int lh_thumb_source_info(const wchar_t *wpath, uint64_t *size, uint64_t *mtime) {
    WIN32_FILE_ATTRIBUTE_DATA fad;
    if (!GetFileAttributesExW(wpath, GetFileExInfoStandard, &fad)) {
        return 0;
    }
    if (fad.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        return 0;
    }
    *size = ((uint64_t)fad.nFileSizeHigh << 32) | (uint64_t)fad.nFileSizeLow;
    *mtime = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) |
             (uint64_t)fad.ftLastWriteTime.dwLowDateTime;
    return 1;
}

static uint64_t lh_fnv1a(uint64_t h, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; i++) {
        h ^= (uint64_t)data[i];
        h *= 1099511628211ull;
    }
    return h;
}

static void lh_put_u32le(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)((v >> 24) & 0xFFu);
}

static void lh_put_u64le(uint8_t *p, uint64_t v) {
    lh_put_u32le(p, (uint32_t)(v & 0xFFFFFFFFu));
    lh_put_u32le(p + 4u, (uint32_t)(v >> 32));
}

static uint32_t lh_get_u32le(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static void lh_thumb_key(const uint8_t *path, size_t path_len, uint64_t size, uint64_t mtime,
                         uint32_t w, uint32_t h, wchar_t key[33]) {
    uint8_t meta[24];
    lh_put_u32le(meta, w);
    lh_put_u32le(meta + 4u, h);
    lh_put_u64le(meta + 8u, size);
    lh_put_u64le(meta + 16u, mtime);
    uint64_t a = lh_fnv1a(14695981039346656037ull, meta, sizeof(meta));
    a = lh_fnv1a(a, path, path_len);
    uint64_t b = lh_fnv1a(1099511628211ull, path, path_len);
    b = lh_fnv1a(b, meta, sizeof(meta));
    static const wchar_t hex[] = L"0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        key[i] = hex[(a >> (60 - i * 4)) & 0xFu];
        key[16 + i] = hex[(b >> (60 - i * 4)) & 0xFu];
    }
    key[32] = 0;
}

static void lh_u64_hex16(uint64_t v, wchar_t out[17]) {
    static const wchar_t hex[] = L"0123456789abcdef";
    for (int i = 0; i < 16; i++) {
        out[i] = hex[(v >> (60 - i * 4)) & 0xFu];
    }
    out[16] = 0;
}

static uint64_t lh_thumb_temp_tag(void) {
    uint64_t seq = (uint64_t)InterlockedIncrement(&g_thumb_temp_seq);
    uint64_t pid = (uint64_t)GetCurrentProcessId();
    uint64_t tick = GetTickCount64();
    return ((pid & 0xFFFFull) << 48) ^ (seq * 0x9E3779B97F4A7C15ull) ^
           (tick * 0xBF58476D1CE4E5B9ull);
}

static int lh_thumb_entry_paths(const wchar_t *dir, const uint8_t *path, size_t path_len,
                                uint64_t size, uint64_t mtime, uint32_t w, uint32_t h,
                                wchar_t *entry, wchar_t *temp) {
    wchar_t key[33];
    lh_thumb_key(path, path_len, size, mtime, w, h, key);
    wchar_t base[LH_PATH_CAP];
    if (!lh_wpath_join(base, LH_PATH_CAP, dir, key)) {
        return 0;
    }
    size_t bl = wcslen(base);
    if (bl + 22u >= LH_PATH_CAP) {
        return 0;
    }
    memcpy(entry, base, bl * sizeof(wchar_t));
    memcpy(entry + bl, L".thm", 5u * sizeof(wchar_t));
    wchar_t tag[17];
    lh_u64_hex16(lh_thumb_temp_tag(), tag);
    memcpy(temp, base, bl * sizeof(wchar_t));
    temp[bl] = L'_';
    memcpy(temp + bl + 1u, tag, 16u * sizeof(wchar_t));
    memcpy(temp + bl + 17u, L".tmp", 5u * sizeof(wchar_t));
    return 1;
}

static void lh_thumb_header(uint8_t *hdr, uint32_t w, uint32_t h) {
    hdr[0] = 'F';
    hdr[1] = 'B';
    hdr[2] = 'T';
    hdr[3] = 'H';
    lh_put_u32le(hdr + 4u, LH_THUMB_VERSION);
    lh_put_u32le(hdr + 8u, w);
    lh_put_u32le(hdr + 12u, h);
}

static int lh_thumb_header_ok(const uint8_t *hdr, uint32_t w, uint32_t h) {
    return hdr[0] == 'F' && hdr[1] == 'B' && hdr[2] == 'T' && hdr[3] == 'H' &&
           lh_get_u32le(hdr + 4u) == LH_THUMB_VERSION &&
           lh_get_u32le(hdr + 8u) == w && lh_get_u32le(hdr + 12u) == h;
}

static int lh_read_exact(HANDLE f, uint8_t *buf, size_t n) {
    size_t got = 0;
    while (got < n) {
        size_t left = n - got;
        DWORD chunk = left > 0xFFFFFFFFu ? 0xFFFFFFFFu : (DWORD)left;
        DWORD r = 0;
        if (!ReadFile(f, buf + got, chunk, &r, NULL) || r == 0) {
            return 0;
        }
        got += (size_t)r;
    }
    return 1;
}

static int lh_write_exact(HANDLE f, const uint8_t *buf, size_t n) {
    size_t put = 0;
    while (put < n) {
        size_t left = n - put;
        DWORD chunk = left > 0xFFFFFFFFu ? 0xFFFFFFFFu : (DWORD)left;
        DWORD w = 0;
        if (!WriteFile(f, buf + put, chunk, &w, NULL) || w == 0) {
            return 0;
        }
        put += (size_t)w;
    }
    return 1;
}

static int lh_thumb_cache_read(const wchar_t *entry, uint32_t w, uint32_t h, uint8_t *out,
                               size_t need) {
    DWORD attrs = GetFileAttributesW(entry);
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
        return 0;
    }
    HANDLE f = CreateFileW(entry, GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (f == INVALID_HANDLE_VALUE) {
        return 0;
    }
    int ok = 0;
    LARGE_INTEGER sz;
    uint64_t expected = (uint64_t)LH_THUMB_HEADER_SIZE + (uint64_t)need;
    if (GetFileSizeEx(f, &sz) && sz.QuadPart >= 0 && (uint64_t)sz.QuadPart == expected) {
        uint8_t hdr[LH_THUMB_HEADER_SIZE];
        if (lh_read_exact(f, hdr, sizeof(hdr)) && lh_thumb_header_ok(hdr, w, h) &&
            lh_read_exact(f, out, need)) {
            ok = 1;
        }
    }
    CloseHandle(f);
    return ok;
}

static int lh_thumb_write_cache_file(const uint8_t *out, size_t out_len, uint32_t w, uint32_t h,
                                     const uint8_t *pixels, size_t need) {
    wchar_t *wout = lh_utf8_to_wide(out, out_len);
    if (!wout) {
        return 0;
    }
    HANDLE f = CreateFileW(wout, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    int ok = 0;
    if (f != INVALID_HANDLE_VALUE) {
        uint8_t hdr[LH_THUMB_HEADER_SIZE];
        lh_thumb_header(hdr, w, h);
        if (lh_write_exact(f, hdr, sizeof(hdr)) && lh_write_exact(f, pixels, need)) {
            ok = 1;
        }
        CloseHandle(f);
        if (!ok) {
            (void)DeleteFileW(wout);
        }
    }
    free(wout);
    return ok;
}

typedef struct LhWBuf {
    wchar_t *p;
    size_t len;
} LhWBuf;

static int lh_wb_init(LhWBuf *b) {
    b->len = 0u;
    b->p = (wchar_t *)malloc(LH_WBUF_CAP * sizeof(wchar_t));
    if (!b->p) {
        return 0;
    }
    b->p[0] = 0;
    return 1;
}

static void lh_wb_free(LhWBuf *b) {
    free(b->p);
    b->p = NULL;
    b->len = 0u;
}

static int lh_wb_append(LhWBuf *b, const wchar_t *s, size_t n) {
    if (n >= LH_WBUF_CAP || b->len + n + 1u > LH_WBUF_CAP) {
        return 0;
    }
    memcpy(b->p + b->len, s, n * sizeof(wchar_t));
    b->len += n;
    b->p[b->len] = 0;
    return 1;
}

static int lh_wb_char(LhWBuf *b, wchar_t c) {
    return lh_wb_append(b, &c, 1u);
}

static int lh_wb_repeat(LhWBuf *b, wchar_t c, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (!lh_wb_char(b, c)) {
            return 0;
        }
    }
    return 1;
}

static int lh_wb_u32(LhWBuf *b, uint32_t v) {
    wchar_t digits[16];
    int n = 0;
    do {
        digits[n++] = (wchar_t)(L'0' + (v % 10u));
        v /= 10u;
    } while (v != 0u && n < 16);
    for (int i = n - 1; i >= 0; i--) {
        if (!lh_wb_char(b, digits[i])) {
            return 0;
        }
    }
    return 1;
}

// Twin of frame_blood.quote_arg in manager.blood; keep Windows quoting rules in sync.
static int lh_wb_quoted(LhWBuf *b, const wchar_t *arg) {
    size_t n = wcslen(arg);
    int quote = n == 0;
    for (size_t i = 0; i < n && !quote; i++) {
        wchar_t c = arg[i];
        if (c == L' ' || c == L'\t' || c == L'"' || c == L'\n' || c == L'\v') {
            quote = 1;
        }
    }
    if (!quote) {
        return lh_wb_append(b, arg, n);
    }
    if (!lh_wb_char(b, L'"')) {
        return 0;
    }
    size_t bs = 0;
    for (size_t i = 0; i < n; i++) {
        wchar_t c = arg[i];
        if (c == L'\\') {
            bs++;
        } else if (c == L'"') {
            if (!lh_wb_repeat(b, L'\\', bs * 2u + 1u) || !lh_wb_char(b, L'"')) {
                return 0;
            }
            bs = 0;
        } else {
            if (!lh_wb_repeat(b, L'\\', bs) || !lh_wb_char(b, c)) {
                return 0;
            }
            bs = 0;
        }
    }
    if (!lh_wb_repeat(b, L'\\', bs * 2u)) {
        return 0;
    }
    return lh_wb_char(b, L'"');
}

static wchar_t *lh_self_exe(void) {
    size_t cap = 1024u;
    for (;;) {
        wchar_t *buf = (wchar_t *)malloc(cap * sizeof(wchar_t));
        if (!buf) {
            return NULL;
        }
        DWORD n = GetModuleFileNameW(NULL, buf, (DWORD)cap);
        if (n == 0u) {
            free(buf);
            return NULL;
        }
        if ((size_t)n < cap) {
            return buf;
        }
        free(buf);
        if (cap >= 32768u) {
            return NULL;
        }
        cap *= 2u;
    }
}

static int lh_thumb_build_cmd(const wchar_t *wsrc, const wchar_t *wtemp, uint32_t w, uint32_t h,
                              LhWBuf *cmd) {
    wchar_t *exe = lh_self_exe();
    if (!exe) {
        return 0;
    }
    int ok = lh_wb_init(cmd);
    if (ok) {
        ok = lh_wb_quoted(cmd, exe);
        if (ok && g_thumb_test_child_mode[0] != 0) {
            ok = lh_wb_append(cmd, L" --fb-thumb-test ", 17u) &&
                 lh_wb_quoted(cmd, g_thumb_test_child_mode);
        }
        ok = ok && lh_wb_append(cmd, L" thumbnail ", 11u) && lh_wb_u32(cmd, w) &&
             lh_wb_char(cmd, L' ') && lh_wb_u32(cmd, h) && lh_wb_char(cmd, L' ') &&
             lh_wb_quoted(cmd, wsrc) && lh_wb_char(cmd, L' ') && lh_wb_quoted(cmd, wtemp);
    }
    free(exe);
    if (!ok) {
        lh_wb_free(cmd);
    }
    return ok;
}

static int lh_thumb_run_child(wchar_t *wcmd, HANDLE cancel_event, const volatile int *cancel,
                              uint8_t *err, size_t err_len) {
    HANDLE job = CreateJobObjectW(NULL, NULL);
    if (!job) {
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 0;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
    memset(&limits, 0, sizeof(limits));
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        CloseHandle(job);
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 0;
    }
    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    BOOL created = CreateProcessW(NULL, wcmd, NULL, NULL, FALSE,
                                  CREATE_SUSPENDED | CREATE_NO_WINDOW, NULL, NULL, &si, &pi);
    if (!created) {
        CloseHandle(job);
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 0;
    }
    (void)InterlockedIncrement(&g_thumb_test_spawn_count);
    (void)InterlockedExchange(&g_thumb_test_last_pid, (LONG)pi.dwProcessId);
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        (void)TerminateProcess(pi.hProcess, 1);
        (void)WaitForSingleObject(pi.hProcess, 500u);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(job);
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 0;
    }
    if (ResumeThread(pi.hThread) == (DWORD)-1) {
        (void)TerminateProcess(pi.hProcess, 1);
        (void)WaitForSingleObject(pi.hProcess, 500u);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        CloseHandle(job);
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 0;
    }
    CloseHandle(pi.hThread);
    int ok = 0;
    if (cancel && *cancel) {
        (void)TerminateProcess(pi.hProcess, 1);
        (void)WaitForSingleObject(pi.hProcess, 500u);
    } else {
        HANDLE waits[2];
        DWORD n = 1u;
        waits[0] = pi.hProcess;
        if (cancel_event) {
            waits[1] = cancel_event;
            n = 2u;
        }
        DWORD w = WaitForMultipleObjects(n, waits, FALSE, LH_THUMB_TIMEOUT_MS);
        if (w == WAIT_OBJECT_0) {
            DWORD code = 1u;
            if (GetExitCodeProcess(pi.hProcess, &code) && code == 0u) {
                ok = 1;
            }
        } else {
            (void)TerminateProcess(pi.hProcess, 1);
            (void)WaitForSingleObject(pi.hProcess, 500u);
        }
    }
    CloseHandle(job);
    CloseHandle(pi.hProcess);
    if (!ok) {
        fb_err_set(err, err_len, "the video thumbnail could not be made");
    }
    return ok;
}

static int32_t thumb_video_fetch(const uint8_t *path, size_t path_len, uint32_t dst_w,
                                 uint32_t dst_h, uint8_t *out, size_t out_cap, uint8_t *err,
                                 size_t err_len, HANDLE cancel_event, const volatile int *cancel) {
    fb_err_clear(err, err_len);
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "invalid video path");
        return 1;
    }
    if (!out || dst_w == 0 || dst_h == 0 || dst_w > FB_MAX_DIMENSION || dst_h > FB_MAX_DIMENSION ||
        (uint64_t)dst_w * (uint64_t)dst_h > FB_MAX_PIXELS) {
        fb_err_set(err, err_len, "invalid thumbnail size");
        return 1;
    }
    uint64_t need = (uint64_t)dst_w * (uint64_t)dst_h * 4u;
    if ((uint64_t)out_cap < need) {
        fb_err_set(err, err_len, "thumbnail buffer is too small");
        return 1;
    }
    wchar_t *wsrc = lh_utf8_to_wide(path, path_len);
    if (!wsrc) {
        fb_err_set(err, err_len, "invalid video path");
        return 1;
    }
    uint64_t size = 0;
    uint64_t mtime = 0;
    if (!lh_thumb_source_info(wsrc, &size, &mtime)) {
        free(wsrc);
        fb_err_set(err, err_len, "video file not found");
        return 1;
    }
    wchar_t dir[LH_PATH_CAP];
    if (!lh_thumb_cache_dir(dir, LH_PATH_CAP) || !lh_thumb_ensure_dir(dir)) {
        free(wsrc);
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 1;
    }
    wchar_t entry[LH_PATH_CAP];
    wchar_t temp[LH_PATH_CAP];
    if (!lh_thumb_entry_paths(dir, path, path_len, size, mtime, dst_w, dst_h, entry, temp)) {
        free(wsrc);
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 1;
    }
    if (lh_thumb_cache_read(entry, dst_w, dst_h, out, (size_t)need)) {
        free(wsrc);
        return 0;
    }
    if (cancel_event) {
        ResetEvent(cancel_event);
    }
    if (cancel && *cancel) {
        free(wsrc);
        fb_err_set(err, err_len, "cancelled");
        return 1;
    }
    LhWBuf cmd;
    if (!lh_thumb_build_cmd(wsrc, temp, dst_w, dst_h, &cmd)) {
        free(wsrc);
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 1;
    }
    int ok = lh_thumb_run_child(cmd.p, cancel_event, cancel, err, err_len);
    lh_wb_free(&cmd);
    free(wsrc);
    if (!ok) {
        (void)DeleteFileW(temp);
        return 1;
    }
    if (!lh_thumb_cache_read(temp, dst_w, dst_h, out, (size_t)need)) {
        (void)DeleteFileW(temp);
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 1;
    }
    if (!MoveFileExW(temp, entry, MOVEFILE_REPLACE_EXISTING)) {
        (void)DeleteFileW(temp);
        fb_err_set(err, err_len, "the video thumbnail could not be made");
        return 1;
    }
    fb_err_clear(err, err_len);
    return 0;
}

int32_t fb_thumb_frame(const uint8_t *path, size_t path_len, uint32_t dst_w, uint32_t dst_h,
                       uint8_t *out, size_t out_cap, uint8_t *err, size_t err_len) {
    return thumb_video_fetch(path, path_len, dst_w, dst_h, out, out_cap, err, err_len, NULL, NULL);
}

// Internal child subcommand: decode one frame and write the cache file to the given output.
int32_t fb_thumb_cli(uint32_t w, uint32_t h, const uint8_t *src, size_t src_len,
                     const uint8_t *out, size_t out_len) {
    if (!src || src_len == 0 || !out || out_len == 0) {
        return 1;
    }
    if (w == 0 || h == 0 || w > FB_MAX_DIMENSION || h > FB_MAX_DIMENSION ||
        (uint64_t)w * (uint64_t)h > FB_MAX_PIXELS) {
        return 1;
    }
    uint64_t need = (uint64_t)w * (uint64_t)h * 4u;
    uint8_t *pix = (uint8_t *)malloc(need ? (size_t)need : 1u);
    if (!pix) {
        return 1;
    }
    uint8_t err[256];
    int32_t rc = thumb_frame_impl(src, src_len, w, h, pix, (size_t)need, err, sizeof(err), NULL);
    if (rc == 0 && !lh_thumb_write_cache_file(out, out_len, w, h, pix, (size_t)need)) {
        rc = 1;
    }
    free(pix);
    return rc != 0 ? 1 : 0;
}

// Makes one cached thumbnail from a picture file (jpg, png, gif first frame, bmp) with
// Windows Imaging Component in the calling worker thread.
static int32_t thumb_picture_fetch(const uint8_t *path, size_t path_len, uint32_t dst_w,
                                   uint32_t dst_h, uint8_t *out, size_t out_cap, uint8_t *err,
                                   size_t err_len, const volatile int *cancel) {
    fb_err_clear(err, err_len);
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "invalid picture path");
        return 1;
    }
    if (!out || dst_w == 0 || dst_h == 0 || dst_w > FB_MAX_DIMENSION || dst_h > FB_MAX_DIMENSION ||
        (uint64_t)dst_w * (uint64_t)dst_h > FB_MAX_PIXELS) {
        fb_err_set(err, err_len, "invalid thumbnail size");
        return 1;
    }
    uint64_t need = (uint64_t)dst_w * (uint64_t)dst_h * 4u;
    if ((uint64_t)out_cap < need) {
        fb_err_set(err, err_len, "thumbnail buffer is too small");
        return 1;
    }
    wchar_t *wpath = lh_utf8_to_wide(path, path_len);
    if (!wpath) {
        fb_err_set(err, err_len, "invalid picture path");
        return 1;
    }
    uint64_t size = 0;
    uint64_t mtime = 0;
    if (!lh_thumb_source_info(wpath, &size, &mtime) || size == 0u || size > 134217728ull) {
        free(wpath);
        fb_err_set(err, err_len, "picture file not found or too large");
        return 1;
    }
    wchar_t dir[LH_PATH_CAP];
    wchar_t entry[LH_PATH_CAP];
    wchar_t temp[LH_PATH_CAP];
    int have_entry = 0;
    if (lh_thumb_cache_dir(dir, LH_PATH_CAP) && lh_thumb_ensure_dir(dir) &&
        lh_thumb_entry_paths(dir, path, path_len, size, mtime, dst_w, dst_h, entry, temp)) {
        have_entry = 1;
        if (lh_thumb_cache_read(entry, dst_w, dst_h, out, (size_t)need)) {
            free(wpath);
            return 0;
        }
    }
    if (cancel && *cancel) {
        free(wpath);
        fb_err_set(err, err_len, "cancelled");
        return 1;
    }
    int com_owned = 0;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        com_owned = 1;
    } else if (hr != RPC_E_CHANGED_MODE) {
        free(wpath);
        lh_err_hr(err, err_len, "the picture decoder could not initialize COM", hr);
        return 1;
    }
    IWICImagingFactory *factory = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICBitmapClipper *clipper = NULL;
    IWICBitmapScaler *scaler = NULL;
    IWICFormatConverter *converter = NULL;
    int32_t rc = 1;
    hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IWICImagingFactory, (void **)&factory);
    if (FAILED(hr) || !factory) {
        lh_err_hr(err, err_len, "the picture decoder could not start", hr);
        goto done;
    }
    hr = factory->lpVtbl->CreateDecoderFromFilename(factory, wpath, NULL, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr) || !decoder) {
        fb_err_set(err, err_len, "not a supported picture");
        goto done;
    }
    GUID container;
    memset(&container, 0, sizeof(container));
    hr = decoder->lpVtbl->GetContainerFormat(decoder, &container);
    if (FAILED(hr) ||
        !(IsEqualGUID(&container, &GUID_ContainerFormatPng) ||
          IsEqualGUID(&container, &GUID_ContainerFormatJpeg) ||
          IsEqualGUID(&container, &GUID_ContainerFormatGif) ||
          IsEqualGUID(&container, &GUID_ContainerFormatBmp))) {
        fb_err_set(err, err_len, "not a supported picture");
        goto done;
    }
    // Frame 0 is the first frame of an animated GIF.
    hr = decoder->lpVtbl->GetFrame(decoder, 0, &frame);
    if (FAILED(hr) || !frame) {
        fb_err_set(err, err_len, "not a supported picture");
        goto done;
    }
    UINT pw = 0;
    UINT ph = 0;
    hr = frame->lpVtbl->GetSize(frame, &pw, &ph);
    if (FAILED(hr) || pw == 0 || ph == 0 || (uint64_t)pw > FB_MAX_DIMENSION ||
        (uint64_t)ph > FB_MAX_DIMENSION ||
        (uint64_t)pw * (uint64_t)ph > LH_PREVIEW_MAX_PIXELS) {
        fb_err_set(err, err_len, "image dimensions are not supported");
        goto done;
    }
    if (cancel && *cancel) {
        fb_err_set(err, err_len, "cancelled");
        goto done;
    }
    uint64_t crop[4] = { 0, 0, 0, 0 };
    if (!frame_blood_cover_crop((uint64_t)pw, (uint64_t)ph, (uint64_t)dst_w, (uint64_t)dst_h,
                                (uint64_t)(uintptr_t)crop) ||
        crop[2] == 0 || crop[3] == 0 || crop[0] + crop[2] > (uint64_t)pw ||
        crop[1] + crop[3] > (uint64_t)ph) {
        fb_err_set(err, err_len, "the thumbnail crop could not be calculated");
        goto done;
    }
    // Crop and scale through WIC's streaming source chain so no full-size RGBA buffer is
    // allocated for a stranger's preview file.
    hr = factory->lpVtbl->CreateBitmapClipper(factory, &clipper);
    if (FAILED(hr) || !clipper) {
        lh_err_hr(err, err_len, "the picture decoder could not start", hr);
        goto done;
    }
    WICRect crop_rect;
    crop_rect.X = (INT)crop[0];
    crop_rect.Y = (INT)crop[1];
    crop_rect.Width = (INT)crop[2];
    crop_rect.Height = (INT)crop[3];
    hr = clipper->lpVtbl->Initialize(clipper, (IWICBitmapSource *)frame, &crop_rect);
    if (FAILED(hr)) {
        fb_err_set(err, err_len, "not a supported picture");
        goto done;
    }
    hr = factory->lpVtbl->CreateBitmapScaler(factory, &scaler);
    if (FAILED(hr) || !scaler) {
        lh_err_hr(err, err_len, "the picture decoder could not start", hr);
        goto done;
    }
    hr = scaler->lpVtbl->Initialize(scaler, (IWICBitmapSource *)clipper, dst_w, dst_h,
                                    WICBitmapInterpolationModeFant);
    if (FAILED(hr)) {
        fb_err_set(err, err_len, "not a supported picture");
        goto done;
    }
    hr = factory->lpVtbl->CreateFormatConverter(factory, &converter);
    if (FAILED(hr) || !converter) {
        lh_err_hr(err, err_len, "the picture decoder could not start", hr);
        goto done;
    }
    hr = converter->lpVtbl->Initialize(converter, (IWICBitmapSource *)scaler,
                                       &GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                       NULL, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        fb_err_set(err, err_len, "not a supported picture");
        goto done;
    }
    if (cancel && *cancel) {
        fb_err_set(err, err_len, "cancelled");
        goto done;
    }
    hr = converter->lpVtbl->CopyPixels(converter, NULL, dst_w * 4u, (UINT)need, out);
    if (FAILED(hr)) {
        fb_err_set(err, err_len, "not a supported picture");
        goto done;
    }
    rc = 0;
    if (have_entry) {
        HANDLE f = CreateFileW(temp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS,
                               FILE_ATTRIBUTE_NORMAL, NULL);
        if (f != INVALID_HANDLE_VALUE) {
            uint8_t hdr[LH_THUMB_HEADER_SIZE];
            lh_thumb_header(hdr, dst_w, dst_h);
            int wrote = lh_write_exact(f, hdr, sizeof(hdr)) && lh_write_exact(f, out, (size_t)need);
            CloseHandle(f);
            if (wrote) {
                (void)MoveFileExW(temp, entry, MOVEFILE_REPLACE_EXISTING);
            } else {
                (void)DeleteFileW(temp);
            }
        }
    }

done:
    LH_REL(converter);
    LH_REL(scaler);
    LH_REL(clipper);
    LH_REL(frame);
    LH_REL(decoder);
    LH_REL(factory);
    if (com_owned) {
        CoUninitialize();
    }
    free(wpath);
    return rc;
}

static int lh_hex_lower(wchar_t c) {
    return (c >= L'0' && c <= L'9') || (c >= L'a' && c <= L'f');
}

static int lh_cache_name_kind(const wchar_t *name) {
    size_t n = wcslen(name);
    if (n != 36u && n != 53u) {
        return 0;
    }
    for (size_t i = 0; i < 32u; i++) {
        if (!lh_hex_lower(name[i])) {
            return 0;
        }
    }
    if (n == 36u) {
        return wcscmp(name + 32u, L".thm") == 0 ? 1 : 0;
    }
    if (name[32] != L'_' || wcscmp(name + 49u, L".tmp") != 0) {
        return 0;
    }
    for (size_t i = 33u; i < 49u; i++) {
        if (!lh_hex_lower(name[i])) {
            return 0;
        }
    }
    return 2;
}

typedef struct LhCacheEntry {
    wchar_t name[40];
    uint64_t size;
    FILETIME mtime;
} LhCacheEntry;

static int lh_filetime_less(const FILETIME *a, const FILETIME *b) {
    return a->dwHighDateTime < b->dwHighDateTime ||
           (a->dwHighDateTime == b->dwHighDateTime && a->dwLowDateTime < b->dwLowDateTime);
}

static int lh_cache_entry_cmp(const void *sa, const void *sb) {
    const LhCacheEntry *a = (const LhCacheEntry *)sa;
    const LhCacheEntry *b = (const LhCacheEntry *)sb;
    if (lh_filetime_less(&a->mtime, &b->mtime)) {
        return -1;
    }
    if (lh_filetime_less(&b->mtime, &a->mtime)) {
        return 1;
    }
    return 0;
}

static void lh_thumb_cache_cleanup(const volatile int *cancel) {
    if (cancel && *cancel) {
        return;
    }
    wchar_t dir[LH_PATH_CAP];
    if (!lh_thumb_cache_dir(dir, LH_PATH_CAP)) {
        return;
    }
    DWORD attrs = GetFileAttributesW(dir);
    if (attrs == INVALID_FILE_ATTRIBUTES || !(attrs & FILE_ATTRIBUTE_DIRECTORY) ||
        (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) {
        return;
    }
    wchar_t pattern[LH_PATH_CAP];
    if (!lh_wpath_join(pattern, LH_PATH_CAP, dir, L"*")) {
        return;
    }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    LhCacheEntry *ents = NULL;
    size_t count = 0;
    size_t cap = 0;
    do {
        if (cancel && *cancel) {
            break;
        }
        if (fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) {
            continue;
        }
        int kind = lh_cache_name_kind(fd.cFileName);
        if (kind == 0) {
            continue;
        }
        wchar_t full[LH_PATH_CAP];
        if (!lh_wpath_join(full, LH_PATH_CAP, dir, fd.cFileName)) {
            continue;
        }
        if (kind == 2) {
            (void)DeleteFileW(full);
            continue;
        }
        if (count == cap) {
            size_t ncap = cap ? cap * 2u : 16u;
            LhCacheEntry *ne = (LhCacheEntry *)realloc(ents, ncap * sizeof(LhCacheEntry));
            if (!ne) {
                break;
            }
            ents = ne;
            cap = ncap;
        }
        size_t nl = wcslen(fd.cFileName);
        if (nl >= sizeof(ents[count].name) / sizeof(ents[count].name[0])) {
            continue;
        }
        memcpy(ents[count].name, fd.cFileName, (nl + 1u) * sizeof(wchar_t));
        ents[count].size = ((uint64_t)fd.nFileSizeHigh << 32) | (uint64_t)fd.nFileSizeLow;
        ents[count].mtime = fd.ftLastWriteTime;
        count++;
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    if (cancel && *cancel) {
        free(ents);
        return;
    }
    uint64_t limit = g_thumb_test_limit ? g_thumb_test_limit : LH_THUMB_CACHE_LIMIT;
    uint64_t total = 0;
    for (size_t i = 0; i < count; i++) {
        total += ents[i].size;
    }
    if (count > 1u) {
        qsort(ents, count, sizeof(ents[0]), lh_cache_entry_cmp);
    }
    size_t i = 0;
    while (total > limit && i < count) {
        if (cancel && *cancel) {
            break;
        }
        wchar_t full[LH_PATH_CAP];
        if (lh_wpath_join(full, LH_PATH_CAP, dir, ents[i].name) && DeleteFileW(full)) {
            if (ents[i].size >= total) {
                total = 0;
            } else {
                total -= ents[i].size;
            }
        }
        i++;
    }
    free(ents);
}

int32_t fb_thumb_test_cache(const uint8_t *dir, size_t dir_len) {
    if (!dir || dir_len == 0) {
        g_thumb_test_cache_set = 0;
        g_thumb_test_cache[0] = 0;
        return 1;
    }
    wchar_t *wd = lh_utf8_to_wide(dir, dir_len);
    if (!wd) {
        return 0;
    }
    int ok = lh_wcopy(g_thumb_test_cache, LH_PATH_CAP, wd);
    free(wd);
    g_thumb_test_cache_set = ok;
    return ok;
}

int32_t fb_thumb_test_limit(uint64_t limit) {
    g_thumb_test_limit = limit;
    return 1;
}

int32_t fb_thumb_test_child_mode(const uint8_t *mode, size_t mode_len) {
    if (!mode || mode_len == 0) {
        g_thumb_test_child_mode[0] = 0;
        return 1;
    }
    wchar_t *wm = lh_utf8_to_wide(mode, mode_len);
    if (!wm) {
        return 0;
    }
    int ok = lh_wcopy(g_thumb_test_child_mode, 64u, wm);
    free(wm);
    return ok ? 1 : 0;
}

void fb_thumb_test_reset(void) {
    g_thumb_test_cache_set = 0;
    g_thumb_test_cache[0] = 0;
    g_thumb_test_limit = 0;
    g_thumb_test_localappdata_set = 0;
    g_thumb_test_localappdata[0] = 0;
    g_thumb_test_child_mode[0] = 0;
    (void)InterlockedExchange(&g_thumb_test_spawn_count, 0);
    (void)InterlockedExchange(&g_thumb_test_last_pid, 0);
}

uint32_t fb_thumb_test_child_count(void) {
    return (uint32_t)InterlockedCompareExchange(&g_thumb_test_spawn_count, 0, 0);
}

int32_t fb_thumb_test_last_child_alive(void) {
    DWORD pid = (DWORD)InterlockedCompareExchange(&g_thumb_test_last_pid, 0, 0);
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
    return ok && code == STILL_ACTIVE ? 1 : 0;
}

int64_t fb_thumb_test_entry(const uint8_t *source, size_t source_len, uint32_t w, uint32_t h,
                            uint8_t *out, size_t out_cap) {
    if (!source || source_len == 0) {
        return -1;
    }
    wchar_t *wsrc = lh_utf8_to_wide(source, source_len);
    if (!wsrc) {
        return -1;
    }
    uint64_t size = 0;
    uint64_t mtime = 0;
    wchar_t dir[LH_PATH_CAP];
    wchar_t entry[LH_PATH_CAP];
    wchar_t temp[LH_PATH_CAP];
    int ok = lh_thumb_source_info(wsrc, &size, &mtime);
    free(wsrc);
    if (!ok || !lh_thumb_cache_dir(dir, LH_PATH_CAP)) {
        return -1;
    }
    if (!lh_thumb_entry_paths(dir, source, source_len, size, mtime, w, h, entry, temp)) {
        return -1;
    }
    return lh_wide_to_utf8_out(entry, out, out_cap);
}

int32_t fb_thumb_test_localappdata(const uint8_t *value, size_t value_len) {
    g_thumb_test_localappdata_set = 1;
    g_thumb_test_localappdata[0] = 0;
    if (!value || value_len == 0) {
        return 1;
    }
    wchar_t *v = lh_utf8_to_wide(value, value_len);
    if (!v) {
        return 0;
    }
    int ok = lh_wcopy(g_thumb_test_localappdata, LH_PATH_CAP, v);
    free(v);
    return ok ? 1 : 0;
}

int64_t fb_thumb_test_quote(const uint8_t *arg, size_t arg_len, uint8_t *out, size_t out_cap) {
    if (!arg) {
        return -1;
    }
    wchar_t *wa = NULL;
    if (arg_len == 0) {
        wa = (wchar_t *)malloc(sizeof(wchar_t));
        if (wa) {
            wa[0] = 0;
        }
    } else {
        wa = lh_utf8_to_wide(arg, arg_len);
    }
    if (!wa) {
        return -1;
    }
    LhWBuf b;
    if (!lh_wb_init(&b)) {
        free(wa);
        return -1;
    }
    int ok = lh_wb_quoted(&b, wa);
    free(wa);
    if (!ok) {
        lh_wb_free(&b);
        return -1;
    }
    int64_t n = lh_wide_to_utf8_out(b.p, out, out_cap);
    lh_wb_free(&b);
    return n;
}

int32_t fb_thumb_test_touch(const uint8_t *path, size_t path_len, uint64_t ticks) {
    wchar_t *wp = lh_utf8_to_wide(path, path_len);
    if (!wp) {
        return 0;
    }
    HANDLE f = CreateFileW(wp, FILE_WRITE_ATTRIBUTES,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                           OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    free(wp);
    if (f == INVALID_HANDLE_VALUE) {
        return 0;
    }
    FILETIME ft;
    ft.dwLowDateTime = (DWORD)(ticks & 0xFFFFFFFFu);
    ft.dwHighDateTime = (DWORD)(ticks >> 32);
    BOOL ok = SetFileTime(f, NULL, NULL, &ft);
    CloseHandle(f);
    return ok ? 1 : 0;
}

// Decodes the whole picture with the Windows Imaging Component so corrupt or
// unsupported files are rejected off the UI thread.
static int32_t validate_picture_file(const uint8_t *path, size_t path_len, uint8_t *err,
                                     size_t err_len, const volatile int *cancel) {
    fb_err_clear(err, err_len);
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "missing file path");
        return 1;
    }
    wchar_t *wpath = lh_utf8_to_wide(path, path_len);
    if (!wpath) {
        fb_err_set(err, err_len, "invalid picture path");
        return 1;
    }
    int com_owned = 0;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    if (SUCCEEDED(hr)) {
        com_owned = 1;
    } else if (hr != RPC_E_CHANGED_MODE) {
        free(wpath);
        lh_err_hr(err, err_len, "the picture decoder could not initialize COM", hr);
        return 1;
    }
    IWICImagingFactory *factory = NULL;
    IWICBitmapDecoder *decoder = NULL;
    IWICBitmapFrameDecode *frame = NULL;
    IWICFormatConverter *converter = NULL;
    int32_t rc = 1;
    hr = CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER,
                          &IID_IWICImagingFactory, (void **)&factory);
    if (FAILED(hr) || !factory) {
        lh_err_hr(err, err_len, "the picture decoder could not start", hr);
        goto done;
    }
    hr = factory->lpVtbl->CreateDecoderFromFilename(factory, wpath, NULL, GENERIC_READ,
                                                    WICDecodeMetadataCacheOnLoad, &decoder);
    if (FAILED(hr) || !decoder) {
        fb_err_set(err, err_len, "not a supported video or picture");
        goto done;
    }
    GUID container;
    memset(&container, 0, sizeof(container));
    hr = decoder->lpVtbl->GetContainerFormat(decoder, &container);
    if (FAILED(hr) ||
        !(IsEqualGUID(&container, &GUID_ContainerFormatPng) ||
          IsEqualGUID(&container, &GUID_ContainerFormatJpeg) ||
          IsEqualGUID(&container, &GUID_ContainerFormatGif) ||
          IsEqualGUID(&container, &GUID_ContainerFormatBmp))) {
        fb_err_set(err, err_len, "not a supported video or picture");
        goto done;
    }
    hr = decoder->lpVtbl->GetFrame(decoder, 0, &frame);
    if (FAILED(hr) || !frame) {
        fb_err_set(err, err_len, "not a supported video or picture");
        goto done;
    }
    UINT pw = 0;
    UINT ph = 0;
    hr = frame->lpVtbl->GetSize(frame, &pw, &ph);
    if (FAILED(hr) || pw == 0 || ph == 0 || (uint64_t)pw > FB_MAX_DIMENSION ||
        (uint64_t)ph > FB_MAX_DIMENSION ||
        (uint64_t)pw * (uint64_t)ph > FB_MAX_PIXELS) {
        fb_err_set(err, err_len, "image dimensions are not supported");
        goto done;
    }
    if (cancel && *cancel) {
        fb_err_set(err, err_len, "cancelled");
        goto done;
    }
    hr = factory->lpVtbl->CreateFormatConverter(factory, &converter);
    if (FAILED(hr) || !converter) {
        lh_err_hr(err, err_len, "the picture decoder could not start", hr);
        goto done;
    }
    hr = converter->lpVtbl->Initialize(converter, (IWICBitmapSource *)frame,
                                       &GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone,
                                       NULL, 0.0, WICBitmapPaletteTypeCustom);
    if (FAILED(hr)) {
        fb_err_set(err, err_len, "not a supported video or picture");
        goto done;
    }
    if (cancel && *cancel) {
        fb_err_set(err, err_len, "cancelled");
        goto done;
    }
    uint64_t need = (uint64_t)pw * (uint64_t)ph * 4u;
    if (need > (uint64_t)0xFFFFFFFFu) {
        fb_err_set(err, err_len, "image dimensions are not supported");
        goto done;
    }
    uint8_t *pixels = (uint8_t *)malloc((size_t)need);
    if (!pixels) {
        fb_err_set(err, err_len, "the picture is too large");
        goto done;
    }
    hr = converter->lpVtbl->CopyPixels(converter, NULL, pw * 4u, (UINT)need, pixels);
    free(pixels);
    if (FAILED(hr)) {
        fb_err_set(err, err_len, "not a supported video or picture");
        goto done;
    }
    rc = 0;

done:
    LH_REL(converter);
    LH_REL(frame);
    LH_REL(decoder);
    LH_REL(factory);
    free(wpath);
    if (com_owned) {
        CoUninitialize();
    }
    return rc;
}
// ---------------------------------------------------------------------------
// Native file picker

typedef struct PickBuf {
    uint8_t *data;
    size_t len;
    size_t cap;
} PickBuf;

typedef struct PickResult {
    uint8_t *data;
    size_t len;
    uint32_t count;
} PickResult;

static void pick_buf_free(PickBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static int pick_buf_append(PickBuf *b, const uint8_t *data, size_t len) {
    if (len > (size_t)-1 - b->len) {
        return 0;
    }
    size_t need = b->len + len;
    if (need > b->cap) {
        size_t next = b->cap != 0 ? b->cap : 4096u;
        while (next < need) {
            if (next > ((size_t)-1) / 2u) {
                next = need;
                break;
            }
            next *= 2u;
        }
        uint8_t *grown = (uint8_t *)realloc(b->data, next);
        if (!grown) {
            return 0;
        }
        b->data = grown;
        b->cap = next;
    }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    return 1;
}

static uint8_t *lh_wide_to_utf8(const wchar_t *src, size_t *out_len) {
    if (!src || !out_len) {
        return NULL;
    }
    int need = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, src, -1, NULL, 0, NULL, NULL);
    if (need <= 0) {
        return NULL;
    }
    uint8_t *out = (uint8_t *)malloc((size_t)need);
    if (!out) {
        return NULL;
    }
    int got = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, src, -1, (char *)out, need,
                                  NULL, NULL);
    if (got <= 0) {
        free(out);
        return NULL;
    }
    *out_len = (size_t)got;
    return out;
}

static int pick_collect_items(IShellItemArray *items, PickBuf *buf, uint32_t *kept,
                              uint8_t *err, size_t err_len) {
    DWORD count = 0;
    HRESULT hr = items->lpVtbl->GetCount(items, &count);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the selected files could not be read", hr);
        return 0;
    }
    if ((uint64_t)count > (uint64_t)LH_PICK_LIMIT) {
        fb_err_set(err, err_len, "select at most 500 files");
        return 0;
    }
    for (DWORD i = 0; i < count; i++) {
        IShellItem *item = NULL;
        hr = items->lpVtbl->GetItemAt(items, (UINT)i, &item);
        if (FAILED(hr) || !item) {
            LH_REL(item);
            lh_err_hr(err, err_len, "the selected files could not be read", hr);
            return 0;
        }
        PWSTR path = NULL;
        hr = item->lpVtbl->GetDisplayName(item, SIGDN_FILESYSPATH, &path);
        if (FAILED(hr) || !path) {
            LH_REL(item);
            continue;
        }
        size_t n = 0;
        uint8_t *u = lh_wide_to_utf8(path, &n);
        CoTaskMemFree(path);
        LH_REL(item);
        if (!u) {
            fb_err_set(err, err_len, "a selected path could not be read");
            return 0;
        }
        int ok = pick_buf_append(buf, u, n);
        free(u);
        if (!ok) {
            fb_err_set(err, err_len, "the selected file list is too large");
            return 0;
        }
        (*kept)++;
    }
    return 1;
}

static PickResult *pick_files_in_apartment(uint64_t owner_hwnd, const uint8_t *filter_name,
                                           size_t name_len, const uint8_t *filter_pattern,
                                           size_t pattern_len, int folder_mode,
                                           uint32_t *out_count, uint64_t *out_bytes,
                                           uint8_t *err, size_t err_len) {
    wchar_t *w_name = NULL;
    wchar_t *w_pattern = NULL;
    IFileOpenDialog *dlg = NULL;
    IShellItemArray *items = NULL;
    PickBuf buf;
    memset(&buf, 0, sizeof(buf));
    int have_list = 0;
    uint32_t count = 0;
    PickResult *result = NULL;

    if (!folder_mode) {
        w_name = lh_utf8_to_wide(filter_name, name_len);
        w_pattern = lh_utf8_to_wide(filter_pattern, pattern_len);
        if (!w_name || !w_pattern) {
            fb_err_set(err, err_len, "invalid file filter");
            goto done;
        }
    }
    HRESULT hr = CoCreateInstance(&LH_CLSID_FileOpenDialog, NULL, CLSCTX_INPROC_SERVER,
                                  &LH_IID_IFileOpenDialog, (void **)&dlg);
    if (FAILED(hr) || !dlg) {
        lh_err_hr(err, err_len, "the file dialog could not be created", hr);
        goto done;
    }
    DWORD opts = 0;
    hr = dlg->lpVtbl->GetOptions(dlg, &opts);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the file dialog could not be configured", hr);
        goto done;
    }
    opts |= FOS_FORCEFILESYSTEM | FOS_FILEMUSTEXIST | FOS_PATHMUSTEXIST | FOS_NOCHANGEDIR;
    if (folder_mode) {
        opts |= FOS_PICKFOLDERS;
        opts &= ~((DWORD)FOS_ALLOWMULTISELECT);
    } else {
        opts |= FOS_ALLOWMULTISELECT;
    }
    hr = dlg->lpVtbl->SetOptions(dlg, opts);
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the file dialog could not be configured", hr);
        goto done;
    }
    if (!folder_mode) {
        COMDLG_FILTERSPEC spec;
        spec.pszName = w_name;
        spec.pszSpec = w_pattern;
        hr = dlg->lpVtbl->SetFileTypes(dlg, 1, &spec);
        if (FAILED(hr)) {
            lh_err_hr(err, err_len, "the file dialog could not be configured", hr);
            goto done;
        }
        hr = dlg->lpVtbl->SetFileTypeIndex(dlg, 1);
        if (FAILED(hr)) {
            lh_err_hr(err, err_len, "the file dialog could not be configured", hr);
            goto done;
        }
    }
    hr = dlg->lpVtbl->Show(dlg, (HWND)(uintptr_t)owner_hwnd);
    if (hr == HRESULT_FROM_WIN32(ERROR_CANCELLED) || hr == E_ABORT) {
        have_list = 1;
        goto pack;
    }
    if (FAILED(hr)) {
        lh_err_hr(err, err_len, "the file dialog failed", hr);
        goto done;
    }
    hr = dlg->lpVtbl->GetResults(dlg, &items);
    if (FAILED(hr) || !items) {
        lh_err_hr(err, err_len, "the selected files could not be read", hr);
        goto done;
    }
    if (!pick_collect_items(items, &buf, &count, err, err_len)) {
        goto done;
    }
    have_list = 1;

pack:
    if (have_list) {
        result = (PickResult *)malloc(sizeof(PickResult));
        if (!result) {
            fb_err_set(err, err_len, "the selected file list is too large");
            goto done;
        }
        result->data = buf.data;
        result->len = buf.len;
        result->count = count;
        buf.data = NULL;
        if (out_count) *out_count = count;
        if (out_bytes) *out_bytes = (uint64_t)result->len;
    }

done:
    pick_buf_free(&buf);
    LH_REL(items);
    LH_REL(dlg);
    free(w_name);
    free(w_pattern);
    return result;
}

static HWND g_picker_owner;

static BOOL CALLBACK picker_owner_proc(HWND hwnd, LPARAM lp) {
    (void)lp;
    if (!IsWindowVisible(hwnd)) {
        return TRUE;
    }
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, 64) == 0 || wcscmp(cls, L"BloodUiWindowClass") != 0) {
        return TRUE;
    }
    DWORD pid = 0u;
    if (GetWindowThreadProcessId(hwnd, &pid) == 0u || pid != GetCurrentProcessId()) {
        return TRUE;
    }
    g_picker_owner = hwnd;
    return FALSE;
}

// Owner for the file dialog: this process's visible top-level library window, or NULL.
uint64_t fb_library_picker_owner(void) {
    g_picker_owner = NULL;
    (void)EnumWindows(picker_owner_proc, 0);
    return (uint64_t)(uintptr_t)g_picker_owner;
}
typedef struct PickSession {
    HANDLE thread;
    HANDLE done;
    DWORD thread_id;
    int active;
    int abandoned;
    int folder_mode;
    uint64_t owner_hwnd;
    uint8_t *filter_name;
    size_t name_len;
    uint8_t *filter_pattern;
    size_t pattern_len;
    PickResult *result;
    uint32_t out_count;
    uint64_t out_bytes;
    uint8_t err[512];
} PickSession;

static PickSession g_pick;

static DWORD WINAPI pick_thread_proc(LPVOID arg) {
    (void)arg;
    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(hr)) {
        lh_err_hr(g_pick.err, sizeof(g_pick.err), "the file dialog could not start", hr);
        g_pick.result = NULL;
        SetEvent(g_pick.done);
        return 0;
    }
    g_pick.result = pick_files_in_apartment(g_pick.owner_hwnd, g_pick.filter_name, g_pick.name_len,
                                            g_pick.filter_pattern, g_pick.pattern_len,
                                            g_pick.folder_mode, &g_pick.out_count,
                                            &g_pick.out_bytes, g_pick.err, sizeof(g_pick.err));
    CoUninitialize();
    SetEvent(g_pick.done);
    return 0;
}

static BOOL CALLBACK pick_close_proc(HWND hwnd, LPARAM lp) {
    (void)lp;
    (void)PostMessageW(hwnd, WM_CLOSE, 0u, 0u);
    return TRUE;
}

// Starts the picker on its own STA thread and returns at once. One picker at a time.
int32_t fb_pick_start(const uint8_t *filter_name, size_t name_len,
                      const uint8_t *filter_pattern, size_t pattern_len, uint8_t *err,
                      size_t err_len) {
    fb_err_clear(err, err_len);
    if (g_pick.active) {
        fb_err_set(err, err_len, "a file picker is already open");
        return 0;
    }
    if (g_pick.abandoned) {
        fb_err_set(err, err_len, "the file picker is closing");
        return 0;
    }
    wchar_t *w_name = lh_utf8_to_wide(filter_name, name_len);
    wchar_t *w_pattern = lh_utf8_to_wide(filter_pattern, pattern_len);
    if (!w_name || !w_pattern) {
        free(w_name);
        free(w_pattern);
        fb_err_set(err, err_len, "invalid file filter");
        return 0;
    }
    free(w_name);
    free(w_pattern);
    uint8_t *name_copy = (uint8_t *)malloc(name_len);
    uint8_t *pattern_copy = (uint8_t *)malloc(pattern_len);
    if (!name_copy || !pattern_copy) {
        free(name_copy);
        free(pattern_copy);
        fb_err_set(err, err_len, "the file dialog could not start");
        return 0;
    }
    memcpy(name_copy, filter_name, name_len);
    memcpy(pattern_copy, filter_pattern, pattern_len);
    HANDLE done = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!done) {
        free(name_copy);
        free(pattern_copy);
        fb_err_set_win32(err, err_len, "the file dialog could not start",
                         (unsigned long)GetLastError());
        return 0;
    }
    memset(&g_pick, 0, sizeof(g_pick));
    g_pick.done = done;
    g_pick.owner_hwnd = fb_library_picker_owner();
    g_pick.filter_name = name_copy;
    g_pick.name_len = name_len;
    g_pick.filter_pattern = pattern_copy;
    g_pick.pattern_len = pattern_len;
    g_pick.folder_mode = 0;
    g_pick.active = 1;
    g_pick.thread = CreateThread(NULL, 0, pick_thread_proc, NULL, 0, NULL);
    if (!g_pick.thread) {
        g_pick.active = 0;
        CloseHandle(done);
        free(name_copy);
        free(pattern_copy);
        g_pick.done = NULL;
        g_pick.filter_name = NULL;
        g_pick.filter_pattern = NULL;
        fb_err_set_win32(err, err_len, "the file dialog thread could not start",
                         (unsigned long)GetLastError());
        return 0;
    }
    g_pick.thread_id = GetThreadId(g_pick.thread);
    return 1;
}

// Single-folder picker for adding one Wallpaper Engine project folder.
int32_t fb_pick_folder_start(uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    if (g_pick.active) {
        fb_err_set(err, err_len, "a file picker is already open");
        return 0;
    }
    if (g_pick.abandoned) {
        fb_err_set(err, err_len, "the file picker is closing");
        return 0;
    }
    HANDLE done = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!done) {
        fb_err_set_win32(err, err_len, "the file dialog could not start",
                         (unsigned long)GetLastError());
        return 0;
    }
    memset(&g_pick, 0, sizeof(g_pick));
    g_pick.done = done;
    g_pick.owner_hwnd = fb_library_picker_owner();
    g_pick.filter_name = NULL;
    g_pick.name_len = 0;
    g_pick.filter_pattern = NULL;
    g_pick.pattern_len = 0;
    g_pick.folder_mode = 1;
    g_pick.active = 1;
    g_pick.thread = CreateThread(NULL, 0, pick_thread_proc, NULL, 0, NULL);
    if (!g_pick.thread) {
        g_pick.active = 0;
        CloseHandle(done);
        g_pick.done = NULL;
        fb_err_set_win32(err, err_len, "the file dialog thread could not start",
                         (unsigned long)GetLastError());
        return 0;
    }
    g_pick.thread_id = GetThreadId(g_pick.thread);
    return 1;
}

// 0 = idle, 1 = picker thread still running, 2 = result ready.
int32_t fb_pick_status(void) {
    if (!g_pick.active) {
        return 0;
    }
    DWORD waited = WaitForSingleObject(g_pick.done, 0u);
    return waited == WAIT_OBJECT_0 ? 2 : 1;
}

// Collects a finished picker result and releases its session. Returns the result handle
// (nonzero also for a cancelled dialog with count 0), or 0 with err set on failure.
uint64_t fb_pick_finish(uint32_t *out_count, uint64_t *out_bytes, uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    if (out_count) *out_count = 0;
    if (out_bytes) *out_bytes = 0;
    if (!g_pick.active) {
        fb_err_set(err, err_len, "no file picker is open");
        return 0;
    }
    if (WaitForSingleObject(g_pick.done, 0u) != WAIT_OBJECT_0) {
        fb_err_set(err, err_len, "the file picker is still open");
        return 0;
    }
    if (g_pick.thread) {
        (void)WaitForSingleObject(g_pick.thread, INFINITE);
        CloseHandle(g_pick.thread);
    }
    CloseHandle(g_pick.done);
    free(g_pick.filter_name);
    free(g_pick.filter_pattern);
    PickResult *result = g_pick.result;
    if (result) {
        if (out_count) *out_count = result->count;
        if (out_bytes) *out_bytes = (uint64_t)result->len;
    } else if (err && err_len > 0) {
        memcpy(err, g_pick.err, err_len);
        err[err_len - 1u] = 0;
    }
    memset(&g_pick, 0, sizeof(g_pick));
    return (uint64_t)(uintptr_t)result;
}

static void pick_pump_messages(void) {
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

// Closes an open dialog (posts WM_CLOSE to the picker thread's windows) and reaps the thread
// with a bounded wait. The wait pumps this thread's messages: when Show returns, the picker
// thread re-enables the owner window with a cross-thread call that would otherwise block.
// If the thread does not finish in time, the memory it still uses is left in place for
// process exit to reclaim.
void fb_pick_cancel(void) {
    if (!g_pick.active) {
        return;
    }
    if (g_pick.thread_id != 0u) {
        (void)EnumThreadWindows(g_pick.thread_id, pick_close_proc, 0);
    }
    DWORD waited = WAIT_OBJECT_0;
    if (g_pick.thread) {
        ULONGLONG start = GetTickCount64();
        for (;;) {
            waited = WaitForSingleObject(g_pick.thread, 10u);
            if (waited == WAIT_OBJECT_0) {
                break;
            }
            pick_pump_messages();
            if (GetTickCount64() - start >= 2000u) {
                waited = WAIT_TIMEOUT;
                break;
            }
        }
    }
    if (waited != WAIT_OBJECT_0) {
        g_pick.abandoned = 1;
        g_pick.active = 0;
        return;
    }
    if (g_pick.thread) {
        CloseHandle(g_pick.thread);
    }
    if (g_pick.done) {
        CloseHandle(g_pick.done);
    }
    if (g_pick.result) {
        fb_library_free((uint64_t)(uintptr_t)g_pick.result);
    }
    free(g_pick.filter_name);
    free(g_pick.filter_pattern);
    memset(&g_pick, 0, sizeof(g_pick));
}
int32_t fb_pick_copy(uint64_t handle, uint8_t *out, size_t out_cap) {
    PickResult *r = (PickResult *)(uintptr_t)handle;
    if (!r) {
        return 1;
    }
    if (r->len == 0) {
        return 0;
    }
    if (!out || out_cap < r->len) {
        return 1;
    }
    memcpy(out, r->data, r->len);
    return 0;
}

void fb_library_free(uint64_t handle) {
    PickResult *r = (PickResult *)(uintptr_t)handle;
    if (r) {
        free(r->data);
        free(r);
    }
}

int32_t fb_library_process_stats(uint32_t *handles, uint64_t *private_kb) {
    if (!handles || !private_kb) {
        return 1;
    }
    DWORD handle_count = 0;
    if (!GetProcessHandleCount(GetCurrentProcess(), &handle_count)) {
        return 1;
    }
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof(pmc));
    pmc.cb = (DWORD)sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc,
                              (DWORD)sizeof(pmc))) {
        return 1;
    }
    *handles = (uint32_t)handle_count;
    *private_kb = (uint64_t)pmc.PrivateUsage / 1024u;
    return 0;
}

// Test tool helper: this process's peak working set in KiB.
uint64_t fb_test_process_peak_working_set_kb(void) {
    PROCESS_MEMORY_COUNTERS pmc;
    memset(&pmc, 0, sizeof(pmc));
    pmc.cb = (DWORD)sizeof(pmc);
    if (!GetProcessMemoryInfo(GetCurrentProcess(), &pmc, (DWORD)sizeof(pmc))) {
        return 0;
    }
    return (uint64_t)pmc.PeakWorkingSetSize / 1024u;
}

// Process image path compared case-insensitively with our executable. Same process always matches.
static int lh_pid_is_self(DWORD pid) {
    if (pid == 0u) {
        return 0;
    }
    if (pid == GetCurrentProcessId()) {
        return 1;
    }
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!proc) {
        return 0;
    }
    wchar_t other[1024];
    DWORD other_len = (DWORD)(sizeof(other) / sizeof(other[0]));
    BOOL ok = QueryFullProcessImageNameW(proc, 0u, other, &other_len);
    CloseHandle(proc);
    if (!ok) {
        return 0;
    }
    wchar_t self[1024];
    DWORD self_len = GetModuleFileNameW(NULL, self, (DWORD)(sizeof(self) / sizeof(self[0])));
    if (self_len == 0u || self_len >= (DWORD)(sizeof(self) / sizeof(self[0]))) {
        return 0;
    }
    return CompareStringOrdinal(other, (int)other_len, self, (int)self_len, TRUE) == CSTR_EQUAL;
}

static HWND g_focus_found;

static BOOL CALLBACK focus_library_proc(HWND hwnd, LPARAM lp) {
    (void)lp;
    if (!IsWindow(hwnd)) {
        return TRUE;
    }
    wchar_t title[64];
    if (GetWindowTextW(hwnd, title, 64) == 0 || wcscmp(title, L"frame-blood") != 0) {
        return TRUE;
    }
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, 64) == 0 || wcscmp(cls, L"BloodUiWindowClass") != 0) {
        return TRUE;
    }
    DWORD pid = 0u;
    if (GetWindowThreadProcessId(hwnd, &pid) == 0u || !lh_pid_is_self(pid)) {
        return TRUE;
    }
    // Another process's window must be visible to be the open library; our own test window
    // may be hidden. Windows from other executables never reach here.
    if (pid != GetCurrentProcessId() && !IsWindowVisible(hwnd)) {
        return TRUE;
    }
    g_focus_found = hwnd;
    return FALSE;
}

// Brings an already open library window belonging to this executable to the front.
// Never touches a window of another process with a different executable.
int32_t fb_library_focus_existing(void) {
    g_focus_found = NULL;
    (void)EnumWindows(focus_library_proc, 0);
    HWND hwnd = g_focus_found;
    if (!hwnd || !IsWindow(hwnd)) {
        return 0;
    }
    if (IsIconic(hwnd)) {
        (void)ShowWindow(hwnd, SW_RESTORE);
    }
    (void)BringWindowToTop(hwnd);
    (void)SetForegroundWindow(hwnd);
    return 1;
}
static HICON g_lib_icon_big;
static HICON g_lib_icon_small;
static int g_lib_icon_loaded;
static HWND g_lib_icon_found;

static BOOL CALLBACK library_icon_proc(HWND hwnd, LPARAM lp) {
    (void)lp;
    if (!IsWindow(hwnd)) {
        return TRUE;
    }
    wchar_t title[64];
    if (GetWindowTextW(hwnd, title, 64) == 0 || wcscmp(title, L"frame-blood") != 0) {
        return TRUE;
    }
    wchar_t cls[64];
    if (GetClassNameW(hwnd, cls, 64) == 0 || wcscmp(cls, L"BloodUiWindowClass") != 0) {
        return TRUE;
    }
    DWORD pid = 0u;
    if (GetWindowThreadProcessId(hwnd, &pid) == 0u || pid != GetCurrentProcessId()) {
        return TRUE;
    }
    g_lib_icon_found = hwnd;
    return FALSE;
}

// The `ui` window class sets no icon, so find this process's library window and
// send it the embedded big and small icons.
int32_t fb_library_apply_icon(void) {
    if (!g_lib_icon_loaded) {
        HINSTANCE hinst = GetModuleHandleW(NULL);
        int big_w = GetSystemMetrics(SM_CXICON);
        int big_h = GetSystemMetrics(SM_CYICON);
        int small_w = GetSystemMetrics(SM_CXSMICON);
        int small_h = GetSystemMetrics(SM_CYSMICON);
        if (big_w <= 0) big_w = 32;
        if (big_h <= 0) big_h = 32;
        if (small_w <= 0) small_w = 16;
        if (small_h <= 0) small_h = 16;
        g_lib_icon_big = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(1), IMAGE_ICON, big_w, big_h, LR_DEFAULTCOLOR);
        g_lib_icon_small = (HICON)LoadImageW(hinst, MAKEINTRESOURCEW(1), IMAGE_ICON, small_w, small_h, LR_DEFAULTCOLOR);
        g_lib_icon_loaded = 1;
    }
    g_lib_icon_found = NULL;
    (void)EnumWindows(library_icon_proc, 0);
    HWND hwnd = g_lib_icon_found;
    if (!hwnd || !IsWindow(hwnd)) {
        return 0;
    }
    if (g_lib_icon_big) {
        (void)SendMessageW(hwnd, WM_SETICON, ICON_BIG, (LPARAM)g_lib_icon_big);
    }
    if (g_lib_icon_small) {
        (void)SendMessageW(hwnd, WM_SETICON, ICON_SMALL, (LPARAM)g_lib_icon_small);
    }
    return 1;
}

static HANDLE g_library_mutex;
static wchar_t g_library_mutex_name[128] = L"Local\\frame-blood-library";

// Tests point the single-instance mutex at a private name so a real library window
// running on the desktop does not decide the test result.
int32_t fb_test_library_mutex_name(const uint8_t *name, size_t len) {
    if (g_library_mutex || len == 0u || len >= (sizeof(g_library_mutex_name) / sizeof(wchar_t)) - 8u) {
        return 0;
    }
    wchar_t *w = lh_utf8_to_wide(name, len);
    if (!w) {
        return 0;
    }
    wcscpy(g_library_mutex_name, w);
    free(w);
    return 1;
}

// Single library window instance: mutex held for the life of the library process, matching
// the manager's own named mutex. Returns 1 acquired, 0 already running, -1 on error.
int32_t fb_library_acquire_single(void) {
    if (g_library_mutex) {
        return 0;
    }
    HANDLE m = CreateMutexW(NULL, FALSE, g_library_mutex_name);
    if (!m) {
        return -1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(m);
        return 0;
    }
    g_library_mutex = m;
    return 1;
}

void fb_library_release_single(void) {
    if (g_library_mutex) {
        CloseHandle(g_library_mutex);
        g_library_mutex = NULL;
    }
    if (g_lib_icon_big) {
        DestroyIcon(g_lib_icon_big);
    }
    if (g_lib_icon_small) {
        DestroyIcon(g_lib_icon_small);
    }
    g_lib_icon_big = NULL;
    g_lib_icon_small = NULL;
    g_lib_icon_loaded = 0;
}

// ---------------------------------------------------------------------------
// Video thumbnail worker: one background thread, one job at a time.

enum {
    LH_THUMB_JOB_VIDEO = 0,
    LH_THUMB_JOB_VALIDATE = 1,
    LH_THUMB_JOB_PICTURE = 2
};

typedef struct ThumbWorker {
    HANDLE thread;
    HANDLE wake;
    HANDLE cancel_event;
    CRITICAL_SECTION lock;
    int lock_ready;
    int started;
    int abandoned;
    volatile int cancel;
    int stop;
    int has_job;
    int job_kind;
    uint64_t job_id;
    uint8_t *job_path;
    size_t job_path_len;
    uint32_t job_w;
    uint32_t job_h;
    int busy;
    int has_result;
    uint64_t res_id;
    int res_ok;
    uint32_t res_w;
    uint32_t res_h;
    uint8_t *res_pixels;
    size_t res_bytes;
} ThumbWorker;

static ThumbWorker g_tw;

static DWORD WINAPI thumb_worker_proc(LPVOID arg) {
    (void)arg;
    lh_thumb_cache_cleanup(&g_tw.cancel);
    for (;;) {
        (void)WaitForSingleObject(g_tw.wake, INFINITE);
        EnterCriticalSection(&g_tw.lock);
        int stop = g_tw.stop;
        int has = g_tw.has_job;
        uint64_t jid = 0;
        uint8_t *jp = NULL;
        size_t jpl = 0;
        uint32_t jw = 0;
        uint32_t jh = 0;
        int jkind = 0;
        if (has) {
            jid = g_tw.job_id;
            jp = g_tw.job_path;
            jpl = g_tw.job_path_len;
            jw = g_tw.job_w;
            jh = g_tw.job_h;
            jkind = g_tw.job_kind;
            g_tw.job_path = NULL;
            g_tw.job_path_len = 0;
            g_tw.has_job = 0;
            g_tw.busy = 1;
        }
        LeaveCriticalSection(&g_tw.lock);
        if (!has) {
            if (stop) {
                break;
            }
            continue;
        }
        size_t need = jkind != LH_THUMB_JOB_VALIDATE ? (size_t)jw * (size_t)jh * 4u : 0u;
        uint8_t *pix = NULL;
        int ok = 0;
        if (jkind == LH_THUMB_JOB_VALIDATE) {
            uint8_t err[512];
            ok = validate_picture_file(jp, jpl, err, sizeof(err), &g_tw.cancel) == 0 ? 1 : 0;
        } else {
            pix = (uint8_t *)malloc(need ? need : 1u);
            uint8_t err[512];
            int rc = 1;
            if (pix) {
                if (jkind == LH_THUMB_JOB_PICTURE) {
                    rc = thumb_picture_fetch(jp, jpl, jw, jh, pix, need, err, sizeof(err),
                                             &g_tw.cancel);
                } else {
                    rc = thumb_video_fetch(jp, jpl, jw, jh, pix, need, err, sizeof(err),
                                           g_tw.cancel_event, &g_tw.cancel);
                }
            }
            if (rc == 0) {
                ok = 1;
            }
        }
        free(jp);
        EnterCriticalSection(&g_tw.lock);
        int stopping = g_tw.stop;
        if (!stopping) {
            if (g_tw.res_pixels) {
                free(g_tw.res_pixels);
            }
            g_tw.res_pixels = ok ? pix : NULL;
            g_tw.res_bytes = ok ? need : 0;
            g_tw.res_id = jid;
            g_tw.res_ok = ok;
            g_tw.res_w = jkind == LH_THUMB_JOB_VALIDATE ? 0u : jw;
            g_tw.res_h = jkind == LH_THUMB_JOB_VALIDATE ? 0u : jh;
            g_tw.has_result = 1;
            pix = NULL;
        }
        g_tw.busy = 0;
        LeaveCriticalSection(&g_tw.lock);
        if (pix) {
            free(pix);
        }
        if (stopping) {
            break;
        }
    }
    return 0;
}

int32_t fb_thumb_worker_start(void) {
    if (g_tw.started) {
        return 1;
    }
    if (g_tw.abandoned) {
        return 0;
    }
    memset(&g_tw, 0, sizeof(g_tw));
    InitializeCriticalSection(&g_tw.lock);
    g_tw.lock_ready = 1;
    g_tw.wake = CreateEventW(NULL, FALSE, FALSE, NULL);
    g_tw.cancel_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g_tw.wake || !g_tw.cancel_event) {
        if (g_tw.wake) {
            CloseHandle(g_tw.wake);
            g_tw.wake = NULL;
        }
        if (g_tw.cancel_event) {
            CloseHandle(g_tw.cancel_event);
            g_tw.cancel_event = NULL;
        }
        DeleteCriticalSection(&g_tw.lock);
        g_tw.lock_ready = 0;
        return 0;
    }
    g_tw.thread = CreateThread(NULL, 0, thumb_worker_proc, NULL, 0, NULL);
    if (!g_tw.thread) {
        CloseHandle(g_tw.wake);
        g_tw.wake = NULL;
        CloseHandle(g_tw.cancel_event);
        g_tw.cancel_event = NULL;
        DeleteCriticalSection(&g_tw.lock);
        g_tw.lock_ready = 0;
        return 0;
    }
    g_tw.started = 1;
    return 1;
}

static int32_t thumb_worker_submit_kind(uint64_t id, const uint8_t *path, size_t path_len,
                                        uint32_t w, uint32_t h, int kind) {
    if (!g_tw.started || !path || path_len == 0) {
        return 0;
    }
    if (kind != LH_THUMB_JOB_VALIDATE && (w == 0 || h == 0)) {
        return 0;
    }
    EnterCriticalSection(&g_tw.lock);
    if (g_tw.stop || g_tw.has_job || g_tw.busy || g_tw.has_result) {
        LeaveCriticalSection(&g_tw.lock);
        return 0;
    }
    uint8_t *copy = (uint8_t *)malloc(path_len);
    if (!copy) {
        LeaveCriticalSection(&g_tw.lock);
        return 0;
    }
    memcpy(copy, path, path_len);
    g_tw.job_id = id;
    g_tw.job_path = copy;
    g_tw.job_path_len = path_len;
    g_tw.job_w = w;
    g_tw.job_h = h;
    g_tw.job_kind = kind;
    g_tw.has_job = 1;
    LeaveCriticalSection(&g_tw.lock);
    SetEvent(g_tw.wake);
    return 1;
}

int32_t fb_thumb_worker_submit(uint64_t id, const uint8_t *path, size_t path_len,
                               uint32_t w, uint32_t h) {
    return thumb_worker_submit_kind(id, path, path_len, w, h, LH_THUMB_JOB_VIDEO);
}

int32_t fb_thumb_worker_submit_picture(uint64_t id, const uint8_t *path, size_t path_len,
                                       uint32_t w, uint32_t h) {
    return thumb_worker_submit_kind(id, path, path_len, w, h, LH_THUMB_JOB_PICTURE);
}

int32_t fb_thumb_worker_validate_submit(uint64_t id, const uint8_t *path, size_t path_len) {
    return thumb_worker_submit_kind(id, path, path_len, 0u, 0u, LH_THUMB_JOB_VALIDATE);
}

int32_t fb_thumb_worker_poll(uint64_t *out_id, uint32_t *out_w, uint32_t *out_h,
                             int32_t *out_ok) {
    if (!out_id || !out_w || !out_h || !out_ok || !g_tw.started) {
        return 0;
    }
    EnterCriticalSection(&g_tw.lock);
    int ready = g_tw.has_result;
    if (ready) {
        *out_id = g_tw.res_id;
        *out_w = g_tw.res_w;
        *out_h = g_tw.res_h;
        *out_ok = g_tw.res_ok ? 1 : 0;
    }
    LeaveCriticalSection(&g_tw.lock);
    return ready ? 1 : 0;
}

int32_t fb_thumb_worker_copy(uint8_t *out, size_t cap) {
    if (!out || !g_tw.started) {
        return 1;
    }
    EnterCriticalSection(&g_tw.lock);
    int rc = 1;
    if (g_tw.has_result && g_tw.res_ok && cap >= g_tw.res_bytes && g_tw.res_bytes > 0) {
        memcpy(out, g_tw.res_pixels, g_tw.res_bytes);
        rc = 0;
    }
    LeaveCriticalSection(&g_tw.lock);
    return rc;
}

void fb_thumb_worker_clear(void) {
    if (!g_tw.started) {
        return;
    }
    EnterCriticalSection(&g_tw.lock);
    if (g_tw.res_pixels) {
        free(g_tw.res_pixels);
        g_tw.res_pixels = NULL;
    }
    g_tw.res_bytes = 0;
    g_tw.has_result = 0;
    LeaveCriticalSection(&g_tw.lock);
}

int32_t fb_thumb_worker_busy(void) {
    if (!g_tw.started) {
        return 0;
    }
    EnterCriticalSection(&g_tw.lock);
    int busy = g_tw.has_job || g_tw.busy;
    LeaveCriticalSection(&g_tw.lock);
    return busy;
}

// Signals stop and cancel, discards queued/uncollected work and joins the decode thread with
// a bounded wait. If the thread does not finish in time, its memory is left in place for
// process exit to reclaim rather than freed under a live thread.
void fb_thumb_worker_stop(void) {
    if (!g_tw.started) {
        return;
    }
    EnterCriticalSection(&g_tw.lock);
    g_tw.stop = 1;
    g_tw.cancel = 1;
    if (g_tw.job_path) {
        free(g_tw.job_path);
        g_tw.job_path = NULL;
        g_tw.job_path_len = 0;
    }
    g_tw.has_job = 0;
    if (g_tw.res_pixels) {
        free(g_tw.res_pixels);
        g_tw.res_pixels = NULL;
    }
    g_tw.res_bytes = 0;
    g_tw.has_result = 0;
    LeaveCriticalSection(&g_tw.lock);
    if (g_tw.cancel_event) {
        SetEvent(g_tw.cancel_event);
    }
    SetEvent(g_tw.wake);
    if (g_tw.thread) {
        DWORD waited = WaitForSingleObject(g_tw.thread, 2000u);
        if (waited != WAIT_OBJECT_0) {
            CloseHandle(g_tw.thread);
            g_tw.thread = NULL;
            g_tw.started = 0;
            g_tw.abandoned = 1;
            return;
        }
        CloseHandle(g_tw.thread);
        g_tw.thread = NULL;
    }
    if (g_tw.cancel_event) {
        CloseHandle(g_tw.cancel_event);
        g_tw.cancel_event = NULL;
    }
    if (g_tw.wake) {
        CloseHandle(g_tw.wake);
        g_tw.wake = NULL;
    }
    if (g_tw.lock_ready) {
        DeleteCriticalSection(&g_tw.lock);
        g_tw.lock_ready = 0;
    }
    memset(&g_tw, 0, sizeof(g_tw));
}
