// SPDX-License-Identifier: GPL-3.0-only
// Ported from frame-rust crates/render/src/still_frame.rs and
// crates/desktop-host/src/{embed,window}.rs, v3.5.0 commit 01f5067.
// Copyright (C) frame-rust contributors; modified for frame-blood.

// One DirectComposition still surface: a WARP D3D11 device uploads the picture once
// into a B8G8R8A8 surface (alpha ignored); no swapchain and no per-frame work.

#include "fb_internal.h"
#include "fb_dcomp.h"
#include <string.h>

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
