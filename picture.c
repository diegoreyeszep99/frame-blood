// SPDX-License-Identifier: GPL-3.0-only
// Ported from frame-rust crates/render/src/still_frame.rs and
// crates/desktop-host/src/{embed,window}.rs, v3.5.0 commit 01f5067.
// Copyright (C) frame-rust contributors; modified for frame-blood.

// One DirectComposition still surface: a WARP D3D11 device uploads the picture once
// into a B8G8R8A8 surface (alpha ignored); no swapchain and no per-frame work.

#include "fb_internal.h"
#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <string.h>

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

typedef struct FbComposition {
    FbDCompDevice *device;
    FbDCompTarget *target;
    FbDCompVisual *visual;
    FbDCompSurface *surface;
} FbComposition;

static FbComposition g_picture_comp;
static const uint8_t *g_picture_rgba;
static uint32_t g_picture_w;
static uint32_t g_picture_h;

// Composition content kept alive while the window exists; the WARP D3D11 device,
// context and temporary upload buffer are released right after the one-time upload.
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
        fb_err_set(err, err_len, "image size overflows the upload buffer");
        return 0;
    }
    size_t byte_count = (size_t)count * 4;
    uint8_t *bgra = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, byte_count);
    if (!bgra) {
        fb_err_set(err, err_len, "could not allocate the upload buffer");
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
        fb_err_set_hresult(err, err_len, "D3D11CreateDevice", hr);
        goto fail;
    }
    if (!d3d || !context) {
        fb_err_set(err, err_len, "D3D11CreateDevice returned no device");
        goto fail;
    }
    hr = d3d->lpVtbl->QueryInterface(d3d, &FB_IID_IDXGIDevice, (void **)&dxgi);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "ID3D11Device::QueryInterface(IDXGIDevice)", hr);
        goto fail;
    }
    if (!dxgi) {
        fb_err_set(err, err_len, "ID3D11Device::QueryInterface returned no DXGI device");
        goto fail;
    }
    hr = DCompositionCreateDevice2(NULL, &FB_IID_IDCompositionDesktopDevice, (void **)&out->device);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "DCompositionCreateDevice2", hr);
        goto fail;
    }
    if (!out->device) {
        fb_err_set(err, err_len, "DCompositionCreateDevice2 returned no device");
        goto fail;
    }
    hr = out->device->lpVtbl->CreateSurfaceFactory(out->device, (IUnknown *)dxgi, &factory);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IDCompositionDevice2::CreateSurfaceFactory", hr);
        goto fail;
    }
    if (!factory) {
        fb_err_set(err, err_len, "IDCompositionDevice2::CreateSurfaceFactory returned no factory");
        goto fail;
    }
    hr = factory->lpVtbl->CreateSurface(factory, w, h, DXGI_FORMAT_B8G8R8A8_UNORM,
                                        DXGI_ALPHA_MODE_IGNORE, &out->surface);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IDCompositionSurfaceFactory::CreateSurface", hr);
        goto fail;
    }
    if (!out->surface) {
        fb_err_set(err, err_len, "IDCompositionSurfaceFactory::CreateSurface returned no surface");
        goto fail;
    }

    POINT offset;
    offset.x = 0;
    offset.y = 0;
    hr = out->surface->lpVtbl->BeginDraw(out->surface, NULL, &FB_IID_ID3D11Texture2D,
                                         (void **)&texture, &offset);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IDCompositionSurface::BeginDraw", hr);
        goto fail;
    }
    if (!texture) {
        fb_err_set(err, err_len, "IDCompositionSurface::BeginDraw returned no texture");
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
        fb_err_set_hresult(err, err_len, "IDCompositionSurface::EndDraw", hr);
        goto fail;
    }
    hr = out->device->lpVtbl->CreateTargetForHwnd(out->device, hwnd, TRUE, &out->target);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IDCompositionDesktopDevice::CreateTargetForHwnd", hr);
        goto fail;
    }
    if (!out->target) {
        fb_err_set(err, err_len, "IDCompositionDesktopDevice::CreateTargetForHwnd returned no target");
        goto fail;
    }
    hr = out->device->lpVtbl->CreateVisual(out->device, &out->visual);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IDCompositionDevice2::CreateVisual", hr);
        goto fail;
    }
    if (!out->visual) {
        fb_err_set(err, err_len, "IDCompositionDevice2::CreateVisual returned no visual");
        goto fail;
    }
    hr = out->visual->lpVtbl->SetContent(out->visual, (IUnknown *)out->surface);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IDCompositionVisual::SetContent", hr);
        goto fail;
    }
    hr = out->target->lpVtbl->SetRoot(out->target, out->visual);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IDCompositionTarget::SetRoot", hr);
        goto fail;
    }
    hr = out->device->lpVtbl->Commit(out->device);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IDCompositionDevice2::Commit", hr);
        goto fail;
    }
    hr = out->device->lpVtbl->WaitForCommitCompletion(out->device);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, err_len, "IDCompositionDevice2::WaitForCommitCompletion", hr);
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

int fb_picture_create(HWND hwnd, const uint8_t *rgba, uint32_t w, uint32_t h,
                      uint8_t *err, size_t err_len) {
    release_composition(&g_picture_comp);
    if (!create_composition(hwnd, rgba, w, h, &g_picture_comp, err, err_len)) {
        g_picture_rgba = NULL;
        g_picture_w = 0;
        g_picture_h = 0;
        return 0;
    }
    g_picture_rgba = rgba;
    g_picture_w = w;
    g_picture_h = h;
    return 1;
}

int fb_picture_recreate(HWND hwnd, uint8_t *err, size_t err_len) {
    if (!g_picture_rgba || g_picture_w == 0 || g_picture_h == 0) {
        fb_err_set(err, err_len, "no picture to recreate");
        return 0;
    }
    release_composition(&g_picture_comp);
    return create_composition(hwnd, g_picture_rgba, g_picture_w, g_picture_h,
                              &g_picture_comp, err, err_len);
}

void fb_picture_detach(void) {
    release_composition(&g_picture_comp);
}

void fb_picture_destroy(void) {
    release_composition(&g_picture_comp);
    g_picture_rgba = NULL;
    g_picture_w = 0;
    g_picture_h = 0;
}
