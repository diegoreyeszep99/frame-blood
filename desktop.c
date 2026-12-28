// SPDX-License-Identifier: GPL-3.0-only
// Ported from frame-rust crates/desktop-host/src/{embed,window,host,raii,monitor}.rs and
// crates/render/src/still_frame.rs, v3.5.0 commit 01f5067.
// Copyright (C) frame-rust contributors; modified for frame-blood
// (flat Win32 calls, DirectComposition still surface, no swapchain loop).

// Owns the struct-heavy Win32 window lifecycle for the static image wallpaper.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifndef WS_EX_NOREDIRECTIONBITMAP
#define WS_EX_NOREDIRECTIONBITMAP 0x00200000L
#endif

// Keep in sync with MAX_DIMENSION and MAX_PIXELS in fit.blood.
// FB_MAX_DIMENSION is also the D3D11 2D texture limit (D3D11_REQ_TEXTURE2D_U_OR_V_DIMENSION).
#define FB_MAX_DIMENSION 16384u
#define FB_MAX_PIXELS 67108864ull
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

// -----------------------------------------------------------------------------
// DirectComposition vtables by hand: dcomp.h has no C interface macros and this
// build is plain C. Every slot below was checked against
// Windows Kits\10\Include\10.0.26100.0\um\dcomp.h and compared with the C
// vtables in anomalyco/blood pkg/ui/win/shell_win.c (v0.0.25, lines 155-250).
// dcomp.h line references below use that header version.
//
// IDCompositionDevice2 (lines 1309-1426): Commit 3, WaitForCommitCompletion 4,
// GetFrameStatistics 5, CreateVisual 6, CreateSurfaceFactory 7, CreateSurface 8,
// ... CreateAnimation 23. IDCompositionDesktopDevice (lines 1440-1459) inherits
// it: CreateTargetForHwnd 24, CreateSurfaceFromHandle 25, CreateSurfaceFromHwnd 26.
// IDCompositionTarget (lines 400-406): SetRoot 3.
// IDCompositionVisual (lines 420-510): MSVC C++ ABI reverses adjacent overloads,
// so SetOffsetX is animation 3 / float 4, SetOffsetY 5 / 6, SetTransform is
// transform 7 / matrix 8, SetClip is clip 13 / rect 14; SetContent is 15.
// IDCompositionSurface (lines 1238-1262): BeginDraw 3, EndDraw 4, SuspendDraw 5,
// ResumeDraw 6, Scroll 7.
// IDCompositionSurfaceFactory (lines 1495-1514): CreateSurface 3, CreateVirtualSurface 4.
// -----------------------------------------------------------------------------
typedef struct FbDCompDevice FbDCompDevice;
typedef struct FbDCompTarget FbDCompTarget;
typedef struct FbDCompVisual FbDCompVisual;
typedef struct FbDCompSurface FbDCompSurface;
typedef struct FbDCompSurfaceFactory FbDCompSurfaceFactory;

typedef struct FbDCompDeviceVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(FbDCompDevice *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(FbDCompDevice *);
    ULONG (STDMETHODCALLTYPE *Release)(FbDCompDevice *);
    HRESULT (STDMETHODCALLTYPE *Commit)(FbDCompDevice *);
    HRESULT (STDMETHODCALLTYPE *WaitForCommitCompletion)(FbDCompDevice *);
    void *slot5_get_frame_statistics;
    HRESULT (STDMETHODCALLTYPE *CreateVisual)(FbDCompDevice *, FbDCompVisual **);
    HRESULT (STDMETHODCALLTYPE *CreateSurfaceFactory)(FbDCompDevice *, IUnknown *, FbDCompSurfaceFactory **);
    void *slot8_create_surface;
    void *slot9_create_virtual_surface;
    void *slot10_create_translate_transform;
    void *slot11_create_scale_transform;
    void *slot12_create_rotate_transform;
    void *slot13_create_skew_transform;
    void *slot14_create_matrix_transform;
    void *slot15_create_transform_group;
    void *slot16_create_translate_transform_3d;
    void *slot17_create_scale_transform_3d;
    void *slot18_create_rotate_transform_3d;
    void *slot19_create_matrix_transform_3d;
    void *slot20_create_transform_3d_group;
    void *slot21_create_effect_group;
    void *slot22_create_rectangle_clip;
    void *slot23_create_animation;
    HRESULT (STDMETHODCALLTYPE *CreateTargetForHwnd)(FbDCompDevice *, HWND, BOOL, FbDCompTarget **);
    void *slot25_create_surface_from_handle;
    void *slot26_create_surface_from_hwnd;
} FbDCompDeviceVtbl;

struct FbDCompDevice {
    const FbDCompDeviceVtbl *lpVtbl;
};

typedef struct FbDCompTargetVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(FbDCompTarget *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(FbDCompTarget *);
    ULONG (STDMETHODCALLTYPE *Release)(FbDCompTarget *);
    HRESULT (STDMETHODCALLTYPE *SetRoot)(FbDCompTarget *, FbDCompVisual *);
} FbDCompTargetVtbl;

struct FbDCompTarget {
    const FbDCompTargetVtbl *lpVtbl;
};

typedef struct FbDCompVisualVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(FbDCompVisual *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(FbDCompVisual *);
    ULONG (STDMETHODCALLTYPE *Release)(FbDCompVisual *);
    void *slot3_set_offset_x_animation;
    void *slot4_set_offset_x_float;
    void *slot5_set_offset_y_animation;
    void *slot6_set_offset_y_float;
    void *slot7_set_transform_object;
    void *slot8_set_transform_matrix;
    void *slot9_set_transform_parent;
    void *slot10_set_effect;
    void *slot11_set_bitmap_interpolation_mode;
    void *slot12_set_border_mode;
    void *slot13_set_clip_object;
    void *slot14_set_clip_rect;
    HRESULT (STDMETHODCALLTYPE *SetContent)(FbDCompVisual *, IUnknown *);
    void *slot16_add_visual;
    void *slot17_remove_visual;
    void *slot18_remove_all_visuals;
    void *slot19_set_composite_mode;
} FbDCompVisualVtbl;

struct FbDCompVisual {
    const FbDCompVisualVtbl *lpVtbl;
};

typedef struct FbDCompSurfaceVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(FbDCompSurface *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(FbDCompSurface *);
    ULONG (STDMETHODCALLTYPE *Release)(FbDCompSurface *);
    HRESULT (STDMETHODCALLTYPE *BeginDraw)(FbDCompSurface *, const RECT *, REFIID, void **, POINT *);
    HRESULT (STDMETHODCALLTYPE *EndDraw)(FbDCompSurface *);
    void *slot5_suspend_draw;
    void *slot6_resume_draw;
    void *slot7_scroll;
} FbDCompSurfaceVtbl;

struct FbDCompSurface {
    const FbDCompSurfaceVtbl *lpVtbl;
};

typedef struct FbDCompSurfaceFactoryVtbl {
    HRESULT (STDMETHODCALLTYPE *QueryInterface)(FbDCompSurfaceFactory *, REFIID, void **);
    ULONG (STDMETHODCALLTYPE *AddRef)(FbDCompSurfaceFactory *);
    ULONG (STDMETHODCALLTYPE *Release)(FbDCompSurfaceFactory *);
    HRESULT (STDMETHODCALLTYPE *CreateSurface)(FbDCompSurfaceFactory *, UINT, UINT, DXGI_FORMAT,
                                               DXGI_ALPHA_MODE, FbDCompSurface **);
    void *slot4_create_virtual_surface;
} FbDCompSurfaceFactoryVtbl;

struct FbDCompSurfaceFactory {
    const FbDCompSurfaceFactoryVtbl *lpVtbl;
};

_Static_assert(offsetof(FbDCompDeviceVtbl, Commit) == 3u * sizeof(void *), "IDCompositionDevice2::Commit");
_Static_assert(offsetof(FbDCompDeviceVtbl, WaitForCommitCompletion) == 4u * sizeof(void *), "IDCompositionDevice2::WaitForCommitCompletion");
_Static_assert(offsetof(FbDCompDeviceVtbl, CreateVisual) == 6u * sizeof(void *), "IDCompositionDevice2::CreateVisual");
_Static_assert(offsetof(FbDCompDeviceVtbl, CreateSurfaceFactory) == 7u * sizeof(void *), "IDCompositionDevice2::CreateSurfaceFactory");
_Static_assert(offsetof(FbDCompDeviceVtbl, CreateTargetForHwnd) == 24u * sizeof(void *), "IDCompositionDesktopDevice::CreateTargetForHwnd");
_Static_assert(offsetof(FbDCompTargetVtbl, SetRoot) == 3u * sizeof(void *), "IDCompositionTarget::SetRoot");
_Static_assert(offsetof(FbDCompVisualVtbl, SetContent) == 15u * sizeof(void *), "IDCompositionVisual::SetContent");
_Static_assert(offsetof(FbDCompSurfaceVtbl, BeginDraw) == 3u * sizeof(void *), "IDCompositionSurface::BeginDraw");
_Static_assert(offsetof(FbDCompSurfaceVtbl, EndDraw) == 4u * sizeof(void *), "IDCompositionSurface::EndDraw");
_Static_assert(offsetof(FbDCompSurfaceFactoryVtbl, CreateSurface) == 3u * sizeof(void *), "IDCompositionSurfaceFactory::CreateSurface");

static const GUID FB_IID_IDCompositionDesktopDevice = {
    0x5F4633FE, 0x1E08, 0x4CB8, { 0x8C, 0x75, 0xCE, 0x24, 0x33, 0x3F, 0x56, 0x02 }
};
static const GUID FB_IID_IDXGIDevice = {
    0x54ec77fa, 0x1377, 0x44e6, { 0x8c, 0x32, 0x88, 0xfd, 0x5f, 0x44, 0xc8, 0x4c }
};
static const GUID FB_IID_ID3D11Texture2D = {
    0x6f15aaf2, 0xd208, 0x4e89, { 0x9a, 0xb4, 0x48, 0x95, 0x35, 0xd3, 0x4f, 0x9c }
};

STDAPI DCompositionCreateDevice2(IUnknown *renderingDevice, REFIID iid, void **dcompositionDevice);

// Implemented by Blood (`@c_fn("frame_blood_select_target")`).
// Writes parent and insert-after handles into two uint64_t slots and returns the mode:
// 0 none, 1 raised desktop Progman child, 2 classic WorkerW sibling, 3 Progman fallback.
extern int32_t frame_blood_select_target(uint64_t progman, uint64_t has_no_redirection_bitmap,
                                         uint64_t progman_child_defview, uint64_t progman_child_workerw,
                                         uint64_t classic_sibling_workerw, uint64_t out_slots);

typedef struct FbFacts {
    uint64_t progman;
    uint64_t progman_child_defview;
    uint64_t progman_child_workerw;
    uint64_t classic_sibling_workerw;
    int has_no_redirection_bitmap;
} FbFacts;

typedef struct FbComposition {
    FbDCompDevice *device;
    FbDCompTarget *target;
    FbDCompVisual *visual;
    FbDCompSurface *surface;
} FbComposition;

static const wchar_t *const FB_CLASS = L"FrameBloodWallpaper";

static HINSTANCE g_hinst;
static HWND g_hwnd;
static HWND g_observer;
static HWND g_parent;
// Composition content kept alive while the window exists; the WARP D3D11 device,
// context and temporary upload buffer are released right after the one-time upload.
static FbComposition g_comp;
// Recovery keeps only the caller's RGBA buffer pointer and dimensions; Blood holds
// that buffer alive for the whole fb_run call, so recreating content costs no copy.
static const uint8_t *g_rgba;
static int32_t g_mon_left;
static int32_t g_mon_top;
static uint32_t g_mon_w;
static uint32_t g_mon_h;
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

static void clear_error(uint8_t *err, size_t cap) {
    if (err && cap > 0) {
        err[0] = 0;
    }
}

static void err_append(uint8_t *err, size_t cap, size_t *at, const char *text) {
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

static void err_append_u32(uint8_t *err, size_t cap, size_t *at, unsigned long value) {
    char digits[16];
    int n = 0;
    do {
        digits[n++] = (char)('0' + (value % 10));
        value /= 10;
    } while (value != 0 && n < 16);
    for (int i = n - 1; i >= 0; i--) {
        char one[2] = { digits[i], 0 };
        err_append(err, cap, at, one);
    }
}

static void err_append_hex32(uint8_t *err, size_t cap, size_t *at, uint32_t value) {
    static const char hex[] = "0123456789ABCDEF";
    char text[11];
    text[0] = '0';
    text[1] = 'x';
    for (int i = 0; i < 8; i++) {
        text[2 + i] = hex[(value >> (28 - i * 4)) & 0xFu];
    }
    text[10] = 0;
    err_append(err, cap, at, text);
}

static void set_error(uint8_t *err, size_t cap, const char *text) {
    size_t at = 0;
    if (err && cap > 0) {
        err[0] = 0;
    }
    err_append(err, cap, &at, text);
}

static void set_win32_error(uint8_t *err, size_t cap, const char *text, unsigned long code) {
    size_t at = 0;
    if (err && cap > 0) {
        err[0] = 0;
    }
    err_append(err, cap, &at, text);
    err_append(err, cap, &at, " (Win32 error ");
    err_append_u32(err, cap, &at, code);
    err_append(err, cap, &at, ")");
}

static void set_hresult_error(uint8_t *err, size_t cap, const char *call, HRESULT hr) {
    size_t at = 0;
    if (err && cap > 0) {
        err[0] = 0;
    }
    err_append(err, cap, &at, call);
    err_append(err, cap, &at, " failed (HRESULT ");
    err_append_hex32(err, cap, &at, (uint32_t)hr);
    err_append(err, cap, &at, ")");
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

// Releases composition objects in reverse dependency order. The target is detached
// and committed before the window is destroyed, then visual (which references the
// surface), surface, target and device are released.
static void release_composition(FbComposition *comp) {
    if (comp->target && comp->device) {
        (void)comp->target->lpVtbl->SetRoot(comp->target, NULL);
        (void)comp->device->lpVtbl->Commit(comp->device);
    }
    if (comp->visual) {
        (void)comp->visual->lpVtbl->Release(comp->visual);
        comp->visual = NULL;
    }
    if (comp->surface) {
        (void)comp->surface->lpVtbl->Release(comp->surface);
        comp->surface = NULL;
    }
    if (comp->target) {
        (void)comp->target->lpVtbl->Release(comp->target);
        comp->target = NULL;
    }
    if (comp->device) {
        (void)comp->device->lpVtbl->Release(comp->device);
        comp->device = NULL;
    }
}

// One-time WARP upload into a DirectComposition B8G8R8A8 surface (alpha ignored).
// WARP is a software D3D11 device: it copies the picture once without waking the
// GPU, has no idle render work, and cannot report hardware device loss/reset.
static int create_composition(HWND hwnd, const uint8_t *rgba, uint32_t w, uint32_t h,
                              FbComposition *out, uint8_t *err, size_t err_len) {
    memset(out, 0, sizeof(*out));
    uint64_t count = (uint64_t)w * (uint64_t)h;
    if (count > (uint64_t)(SIZE_MAX / 4)) {
        set_error(err, err_len, "image size overflows the upload buffer");
        return 0;
    }
    size_t byte_count = (size_t)count * 4;
    uint8_t *bgra = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, byte_count);
    if (!bgra) {
        set_error(err, err_len, "could not allocate the upload buffer");
        return 0;
    }
    for (size_t i = 0; i < (size_t)count; i++) {
        bgra[i * 4 + 0] = rgba[i * 4 + 2];
        bgra[i * 4 + 1] = rgba[i * 4 + 1];
        bgra[i * 4 + 2] = rgba[i * 4 + 0];
        bgra[i * 4 + 3] = 255;
    }

    HRESULT hr;
    ID3D11Device *d3d = NULL;
    ID3D11DeviceContext *context = NULL;
    IDXGIDevice *dxgi = NULL;
    FbDCompSurfaceFactory *factory = NULL;
    ID3D11Texture2D *texture = NULL;

    hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                           NULL, 0, D3D11_SDK_VERSION, &d3d, NULL, &context);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "D3D11CreateDevice", hr);
        goto fail;
    }
    if (!d3d || !context) {
        set_error(err, err_len, "D3D11CreateDevice returned no device");
        goto fail;
    }
    hr = d3d->lpVtbl->QueryInterface(d3d, &FB_IID_IDXGIDevice, (void **)&dxgi);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "ID3D11Device::QueryInterface(IDXGIDevice)", hr);
        goto fail;
    }
    if (!dxgi) {
        set_error(err, err_len, "ID3D11Device::QueryInterface returned no DXGI device");
        goto fail;
    }
    hr = DCompositionCreateDevice2(NULL, &FB_IID_IDCompositionDesktopDevice, (void **)&out->device);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "DCompositionCreateDevice2", hr);
        goto fail;
    }
    if (!out->device) {
        set_error(err, err_len, "DCompositionCreateDevice2 returned no device");
        goto fail;
    }
    hr = out->device->lpVtbl->CreateSurfaceFactory(out->device, (IUnknown *)dxgi, &factory);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionDevice2::CreateSurfaceFactory", hr);
        goto fail;
    }
    if (!factory) {
        set_error(err, err_len, "IDCompositionDevice2::CreateSurfaceFactory returned no factory");
        goto fail;
    }
    hr = factory->lpVtbl->CreateSurface(factory, w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                        DXGI_ALPHA_MODE_IGNORE, &out->surface);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionSurfaceFactory::CreateSurface", hr);
        goto fail;
    }
    if (!out->surface) {
        set_error(err, err_len, "IDCompositionSurfaceFactory::CreateSurface returned no surface");
        goto fail;
    }

    POINT offset;
    offset.x = 0;
    offset.y = 0;
    hr = out->surface->lpVtbl->BeginDraw(out->surface, NULL, &FB_IID_ID3D11Texture2D,
                                         (void **)&texture, &offset);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionSurface::BeginDraw", hr);
        goto fail;
    }
    if (!texture) {
        set_error(err, err_len, "IDCompositionSurface::BeginDraw returned no texture");
        goto fail;
    }
    uint32_t left = offset.x > 0 ? (uint32_t)offset.x : 0u;
    uint32_t top = offset.y > 0 ? (uint32_t)offset.y : 0u;
    D3D11_BOX box;
    box.left = left;
    box.top = top;
    box.front = 0;
    box.right = left + w;
    box.bottom = top + h;
    box.back = 1;
    context->lpVtbl->UpdateSubresource(context, (ID3D11Resource *)texture, 0, &box, bgra,
                                       (UINT)(w * 4), 0);
    hr = out->surface->lpVtbl->EndDraw(out->surface);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionSurface::EndDraw", hr);
        goto fail;
    }
    hr = out->device->lpVtbl->CreateTargetForHwnd(out->device, hwnd, TRUE, &out->target);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionDesktopDevice::CreateTargetForHwnd", hr);
        goto fail;
    }
    if (!out->target) {
        set_error(err, err_len, "IDCompositionDesktopDevice::CreateTargetForHwnd returned no target");
        goto fail;
    }
    hr = out->device->lpVtbl->CreateVisual(out->device, &out->visual);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionDevice2::CreateVisual", hr);
        goto fail;
    }
    if (!out->visual) {
        set_error(err, err_len, "IDCompositionDevice2::CreateVisual returned no visual");
        goto fail;
    }
    hr = out->visual->lpVtbl->SetContent(out->visual, (IUnknown *)out->surface);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionVisual::SetContent", hr);
        goto fail;
    }
    hr = out->target->lpVtbl->SetRoot(out->target, out->visual);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionTarget::SetRoot", hr);
        goto fail;
    }
    hr = out->device->lpVtbl->Commit(out->device);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionDevice2::Commit", hr);
        goto fail;
    }
    hr = out->device->lpVtbl->WaitForCommitCompletion(out->device);
    if (FAILED(hr)) {
        set_hresult_error(err, err_len, "IDCompositionDevice2::WaitForCommitCompletion", hr);
        goto fail;
    }

    if (texture) {
        (void)texture->lpVtbl->Release(texture);
    }
    if (factory) {
        (void)factory->lpVtbl->Release(factory);
    }
    if (dxgi) {
        (void)dxgi->lpVtbl->Release(dxgi);
    }
    if (context) {
        (void)context->lpVtbl->Release(context);
    }
    if (d3d) {
        (void)d3d->lpVtbl->Release(d3d);
    }
    HeapFree(GetProcessHeap(), 0, bgra);
    return 1;

fail:
    if (texture) {
        (void)texture->lpVtbl->Release(texture);
    }
    if (factory) {
        (void)factory->lpVtbl->Release(factory);
    }
    if (dxgi) {
        (void)dxgi->lpVtbl->Release(dxgi);
    }
    if (context) {
        (void)context->lpVtbl->Release(context);
    }
    if (d3d) {
        (void)d3d->lpVtbl->Release(d3d);
    }
    HeapFree(GetProcessHeap(), 0, bgra);
    release_composition(out);
    return 0;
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

static void try_reattach_once(void);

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
            return DefWindowProcW(hwnd, msg, wp, lp);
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
            // DirectComposition presents the picture; only clear the update region.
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

// Created hidden as a top-level WS_POPUP window; attach_window later switches it to WS_CHILD
// and calls SetParent. Creating a WS_CHILD window directly under the desktop parent fails on
// Windows 11 24H2.
static HWND create_top_level_window(void) {
    DWORD ex = WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP;
    DWORD style = WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS;
    return CreateWindowExW(ex, FB_CLASS, L"frame-blood", style, g_mon_left, g_mon_top,
                           (int)g_mon_w, (int)g_mon_h, NULL, NULL, g_hinst, NULL);
}

// Styles, SetParent and hidden positioning, in upstream's order. The window is shown
// separately after the composition target has been committed.
static int attach_window(HWND hwnd, HWND parent, HWND insert_after) {
    if (!hwnd || !IsWindow(hwnd) || !parent || !IsWindow(parent)) {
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
    corners[0].x = g_mon_left;
    corners[0].y = g_mon_top;
    corners[1].x = g_mon_left + (int32_t)g_mon_w;
    corners[1].y = g_mon_top + (int32_t)g_mon_h;
    MapWindowPoints(NULL, parent, corners, 2);

    UINT flags = SWP_NOACTIVATE | SWP_HIDEWINDOW;
    if (!insert_after) {
        flags |= SWP_NOZORDER;
    }
    if (!SetWindowPos(hwnd, insert_after, corners[0].x, corners[0].y,
                      (int)g_mon_w, (int)g_mon_h, flags)) {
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

static void stop_recovery(void) {
    g_recovering = 0;
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_RESTART_TIMER_ID);
    }
}

// One non-blocking recovery step per timer tick, while the message loop keeps running.
static void try_reattach_once(void) {
    HWND parent = NULL;
    HWND insert = NULL;
    // Recovery only probes; it never sends 0x052C or sleeps, so it stays fast.
    if (resolve_target(0, &parent, &insert)) {
        int recreated = 0;
        if (!g_hwnd || !IsWindow(g_hwnd)) {
            release_composition(&g_comp);
            g_hwnd = NULL;
            if (register_class()) {
                g_hwnd = create_top_level_window();
            }
            if (g_hwnd) {
                recreated = 1;
            }
        }
        if (g_hwnd && attach_window(g_hwnd, parent, insert)) {
            if (recreated) {
                if (!create_composition(g_hwnd, g_rgba, g_mon_w, g_mon_h, &g_comp,
                                        g_recovery_error, sizeof(g_recovery_error))) {
                    g_recovery_failed = 1;
                    if (g_hwnd && IsWindow(g_hwnd)) {
                        DestroyWindow(g_hwnd);
                    }
                    g_hwnd = NULL;
                    stop_recovery();
                    if (g_main_thread != 0) {
                        PostThreadMessageW(g_main_thread, WM_QUIT, 0, 0);
                    }
                    return;
                }
            }
            show_window(g_hwnd, insert);
            stop_recovery();
            return;
        }
    }
    if (GetTickCount64() >= g_recovery_deadline) {
        release_composition(&g_comp);
        if (g_hwnd && IsWindow(g_hwnd)) {
            DestroyWindow(g_hwnd);
        }
        g_hwnd = NULL;
        g_recovery_failed = 1;
        set_error(g_recovery_error, sizeof(g_recovery_error),
                  "could not reattach the wallpaper window after Explorer restarted");
        stop_recovery();
        if (g_main_thread != 0) {
            PostThreadMessageW(g_main_thread, WM_QUIT, 0, 0);
        }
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
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_RESTART_TIMER_ID);
        DestroyWindow(g_observer);
    }
    g_observer = NULL;
    g_recovering = 0;
    // Detach and release composition before the window handle goes away.
    release_composition(&g_comp);
    HWND parent = g_parent;
    if (g_hwnd && IsWindow(g_hwnd)) {
        DestroyWindow(g_hwnd);
    }
    g_hwnd = NULL;
    g_rgba = NULL;
    refresh_desktop_surface(parent);
    if (g_class_registered) {
        UnregisterClassW(FB_CLASS, g_hinst);
        g_class_registered = 0;
    }
    if (g_cleanup_done) {
        SetEvent(g_cleanup_done);
        g_cleanup_done = NULL;
    }
}

int32_t fb_primary_monitor(int32_t *out) {
    if (!out) {
        return -1;
    }
    enable_per_monitor_dpi();
    POINT origin;
    origin.x = 0;
    origin.y = 0;
    HMONITOR monitor = MonitorFromPoint(origin, MONITOR_DEFAULTTOPRIMARY);
    if (!monitor) {
        return -2;
    }
    MONITORINFO info;
    memset(&info, 0, sizeof(info));
    info.cbSize = sizeof(info);
    if (!GetMonitorInfoW(monitor, &info)) {
        return -3;
    }
    int32_t width = info.rcMonitor.right - info.rcMonitor.left;
    int32_t height = info.rcMonitor.bottom - info.rcMonitor.top;
    if (width <= 0 || height <= 0) {
        return -4;
    }
    out[0] = info.rcMonitor.left;
    out[1] = info.rcMonitor.top;
    out[2] = width;
    out[3] = height;
    return 0;
}

int32_t fb_run(const uint8_t *pixels, size_t pixels_len, uint32_t w, uint32_t h,
               int32_t mon_left, int32_t mon_top, uint32_t mon_w, uint32_t mon_h,
               uint8_t *err, size_t err_len) {
    clear_error(err, err_len);
    g_recovery_failed = 0;
    g_recovering = 0;
    g_recovery_error[0] = 0;
    if (!pixels || pixels_len == 0) {
        set_error(err, err_len, "missing image pixels");
        return -1;
    }
    if (w == 0 || h == 0 || w > FB_MAX_DIMENSION || h > FB_MAX_DIMENSION ||
        mon_w == 0 || mon_h == 0 || mon_w > FB_MAX_DIMENSION || mon_h > FB_MAX_DIMENSION) {
        set_error(err, err_len, "invalid image or monitor dimensions");
        return -1;
    }
    uint64_t pixel_count = (uint64_t)w * (uint64_t)h;
    uint64_t mon_count = (uint64_t)mon_w * (uint64_t)mon_h;
    if (pixel_count > FB_MAX_PIXELS || mon_count > FB_MAX_PIXELS) {
        set_error(err, err_len, "image or monitor dimensions exceed the pixel limit");
        return -1;
    }
    if (w != mon_w || h != mon_h) {
        set_error(err, err_len, "scaled image does not match the monitor size");
        return -1;
    }
    if (pixel_count > (uint64_t)(SIZE_MAX / 4) || pixels_len < (size_t)(pixel_count * 4)) {
        set_error(err, err_len, "pixel buffer is smaller than the image");
        return -1;
    }

    enable_per_monitor_dpi();
    g_mon_left = mon_left;
    g_mon_top = mon_top;
    g_mon_w = mon_w;
    g_mon_h = mon_h;
    g_rgba = pixels;
    g_main_thread = GetCurrentThreadId();
    g_hinst = GetModuleHandleW(NULL);
    if (!g_hinst) {
        set_win32_error(err, err_len, "GetModuleHandleW", GetLastError());
        return -1;
    }
    g_taskbar_msg = RegisterWindowMessageW(L"TaskbarCreated");
    if (!register_class()) {
        set_win32_error(err, err_len, "RegisterClassW", GetLastError());
        cleanup_all();
        return -1;
    }
    g_cleanup_done = CreateEventW(NULL, TRUE, FALSE, NULL);

    HWND parent = NULL;
    HWND insert_after = NULL;
    if (!resolve_target(1, &parent, &insert_after)) {
        set_error(err, err_len, "could not find the Explorer desktop window");
        cleanup_all();
        return -1;
    }
    g_hwnd = create_top_level_window();
    if (!g_hwnd) {
        set_win32_error(err, err_len, "CreateWindowExW", GetLastError());
        cleanup_all();
        return -1;
    }
    if (!attach_window(g_hwnd, parent, insert_after)) {
        set_win32_error(err, err_len, "SetParent/SetWindowPos", GetLastError());
        cleanup_all();
        return -1;
    }
    if (!create_composition(g_hwnd, pixels, w, h, &g_comp, err, err_len)) {
        cleanup_all();
        return -1;
    }
    g_observer = create_observer_window();
    if (!g_observer) {
        set_win32_error(err, err_len, "CreateWindowExW(observer)", GetLastError());
        cleanup_all();
        return -1;
    }
    // Installed after the window exists so the thread has a message queue that
    // the console handler can post WM_QUIT to.
    if (!SetConsoleCtrlHandler(fb_console_ctrl, TRUE)) {
        set_win32_error(err, err_len, "SetConsoleCtrlHandler", GetLastError());
        cleanup_all();
        return -1;
    }
    g_console_handler_installed = 1;
    show_window(g_hwnd, insert_after);

    MSG msg;
    while (GetMessageW(&msg, NULL, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
        if (InterlockedExchange(&g_restart_requested, 0) != 0) {
            begin_recovery();
        }
        if (InterlockedCompareExchange(&g_quit_requested, 0, 0) != 0) {
            break;
        }
    }
    cleanup_all();
    if (g_recovery_failed) {
        set_error(err, err_len, (const char *)g_recovery_error);
        return -1;
    }
    return 0;
}

// Verification helper: runs the real composition path on a hidden, unparented top-level
// window of our own. Success checks every call through Commit and WaitForCommitCompletion;
// it does not prove visibility on the desktop.
int32_t fb_test_composition(const uint8_t *pixels, size_t pixels_len, uint32_t w, uint32_t h,
                            uint8_t *err, size_t err_len) {
    clear_error(err, err_len);
    if (!pixels || pixels_len == 0) {
        set_error(err, err_len, "missing image pixels");
        return -1;
    }
    if (w == 0 || h == 0 || w > FB_MAX_DIMENSION || h > FB_MAX_DIMENSION) {
        set_error(err, err_len, "invalid image dimensions");
        return -1;
    }
    uint64_t count = (uint64_t)w * (uint64_t)h;
    if (count > FB_MAX_PIXELS || count > (uint64_t)(SIZE_MAX / 4) ||
        pixels_len < (size_t)(count * 4)) {
        set_error(err, err_len, "pixel buffer is smaller than the image");
        return -1;
    }
    g_hinst = GetModuleHandleW(NULL);
    if (!g_hinst) {
        set_win32_error(err, err_len, "GetModuleHandleW", GetLastError());
        return -1;
    }
    int was_registered = g_class_registered;
    if (!register_class()) {
        set_win32_error(err, err_len, "RegisterClassW", GetLastError());
        return -1;
    }
    HWND hwnd = CreateWindowExW(
        WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW | WS_EX_TRANSPARENT | WS_EX_NOREDIRECTIONBITMAP,
        FB_CLASS, L"frame-blood-composition-test", WS_POPUP | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        0, 0, (int)w, (int)h, NULL, NULL, g_hinst, NULL);
    if (!hwnd) {
        set_win32_error(err, err_len, "CreateWindowExW", GetLastError());
        if (!was_registered && g_class_registered) {
            UnregisterClassW(FB_CLASS, g_hinst);
            g_class_registered = 0;
        }
        return -1;
    }
    FbComposition comp;
    int ok = create_composition(hwnd, pixels, w, h, &comp, err, err_len);
    release_composition(&comp);
    DestroyWindow(hwnd);
    if (!was_registered && g_class_registered) {
        UnregisterClassW(FB_CLASS, g_hinst);
        g_class_registered = 0;
    }
    return ok ? 0 : -1;
}
