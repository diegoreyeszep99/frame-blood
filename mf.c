// SPDX-License-Identifier: GPL-3.0-only
// Media Foundation video player for frame-blood. A single playback thread owns
// the source reader, the D3D11 device and video processor, and a two-buffer
// DirectComposition swapchain. The UI thread owns the window, messages and
// observer; it never decodes, presents or waits unbounded on this thread.

#include "fb_internal.h"
#include "fb_dcomp.h"
#include <d3d11.h>
#include <d3d10.h>
#include <dxgi1_2.h>
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mfobjects.h>
#include <shlwapi.h>
#include <propidl.h>
#include <mmsystem.h>
#include <stdio.h>
#include <string.h>

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002u
#endif

#ifndef LOAD_LIBRARY_SEARCH_SYSTEM32
#define LOAD_LIBRARY_SEARCH_SYSTEM32 0x00000800u
#endif

static HMODULE g_mf_plat_dll;
static HMODULE g_mf_readwrite_dll;
static int g_mf_force_missing;

// Delay-loaded Media Foundation DLLs must be present before the first MF call;
// keep both modules loaded for the life of the process.
int fb_mf_dlls_ready(void) {
    if (g_mf_force_missing) {
        return 0;
    }
    if (!g_mf_plat_dll) {
        g_mf_plat_dll = LoadLibraryExW(L"mfplat.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    if (!g_mf_plat_dll) {
        return 0;
    }
    if (!g_mf_readwrite_dll) {
        g_mf_readwrite_dll =
            LoadLibraryExW(L"mfreadwrite.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    }
    return g_mf_readwrite_dll ? 1 : 0;
}

void fb_mf_test_dlls_missing(int32_t on) {
    g_mf_force_missing = on != 0 ? 1 : 0;
}

#define MF_MAX_REBUILD 3
#define MF_REBUILD_WAIT_MS 200u
#define MF_STOP_JOIN_MS 3000u
#define MF_TARGET_RETRY_MAX 3u
#define MF_ALL_OUTPUTS_FAILED_SEC 1.5

extern int32_t frame_blood_cover_crop(uint64_t src_w, uint64_t src_h, uint64_t dst_w,
                                      uint64_t dst_h, uint64_t out);

// Manual interface ids: this is plain C, so __uuidof is unavailable.
static const GUID FB_IID_ID3D10Multithread = {
    0x9B7E4E00, 0x342C, 0x4106, { 0xA1, 0x9F, 0x4F, 0x27, 0x04, 0xF6, 0x89, 0xF0 }
};
static const GUID FB_IID_ID3D11VideoDevice = {
    0x10EC4D5B, 0x975A, 0x4689, { 0xB9, 0xE4, 0xD0, 0xAA, 0xC3, 0x0F, 0xE3, 0x33 }
};
static const GUID FB_IID_ID3D11VideoContext = {
    0x61F21C45, 0x3C0E, 0x4A74, { 0x9C, 0xEA, 0x67, 0x10, 0x0D, 0x9A, 0xD5, 0xE4 }
};
static const GUID FB_IID_IDXGIFactory2 = {
    0x50c83a1c, 0xe072, 0x4c48, { 0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0 }
};
static const GUID FB_IID_IMFDXGIBuffer = {
    0xe7174cfa, 0x1c9e, 0x48b1, { 0x88, 0x66, 0x62, 0x62, 0x26, 0xbf, 0xc2, 0x58 }
};
static const GUID FB_GUID_NULL = { 0, 0, 0, { 0, 0, 0, 0, 0, 0, 0, 0 } };

#define MF_REL(p) \
    do { \
        if (p) { \
            (p)->lpVtbl->Release(p); \
            (p) = NULL; \
        } \
    } while (0)

typedef struct MfDevice {
    ID3D11Device *d3d;
    ID3D11DeviceContext *ctx;
    IMFDXGIDeviceManager *mgr;
    UINT token;
    ID3D11VideoDevice *vdev;
    ID3D11VideoContext *vctx;
} MfDevice;

typedef struct MfSwap {
    HWND hwnd;
    IDXGISwapChain1 *sc;
    ID3D11Texture2D *back;
    ID3D11VideoProcessorOutputView *out_view;
    FbDCompDevice *dcomp;
    FbDCompTarget *target;
    FbDCompVisual *visual;
} MfSwap;

typedef struct MfReader {
    IStream *file;
    IMFByteStream *bs;
    IMFAttributes *attrs;
    IMFSourceReader *reader;
    IMFMediaType *out_type;
    IMFMediaType *cur_type;
    int width;
    int height;
    double duration;
    int bt709;
    int full_range;
    // Audio stream output (16-bit PCM at the WASAPI mix rate and channels).
    int audio;
    UINT32 audio_rate;
    UINT32 audio_channels;
} MfReader;

// One decoded audio sample being fed to WASAPI, kept locked like the probe.
typedef struct MfAudioCursor {
    IMFSample *sample;
    IMFMediaBuffer *buf;
    const uint8_t *data;
    UINT32 frames;
    UINT32 off;
    double pts;
    int eos;
} MfAudioCursor;

typedef struct MfOutput {
    int active;
    uint64_t id;
    HWND hwnd;
    uint32_t out_w;
    uint32_t out_h;
    int present;
    MfSwap swap;
    ID3D11VideoProcessorEnumerator *enumr;
    ID3D11VideoProcessor *vp;
    RECT src_rect;
    RECT dst_rect;
    uint64_t frames;
    double last_pts;
} MfOutput;

typedef struct MfFailure {
    uint64_t id;
    HWND hwnd;
    uint32_t width;
    uint32_t height;
    uint32_t count;
} MfFailure;

typedef struct MfPlayback {
    MfDevice dev;
    MfReader reader;
    FbAudio *audio;
    int audio_stuck; // audio stream stayed selected; the reader must be rebuilt
    MfOutput outputs[FB_MAX_TARGETS];
    int output_count;
    MfFailure failures[FB_MAX_TARGETS];
    int failure_count;
} MfPlayback;

typedef struct FbMfState {
    SRWLOCK lock;
    HANDLE thread;
    DWORD ui_thread;
    HANDLE stop_event;
    HANDLE wake_event;
    wchar_t *path;
    uint32_t volume;
    int sound;
    volatile LONG stop_req;
    volatile LONG paused;
    volatile LONG release_req;
    uint8_t error[256];
    int error_runtime;
    uint32_t generation;
    uint32_t next_generation;
    double saved_pos;
    FbMfStats stats;
    FbMfTargetSpec target_specs[FB_MAX_TARGETS];
    int target_count;
    uint32_t target_epoch;
    uint32_t applied_epoch;
    FbMfTargetStats target_stats[FB_MAX_TARGETS];
    int target_stats_count;
    uint64_t test_fail_id;
    uint32_t test_fail_count;
    uint32_t test_hold_targets_ms;
} FbMfState;

static FbMfState g_mf;

static uint32_t mf_failure_record(MfPlayback *pb, uint64_t id, HWND hwnd,
                                  uint32_t width, uint32_t height);

// Worker result codes.
enum {
    MF_PLAY_STOP = 0,
    MF_PLAY_RELEASE = 1,
    MF_PLAY_LOST = 2,
    MF_PLAY_FATAL = 3,
    MF_PLAY_SYNC = 4,
    MF_PLAY_REBUILD = 5,
};

enum {
    MF_EXIT_STOP = 0,
    MF_EXIT_RELEASED = 1,
    MF_EXIT_START_FAILED = 2,
    MF_EXIT_ERROR = 3,
};

static double mf_now_sec(void) {
    static LARGE_INTEGER freq = { 0, 0 };
    if (freq.QuadPart == 0) {
        QueryPerformanceFrequency(&freq);
    }
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (freq.QuadPart == 0) {
        return 0.0;
    }
    return (double)now.QuadPart / (double)freq.QuadPart;
}

static int mf_stop_requested(void) {
    return InterlockedCompareExchange(&g_mf.stop_req, 0, 0) != 0;
}

static int mf_pause_requested(void) {
    return InterlockedCompareExchange(&g_mf.paused, 0, 0) != 0;
}

static int mf_release_requested(void) {
    return InterlockedCompareExchange(&g_mf.release_req, 0, 0) != 0;
}

static void mf_post_event(UINT event_code, uint32_t generation) {
    DWORD tid = 0;
    AcquireSRWLockShared(&g_mf.lock);
    tid = g_mf.ui_thread;
    ReleaseSRWLockShared(&g_mf.lock);
    if (tid != 0) {
        (void)PostThreadMessageW(tid, FB_WM_VIDEO_EVENT, (WPARAM)event_code,
                                 (LPARAM)(uintptr_t)generation);
    }
}

static void mf_publish_error(const uint8_t *text, int runtime) {
    AcquireSRWLockExclusive(&g_mf.lock);
    size_t i = 0;
    if (text) {
        while (text[i] != 0 && i + 1 < sizeof(g_mf.error)) {
            g_mf.error[i] = text[i];
            i++;
        }
    }
    g_mf.error[i] = 0;
    g_mf.error_runtime = runtime;
    ReleaseSRWLockExclusive(&g_mf.lock);
}

static void mf_set_error_hr(uint8_t *err, size_t cap, const char *call, HRESULT hr) {
    fb_err_set_hresult(err, cap, call, hr);
}

static void mf_device_close(MfDevice *d) {
    MF_REL(d->vctx);
    MF_REL(d->vdev);
    MF_REL(d->mgr);
    MF_REL(d->ctx);
    MF_REL(d->d3d);
    memset(d, 0, sizeof(*d));
}

static void mf_swap_close(MfSwap *s) {
    if (s->target && s->visual) {
        (void)s->visual->lpVtbl->SetContent(s->visual, NULL);
        (void)s->target->lpVtbl->SetRoot(s->target, NULL);
        if (s->dcomp) {
            (void)s->dcomp->lpVtbl->Commit(s->dcomp);
        }
    }
    MF_REL(s->out_view);
    MF_REL(s->back);
    MF_REL(s->sc);
    MF_REL(s->visual);
    MF_REL(s->target);
    MF_REL(s->dcomp);
    memset(s, 0, sizeof(*s));
}

static void mf_output_close(MfOutput *o) {
    MF_REL(o->vp);
    MF_REL(o->enumr);
    mf_swap_close(&o->swap);
    memset(o, 0, sizeof(*o));
}

static void mf_reader_close(MfReader *r) {
    MF_REL(r->cur_type);
    MF_REL(r->out_type);
    MF_REL(r->reader);
    MF_REL(r->attrs);
    MF_REL(r->bs);
    MF_REL(r->file);
    memset(r, 0, sizeof(*r));
}

static void mf_playback_close(MfPlayback *pb) {
    if (pb->audio) {
        fb_audio_close(pb->audio);
        pb->audio = NULL;
    }
    for (int i = 0; i < pb->output_count; i++) {
        mf_output_close(&pb->outputs[i]);
    }
    pb->output_count = 0;
    mf_reader_close(&pb->reader);
    mf_device_close(&pb->dev);
}

static int mf_device_open(MfDevice *d, uint8_t *err, size_t cap) {
    memset(d, 0, sizeof(*d));
    D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL,
                                   D3D11_CREATE_DEVICE_VIDEO_SUPPORT | D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   levels, 2, D3D11_SDK_VERSION, &d->d3d, NULL, &d->ctx);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "D3D11CreateDevice", hr);
        return 0;
    }
    ID3D10Multithread *mt = NULL;
    hr = d->d3d->lpVtbl->QueryInterface(d->d3d, &FB_IID_ID3D10Multithread, (void **)&mt);
    if (SUCCEEDED(hr) && mt) {
        (void)mt->lpVtbl->SetMultithreadProtected(mt, TRUE);
        MF_REL(mt);
    }
    hr = MFCreateDXGIDeviceManager(&d->token, &d->mgr);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "MFCreateDXGIDeviceManager", hr);
        mf_device_close(d);
        return 0;
    }
    hr = d->mgr->lpVtbl->ResetDevice(d->mgr, (IUnknown *)d->d3d, d->token);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "IMFDXGIDeviceManager::ResetDevice", hr);
        mf_device_close(d);
        return 0;
    }
    hr = d->d3d->lpVtbl->QueryInterface(d->d3d, &FB_IID_ID3D11VideoDevice, (void **)&d->vdev);
    if (FAILED(hr) || !d->vdev) {
        mf_set_error_hr(err, cap, "ID3D11Device::QueryInterface(ID3D11VideoDevice)", hr);
        mf_device_close(d);
        return 0;
    }
    hr = d->ctx->lpVtbl->QueryInterface(d->ctx, &FB_IID_ID3D11VideoContext, (void **)&d->vctx);
    if (FAILED(hr) || !d->vctx) {
        mf_set_error_hr(err, cap, "ID3D11DeviceContext::QueryInterface(ID3D11VideoContext)", hr);
        mf_device_close(d);
        return 0;
    }
    return 1;
}

static int mf_output_processor_setup(MfDevice *d, MfOutput *o, int src_w, int src_h,
                                     int bt709, int full_range, uint8_t *err, size_t cap) {
    MF_REL(o->vp);
    MF_REL(o->enumr);
    int out_w = (int)o->out_w;
    int out_h = (int)o->out_h;
    D3D11_VIDEO_PROCESSOR_CONTENT_DESC cdesc;
    memset(&cdesc, 0, sizeof(cdesc));
    cdesc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
    cdesc.InputWidth = (UINT)src_w;
    cdesc.InputHeight = (UINT)src_h;
    cdesc.OutputWidth = (UINT)out_w;
    cdesc.OutputHeight = (UINT)out_h;
    cdesc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
    HRESULT hr = d->vdev->lpVtbl->CreateVideoProcessorEnumerator(d->vdev, &cdesc, &o->enumr);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "ID3D11VideoDevice::CreateVideoProcessorEnumerator", hr);
        return 0;
    }
    hr = d->vdev->lpVtbl->CreateVideoProcessor(d->vdev, o->enumr, 0, &o->vp);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "ID3D11VideoDevice::CreateVideoProcessor", hr);
        return 0;
    }
    // Cover crop rectangle comes from Blood's pure cover_crop (fit.blood).
    uint64_t crop[4] = { 0, 0, 0, 0 };
    if (!frame_blood_cover_crop((uint64_t)src_w, (uint64_t)src_h, (uint64_t)out_w,
                                (uint64_t)out_h, (uint64_t)(uintptr_t)crop) ||
        crop[2] == 0 || crop[3] == 0) {
        fb_err_set(err, cap, "cover crop rectangle calculation failed");
        return 0;
    }
    o->src_rect.left = (LONG)crop[0];
    o->src_rect.top = (LONG)crop[1];
    o->src_rect.right = (LONG)(crop[0] + crop[2]);
    o->src_rect.bottom = (LONG)(crop[1] + crop[3]);
    o->dst_rect.left = 0;
    o->dst_rect.top = 0;
    o->dst_rect.right = out_w;
    o->dst_rect.bottom = out_h;
    (void)d->vctx->lpVtbl->VideoProcessorSetStreamSourceRect(d->vctx, o->vp, 0, TRUE, &o->src_rect);
    (void)d->vctx->lpVtbl->VideoProcessorSetStreamDestRect(d->vctx, o->vp, 0, TRUE, &o->dst_rect);
    (void)d->vctx->lpVtbl->VideoProcessorSetOutputTargetRect(d->vctx, o->vp, TRUE, &o->dst_rect);
    (void)d->vctx->lpVtbl->VideoProcessorSetStreamFrameFormat(
        d->vctx, o->vp, 0, D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE);

    D3D11_VIDEO_PROCESSOR_COLOR_SPACE in_cs;
    memset(&in_cs, 0, sizeof(in_cs));
    in_cs.Usage = 0;
    in_cs.RGB_Range = 0;
    in_cs.YCbCr_Matrix = bt709 ? 1u : 0u;
    in_cs.YCbCr_xvYCC = 0;
    in_cs.Nominal_Range = full_range ? D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255
                                     : D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_16_235;
    D3D11_VIDEO_PROCESSOR_COLOR_SPACE out_cs;
    memset(&out_cs, 0, sizeof(out_cs));
    out_cs.Usage = 0;
    out_cs.RGB_Range = 0;
    out_cs.YCbCr_Matrix = 1u;
    out_cs.Nominal_Range = D3D11_VIDEO_PROCESSOR_NOMINAL_RANGE_0_255;
    (void)d->vctx->lpVtbl->VideoProcessorSetStreamColorSpace(d->vctx, o->vp, 0, &in_cs);
    (void)d->vctx->lpVtbl->VideoProcessorSetOutputColorSpace(d->vctx, o->vp, &out_cs);
    return 1;
}

static void mf_read_color(IMFMediaType *type, UINT32 *matrix, UINT32 *range, int *have_matrix, int *have_range) {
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

static int mf_reader_open(MfReader *r, MfDevice *d, const wchar_t *path, double start_sec,
                          uint8_t *err, size_t cap) {
    memset(r, 0, sizeof(*r));
    HRESULT hr = SHCreateStreamOnFileEx(path, STGM_READ | STGM_SHARE_DENY_WRITE,
                                        FILE_ATTRIBUTE_NORMAL, FALSE, NULL, &r->file);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "SHCreateStreamOnFileEx", hr);
        return 0;
    }
    // Wrap the local file in a byte stream: Media Foundation then has no
    // URL or file path from which to resolve external references.
    hr = MFCreateMFByteStreamOnStream(r->file, &r->bs);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "MFCreateMFByteStreamOnStream", hr);
        mf_reader_close(r);
        return 0;
    }
    hr = MFCreateAttributes(&r->attrs, 8);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "MFCreateAttributes", hr);
        mf_reader_close(r);
        return 0;
    }
    (void)r->attrs->lpVtbl->SetUnknown(r->attrs, &MF_SOURCE_READER_D3D_MANAGER,
                                       (IUnknown *)d->mgr);
    (void)r->attrs->lpVtbl->SetUINT32(r->attrs, &MF_READWRITE_ENABLE_HARDWARE_TRANSFORMS, 1);
    (void)r->attrs->lpVtbl->SetUINT32(r->attrs, &MF_LOW_LATENCY, 1);
    hr = MFCreateSourceReaderFromByteStream(r->bs, r->attrs, &r->reader);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "MFCreateSourceReaderFromByteStream", hr);
        mf_reader_close(r);
        return 0;
    }
    (void)r->reader->lpVtbl->SetStreamSelection(
        r->reader, (DWORD)MF_SOURCE_READER_ALL_STREAMS, FALSE);
    (void)r->reader->lpVtbl->SetStreamSelection(
        r->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, TRUE);
    hr = MFCreateMediaType(&r->out_type);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "MFCreateMediaType", hr);
        mf_reader_close(r);
        return 0;
    }
    (void)r->out_type->lpVtbl->SetGUID(r->out_type, &MF_MT_MAJOR_TYPE, &MFMediaType_Video);
    (void)r->out_type->lpVtbl->SetGUID(r->out_type, &MF_MT_SUBTYPE, &MFVideoFormat_NV12);
    hr = r->reader->lpVtbl->SetCurrentMediaType(
        r->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, NULL, r->out_type);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "IMFSourceReader::SetCurrentMediaType(NV12)", hr);
        mf_reader_close(r);
        return 0;
    }
    hr = r->reader->lpVtbl->GetCurrentMediaType(
        r->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, &r->cur_type);
    if (FAILED(hr) || !r->cur_type) {
        mf_set_error_hr(err, cap, "IMFSourceReader::GetCurrentMediaType", hr);
        mf_reader_close(r);
        return 0;
    }
    UINT64 packed = 0;
    if (SUCCEEDED(r->cur_type->lpVtbl->GetUINT64(r->cur_type, &MF_MT_FRAME_SIZE, &packed))) {
        r->width = (int)(packed >> 32);
        r->height = (int)(packed & 0xFFFFFFFFu);
    }
    if (r->width <= 0 || r->height <= 0) {
        fb_err_set(err, cap, "the video has invalid dimensions");
        mf_reader_close(r);
        return 0;
    }
    PROPVARIANT pv;
    memset(&pv, 0, sizeof(pv));
    if (SUCCEEDED(r->reader->lpVtbl->GetPresentationAttribute(
            r->reader, (DWORD)MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &pv)) &&
        pv.vt == VT_UI8) {
        r->duration = (double)pv.uhVal.QuadPart / 1e7;
    }
    PropVariantClear(&pv);

    // Color metadata comes from the source media type when present. HD
    // defaults to BT.709 and SD to BT.601, limited range, matching the probe.
    UINT32 matrix = 0, range = 0;
    int have_matrix = 0, have_range = 0;
    IMFMediaType *native = NULL;
    if (SUCCEEDED(r->reader->lpVtbl->GetNativeMediaType(
            r->reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &native)) &&
        native) {
        mf_read_color(native, &matrix, &range, &have_matrix, &have_range);
        MF_REL(native);
    }
    if (!have_matrix || !have_range) {
        UINT32 m2 = 0, r2 = 0;
        int hm2 = 0, hr2 = 0;
        mf_read_color(r->cur_type, &m2, &r2, &hm2, &hr2);
        if (!have_matrix && hm2) {
            matrix = m2;
            have_matrix = 1;
        }
        if (!have_range && hr2) {
            range = r2;
            have_range = 1;
        }
    }
    r->bt709 = r->height >= 720 ? 1 : 0;
    if (have_matrix) {
        if (matrix == MFVideoTransferMatrix_BT709) {
            r->bt709 = 1;
        } else if (matrix == MFVideoTransferMatrix_BT601 ||
                   matrix == MFVideoTransferMatrix_SMPTE240M) {
            r->bt709 = 0;
        }
    }
    r->full_range = 0;
    if (have_range) {
        if (range == MFNominalRange_0_255) {
            r->full_range = 1;
        } else if (range == MFNominalRange_16_235) {
            r->full_range = 0;
        }
    }
    if (start_sec > 0.0) {
        PROPVARIANT var;
        memset(&var, 0, sizeof(var));
        var.vt = VT_I8;
        var.hVal.QuadPart = (LONGLONG)(start_sec * 1e7);
        hr = r->reader->lpVtbl->SetCurrentPosition(r->reader, &FB_GUID_NULL, &var);
        if (FAILED(hr)) {
            mf_set_error_hr(err, cap, "IMFSourceReader::SetCurrentPosition", hr);
            mf_reader_close(r);
            return 0;
        }
    }
    return 1;
}

// Audio failures never fail the video open: they log one line and keep the
// video playing without sound.
static void mf_log_degrade(const char *text) {
    (void)fprintf(stderr, "frame-blood: %s\n", text);
    fflush(stderr);
}

static void mf_audio_cursor_drop(MfAudioCursor *c) {
    if (c->buf) {
        if (c->data) {
            (void)c->buf->lpVtbl->Unlock(c->buf);
            c->data = NULL;
        }
        MF_REL(c->buf);
    }
    MF_REL(c->sample);
    c->frames = 0;
    c->off = 0;
}

static void mf_audio_kill(MfPlayback *pb, MfAudioCursor *c) {
    if (c) {
        mf_audio_cursor_drop(c);
    }
    if (pb->audio) {
        fb_audio_close(pb->audio);
        pb->audio = NULL;
    }
    int was_selected = pb->reader.audio;
    pb->reader.audio = 0;
    if (pb->reader.reader) {
        HRESULT hr = pb->reader.reader->lpVtbl->SetStreamSelection(
            pb->reader.reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, FALSE);
        if (FAILED(hr) && was_selected) {
            // A selected audio stream that is never drained stalls video
            // ReadSample through source-reader backpressure, so ask mf_play to
            // rebuild the reader (and degrade cleanly on the retry).
            char text[192];
            fb_err_set_hresult((uint8_t *)text, sizeof(text),
                               "IMFSourceReader::SetStreamSelection(audio off)", hr);
            mf_log_degrade(text);
            pb->audio_stuck = 1;
        }
    }
}

static void mf_audio_degrade(MfPlayback *pb, MfAudioCursor *c, const char *reason) {
    char line[256];
    if (reason && reason[0] != 0) {
        snprintf(line, sizeof(line), "audio disabled: %s", reason);
    } else {
        snprintf(line, sizeof(line), "audio playback failed; continuing without sound");
    }
    mf_log_degrade(line);
    mf_audio_kill(pb, c);
}

// Selects the first audio stream and requests 16-bit PCM matching the WASAPI
// mix format. Returns 1 when audio is ready, 0 after degrading to silent video.
static int mf_reader_enable_audio(MfPlayback *pb, uint32_t volume) {
    MfReader *r = &pb->reader;
    FbAudioFormat fmt;
    memset(&fmt, 0, sizeof(fmt));
    uint8_t err[192];
    memset(err, 0, sizeof(err));
    FbAudio *audio = fb_audio_open(volume, &fmt, err, sizeof(err));
    if (!audio) {
        mf_audio_degrade(pb, NULL, (const char *)err);
        return 0;
    }
    HRESULT hr = r->reader->lpVtbl->SetStreamSelection(
        r->reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, TRUE);
    if (FAILED(hr)) {
        char text[192];
        fb_err_set_hresult((uint8_t *)text, sizeof(text),
                           "IMFSourceReader::SetStreamSelection(audio on)", hr);
        fb_audio_close(audio);
        mf_audio_degrade(pb, NULL, text);
        return 0;
    }
    r->audio = 1;
    IMFMediaType *out = NULL;
    hr = MFCreateMediaType(&out);
    if (SUCCEEDED(hr) && out) {
        (void)out->lpVtbl->SetGUID(out, &MF_MT_MAJOR_TYPE, &MFMediaType_Audio);
        (void)out->lpVtbl->SetGUID(out, &MF_MT_SUBTYPE, &MFAudioFormat_PCM);
        (void)out->lpVtbl->SetUINT32(out, &MF_MT_AUDIO_SAMPLES_PER_SECOND, fmt.rate);
        (void)out->lpVtbl->SetUINT32(out, &MF_MT_AUDIO_NUM_CHANNELS, fmt.channels);
        (void)out->lpVtbl->SetUINT32(out, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
        hr = r->reader->lpVtbl->SetCurrentMediaType(
            r->reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, NULL, out);
    }
    MF_REL(out);
    if (FAILED(hr)) {
        char text[192];
        fb_err_set_hresult((uint8_t *)text, sizeof(text), "audio stream rejected", hr);
        fb_audio_close(audio);
        mf_audio_degrade(pb, NULL, text);
        return 0;
    }
    IMFMediaType *cur = NULL;
    UINT32 rate = 0, channels = 0, bits = 0;
    if (SUCCEEDED(r->reader->lpVtbl->GetCurrentMediaType(
            r->reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, &cur)) &&
        cur) {
        (void)cur->lpVtbl->GetUINT32(cur, &MF_MT_AUDIO_SAMPLES_PER_SECOND, &rate);
        (void)cur->lpVtbl->GetUINT32(cur, &MF_MT_AUDIO_NUM_CHANNELS, &channels);
        (void)cur->lpVtbl->GetUINT32(cur, &MF_MT_AUDIO_BITS_PER_SAMPLE, &bits);
    }
    MF_REL(cur);
    if (rate != fmt.rate || channels != fmt.channels || bits != 16) {
        char text[192];
        snprintf(text, sizeof(text),
                 "audio PCM output does not match the mix format (%u/%u/%u, want %u/%u/16)",
                 (unsigned)rate, (unsigned)channels, (unsigned)bits, (unsigned)fmt.rate,
                 (unsigned)fmt.channels);
        fb_audio_close(audio);
        mf_audio_degrade(pb, NULL, text);
        return 0;
    }
    r->audio_rate = fmt.rate;
    r->audio_channels = fmt.channels;
    pb->audio = audio;
    return 1;
}

// 1 loaded, 0 nothing available yet, -1 end of stream, -2 read failure (degraded).
static int mf_audio_load(MfPlayback *pb, MfAudioCursor *c) {
    DWORD actual = 0, flags = 0;
    LONGLONG ts = 0;
    IMFSample *s = NULL;
    HRESULT hr = pb->reader.reader->lpVtbl->ReadSample(
        pb->reader.reader, (DWORD)MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, &actual, &flags,
        &ts, &s);
    if (FAILED(hr)) {
        MF_REL(s);
        uint8_t text[192];
        fb_err_set_hresult(text, sizeof(text), "audio ReadSample", hr);
        mf_audio_degrade(pb, c, (const char *)text);
        return -2;
    }
    if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
        MF_REL(s);
        return -1;
    }
    if (!s) {
        return 0;
    }
    IMFMediaBuffer *mb = NULL;
    hr = s->lpVtbl->ConvertToContiguousBuffer(s, &mb);
    if (FAILED(hr) || !mb) {
        MF_REL(mb);
        MF_REL(s);
        uint8_t text[192];
        fb_err_set_hresult(text, sizeof(text), "IMFSample::ConvertToContiguousBuffer", hr);
        mf_audio_degrade(pb, c, (const char *)text);
        return -2;
    }
    BYTE *data = NULL;
    DWORD max_len = 0, cur_len = 0;
    hr = mb->lpVtbl->Lock(mb, &data, &max_len, &cur_len);
    if (FAILED(hr) || !data) {
        MF_REL(mb);
        MF_REL(s);
        uint8_t text[192];
        fb_err_set_hresult(text, sizeof(text), "IMFMediaBuffer::Lock", hr);
        mf_audio_degrade(pb, c, (const char *)text);
        return -2;
    }
    UINT32 frame_bytes = pb->reader.audio_channels * 2u;
    UINT32 frames = frame_bytes > 0 ? (UINT32)(cur_len / frame_bytes) : 0;
    if (frames == 0) {
        (void)mb->lpVtbl->Unlock(mb);
        MF_REL(mb);
        MF_REL(s);
        return 0;
    }
    c->sample = s;
    c->buf = mb;
    c->data = data;
    c->frames = frames;
    c->off = 0;
    c->pts = (double)ts / 1e7;
    return 1;
}

// Tops up the WASAPI buffer from decoded audio samples. Returns 0 when audio
// degraded (pb->audio is cleared and the caller continues with video only).
static int mf_audio_service(MfPlayback *pb, MfAudioCursor *c, double base_wall) {
    while (pb->audio && !c->eos) {
        if (!c->sample) {
            int got = mf_audio_load(pb, c);
            if (got == 0) {
                return 1;
            }
            if (got == -1) {
                c->eos = 1;
                return 1;
            }
            if (got == -2) {
                return 0;
            }
        }
        UINT32 left = c->frames - c->off;
        double frame_wall = base_wall + c->pts +
                            (double)c->off / (double)pb->reader.audio_rate;
        const uint8_t *src = c->data + (size_t)c->off * (size_t)pb->reader.audio_channels * 2u;
        UINT32 wrote = fb_audio_feed(pb->audio, src, left, pb->reader.audio_channels, frame_wall);
        if (!fb_audio_alive(pb->audio)) {
            mf_audio_degrade(pb, c, fb_audio_error(pb->audio));
            return 0;
        }
        if (wrote == 0) {
            return 1;
        }
        c->off += wrote;
        if (c->off >= c->frames) {
            mf_audio_cursor_drop(c);
        }
    }
    return 1;
}

// Feeds audio and starts the client when its aligned wall time arrives.
static void mf_audio_pump(MfPlayback *pb, MfAudioCursor *c, double base_wall) {
    if (!pb->audio || base_wall < 0.0) {
        return;
    }
    if (!mf_audio_service(pb, c, base_wall)) {
        return;
    }
    if (pb->audio && !fb_audio_start_due(pb->audio, mf_now_sec())) {
        mf_audio_degrade(pb, c, fb_audio_error(pb->audio));
    }
}

// Loop seam: drop buffered audio and the pending sample; the next loop's first
// audio pts re-anchors the flush against the continuous base wall clock.
static void mf_audio_restart(MfPlayback *pb, MfAudioCursor *c) {
    if (pb->audio) {
        fb_audio_flush(pb->audio);
    }
    mf_audio_cursor_drop(c);
    c->eos = 0;
}

static void mf_audio_pause(MfPlayback *pb) {
    if (pb->audio) {
        fb_audio_flush(pb->audio);
    }
}

static int mf_swap_open(MfSwap *s, MfDevice *d, HWND hwnd, int out_w, int out_h,
                        ID3D11VideoProcessorEnumerator *enumr, uint8_t *err, size_t cap) {
    memset(s, 0, sizeof(*s));
    s->hwnd = hwnd;
    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory2 *factory = NULL;
    HRESULT hr = d->d3d->lpVtbl->QueryInterface(d->d3d, &FB_IID_IDXGIDevice, (void **)&dxgi_dev);
    if (FAILED(hr) || !dxgi_dev) {
        mf_set_error_hr(err, cap, "ID3D11Device::QueryInterface(IDXGIDevice)", hr);
        goto fail;
    }
    hr = dxgi_dev->lpVtbl->GetAdapter(dxgi_dev, &adapter);
    if (FAILED(hr) || !adapter) {
        mf_set_error_hr(err, cap, "IDXGIDevice::GetAdapter", hr);
        goto fail;
    }
    hr = adapter->lpVtbl->GetParent(adapter, &FB_IID_IDXGIFactory2, (void **)&factory);
    if (FAILED(hr) || !factory) {
        mf_set_error_hr(err, cap, "IDXGIAdapter::GetParent(IDXGIFactory2)", hr);
        goto fail;
    }
    DXGI_SWAP_CHAIN_DESC1 desc;
    memset(&desc, 0, sizeof(desc));
    desc.Width = (UINT)out_w;
    desc.Height = (UINT)out_h;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    hr = factory->lpVtbl->CreateSwapChainForComposition(
        factory, (IUnknown *)d->d3d, &desc, NULL, &s->sc);
    if (FAILED(hr)) {
        desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        hr = factory->lpVtbl->CreateSwapChainForComposition(
            factory, (IUnknown *)d->d3d, &desc, NULL, &s->sc);
    }
    if (FAILED(hr) || !s->sc) {
        mf_set_error_hr(err, cap, "IDXGIFactory2::CreateSwapChainForComposition", hr);
        goto fail;
    }
    hr = DCompositionCreateDevice2(NULL, &FB_IID_IDCompositionDesktopDevice,
                                   (void **)&s->dcomp);
    if (FAILED(hr) || !s->dcomp) {
        mf_set_error_hr(err, cap, "DCompositionCreateDevice2", hr);
        goto fail;
    }
    hr = s->dcomp->lpVtbl->CreateTargetForHwnd(s->dcomp, hwnd, TRUE, &s->target);
    if (FAILED(hr) || !s->target) {
        mf_set_error_hr(err, cap, "IDCompositionDesktopDevice::CreateTargetForHwnd", hr);
        goto fail;
    }
    hr = s->dcomp->lpVtbl->CreateVisual(s->dcomp, &s->visual);
    if (FAILED(hr) || !s->visual) {
        mf_set_error_hr(err, cap, "IDCompositionDevice2::CreateVisual", hr);
        goto fail;
    }
    hr = s->visual->lpVtbl->SetContent(s->visual, (IUnknown *)s->sc);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "IDCompositionVisual::SetContent", hr);
        goto fail;
    }
    hr = s->target->lpVtbl->SetRoot(s->target, s->visual);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "IDCompositionTarget::SetRoot", hr);
        goto fail;
    }
    hr = s->dcomp->lpVtbl->Commit(s->dcomp);
    if (FAILED(hr)) {
        mf_set_error_hr(err, cap, "IDCompositionDevice2::Commit", hr);
        goto fail;
    }
    hr = s->sc->lpVtbl->GetBuffer(s->sc, 0, &FB_IID_ID3D11Texture2D, (void **)&s->back);
    if (FAILED(hr) || !s->back) {
        mf_set_error_hr(err, cap, "IDXGISwapChain1::GetBuffer", hr);
        goto fail;
    }
    D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC ovd;
    memset(&ovd, 0, sizeof(ovd));
    ovd.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
    ovd.Texture2D.MipSlice = 0;
    hr = d->vdev->lpVtbl->CreateVideoProcessorOutputView(
        d->vdev, (ID3D11Resource *)s->back, enumr, &ovd, &s->out_view);
    if (FAILED(hr) || !s->out_view) {
        mf_set_error_hr(err, cap, "ID3D11VideoDevice::CreateVideoProcessorOutputView", hr);
        goto fail;
    }
    MF_REL(factory);
    MF_REL(adapter);
    MF_REL(dxgi_dev);
    return 1;

fail:
    MF_REL(factory);
    MF_REL(adapter);
    MF_REL(dxgi_dev);
    mf_swap_close(s);
    return 0;
}

static int mf_output_open(MfPlayback *pb, MfOutput *o, const FbMfTargetSpec *spec,
                          uint8_t *err, size_t cap) {
    memset(o, 0, sizeof(*o));
    o->active = 1;
    o->id = spec->id;
    o->hwnd = spec->hwnd;
    o->out_w = spec->width;
    o->out_h = spec->height;
    o->present = spec->present ? 1 : 0;
    if (!spec->hwnd || spec->width == 0 || spec->height == 0) {
        fb_err_set(err, cap, "invalid monitor target dimensions or window");
        return 0;
    }
    if (!mf_output_processor_setup(&pb->dev, o, pb->reader.width, pb->reader.height,
                                   pb->reader.bt709, pb->reader.full_range, err, cap)) {
        mf_output_close(o);
        return 0;
    }
    if (!mf_swap_open(&o->swap, &pb->dev, o->hwnd, (int)o->out_w, (int)o->out_h,
                      o->enumr, err, cap)) {
        mf_output_close(o);
        return 0;
    }
    return 1;
}

static int mf_open_all(MfPlayback *pb, const wchar_t *path, double start_sec,
                       const FbMfTargetSpec *specs, int spec_count, int sound, uint32_t volume,
                       uint8_t *err, size_t cap) {
    memset(pb, 0, sizeof(*pb));
    if (spec_count <= 0 || spec_count > FB_MAX_TARGETS) {
        fb_err_set(err, cap, "invalid monitor target count");
        return 0;
    }
    if (!mf_device_open(&pb->dev, err, cap)) {
        return 0;
    }
    if (!mf_reader_open(&pb->reader, &pb->dev, path, start_sec, err, cap)) {
        mf_playback_close(pb);
        return 0;
    }
    if (sound) {
        // A failed audio open or rejected audio type degrades to silent video.
        (void)mf_reader_enable_audio(pb, volume);
    }
    if (pb->audio && start_sec > 0.0) {
        // Configuring the audio stream after the reader open seek can leave it
        // at zero; seek both streams together again so audio resumes in place.
        PROPVARIANT var;
        memset(&var, 0, sizeof(var));
        var.vt = VT_I8;
        var.hVal.QuadPart = (LONGLONG)(start_sec * 1e7);
        HRESULT hr = pb->reader.reader->lpVtbl->SetCurrentPosition(pb->reader.reader,
                                                                    &FB_GUID_NULL, &var);
        if (FAILED(hr)) {
            uint8_t text[192];
            fb_err_set_hresult(text, sizeof(text), "audio seek", hr);
            mf_audio_degrade(pb, NULL, (const char *)text);
        }
    }
    for (int i = 0; i < spec_count; i++) {
        if (!mf_output_open(pb, &pb->outputs[pb->output_count], &specs[i], err, cap)) {
            // A single bad target is local at startup too; it retries through
            // reconciliation and only all outputs failing past the bound is fatal.
            mf_failure_record(pb, specs[i].id, specs[i].hwnd, specs[i].width, specs[i].height);
            continue;
        }
        pb->output_count++;
    }
    return 1;
}

static int mf_is_device_lost(HRESULT hr) {
    return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
}

enum {
    MF_PROC_OK = 0,
    MF_PROC_NO_HW = 1,
    MF_PROC_LOST = 2,
    MF_PROC_FAIL = 3,
};

static void mf_publish_targets(MfPlayback *pb) {
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.target_stats_count = pb->output_count;
    for (int i = 0; i < pb->output_count && i < FB_MAX_TARGETS; i++) {
        MfOutput *o = &pb->outputs[i];
        FbMfTargetStats *st = &g_mf.target_stats[i];
        memset(st, 0, sizeof(*st));
        st->id = o->id;
        st->frames = o->frames;
        st->last_pts = o->last_pts;
        st->active = o->active;
        st->present = o->present;
        st->out_w = o->out_w;
        st->out_h = o->out_h;
        st->src_x = o->src_rect.left;
        st->src_y = o->src_rect.top;
        st->src_w = o->src_rect.right - o->src_rect.left;
        st->src_h = o->src_rect.bottom - o->src_rect.top;
    }
    for (int i = pb->output_count; i < FB_MAX_TARGETS; i++) {
        memset(&g_mf.target_stats[i], 0, sizeof(g_mf.target_stats[i]));
    }
    ReleaseSRWLockExclusive(&g_mf.lock);
}

static int mf_targets_pending(uint32_t applied_epoch) {
    int pending = 0;
    AcquireSRWLockShared(&g_mf.lock);
    pending = g_mf.target_epoch != applied_epoch ? 1 : 0;
    ReleaseSRWLockShared(&g_mf.lock);
    return pending;
}

static void mf_snapshot_targets(FbMfTargetSpec *specs, int *count, uint32_t *epoch) {
    AcquireSRWLockShared(&g_mf.lock);
    *count = g_mf.target_count;
    *epoch = g_mf.target_epoch;
    for (int i = 0; i < *count && i < FB_MAX_TARGETS; i++) {
        specs[i] = g_mf.target_specs[i];
    }
    ReleaseSRWLockShared(&g_mf.lock);
}

static MfFailure *mf_failure_find(MfPlayback *pb, uint64_t id) {
    for (int i = 0; i < pb->failure_count; i++) {
        if (pb->failures[i].id == id) {
            return &pb->failures[i];
        }
    }
    return NULL;
}

static uint32_t mf_failure_record(MfPlayback *pb, uint64_t id, HWND hwnd,
                                  uint32_t width, uint32_t height) {
    MfFailure *f = mf_failure_find(pb, id);
    if (!f) {
        if (pb->failure_count >= FB_MAX_TARGETS) {
            return MF_TARGET_RETRY_MAX + 1;
        }
        f = &pb->failures[pb->failure_count++];
        memset(f, 0, sizeof(*f));
        f->id = id;
    }
    if (f->hwnd != hwnd || f->width != width || f->height != height) {
        f->hwnd = hwnd;
        f->width = width;
        f->height = height;
        f->count = 0;
    }
    f->count++;
    return f->count;
}

static int mf_failure_blocked(MfPlayback *pb, const FbMfTargetSpec *spec) {
    MfFailure *f = mf_failure_find(pb, spec->id);
    if (!f) {
        return 0;
    }
    if (f->hwnd != spec->hwnd || f->width != spec->width || f->height != spec->height) {
        return 0;
    }
    return f->count > MF_TARGET_RETRY_MAX ? 1 : 0;
}

static void mf_failure_reset(MfPlayback *pb, uint64_t id) {
    MfFailure *f = mf_failure_find(pb, id);
    if (f) {
        f->count = 0;
    }
}

static int mf_test_take_failure(uint64_t id) {
    int hit = 0;
    AcquireSRWLockExclusive(&g_mf.lock);
    if (g_mf.test_fail_id == id && g_mf.test_fail_count > 0) {
        g_mf.test_fail_count--;
        hit = 1;
    }
    ReleaseSRWLockExclusive(&g_mf.lock);
    return hit;
}

static int mf_reconcile_outputs(MfPlayback *pb, uint32_t *applied_epoch,
                                uint8_t *err, size_t cap, uint32_t generation) {
    FbMfTargetSpec specs[FB_MAX_TARGETS];
    int count = 0;
    uint32_t epoch = 0;
    mf_snapshot_targets(specs, &count, &epoch);
    if (epoch == *applied_epoch) {
        return 1;
    }
    if (count <= 0 || count > FB_MAX_TARGETS) {
        fb_err_set(err, cap, "no monitor targets to update");
        return 0;
    }
    uint32_t hold_ms = 0;
    AcquireSRWLockExclusive(&g_mf.lock);
    hold_ms = g_mf.test_hold_targets_ms;
    g_mf.test_hold_targets_ms = 0;
    ReleaseSRWLockExclusive(&g_mf.lock);
    if (hold_ms > 0) {
        Sleep(hold_ms);
    }
    MfOutput next[FB_MAX_TARGETS];
    memset(next, 0, sizeof(next));
    int next_count = 0;
    int used[FB_MAX_TARGETS];
    memset(used, 0, sizeof(used));
    int had_failure = 0;
    for (int i = 0; i < count; i++) {
        int match = -1;
        for (int j = 0; j < pb->output_count; j++) {
            MfOutput *o = &pb->outputs[j];
            if (used[j] || !o->active) {
                continue;
            }
            if (o->id == specs[i].id && o->hwnd == specs[i].hwnd &&
                o->out_w == specs[i].width && o->out_h == specs[i].height) {
                match = j;
                break;
            }
        }
        if (match >= 0) {
            next[next_count] = pb->outputs[match];
            memset(&pb->outputs[match], 0, sizeof(pb->outputs[match]));
            used[match] = 1;
            next[next_count].present = specs[i].present ? 1 : 0;
            next_count++;
            continue;
        }
        // Same monitor changed size or window: release its old swapchain on
        // this thread before creating the replacement for the same HWND.
        for (int j = 0; j < pb->output_count; j++) {
            MfOutput *o = &pb->outputs[j];
            if (!used[j] && o->active && o->id == specs[i].id) {
                mf_output_close(o);
                used[j] = 1;
                break;
            }
        }
        if (mf_failure_blocked(pb, &specs[i])) {
            // Retry bound reached for this target; leave it dropped.
            continue;
        }
        if (!mf_output_open(pb, &next[next_count], &specs[i], err, cap)) {
            // A single bad target is local: drop it, let the UI check the
            // layout again, and keep the other monitors playing.
            mf_failure_record(pb, specs[i].id, specs[i].hwnd, specs[i].width, specs[i].height);
            had_failure = 1;
            continue;
        }
        mf_failure_reset(pb, specs[i].id);
        next_count++;
    }
    for (int j = 0; j < pb->output_count; j++) {
        if (!used[j]) {
            mf_output_close(&pb->outputs[j]);
        }
    }
    memset(pb->outputs, 0, sizeof(pb->outputs));
    for (int i = 0; i < next_count; i++) {
        pb->outputs[i] = next[i];
    }
    pb->output_count = next_count;
    *applied_epoch = epoch;
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.applied_epoch = epoch;
    ReleaseSRWLockExclusive(&g_mf.lock);
    mf_publish_targets(pb);
    if (had_failure) {
        mf_post_event(FB_VIDEO_EVENT_TARGET_CHECK, generation);
    }
    mf_post_event(FB_VIDEO_EVENT_TARGETS, generation);
    return 1;
}

static int mf_process_and_present(MfPlayback *pb, IMFSample *sample, int first, double pts,
                                  HRESULT *out_hr, int *had_failure) {
    IMFMediaBuffer *buf = NULL;
    IMFDXGIBuffer *dxgi_buf = NULL;
    ID3D11Texture2D *nv12 = NULL;
    UINT sub = 0;
    *out_hr = S_OK;
    *had_failure = 0;
    HRESULT hr = sample->lpVtbl->GetBufferByIndex(sample, 0, &buf);
    if (FAILED(hr) || !buf) {
        *out_hr = hr;
        MF_REL(buf);
        return MF_PROC_FAIL;
    }
    hr = buf->lpVtbl->QueryInterface(buf, &FB_IID_IMFDXGIBuffer, (void **)&dxgi_buf);
    if (FAILED(hr) || !dxgi_buf) {
        MF_REL(dxgi_buf);
        MF_REL(buf);
        return MF_PROC_NO_HW;
    }
    hr = dxgi_buf->lpVtbl->GetSubresourceIndex(dxgi_buf, &sub);
    if (FAILED(hr)) {
        *out_hr = hr;
        MF_REL(dxgi_buf);
        MF_REL(buf);
        return MF_PROC_FAIL;
    }
    hr = dxgi_buf->lpVtbl->GetResource(dxgi_buf, &FB_IID_ID3D11Texture2D, (void **)&nv12);
    if (FAILED(hr) || !nv12) {
        *out_hr = hr;
        MF_REL(nv12);
        MF_REL(dxgi_buf);
        MF_REL(buf);
        return MF_PROC_NO_HW;
    }
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC ivd;
    memset(&ivd, 0, sizeof(ivd));
    ivd.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    ivd.Texture2D.MipSlice = 0;
    ivd.Texture2D.ArraySlice = sub;
    int result = MF_PROC_OK;
    int old_count = pb->output_count;
    for (int i = 0; i < old_count; i++) {
        MfOutput *o = &pb->outputs[i];
        if (!o->active) {
            continue;
        }
        // Covered monitors keep their previous swapchain frame. The first
        // frame initializes every target, even a covered one, so it has a
        // last frame ready when it becomes visible.
        if (!first && !o->present) {
            continue;
        }
        if (mf_test_take_failure(o->id)) {
            mf_failure_record(pb, o->id, o->hwnd, o->out_w, o->out_h);
            mf_output_close(o);
            *had_failure = 1;
            continue;
        }
        ID3D11VideoProcessorInputView *in_view = NULL;
        hr = pb->dev.vdev->lpVtbl->CreateVideoProcessorInputView(
            pb->dev.vdev, (ID3D11Resource *)nv12, o->enumr, &ivd, &in_view);
        if (FAILED(hr) || !in_view) {
            *out_hr = hr;
            MF_REL(in_view);
            if (mf_is_device_lost(hr)) {
                result = MF_PROC_LOST;
                break;
            }
            mf_failure_record(pb, o->id, o->hwnd, o->out_w, o->out_h);
            mf_output_close(o);
            *had_failure = 1;
            continue;
        }
        D3D11_VIDEO_PROCESSOR_STREAM stream;
        memset(&stream, 0, sizeof(stream));
        stream.Enable = TRUE;
        stream.pInputSurface = in_view;
        hr = pb->dev.vctx->lpVtbl->VideoProcessorBlt(
            pb->dev.vctx, o->vp, o->swap.out_view, 0, 1, &stream);
        MF_REL(in_view);
        if (FAILED(hr)) {
            *out_hr = hr;
            if (mf_is_device_lost(hr)) {
                result = MF_PROC_LOST;
                break;
            }
            mf_failure_record(pb, o->id, o->hwnd, o->out_w, o->out_h);
            mf_output_close(o);
            *had_failure = 1;
            continue;
        }
        // Present with sync interval 0: one monitor's refresh never delays
        // the other monitors or the shared QPC clock.
        hr = o->swap.sc->lpVtbl->Present(o->swap.sc, 0, 0);
        if (FAILED(hr)) {
            *out_hr = hr;
            if (mf_is_device_lost(hr)) {
                result = MF_PROC_LOST;
                break;
            }
            mf_failure_record(pb, o->id, o->hwnd, o->out_w, o->out_h);
            mf_output_close(o);
            *had_failure = 1;
            continue;
        }
        o->frames++;
        o->last_pts = pts;
        mf_failure_reset(pb, o->id);
    }
    if (result == MF_PROC_OK) {
        int write = 0;
        for (int i = 0; i < pb->output_count; i++) {
            if (pb->outputs[i].active) {
                if (write != i) {
                    pb->outputs[write] = pb->outputs[i];
                }
                write++;
            }
        }
        for (int i = write; i < pb->output_count; i++) {
            memset(&pb->outputs[i], 0, sizeof(pb->outputs[i]));
        }
        pb->output_count = write;
    }
    MF_REL(nv12);
    MF_REL(dxgi_buf);
    MF_REL(buf);
    return result;
}

static void mf_note_wrap(void) {
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.stats.wraps++;
    ReleaseSRWLockExclusive(&g_mf.lock);
}

static void mf_note_lost(void) {
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.stats.device_lost++;
    ReleaseSRWLockExclusive(&g_mf.lock);
}

static void mf_note_frame(double pts, int late) {
    AcquireSRWLockExclusive(&g_mf.lock);
    if (g_mf.stats.frames == 0) {
        g_mf.stats.first_pts = pts;
    }
    g_mf.stats.frames++;
    if (late) {
        g_mf.stats.late++;
    }
    g_mf.stats.last_pts = pts;
    g_mf.stats.hw = 1;
    g_mf.saved_pos = pts;
    ReleaseSRWLockExclusive(&g_mf.lock);
}

static void mf_mark_ready(uint32_t generation) {
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.stats.ready = 1;
    ReleaseSRWLockExclusive(&g_mf.lock);
    mf_post_event(FB_VIDEO_EVENT_READY, generation);
}

// Wait while paused with no sample read: this stops decoding immediately.
// Returns MF_PLAY_RELEASE, MF_PLAY_STOP, MF_PLAY_SYNC (target layout changed)
// or MF_PLAY_FATAL (resumed).
static int mf_wait_while_paused(uint32_t applied_epoch) {
    for (;;) {
        if (mf_stop_requested()) {
            return MF_PLAY_STOP;
        }
        if (mf_release_requested()) {
            return MF_PLAY_RELEASE;
        }
        if (mf_targets_pending(applied_epoch)) {
            return MF_PLAY_SYNC;
        }
        if (!mf_pause_requested()) {
            return MF_PLAY_FATAL;
        }
        HANDLE waits[2];
        waits[0] = g_mf.stop_event;
        waits[1] = g_mf.wake_event;
        if (!waits[0] || !waits[1]) {
            Sleep(10);
            continue;
        }
        DWORD w = WaitForMultipleObjects(2, waits, FALSE, INFINITE);
        if (w == WAIT_OBJECT_0) {
            return MF_PLAY_STOP;
        }
    }
}

static void mf_wait_ms(DWORD ms) {
    HANDLE stop = g_mf.stop_event;
    if (stop) {
        (void)WaitForSingleObject(stop, ms);
    } else {
        Sleep(ms);
    }
}

static int mf_play(MfPlayback *pb, double start_pos, int *ready_posted, double *pos_out,
                   uint8_t *err, size_t cap, int *attempts, uint32_t generation,
                   uint32_t *applied_epoch) {
    HANDLE htimer = CreateWaitableTimerExW(NULL, NULL, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                           TIMER_ALL_ACCESS);
    double skip_target = start_pos > 0.0 ? start_pos : 0.0;
    double base_wall = -1.0;
    double last_presented = -1.0;
    double last_delta = 0.0;
    double last_saved = start_pos;
    int ready = *ready_posted;
    int result = MF_PLAY_FATAL;
    int eos_without_frame = 0;
    double empty_since = -1.0;
    double no_output_since = -1.0;
    MfAudioCursor ac;
    memset(&ac, 0, sizeof(ac));

    for (;;) {
        if (mf_stop_requested()) {
            result = MF_PLAY_STOP;
            break;
        }
        if (mf_release_requested()) {
            result = MF_PLAY_RELEASE;
            break;
        }
        if (pb->audio_stuck) {
            fb_err_set(err, cap, "the audio stream could not be detached from the reader");
            result = MF_PLAY_REBUILD;
            break;
        }
        if (mf_targets_pending(*applied_epoch)) {
            if (!mf_reconcile_outputs(pb, applied_epoch, err, cap, generation)) {
                result = MF_PLAY_FATAL;
                break;
            }
        }
        if (pb->output_count == 0) {
            double now_out = mf_now_sec();
            if (no_output_since < 0.0) {
                no_output_since = now_out;
                mf_post_event(FB_VIDEO_EVENT_TARGET_CHECK, generation);
            } else if (now_out - no_output_since > MF_ALL_OUTPUTS_FAILED_SEC) {
                fb_err_set(err, cap, "every video output failed");
                result = MF_PLAY_FATAL;
                break;
            }
            HANDLE out_waits[2];
            out_waits[0] = g_mf.stop_event;
            out_waits[1] = g_mf.wake_event;
            if (out_waits[0] && out_waits[1]) {
                (void)WaitForMultipleObjects(2, out_waits, FALSE, 50);
            } else {
                Sleep(50);
            }
            continue;
        }
        no_output_since = -1.0;
        if (ready && mf_pause_requested()) {
            mf_audio_pause(pb);
            int w = mf_wait_while_paused(*applied_epoch);
            if (w == MF_PLAY_SYNC) {
                if (!mf_reconcile_outputs(pb, applied_epoch, err, cap, generation)) {
                    result = MF_PLAY_FATAL;
                    break;
                }
                continue;
            }
            if (w != MF_PLAY_FATAL) {
                result = w;
                break;
            }
            base_wall = -1.0;
            continue;
        }
        DWORD actual = 0;
        DWORD flags = 0;
        LONGLONG ts = 0;
        IMFSample *sample = NULL;
        HRESULT hr = pb->reader.reader->lpVtbl->ReadSample(
            pb->reader.reader, (DWORD)MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, &actual, &flags,
            &ts, &sample);
        if (FAILED(hr)) {
            MF_REL(sample);
            if (mf_is_device_lost(hr)) {
                result = MF_PLAY_LOST;
                break;
            }
            mf_set_error_hr(err, cap, "IMFSourceReader::ReadSample", hr);
            result = MF_PLAY_FATAL;
            break;
        }
        if (mf_stop_requested()) {
            MF_REL(sample);
            result = MF_PLAY_STOP;
            break;
        }
        if (mf_release_requested()) {
            MF_REL(sample);
            result = MF_PLAY_RELEASE;
            break;
        }
        if (flags & MF_SOURCE_READERF_ENDOFSTREAM) {
            // The end-of-stream call can carry the last frame already shown;
            // discard it and restart from zero for the next loop.
            MF_REL(sample);
            // A seek before the saved position must not skip every frame of
            // the next loop too.
            skip_target = 0.0;
            empty_since = -1.0;
            int had_frame = last_presented >= 0.0;
            if (!had_frame) {
                eos_without_frame++;
                if (eos_without_frame >= 2) {
                    fb_err_set(err, cap, "the video has no presentable frames");
                    result = MF_PLAY_FATAL;
                    break;
                }
            } else {
                eos_without_frame = 0;
            }
            PROPVARIANT var;
            memset(&var, 0, sizeof(var));
            var.vt = VT_I8;
            var.hVal.QuadPart = 0;
            hr = pb->reader.reader->lpVtbl->SetCurrentPosition(pb->reader.reader, &FB_GUID_NULL, &var);
            if (FAILED(hr)) {
                if (mf_is_device_lost(hr)) {
                    result = MF_PLAY_LOST;
                } else {
                    mf_set_error_hr(err, cap, "IMFSourceReader::SetCurrentPosition(loop)", hr);
                    result = MF_PLAY_FATAL;
                }
                break;
            }
            mf_note_wrap();
            // Restart audio at zero together with the video seek; the next
            // audio pts re-anchors against the continuous base wall clock.
            // Audio drift is bounded by this loop re-anchor (probe measured a
            // 0.65 ms span over 60 s, slope 1.000011), so the design's ~50 ms
            // resync was deliberately omitted.
            mf_audio_restart(pb, &ac);
            // Keep the timeline continuous across the seam: the next loop's
            // first frame is due one media duration after the previous first
            // frame, not immediately after the last one (which showed one
            // extra boundary frame per loop).
            if (had_frame) {
                if (pb->reader.duration > 0.0) {
                    base_wall += pb->reader.duration;
                } else if (last_delta > 0.0001) {
                    base_wall += last_presented + last_delta;
                } else {
                    base_wall = -1.0;
                }
            } else {
                base_wall = -1.0;
            }
            last_presented = -1.0;
            last_delta = 0.0;
            continue;
        }
        if (!sample) {
            double now_empty = mf_now_sec();
            if (empty_since < 0.0) {
                empty_since = now_empty;
            } else {
                double limit = ready ? 30.0 : 5.0;
                if (now_empty - empty_since > limit) {
                    fb_err_set(err, cap, ready ? "the video stopped producing frames"
                                               : "the video did not produce a first frame");
                    result = MF_PLAY_FATAL;
                    break;
                }
            }
            mf_audio_pump(pb, &ac, base_wall);
            Sleep(1);
            continue;
        }
        empty_since = -1.0;
        double pts = (double)ts / 1e7;
        if (skip_target > 0.0 && pts + 0.001 < skip_target) {
            // Paced discard avoids retaining the decoder/driver sample pool
            // after a seek to a keyframe before the saved position.
            Sleep(1);
            MF_REL(sample);
            continue;
        }
        skip_target = 0.0;
        if (last_presented >= 0.0 && pts <= last_presented + 0.0005) {
            // Trim a duplicate boundary frame at the loop seam.
            MF_REL(sample);
            continue;
        }
        if (last_presented >= 0.0 && pts + 0.1 < last_presented) {
            base_wall = -1.0;
            last_delta = 0.0;
        } else if (last_presented >= 0.0 && pts > last_presented) {
            last_delta = pts - last_presented;
        }
        double now = mf_now_sec();
        if (base_wall < 0.0) {
            base_wall = now - pts;
        }
        double target = base_wall + pts;
        for (;;) {
            if (mf_stop_requested()) {
                MF_REL(sample);
                result = MF_PLAY_STOP;
                goto done;
            }
            if (mf_release_requested()) {
                MF_REL(sample);
                result = MF_PLAY_RELEASE;
                goto done;
            }
            if (mf_targets_pending(*applied_epoch)) {
                if (!mf_reconcile_outputs(pb, applied_epoch, err, cap, generation)) {
                    MF_REL(sample);
                    result = MF_PLAY_FATAL;
                    goto done;
                }
                continue;
            }
            if (ready && mf_pause_requested()) {
                mf_audio_pause(pb);
                int w = mf_wait_while_paused(*applied_epoch);
                if (w == MF_PLAY_SYNC) {
                    if (!mf_reconcile_outputs(pb, applied_epoch, err, cap, generation)) {
                        MF_REL(sample);
                        result = MF_PLAY_FATAL;
                        goto done;
                    }
                    continue;
                }
                if (w != MF_PLAY_FATAL) {
                    MF_REL(sample);
                    result = w;
                    goto done;
                }
                now = mf_now_sec();
                base_wall = now - pts;
                target = base_wall + pts;
                break;
            }
            mf_audio_pump(pb, &ac, base_wall);
            if (pb->audio_stuck) {
                MF_REL(sample);
                fb_err_set(err, cap, "the audio stream could not be detached from the reader");
                result = MF_PLAY_REBUILD;
                goto done;
            }
            now = mf_now_sec();
            if (now >= target - 0.00005) {
                break;
            }
            double remain_ms = (target - now) * 1000.0;
            double audio_at = 0.0;
            if (pb->audio && fb_audio_start_pending(pb->audio, &audio_at)) {
                double audio_ms = (audio_at - now) * 1000.0;
                if (audio_ms < remain_ms) {
                    remain_ms = audio_ms;
                }
            }
            HANDLE waits[4];
            DWORD base_count = 0;
            waits[base_count++] = g_mf.stop_event;
            waits[base_count++] = g_mf.wake_event;
            if (pb->audio && !ac.eos) {
                HANDLE aev = fb_audio_event(pb->audio);
                if (aev) {
                    waits[base_count++] = aev;
                }
            }
            DWORD w;
            if (remain_ms < 0.0) {
                remain_ms = 0.0;
            }
            if (htimer) {
                LARGE_INTEGER due;
                due.QuadPart = -(LONGLONG)(remain_ms * 10000.0);
                if (!SetWaitableTimer(htimer, &due, 0, NULL, NULL, FALSE)) {
                    w = WaitForMultipleObjects(base_count, waits, FALSE,
                                               (DWORD)(remain_ms > 1.0 ? remain_ms : 1.0));
                } else {
                    waits[base_count] = htimer;
                    w = WaitForMultipleObjects(base_count + 1, waits, FALSE, INFINITE);
                }
            } else {
                w = WaitForMultipleObjects(base_count, waits, FALSE,
                                           (DWORD)(remain_ms > 1.0 ? remain_ms : 1.0));
            }
            if (w == WAIT_FAILED) {
                MF_REL(sample);
                fb_err_set(err, cap, "waiting for the next video frame failed");
                result = MF_PLAY_FATAL;
                goto done;
            }
        }
        int late = (now > target + 0.050) ? 1 : 0;
        HRESULT phr = S_OK;
        int first = ready ? 0 : 1;
        int had_fail = 0;
        int pr = mf_process_and_present(pb, sample, first, pts, &phr, &had_fail);
        MF_REL(sample);
        if (pr == MF_PROC_LOST) {
            result = MF_PLAY_LOST;
            break;
        }
        if (pr == MF_PROC_NO_HW) {
            fb_err_set(err, cap, "Media Foundation did not provide a hardware-decoded video frame");
            result = MF_PLAY_FATAL;
            break;
        }
        if (pr != MF_PROC_OK) {
            mf_set_error_hr(err, cap, "VideoPipeline", phr);
            result = MF_PLAY_FATAL;
            break;
        }
        if (had_fail) {
            mf_post_event(FB_VIDEO_EVENT_TARGET_CHECK, generation);
        }
        mf_publish_targets(pb);
        if (pb->output_count > 0) {
            last_presented = pts;
            last_saved = pts;
            mf_note_frame(pts, late);
            if (attempts) {
                *attempts = 0;
            }
            if (!ready) {
                ready = 1;
                *ready_posted = 1;
                mf_mark_ready(generation);
            }
        }
    }
done:
    mf_audio_cursor_drop(&ac);
    if (htimer) {
        CloseHandle(htimer);
    }
    *pos_out = last_saved;
    return result;
}

static DWORD WINAPI mf_thread_proc(LPVOID arg) {
    uint32_t generation = (uint32_t)(uintptr_t)arg;
    int co_ok = 0;
    int mf_ok = 0;
    int period_ok = 0;
    HRESULT hr = CoInitializeEx(NULL, COINIT_MULTITHREADED);
    co_ok = SUCCEEDED(hr) ? 1 : 0;
    if (!co_ok) {
        uint8_t local[256];
        mf_set_error_hr(local, sizeof(local), "CoInitializeEx", hr);
        AcquireSRWLockExclusive(&g_mf.lock);
        g_mf.stats.running = 0;
        size_t i = 0;
        while (i + 1 < sizeof(g_mf.error) && local[i] != 0) {
            g_mf.error[i] = local[i];
            i++;
        }
        g_mf.error[i] = 0;
        ReleaseSRWLockExclusive(&g_mf.lock);
        mf_post_event(FB_VIDEO_EVENT_START_FAILED, generation);
        return 0;
    }
    uint8_t local_start[256];
    memset(local_start, 0, sizeof(local_start));
    if (!fb_mf_dlls_ready()) {
        fb_err_set(local_start, sizeof(local_start), "Media Foundation did not start");
        mf_ok = 0;
    } else {
        hr = MFStartup(MF_VERSION, MFSTARTUP_FULL);
        mf_ok = SUCCEEDED(hr) ? 1 : 0;
        if (!mf_ok) {
            mf_set_error_hr(local_start, sizeof(local_start), "MFStartup", hr);
        }
    }
    if (!mf_ok) {
        AcquireSRWLockExclusive(&g_mf.lock);
        g_mf.stats.running = 0;
        size_t i = 0;
        while (i + 1 < sizeof(g_mf.error) && local_start[i] != 0) {
            g_mf.error[i] = local_start[i];
            i++;
        }
        g_mf.error[i] = 0;
        ReleaseSRWLockExclusive(&g_mf.lock);
        mf_post_event(FB_VIDEO_EVENT_START_FAILED, generation);
        CoUninitialize();
        return 0;
    }
    timeBeginPeriod(1);
    period_ok = 1;

    wchar_t *path = NULL;
    double start_pos = 0.0;
    uint32_t volume = 0;
    int sound = 0;
    AcquireSRWLockExclusive(&g_mf.lock);
    path = g_mf.path;
    start_pos = g_mf.saved_pos;
    volume = g_mf.volume;
    sound = g_mf.sound;
    memset(&g_mf.stats, 0, sizeof(g_mf.stats));
    g_mf.stats.running = 1;
    g_mf.stats.saved_pos = start_pos;
    ReleaseSRWLockExclusive(&g_mf.lock);

    int exit_status = MF_EXIT_STOP;
    double exit_pos = start_pos;
    int exit_pos_valid = 0;
    uint8_t exit_err[256];
    memset(exit_err, 0, sizeof(exit_err));
    int ready_posted = 0;
    double current_pos = start_pos;
    int attempts = 0;

    for (;;) {
        FbMfTargetSpec specs[FB_MAX_TARGETS];
        int spec_count = 0;
        uint32_t spec_epoch = 0;
        mf_snapshot_targets(specs, &spec_count, &spec_epoch);
        MfPlayback pb;
        uint8_t local[256];
        memset(local, 0, sizeof(local));
        if (!mf_open_all(&pb, path, current_pos, specs, spec_count, sound, volume, local,
                         sizeof(local))) {
            if (ready_posted && attempts < MF_MAX_REBUILD) {
                attempts++;
                mf_wait_ms(MF_REBUILD_WAIT_MS);
                if (mf_stop_requested()) {
                    exit_status = MF_EXIT_STOP;
                    exit_pos = current_pos;
                    exit_pos_valid = 1;
                    break;
                }
                if (mf_release_requested()) {
                    exit_status = MF_EXIT_RELEASED;
                    exit_pos = current_pos;
                    exit_pos_valid = 1;
                    break;
                }
                continue;
            }
            memcpy(exit_err, local, sizeof(exit_err));
            exit_status = ready_posted ? MF_EXIT_ERROR : MF_EXIT_START_FAILED;
            break;
        }
        uint32_t applied_epoch = spec_epoch;
        AcquireSRWLockExclusive(&g_mf.lock);
        g_mf.applied_epoch = applied_epoch;
        ReleaseSRWLockExclusive(&g_mf.lock);
        mf_publish_targets(&pb);
        int play = mf_play(&pb, current_pos, &ready_posted, &current_pos, local,
                           sizeof(local), &attempts, generation, &applied_epoch);
        mf_playback_close(&pb);
        if (play == MF_PLAY_STOP) {
            exit_status = MF_EXIT_STOP;
            exit_pos = current_pos;
            exit_pos_valid = 1;
            break;
        }
        if (play == MF_PLAY_RELEASE) {
            exit_status = MF_EXIT_RELEASED;
            exit_pos = current_pos;
            exit_pos_valid = 1;
            break;
        }
        if (play == MF_PLAY_LOST || play == MF_PLAY_REBUILD) {
            if (play == MF_PLAY_LOST) {
                mf_note_lost();
            }
            attempts++;
            if (attempts <= MF_MAX_REBUILD) {
                mf_wait_ms(MF_REBUILD_WAIT_MS);
                if (mf_stop_requested()) {
                    exit_status = MF_EXIT_STOP;
                    exit_pos = current_pos;
                    exit_pos_valid = 1;
                    break;
                }
                if (mf_release_requested()) {
                    exit_status = MF_EXIT_RELEASED;
                    exit_pos = current_pos;
                    exit_pos_valid = 1;
                    break;
                }
                continue;
            }
            if (play == MF_PLAY_LOST) {
                fb_err_set(exit_err, sizeof(exit_err),
                           "the graphics device was lost and could not be recreated");
            } else {
                fb_err_set(exit_err, sizeof(exit_err),
                           "the audio stream could not be detached and the video could not be restarted");
            }
            exit_status = ready_posted ? MF_EXIT_ERROR : MF_EXIT_START_FAILED;
            break;
        }
        memcpy(exit_err, local, sizeof(exit_err));
        if (exit_err[0] == 0) {
            fb_err_set(exit_err, sizeof(exit_err), "video playback failed");
        }
        exit_status = ready_posted ? MF_EXIT_ERROR : MF_EXIT_START_FAILED;
        break;
    }

    if (period_ok) {
        timeEndPeriod(1);
    }
    if (mf_ok) {
        MFShutdown();
    }
    if (co_ok) {
        CoUninitialize();
    }

    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.stats.running = 0;
    if (exit_pos_valid) {
        g_mf.saved_pos = exit_pos;
        g_mf.stats.saved_pos = exit_pos;
    }
    if (exit_status == MF_EXIT_RELEASED) {
        g_mf.stats.released = 1;
    }
    if (exit_status == MF_EXIT_START_FAILED || exit_status == MF_EXIT_ERROR) {
        size_t i = 0;
        while (i + 1 < sizeof(g_mf.error) && exit_err[i] != 0) {
            g_mf.error[i] = exit_err[i];
            i++;
        }
        g_mf.error[i] = 0;
        g_mf.error_runtime = exit_status == MF_EXIT_ERROR ? 1 : 0;
    }
    ReleaseSRWLockExclusive(&g_mf.lock);

    if (exit_status == MF_EXIT_RELEASED) {
        mf_post_event(FB_VIDEO_EVENT_RELEASED, generation);
    } else if (exit_status == MF_EXIT_START_FAILED) {
        mf_post_event(FB_VIDEO_EVENT_START_FAILED, generation);
    } else if (exit_status == MF_EXIT_ERROR) {
        mf_post_event(FB_VIDEO_EVENT_ERROR, generation);
    }
    return 0;
}

static int mf_create_events(void) {
    g_mf.stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_mf.wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_mf.stop_event || !g_mf.wake_event) {
        if (g_mf.stop_event) {
            CloseHandle(g_mf.stop_event);
            g_mf.stop_event = NULL;
        }
        if (g_mf.wake_event) {
            CloseHandle(g_mf.wake_event);
            g_mf.wake_event = NULL;
        }
        return 0;
    }
    return 1;
}

static void mf_clear_events(void) {
    if (g_mf.stop_event) {
        CloseHandle(g_mf.stop_event);
        g_mf.stop_event = NULL;
    }
    if (g_mf.wake_event) {
        CloseHandle(g_mf.wake_event);
        g_mf.wake_event = NULL;
    }
}

void fb_mf_stop(void) {
    HANDLE thread = NULL;
    AcquireSRWLockExclusive(&g_mf.lock);
    InterlockedExchange(&g_mf.stop_req, 1);
    g_mf.generation = 0; // invalidate events posted by the thread being stopped
    thread = g_mf.thread;
    ReleaseSRWLockExclusive(&g_mf.lock);
    if (g_mf.stop_event) {
        SetEvent(g_mf.stop_event);
    }
    if (g_mf.wake_event) {
        SetEvent(g_mf.wake_event);
    }
    if (thread) {
        DWORD w = WaitForSingleObject(thread, MF_STOP_JOIN_MS);
        if (w == WAIT_TIMEOUT) {
            (void)CancelSynchronousIo(thread);
            w = WaitForSingleObject(thread, MF_STOP_JOIN_MS);
            if (w == WAIT_TIMEOUT) {
                (void)TerminateThread(thread, 0);
                (void)WaitForSingleObject(thread, INFINITE);
            }
        }
        CloseHandle(thread);
        AcquireSRWLockExclusive(&g_mf.lock);
        g_mf.thread = NULL;
        g_mf.stats.running = 0;
        ReleaseSRWLockExclusive(&g_mf.lock);
    }
    mf_clear_events();
}

static int mf_start_thread(void) {
    g_mf.ui_thread = GetCurrentThreadId();
    InterlockedExchange(&g_mf.stop_req, 0);
    InterlockedExchange(&g_mf.release_req, 0);
    if (!mf_create_events()) {
        return 0;
    }
    AcquireSRWLockExclusive(&g_mf.lock);
    uint32_t next = g_mf.next_generation + 1;
    if (next == 0) {
        next = 1;
    }
    g_mf.next_generation = next;
    g_mf.generation = next;
    g_mf.error[0] = 0;
    g_mf.error_runtime = 0;
    g_mf.stats.ready = 0;
    g_mf.stats.released = 0;
    g_mf.stats.running = 1;
    uint32_t generation = next;
    ReleaseSRWLockExclusive(&g_mf.lock);
    HANDLE thread = CreateThread(NULL, 0, mf_thread_proc, (LPVOID)(uintptr_t)generation, 0, NULL);
    if (!thread) {
        AcquireSRWLockExclusive(&g_mf.lock);
        g_mf.generation = 0;
        g_mf.stats.running = 0;
        ReleaseSRWLockExclusive(&g_mf.lock);
        mf_clear_events();
        return 0;
    }
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.thread = thread;
    ReleaseSRWLockExclusive(&g_mf.lock);
    return 1;
}

int fb_mf_set_targets(const FbMfTargetSpec *specs, int count) {
    if (count < 0 || count > FB_MAX_TARGETS || (count > 0 && !specs)) {
        return 0;
    }
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.target_count = count;
    for (int i = 0; i < count; i++) {
        g_mf.target_specs[i] = specs[i];
    }
    for (int i = count; i < FB_MAX_TARGETS; i++) {
        memset(&g_mf.target_specs[i], 0, sizeof(g_mf.target_specs[i]));
    }
    g_mf.target_epoch++;
    if (g_mf.target_epoch == 0) {
        g_mf.target_epoch = 1;
    }
    ReleaseSRWLockExclusive(&g_mf.lock);
    HANDLE wake = g_mf.wake_event;
    if (wake) {
        SetEvent(wake);
    }
    return 1;
}

int fb_mf_wait_targets(uint32_t timeout_ms) {
    uint64_t start = GetTickCount64();
    for (;;) {
        int running = 0;
        uint32_t applied = 0;
        uint32_t want = 0;
        AcquireSRWLockShared(&g_mf.lock);
        running = g_mf.thread != NULL ? 1 : 0;
        applied = g_mf.applied_epoch;
        want = g_mf.target_epoch;
        ReleaseSRWLockShared(&g_mf.lock);
        if (!running || applied == want) {
            return 1;
        }
        if (GetTickCount64() - start >= (uint64_t)timeout_ms) {
            return 0;
        }
        Sleep(1);
    }
}

int fb_mf_targets_applied(void) {
    int applied = 1;
    AcquireSRWLockShared(&g_mf.lock);
    if (g_mf.thread != NULL && g_mf.stats.running &&
        g_mf.applied_epoch != g_mf.target_epoch) {
        applied = 0;
    }
    ReleaseSRWLockShared(&g_mf.lock);
    return applied;
}

int fb_mf_open_start(const uint8_t *path, size_t path_len, uint32_t volume, int sound,
                     uint8_t *err, size_t err_len) {
    fb_mf_close();
    if (!path || path_len == 0) {
        fb_err_set(err, err_len, "invalid Media Foundation video request");
        return 0;
    }
    if (volume > 100) {
        volume = 100;
    }
    int target_count = 0;
    AcquireSRWLockShared(&g_mf.lock);
    target_count = g_mf.target_count;
    ReleaseSRWLockShared(&g_mf.lock);
    if (target_count <= 0) {
        fb_err_set(err, err_len, "no monitor targets for Media Foundation playback");
        return 0;
    }
    int wide_len = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)path,
                                       (int)path_len, NULL, 0);
    if (wide_len <= 0) {
        fb_err_set(err, err_len, "video path is not valid UTF-8");
        return 0;
    }
    wchar_t *wide = (wchar_t *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY,
                                         ((size_t)wide_len + 1) * sizeof(wchar_t));
    if (!wide) {
        fb_err_set(err, err_len, "could not allocate the video path");
        return 0;
    }
    if (MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)path_len,
                            wide, wide_len) != wide_len) {
        HeapFree(GetProcessHeap(), 0, wide);
        fb_err_set(err, err_len, "video path is not valid UTF-8");
        return 0;
    }
    wide[wide_len] = 0;
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.path = wide;
    g_mf.volume = volume;
    g_mf.sound = sound ? 1 : 0;
    g_mf.saved_pos = 0.0;
    memset(&g_mf.stats, 0, sizeof(g_mf.stats));
    g_mf.error[0] = 0;
    ReleaseSRWLockExclusive(&g_mf.lock);
    InterlockedExchange(&g_mf.paused, 0);
    if (!mf_start_thread()) {
        fb_err_set(err, err_len, "could not start the Media Foundation playback thread");
        fb_mf_close();
        return 0;
    }
    return 1;
}

int fb_mf_resume(int start_paused, uint8_t *err, size_t err_len) {
    fb_mf_stop();
    int have_path = 0;
    int target_count = 0;
    AcquireSRWLockShared(&g_mf.lock);
    have_path = g_mf.path != NULL ? 1 : 0;
    target_count = g_mf.target_count;
    ReleaseSRWLockShared(&g_mf.lock);
    if (!have_path) {
        fb_err_set(err, err_len, "no video to resume");
        return 0;
    }
    if (target_count <= 0) {
        fb_err_set(err, err_len, "no monitor targets for Media Foundation resume");
        return 0;
    }
    InterlockedExchange(&g_mf.paused, start_paused ? 1 : 0);
    if (!mf_start_thread()) {
        fb_err_set(err, err_len, "could not start the Media Foundation playback thread");
        return 0;
    }
    return 1;
}

void fb_mf_set_paused(int paused) {
    InterlockedExchange(&g_mf.paused, paused ? 1 : 0);
    HANDLE wake = g_mf.wake_event;
    if (wake) {
        SetEvent(wake);
    }
}

int fb_mf_release_paused(void) {
    int running = 0;
    AcquireSRWLockShared(&g_mf.lock);
    running = g_mf.thread != NULL ? 1 : 0;
    ReleaseSRWLockShared(&g_mf.lock);
    if (!running) {
        return 0;
    }
    InterlockedExchange(&g_mf.release_req, 1);
    HANDLE wake = g_mf.wake_event;
    if (wake) {
        SetEvent(wake);
    }
    return 1;
}

void fb_mf_close(void) {
    fb_mf_stop();
    AcquireSRWLockExclusive(&g_mf.lock);
    if (g_mf.path) {
        HeapFree(GetProcessHeap(), 0, g_mf.path);
        g_mf.path = NULL;
    }
    g_mf.ui_thread = 0;
    g_mf.saved_pos = 0.0;
    g_mf.volume = 0;
    g_mf.sound = 0;
    g_mf.error[0] = 0;
    memset(&g_mf.stats, 0, sizeof(g_mf.stats));
    g_mf.target_stats_count = 0;
    memset(g_mf.target_stats, 0, sizeof(g_mf.target_stats));
    ReleaseSRWLockExclusive(&g_mf.lock);
    InterlockedExchange(&g_mf.paused, 0);
    InterlockedExchange(&g_mf.stop_req, 0);
    InterlockedExchange(&g_mf.release_req, 0);
}

uint32_t fb_mf_generation(void) {
    uint32_t generation = 0;
    AcquireSRWLockShared(&g_mf.lock);
    generation = g_mf.generation;
    ReleaseSRWLockShared(&g_mf.lock);
    return generation;
}

void fb_mf_test_set_saved_position(double pos) {
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.saved_pos = pos;
    ReleaseSRWLockExclusive(&g_mf.lock);
}

void fb_mf_test_fail_target(uint64_t id, uint32_t count) {
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.test_fail_id = id;
    g_mf.test_fail_count = count;
    ReleaseSRWLockExclusive(&g_mf.lock);
}

void fb_mf_test_hold_targets(uint32_t ms) {
    AcquireSRWLockExclusive(&g_mf.lock);
    g_mf.test_hold_targets_ms = ms;
    ReleaseSRWLockExclusive(&g_mf.lock);
}

double fb_mf_saved_position(void) {
    double pos = 0.0;
    AcquireSRWLockShared(&g_mf.lock);
    pos = g_mf.saved_pos;
    ReleaseSRWLockShared(&g_mf.lock);
    return pos;
}

void fb_mf_get_stats(FbMfStats *out) {
    if (!out) {
        return;
    }
    AcquireSRWLockShared(&g_mf.lock);
    *out = g_mf.stats;
    out->saved_pos = g_mf.saved_pos;
    out->paused = InterlockedCompareExchange(&g_mf.paused, 0, 0) ? 1 : 0;
    ReleaseSRWLockShared(&g_mf.lock);
}

int fb_mf_get_target_stats(uint64_t id, FbMfTargetStats *out) {
    if (!out) {
        return 0;
    }
    int found = 0;
    AcquireSRWLockShared(&g_mf.lock);
    for (int i = 0; i < g_mf.target_stats_count && i < FB_MAX_TARGETS; i++) {
        if (g_mf.target_stats[i].id == id && g_mf.target_stats[i].active) {
            *out = g_mf.target_stats[i];
            found = 1;
            break;
        }
    }
    ReleaseSRWLockShared(&g_mf.lock);
    return found;
}

void fb_mf_get_error(uint8_t *err, size_t err_len) {
    if (!err || err_len == 0) {
        return;
    }
    AcquireSRWLockShared(&g_mf.lock);
    size_t i = 0;
    while (i + 1 < err_len && g_mf.error[i] != 0) {
        err[i] = g_mf.error[i];
        i++;
    }
    err[i] = 0;
    ReleaseSRWLockShared(&g_mf.lock);
}
