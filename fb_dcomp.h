// SPDX-License-Identifier: GPL-3.0-only
// Shared DirectComposition vtables and GUIDs for picture.c (still surface) and
// mf.c (video swapchain). dcomp.h has no C interface macros and this build is
// plain C. Every slot below was checked against Windows Kits\10\Include\
// 10.0.26100.0\um\dcomp.h and compared with the C vtables in
// anomalyco/blood pkg/ui/win/shell_win.c (v0.0.25, lines 155-250).

#ifndef FB_DCOMP_H
#define FB_DCOMP_H

#include <objbase.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <stddef.h>

// IDCompositionDevice2 (dcomp.h lines 1309-1426): Commit 3, WaitForCommitCompletion 4,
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

#endif
