// SPDX-License-Identifier: GPL-3.0-only
// D3D11 scene renderer for `frame-blood scene`: executes the render graph planned in
// Blood (targets, shared textures, passes, draws, copies and composites), compiles
// translated HLSL with d3dcompiler_47 (loaded from System32 on demand) and presents
// each monitor's DirectComposition swapchain on a worker thread. The UI thread keeps
// the window, messages and pause policy.

#include "fb_internal.h"
#include "fb_dcomp.h"
#include <d3d11shader.h>
#include <psapi.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>

// ---------------------------------------------------------------------------
// Plan limits; keep in sync with scene_plan.blood.
// ---------------------------------------------------------------------------

#define SCENE_MAX_PASSES 256
#define SCENE_MAX_TARGETS 48
#define SCENE_MAX_GROUPS 257
#define SCENE_MAX_COMMANDS 1024
#define SCENE_MAX_STATIC_TEX 512
#define SCENE_MAX_SPRITE_FRAMES 16384u
#define SCENE_MAX_UNIFORMS 128
#define SCENE_MAX_TEXTURES 16
#define SCENE_MAX_NAME 96
#define SCENE_MAX_SHADER (8u * 1024u * 1024u)
#define SCENE_MAX_PLAN (512ull * 1024ull * 1024ull)
#define SCENE_MAX_PLAN_TEX (256ull * 1024ull * 1024ull)
#define SCENE_MAX_TARGET_BYTES (256ull * 1024ull * 1024ull)
#define SCENE_MAX_RT_SIDE 4096u
#define SCENE_MAX_CBVARS 512
#define SCENE_MAX_BINDS 32
#define SCENE_MAX_CB_BYTES 8192u
#define SCENE_MAX_REBUILD 3
#define SCENE_REBUILD_WAIT_MS 200u
#define SCENE_TARGET_RETRY_MAX 3u
#define SCENE_OUTPUT_RETRY_SEC 0.25
#define SCENE_STABLE_SEC 5.0
#define SCENE_ALL_OUTPUTS_FAILED_SEC 1.5
#define SCENE_FRAME_SEC (1.0 / 30.0)
// Once the scene has been shown (or rebuilt) and 4 s of smooth frames went by,
// return pages only loading used to Windows once, as frame-rust does.
#define SCENE_TRIM_SETTLE_SEC 4.0
#define SCENE_SMOOTH_LATE_SEC 0.12
#define SCENE_THREAD_STACK (8u * 1024u * 1024u)
#define SCENE_MAX_PIXELS_BOUND ((uint64_t)FB_MAX_PIXELS)

#define SCENE_REL(p) \
    do { \
        if (p) { \
            (p)->lpVtbl->Release(p); \
            (p) = NULL; \
        } \
    } while (0)

typedef HRESULT(WINAPI *FbD3DCompileFn)(
    LPCVOID pSrcData, SIZE_T SrcDataSize, LPCSTR pSourceName,
    const D3D_SHADER_MACRO *pDefines, ID3DInclude *pInclude,
    LPCSTR pEntrypoint, LPCSTR pTarget, UINT Flags1, UINT Flags2,
    ID3DBlob **ppCode, ID3DBlob **ppErrorMsgs);
typedef HRESULT(WINAPI *FbD3DReflectFn)(
    LPCVOID pSrcData, SIZE_T SrcDataSize, REFIID pInterface, void **ppReflector);

static HMODULE g_compiler_dll = NULL;
static FbD3DCompileFn g_d3d_compile = NULL;
static FbD3DReflectFn g_d3d_reflect = NULL;
static char g_compiler_error[256] = { 0 };

static const GUID FB_IID_SHADER_REFLECTION = {
    0x8d536ca1, 0x0cca, 0x4956, { 0xa8, 0x37, 0x78, 0x69, 0x63, 0x75, 0x55, 0x84 }
};
static const GUID FB_IID_IDXGIFactory2 = {
    0x50c83a1c, 0xe072, 0x4c48, { 0x87, 0xb0, 0x36, 0x30, 0xfa, 0x36, 0xa6, 0xd0 }
};

static int scene_stop_requested(void);

static int sr_load_compiler(void) {
    if (g_d3d_compile && g_d3d_reflect) {
        return 1;
    }
    if (!g_compiler_dll) {
        g_compiler_dll = LoadLibraryExW(L"d3dcompiler_47.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
        if (!g_compiler_dll) {
            snprintf(g_compiler_error, sizeof(g_compiler_error),
                     "d3dcompiler_47.dll could not be loaded (error %lu)", (unsigned long)GetLastError());
            return 0;
        }
    }
    g_d3d_compile = (FbD3DCompileFn)(void *)GetProcAddress(g_compiler_dll, "D3DCompile");
    g_d3d_reflect = (FbD3DReflectFn)(void *)GetProcAddress(g_compiler_dll, "D3DReflect");
    if (!g_d3d_compile || !g_d3d_reflect) {
        snprintf(g_compiler_error, sizeof(g_compiler_error),
                 "d3dcompiler_47.dll has no D3DCompile/D3DReflect export");
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Plan parsing
// ---------------------------------------------------------------------------

typedef struct SceneUniformPlan {
    char name[SCENE_MAX_NAME];
    uint32_t kind;
    uint32_t size;
    uint8_t data[64];
} SceneUniformPlan;

typedef struct SceneTexPlan {
    char name[SCENE_MAX_NAME];
    uint32_t kind;
    uint32_t index;
    uint32_t w;
    uint32_t h;
    uint32_t slot;
    uint32_t sampler;
} SceneTexPlan;

typedef struct ScenePassPlan {
    const char *vs;
    uint32_t vs_len;
    const char *ps;
    uint32_t ps_len;
    uint32_t group;
    uint32_t uniform_count;
    SceneUniformPlan uniforms[SCENE_MAX_UNIFORMS];
    uint32_t texture_count;
    SceneTexPlan textures[SCENE_MAX_TEXTURES];
} ScenePassPlan;

typedef struct SceneTargetPlan {
    uint32_t w;
    uint32_t h;
    uint32_t format;
} SceneTargetPlan;

typedef struct SceneSpriteFramePlan {
    float frame_time;
    float x, y, width, width_y, height_x, height;
} SceneSpriteFramePlan;

typedef struct SceneTexturePlan {
    uint32_t w;
    uint32_t h;
    const uint8_t *rgba;
    uint32_t flags;
    uint32_t frame_start;
    uint32_t frame_count;
} SceneTexturePlan;

typedef struct SceneCommandPlan {
    uint32_t kind;
    uint32_t pass;
    uint32_t target;
    uint32_t source;
    uint32_t group;
    float mx, my, nx, ny, tx, ty;
    float tint[3];
    float alpha;
    uint32_t blend;
    uint32_t premul;
} SceneCommandPlan;

typedef struct SceneGroupPlan {
    uint32_t input;
    uint32_t output;
} SceneGroupPlan;

typedef struct ScenePlanParsed {
    uint32_t width;
    uint32_t height;
    float clear[4];
    uint32_t target_count;
    SceneTargetPlan targets[SCENE_MAX_TARGETS];
    uint32_t texture_count;
    SceneTexturePlan textures[SCENE_MAX_STATIC_TEX];
    uint32_t sprite_frame_count;
    SceneSpriteFramePlan sprite_frames[SCENE_MAX_SPRITE_FRAMES];
    uint32_t pass_count;
    ScenePassPlan passes[SCENE_MAX_PASSES];
    uint32_t command_count;
    SceneCommandPlan commands[SCENE_MAX_COMMANDS];
    uint32_t group_count;
    SceneGroupPlan groups[SCENE_MAX_GROUPS];
} ScenePlanParsed;

typedef struct SrCursor {
    const uint8_t *p;
    size_t len;
    size_t pos;
} SrCursor;

static int sr_cur_u32(SrCursor *c, uint32_t *v) {
    if (c->pos + 4u > c->len) {
        return 0;
    }
    const uint8_t *p = c->p + c->pos;
    *v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    c->pos += 4u;
    return 1;
}

static int sr_cur_bytes(SrCursor *c, size_t n, const uint8_t **out) {
    if (n > c->len || c->pos > c->len - n) {
        return 0;
    }
    *out = c->p + c->pos;
    c->pos += n;
    return 1;
}

static float sr_bits_float(uint32_t u) {
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static int sr_float_ok(float f) {
    return f == f && f <= 1e30f && f >= -1e30f;
}

static int sr_name_ok(const char *s, size_t n) {
    if (n == 0u || n >= SCENE_MAX_NAME) {
        return 0;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
        if (!ok) {
            return 0;
        }
    }
    return 1;
}

// Kind -> byte size. Mirrors kind_of_type/kind_float_count in scene_plan.blood:
// 0 float, 1 float2, 2 float3, 3 float4, 4 float4x4, 5 float3x3, 6 int/uint.
static uint32_t sr_kind_bytes(uint32_t kind) {
    static const uint32_t sizes[7] = { 4u, 8u, 12u, 16u, 64u, 36u, 4u };
    return kind < 7u ? sizes[kind] : sizes[0];
}

static int sr_dimensions_ok(uint32_t w, uint32_t h) {
    if (w == 0u || h == 0u || w > FB_MAX_DIMENSION || h > FB_MAX_DIMENSION) {
        return 0;
    }
    return (uint64_t)w * (uint64_t)h <= SCENE_MAX_PIXELS_BOUND;
}

static int sr_parse_plan(const uint8_t *data, size_t len, ScenePlanParsed *plan, uint8_t *err, size_t cap) {
    memset(plan, 0, sizeof(*plan));
    SrCursor c;
    c.p = data;
    c.len = len;
    c.pos = 0;
    uint32_t version = 0;
    if (!sr_cur_u32(&c, &version) || version != 3u) {
        fb_err_set(err, cap, "scene plan has an unsupported version");
        return 0;
    }
    if (!sr_cur_u32(&c, &plan->width) || !sr_cur_u32(&c, &plan->height) ||
        !sr_dimensions_ok(plan->width, plan->height) ||
        plan->width > SCENE_MAX_RT_SIDE || plan->height > SCENE_MAX_RT_SIDE) {
        fb_err_set(err, cap, "scene plan has invalid dimensions");
        return 0;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t bits = 0;
        if (!sr_cur_u32(&c, &bits)) {
            fb_err_set(err, cap, "scene plan is truncated");
            return 0;
        }
        plan->clear[i] = sr_bits_float(bits);
        if (!sr_float_ok(plan->clear[i])) {
            fb_err_set(err, cap, "scene clear colour is not finite");
            return 0;
        }
    }
    if (!sr_cur_u32(&c, &plan->target_count) || plan->target_count == 0u ||
        plan->target_count > SCENE_MAX_TARGETS) {
        fb_err_set(err, cap, "scene plan has an invalid target count");
        return 0;
    }
    uint64_t target_total = 0;
    for (uint32_t ti = 0; ti < plan->target_count; ti++) {
        SceneTargetPlan *t = &plan->targets[ti];
        if (!sr_cur_u32(&c, &t->w) || !sr_cur_u32(&c, &t->h) || !sr_cur_u32(&c, &t->format) ||
            t->format > 1u || !sr_dimensions_ok(t->w, t->h) ||
            t->w > SCENE_MAX_RT_SIDE || t->h > SCENE_MAX_RT_SIDE) {
            fb_err_set(err, cap, "scene render target has invalid dimensions");
            return 0;
        }
        uint64_t b = (uint64_t)t->w * (uint64_t)t->h * (t->format == 1u ? 2u : 4u);
        if (b > SCENE_MAX_TARGET_BYTES || target_total > SCENE_MAX_TARGET_BYTES - b) {
            fb_err_set(err, cap, "scene render targets exceed the memory limit");
            return 0;
        }
        target_total += b;
    }
    if (plan->targets[0].w != plan->width || plan->targets[0].h != plan->height) {
        fb_err_set(err, cap, "scene target 0 does not match the canvas");
        return 0;
    }
    if (!sr_cur_u32(&c, &plan->texture_count) || plan->texture_count > SCENE_MAX_STATIC_TEX) {
        fb_err_set(err, cap, "scene plan has too many textures");
        return 0;
    }
    uint64_t total_tex = 0;
    for (uint32_t ti = 0; ti < plan->texture_count; ti++) {
        SceneTexturePlan *t = &plan->textures[ti];
        uint32_t data_len = 0;
        const uint8_t *rgba = NULL;
        if (!sr_cur_u32(&c, &t->w) || !sr_cur_u32(&c, &t->h) || !sr_dimensions_ok(t->w, t->h)) {
            fb_err_set(err, cap, "scene texture has invalid dimensions");
            return 0;
        }
        uint64_t need = (uint64_t)t->w * (uint64_t)t->h * 4u;
        if (need > SCENE_MAX_PLAN_TEX) {
            fb_err_set(err, cap, "scene texture is too large");
            return 0;
        }
        if (!sr_cur_u32(&c, &data_len) || (uint64_t)data_len != need ||
            !sr_cur_bytes(&c, (size_t)need, &rgba)) {
            fb_err_set(err, cap, "scene texture data has the wrong size");
            return 0;
        }
        total_tex += need;
        if (total_tex > SCENE_MAX_PLAN_TEX) {
            fb_err_set(err, cap, "scene textures exceed the memory limit");
            return 0;
        }
        t->rgba = rgba;
        if (!sr_cur_u32(&c, &t->flags) || !sr_cur_u32(&c, &t->frame_count) ||
            t->frame_count > SCENE_MAX_SPRITE_FRAMES ||
            t->frame_count > SCENE_MAX_SPRITE_FRAMES - plan->sprite_frame_count) {
            fb_err_set(err, cap, "scene sprite texture has an invalid frame count");
            return 0;
        }
        t->frame_start = plan->sprite_frame_count;
        for (uint32_t fi = 0; fi < t->frame_count; fi++) {
            uint32_t bits[7];
            for (int k = 0; k < 7; k++) {
                if (!sr_cur_u32(&c, &bits[k])) {
                    fb_err_set(err, cap, "scene plan is truncated");
                    return 0;
                }
            }
            SceneSpriteFramePlan *fr = &plan->sprite_frames[plan->sprite_frame_count++];
            fr->frame_time = sr_bits_float(bits[0]);
            fr->x = sr_bits_float(bits[1]);
            fr->y = sr_bits_float(bits[2]);
            fr->width = sr_bits_float(bits[3]);
            fr->width_y = sr_bits_float(bits[4]);
            fr->height_x = sr_bits_float(bits[5]);
            fr->height = sr_bits_float(bits[6]);
            if (!sr_float_ok(fr->frame_time) || fr->frame_time < 0.0f ||
                !sr_float_ok(fr->x) || !sr_float_ok(fr->y) || !sr_float_ok(fr->width) ||
                !sr_float_ok(fr->width_y) || !sr_float_ok(fr->height_x) || !sr_float_ok(fr->height)) {
                fb_err_set(err, cap, "scene sprite frame has invalid values");
                return 0;
            }
            double fx = fr->x, fy = fr->y, fw = fr->width, fwy = fr->width_y;
            double fhx = fr->height_x, fh = fr->height;
            double xs[4] = { fx, fx + fw, fx + fhx, fx + fw + fhx };
            double ys[4] = { fy, fy + fwy, fy + fh, fy + fwy + fh };
            double minx = xs[0], maxx = xs[0], miny = ys[0], maxy = ys[0];
            for (int k = 1; k < 4; k++) {
                if (xs[k] < minx) minx = xs[k];
                if (xs[k] > maxx) maxx = xs[k];
                if (ys[k] < miny) miny = ys[k];
                if (ys[k] > maxy) maxy = ys[k];
            }
            if (minx < 0.0 || miny < 0.0 || maxx > (double)t->w + 0.001 ||
                maxy > (double)t->h + 0.001 || maxx - minx <= 0.0 || maxy - miny <= 0.0) {
                fb_err_set(err, cap, "scene sprite frame is out of bounds");
                return 0;
            }
        }
    }
    if (!sr_cur_u32(&c, &plan->pass_count) || plan->pass_count == 0u ||
        plan->pass_count > SCENE_MAX_PASSES) {
        fb_err_set(err, cap, "scene plan has an invalid pass count");
        return 0;
    }
    for (uint32_t pi = 0; pi < plan->pass_count; pi++) {
        ScenePassPlan *pass = &plan->passes[pi];
        uint32_t vs_len = 0, ps_len = 0;
        const uint8_t *vs = NULL, *ps = NULL;
        if (!sr_cur_u32(&c, &vs_len) || vs_len == 0u || vs_len > SCENE_MAX_SHADER ||
            !sr_cur_bytes(&c, vs_len, &vs)) {
            fb_err_set(err, cap, "scene plan has invalid shader text");
            return 0;
        }
        if (!sr_cur_u32(&c, &ps_len) || ps_len == 0u || ps_len > SCENE_MAX_SHADER ||
            !sr_cur_bytes(&c, ps_len, &ps)) {
            fb_err_set(err, cap, "scene plan has invalid shader text");
            return 0;
        }
        pass->vs = (const char *)vs;
        pass->vs_len = vs_len;
        pass->ps = (const char *)ps;
        pass->ps_len = ps_len;
        if (!sr_cur_u32(&c, &pass->group)) {
            fb_err_set(err, cap, "scene plan is truncated");
            return 0;
        }
        if (!sr_cur_u32(&c, &pass->uniform_count) || pass->uniform_count > SCENE_MAX_UNIFORMS) {
            fb_err_set(err, cap, "scene plan has too many uniforms");
            return 0;
        }
        for (uint32_t ui = 0; ui < pass->uniform_count; ui++) {
            uint32_t n = 0;
            const uint8_t *nb = NULL;
            if (!sr_cur_u32(&c, &n) || n > SCENE_MAX_NAME || !sr_cur_bytes(&c, n, &nb) ||
                !sr_name_ok((const char *)nb, n)) {
                fb_err_set(err, cap, "scene plan has an invalid uniform name");
                return 0;
            }
            SceneUniformPlan *u = &pass->uniforms[ui];
            memset(u, 0, sizeof(*u));
            memcpy(u->name, nb, n);
            if (!sr_cur_u32(&c, &u->kind) || u->kind > 6u) {
                fb_err_set(err, cap, "scene plan has an invalid uniform type");
                return 0;
            }
            u->size = sr_kind_bytes(u->kind);
            const uint8_t *vals = NULL;
            if (!sr_cur_bytes(&c, 64u, &vals)) {
                fb_err_set(err, cap, "scene plan is truncated");
                return 0;
            }
            for (int k = 0; k < 16; k++) {
                uint32_t bits = (uint32_t)vals[k * 4] | ((uint32_t)vals[k * 4 + 1] << 8) |
                                ((uint32_t)vals[k * 4 + 2] << 16) | ((uint32_t)vals[k * 4 + 3] << 24);
                if (!sr_float_ok(sr_bits_float(bits))) {
                    fb_err_set(err, cap, "scene pass uniform has a non-finite value");
                    return 0;
                }
            }
            memcpy(u->data, vals, 64u);
        }
        if (!sr_cur_u32(&c, &pass->texture_count) || pass->texture_count > SCENE_MAX_TEXTURES) {
            fb_err_set(err, cap, "scene plan has too many textures");
            return 0;
        }
        for (uint32_t ti = 0; ti < pass->texture_count; ti++) {
            uint32_t n = 0;
            const uint8_t *nb = NULL;
            if (!sr_cur_u32(&c, &n) || n > SCENE_MAX_NAME || !sr_cur_bytes(&c, n, &nb) ||
                !sr_name_ok((const char *)nb, n)) {
                fb_err_set(err, cap, "scene plan has an invalid texture name");
                return 0;
            }
            SceneTexPlan *t = &pass->textures[ti];
            memset(t, 0, sizeof(*t));
            memcpy(t->name, nb, n);
            if (!sr_cur_u32(&c, &t->kind) || t->kind > 2u ||
                !sr_cur_u32(&c, &t->index) || !sr_cur_u32(&c, &t->w) || !sr_cur_u32(&c, &t->h) ||
                !sr_cur_u32(&c, &t->slot) || t->slot > 15u ||
                !sr_cur_u32(&c, &t->sampler) || t->sampler > 3u) {
                fb_err_set(err, cap, "scene plan has an invalid texture source");
                return 0;
            }
            if (t->kind == 0u) {
                if (t->index >= plan->texture_count ||
                    t->w != plan->textures[t->index].w || t->h != plan->textures[t->index].h) {
                    fb_err_set(err, cap, "scene pass texture index is out of range");
                    return 0;
                }
            } else if (t->kind == 1u) {
                if (t->index >= plan->target_count ||
                    t->w != plan->targets[t->index].w || t->h != plan->targets[t->index].h) {
                    fb_err_set(err, cap, "scene pass target index is out of range");
                    return 0;
                }
            } else if (t->w != 1u || t->h != 1u) {
                fb_err_set(err, cap, "scene fallback texture has invalid dimensions");
                return 0;
            }
        }
    }
    if (!sr_cur_u32(&c, &plan->command_count) || plan->command_count == 0u ||
        plan->command_count > SCENE_MAX_COMMANDS) {
        fb_err_set(err, cap, "scene plan has an invalid command count");
        return 0;
    }
    for (uint32_t ci = 0; ci < plan->command_count; ci++) {
        SceneCommandPlan *cmd = &plan->commands[ci];
        memset(cmd, 0, sizeof(*cmd));
        if (!sr_cur_u32(&c, &cmd->kind) || cmd->kind > 3u) {
            fb_err_set(err, cap, "scene command has an invalid kind");
            return 0;
        }
        if (cmd->kind == 0u) {
            if (!sr_cur_u32(&c, &cmd->pass) || !sr_cur_u32(&c, &cmd->target) ||
                !sr_cur_u32(&c, &cmd->group) ||
                cmd->pass >= plan->pass_count || cmd->target >= plan->target_count) {
                fb_err_set(err, cap, "scene draw command is out of range");
                return 0;
            }
            const ScenePassPlan *pp = &plan->passes[cmd->pass];
            for (uint32_t bi = 0; bi < pp->texture_count; bi++) {
                if (pp->textures[bi].kind == 1u && pp->textures[bi].index == cmd->target) {
                    fb_err_set(err, cap, "scene pass reads the target it writes");
                    return 0;
                }
            }
        } else if (cmd->kind == 1u || cmd->kind == 3u) {
            if (!sr_cur_u32(&c, &cmd->source) || !sr_cur_u32(&c, &cmd->target) ||
                !sr_cur_u32(&c, &cmd->group) ||
                cmd->source >= plan->target_count || cmd->target >= plan->target_count ||
                cmd->source == cmd->target ||
                plan->targets[cmd->source].w != plan->targets[cmd->target].w ||
                plan->targets[cmd->source].h != plan->targets[cmd->target].h ||
                plan->targets[cmd->source].format != plan->targets[cmd->target].format) {
                fb_err_set(err, cap, "scene copy command is out of range");
                return 0;
            }
        } else {
            uint32_t vals[12];
            if (!sr_cur_u32(&c, &cmd->source) || !sr_cur_u32(&c, &cmd->target) ||
                cmd->source >= plan->target_count || cmd->target >= plan->target_count ||
                cmd->source == cmd->target) {
                fb_err_set(err, cap, "scene composite command is out of range");
                return 0;
            }
            for (int k = 0; k < 12; k++) {
                if (!sr_cur_u32(&c, &vals[k])) {
                    fb_err_set(err, cap, "scene plan is truncated");
                    return 0;
                }
            }
            cmd->mx = sr_bits_float(vals[0]);
            cmd->my = sr_bits_float(vals[1]);
            cmd->nx = sr_bits_float(vals[2]);
            cmd->ny = sr_bits_float(vals[3]);
            cmd->tx = sr_bits_float(vals[4]);
            cmd->ty = sr_bits_float(vals[5]);
            cmd->tint[0] = sr_bits_float(vals[6]);
            cmd->tint[1] = sr_bits_float(vals[7]);
            cmd->tint[2] = sr_bits_float(vals[8]);
            cmd->alpha = sr_bits_float(vals[9]);
            cmd->blend = vals[10];
            cmd->premul = vals[11];
            if (!sr_float_ok(cmd->mx) || !sr_float_ok(cmd->my) || !sr_float_ok(cmd->nx) ||
                !sr_float_ok(cmd->ny) || !sr_float_ok(cmd->tx) || !sr_float_ok(cmd->ty) ||
                !sr_float_ok(cmd->tint[0]) || !sr_float_ok(cmd->tint[1]) ||
                !sr_float_ok(cmd->tint[2]) || !sr_float_ok(cmd->alpha) ||
                cmd->blend > 6u || cmd->premul > 2u) {
                fb_err_set(err, cap, "scene composite command has invalid values");
                return 0;
            }
        }
    }
    if (!sr_cur_u32(&c, &plan->group_count) || plan->group_count == 0u ||
        plan->group_count > SCENE_MAX_GROUPS) {
        fb_err_set(err, cap, "scene plan has an invalid group count");
        return 0;
    }
    for (uint32_t gi = 0; gi < plan->group_count; gi++) {
        SceneGroupPlan *g = &plan->groups[gi];
        if (!sr_cur_u32(&c, &g->input) || !sr_cur_u32(&c, &g->output) ||
            g->input >= plan->target_count || g->output >= plan->target_count) {
            fb_err_set(err, cap, "scene group target is out of range");
            return 0;
        }
        if (gi > 0u) {
            if (g->input == g->output ||
                plan->targets[g->input].w != plan->targets[g->output].w ||
                plan->targets[g->input].h != plan->targets[g->output].h ||
                plan->targets[g->input].format != plan->targets[g->output].format) {
                fb_err_set(err, cap, "scene group targets do not match");
                return 0;
            }
        }
    }
    for (uint32_t pi = 0; pi < plan->pass_count; pi++) {
        if (plan->passes[pi].group >= plan->group_count) {
            fb_err_set(err, cap, "scene pass group is out of range");
            return 0;
        }
    }
    for (uint32_t ci = 0; ci < plan->command_count; ci++) {
        const SceneCommandPlan *cmd = &plan->commands[ci];
        if (cmd->kind != 2u && cmd->group >= plan->group_count) {
            fb_err_set(err, cap, "scene command group is out of range");
            return 0;
        }
    }
    if (c.pos != c.len) {
        fb_err_set(err, cap, "scene plan has trailing data");
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Compiled shader stages, render targets and static textures
// ---------------------------------------------------------------------------

typedef struct SceneVar {
    uint32_t offset;
    uint32_t size;
    int32_t plan_index;
    int is_time;
    uint32_t sheet_mode;
} SceneVar;

typedef struct SceneBind {
    uint32_t is_sampler;
    uint32_t bind_point;
    uint32_t texture_index;
} SceneBind;

typedef struct SceneStage {
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11Buffer *cb;
    uint32_t cb_size;
    int cb_static;
    uint8_t cb_cpu[SCENE_MAX_CB_BYTES];
    SceneVar vars[SCENE_MAX_CBVARS];
    int var_count;
    SceneBind binds[SCENE_MAX_BINDS];
    int bind_count;
} SceneStage;

typedef struct SceneCompiledPass {
    SceneStage vs;
    SceneStage ps;
    ID3D11InputLayout *layout;
} SceneCompiledPass;

typedef struct SceneTarget {
    ID3D11Texture2D *tex;
    ID3D11RenderTargetView *rtv;
    ID3D11ShaderResourceView *srv;
    uint32_t w;
    uint32_t h;
    uint32_t format;
} SceneTarget;

typedef struct SceneRender {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    ScenePlanParsed plan;
    SceneTarget targets[SCENE_MAX_TARGETS];
    int target_count;
    ID3D11ShaderResourceView *static_srvs[SCENE_MAX_STATIC_TEX];
    int static_count;
    SceneCompiledPass passes[SCENE_MAX_PASSES];
    int pass_count;
    ID3D11ShaderResourceView *white;
    ID3D11SamplerState *samplers[4];
    ID3D11RasterizerState *raster;
    ID3D11Buffer *quad;
    ID3D11VertexShader *comp_vs;
    ID3D11PixelShader *comp_ps;
    ID3D11InputLayout *comp_layout;
    ID3D11Buffer *comp_cbs[SCENE_MAX_COMMANDS];
    ID3D11BlendState *blends[7];
    ID3D11VertexShader *blit_vs;
    ID3D11PixelShader *blit_ps;
    ID3D11InputLayout *blit_layout;
    int failed_groups[SCENE_MAX_GROUPS];
    int skipped_groups;
    int frames_drawn;
    uint8_t cmd_skip[SCENE_MAX_COMMANDS];
    uint8_t cmd_fused[SCENE_MAX_COMMANDS];
    uint8_t cmd_fused_blend[SCENE_MAX_COMMANDS];
} SceneRender;

static const char *SR_BLIT_VS =
    "cbuffer Blit : register(b0) { float4 g_UvXform; };\n"
    "struct VSIn { float3 pos : POSITION; float2 uv : TEXCOORD0; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VSOut main(VSIn IN) {\n"
    "    VSOut OUT;\n"
    "    OUT.pos = float4(IN.pos, 1.0);\n"
    "    OUT.uv = IN.uv * g_UvXform.xy + g_UvXform.zw;\n"
    "    return OUT;\n"
    "}\n";

static const char *SR_BLIT_PS =
    "Texture2D g_Scene : register(t0);\n"
    "SamplerState g_Scene_s : register(s0);\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut IN) : SV_Target {\n"
    "    return float4(g_Scene.Sample(g_Scene_s, IN.uv).rgb, 1.0);\n"
    "}\n";

static const char *SR_COMP_VS =
    "cbuffer Comp : register(b0) { float4 g_M0; float4 g_M1; float4 g_M2; float4 g_Tint; float4 g_Extra; };\n"
    "struct VSIn { float3 pos : POSITION; float2 uv : TEXCOORD0; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "VSOut main(VSIn IN) {\n"
    "    VSOut O;\n"
    "    float2 p = IN.pos.xy;\n"
    "    float2 q;\n"
    "    q.x = p.x * g_M0.x + p.y * g_M1.x + g_M2.x;\n"
    "    q.y = p.x * g_M0.y + p.y * g_M1.y + g_M2.y;\n"
    "    O.pos = float4(q, 0.0, 1.0);\n"
    "    O.uv = IN.uv;\n"
    "    return O;\n"
    "}\n";

static const char *SR_COMP_PS =
    "Texture2D g_Src : register(t0);\n"
    "SamplerState g_Src_s : register(s0);\n"
    "cbuffer Comp : register(b0) { float4 g_M0; float4 g_M1; float4 g_M2; float4 g_Tint; float4 g_Extra; };\n"
    "struct VSOut { float4 pos : SV_POSITION; float2 uv : TEXCOORD0; };\n"
    "float4 main(VSOut IN) : SV_Target {\n"
    "    float4 c = g_Src.Sample(g_Src_s, IN.uv);\n"
    "    c.rgb *= g_Tint.rgb;\n"
    "    c.a *= g_Tint.a;\n"
    "    uint pm = (uint)g_Extra.x;\n"
    "    if (pm == 1) c.rgb *= c.a;\n"
    "    else if (pm == 2) c.rgb = lerp(float3(1.0, 1.0, 1.0), c.rgb, c.a);\n"
    "    return c;\n"
    "}\n";

static const float SR_QUAD[4][9] = {
    { -1.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f },
    { 1.0f, 1.0f, 0.0f, 1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f },
    { -1.0f, -1.0f, 0.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f },
    { 1.0f, -1.0f, 0.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f },
};

static void sr_stage_close(SceneStage *st) {
    SCENE_REL(st->cb);
    SCENE_REL(st->vs);
    SCENE_REL(st->ps);
    memset(st, 0, sizeof(*st));
}

static void sr_pass_close(SceneCompiledPass *cp) {
    sr_stage_close(&cp->vs);
    sr_stage_close(&cp->ps);
    SCENE_REL(cp->layout);
}

static void sr_render_close(SceneRender *r) {
    for (int i = 0; i < r->pass_count && i < SCENE_MAX_PASSES; i++) {
        sr_pass_close(&r->passes[i]);
    }
    for (int i = 0; i < r->target_count && i < SCENE_MAX_TARGETS; i++) {
        SCENE_REL(r->targets[i].srv);
        SCENE_REL(r->targets[i].rtv);
        SCENE_REL(r->targets[i].tex);
    }
    for (int i = 0; i < r->static_count && i < SCENE_MAX_STATIC_TEX; i++) {
        SCENE_REL(r->static_srvs[i]);
    }
    for (int i = 0; i < SCENE_MAX_COMMANDS; i++) {
        SCENE_REL(r->comp_cbs[i]);
    }
    for (int i = 0; i < 7; i++) {
        SCENE_REL(r->blends[i]);
    }
    SCENE_REL(r->comp_layout);
    SCENE_REL(r->comp_ps);
    SCENE_REL(r->comp_vs);
    SCENE_REL(r->blit_layout);
    SCENE_REL(r->blit_ps);
    SCENE_REL(r->blit_vs);
    SCENE_REL(r->quad);
    SCENE_REL(r->raster);
    for (int i = 0; i < 4; i++) {
        SCENE_REL(r->samplers[i]);
    }
    SCENE_REL(r->white);
    SCENE_REL(r->ctx);
    SCENE_REL(r->dev);
    r->pass_count = 0;
    r->target_count = 0;
    r->static_count = 0;
}

static int sr_compile_stage(const char *src, uint32_t len, const char *name, const char *profile,
                            ID3DBlob **out_code, uint8_t *err, size_t cap) {
    if (!sr_load_compiler()) {
        fb_err_set(err, cap, g_compiler_error);
        return 0;
    }
    ID3DBlob *code = NULL;
    ID3DBlob *errors = NULL;
    HRESULT hr = g_d3d_compile(src, (SIZE_T)len, name, NULL, NULL, "main", profile,
                               0x1000u /* D3DCOMPILE_ENABLE_BACKWARDS_COMPATIBILITY */, 0,
                               &code, &errors);
    if (errors) {
        const char *msg = (const char *)errors->lpVtbl->GetBufferPointer(errors);
        if (msg) {
            char line[320];
            snprintf(line, sizeof(line), "shader %.60s failed to compile: %.220s", name, msg);
            size_t at = 0;
            fb_err_clear(err, cap);
            fb_err_append(err, cap, &at, line);
        } else {
            fb_err_set_hresult(err, cap, "shader compile", hr);
        }
        errors->lpVtbl->Release(errors);
    }
    if (FAILED(hr) || !code) {
        SCENE_REL(code);
        if (!err || cap == 0 || err[0] == 0) {
            fb_err_set_hresult(err, cap, "shader compile", hr);
        }
        return 0;
    }
    *out_code = code;
    return 1;
}

static const SceneTexturePlan *sr_pass_sheet(const ScenePlanParsed *plan, const ScenePassPlan *pp) {
    for (uint32_t i = 0; i < pp->texture_count; i++) {
        const SceneTexPlan *tp = &pp->textures[i];
        if (tp->slot != 0u || tp->kind != 0u || tp->index >= plan->texture_count) {
            continue;
        }
        const SceneTexturePlan *tx = &plan->textures[tp->index];
        if (tx->frame_count > 0u && tx->frame_start <= plan->sprite_frame_count &&
            tx->frame_count <= plan->sprite_frame_count - tx->frame_start) {
            return tx;
        }
    }
    return NULL;
}

static void sr_stage_update_cb(SceneRender *r, SceneStage *st, const ScenePassPlan *pp, double time) {
    if (!st->cb) {
        return;
    }
    memset(st->cb_cpu, 0, st->cb_size);
    for (int i = 0; i < st->var_count; i++) {
        SceneVar *v = &st->vars[i];
        if (v->is_time) {
            float f = (float)time;
            uint32_t n = v->size < 4u ? v->size : 4u;
            memcpy(st->cb_cpu + v->offset, &f, n);
            continue;
        }
        if (v->plan_index < 0 || (uint32_t)v->plan_index >= pp->uniform_count) {
            continue;
        }
        const SceneUniformPlan *u = &pp->uniforms[v->plan_index];
        uint32_t n = u->size < v->size ? u->size : v->size;
        memcpy(st->cb_cpu + v->offset, u->data, n);
    }
    if (st->var_count > 0) {
        const SceneTexturePlan *tx = NULL;
        int checked = 0;
        for (int i = 0; i < st->var_count; i++) {
            SceneVar *v = &st->vars[i];
            if (v->sheet_mode == 0u) {
                continue;
            }
            if (!checked) {
                tx = sr_pass_sheet(&r->plan, pp);
                checked = 1;
            }
            if (!tx) {
                continue;
            }
            double total = 0.0;
            for (uint32_t fi = 0; fi < tx->frame_count; fi++) {
                const SceneSpriteFramePlan *fr = &r->plan.sprite_frames[tx->frame_start + fi];
                double dt = fr->frame_time > 1e-4f ? (double)fr->frame_time : (1.0 / 30.0);
                total += dt;
            }
            double tt = total > 1e-9 ? fmod(time, total) : 0.0;
            if (tt < 0.0) {
                tt += total;
            }
            uint32_t pick = tx->frame_count - 1u;
            double acc = 0.0;
            for (uint32_t fi = 0; fi < tx->frame_count; fi++) {
                const SceneSpriteFramePlan *fr = &r->plan.sprite_frames[tx->frame_start + fi];
                double dt = fr->frame_time > 1e-4f ? (double)fr->frame_time : (1.0 / 30.0);
                acc += dt;
                if (tt < acc) {
                    pick = fi;
                    break;
                }
            }
            const SceneSpriteFramePlan *fr = &r->plan.sprite_frames[tx->frame_start + pick];
            double tw = tx->w > 0u ? (double)tx->w : 1.0;
            double th = tx->h > 0u ? (double)tx->h : 1.0;
            float vals[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            uint32_t n = 4u;
            if (v->sheet_mode == 2u) {
                vals[0] = (float)(fr->width / tw);
                vals[1] = (float)(fr->width_y / th);
                vals[2] = (float)(fr->height_x / tw);
                vals[3] = (float)(fr->height / th);
                n = 4u;
            } else {
                vals[0] = (float)(fr->x / tw);
                vals[1] = (float)(fr->y / th);
                n = 2u;
            }
            uint32_t bytes = n * 4u;
            if (v->offset < st->cb_size && bytes > st->cb_size - v->offset) {
                bytes = st->cb_size - v->offset;
            }
            if (bytes > 0u && v->offset < st->cb_size) {
                memcpy(st->cb_cpu + v->offset, vals, bytes);
            }
        }
    }
    D3D11_MAPPED_SUBRESOURCE mapped;
    memset(&mapped, 0, sizeof(mapped));
    if (SUCCEEDED(r->ctx->lpVtbl->Map(r->ctx, (ID3D11Resource *)st->cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped))) {
        memcpy(mapped.pData, st->cb_cpu, st->cb_size);
        r->ctx->lpVtbl->Unmap(r->ctx, (ID3D11Resource *)st->cb, 0);
    }
}

static int sr_stage_build(SceneRender *r, SceneStage *st, int is_vertex, const char *src, uint32_t len,
                          const char *label, const ScenePassPlan *plan,
                          ID3D11InputLayout **out_layout, uint8_t *err, size_t cap) {
    memset(st, 0, sizeof(*st));
    ID3DBlob *code = NULL;
    if (!sr_compile_stage(src, len, label, is_vertex ? "vs_5_0" : "ps_5_0", &code, err, cap)) {
        return 0;
    }
    const void *bytes = code->lpVtbl->GetBufferPointer(code);
    SIZE_T codelen = code->lpVtbl->GetBufferSize(code);
    HRESULT hr;
    if (is_vertex) {
        hr = r->dev->lpVtbl->CreateVertexShader(r->dev, bytes, codelen, NULL, &st->vs);
    } else {
        hr = r->dev->lpVtbl->CreatePixelShader(r->dev, bytes, codelen, NULL, &st->ps);
    }
    if (FAILED(hr)) {
        fb_err_set_hresult(err, cap, "CreateShader", hr);
        code->lpVtbl->Release(code);
        return 0;
    }
    ID3D11ShaderReflection *refl = NULL;
    hr = g_d3d_reflect(bytes, codelen, &FB_IID_SHADER_REFLECTION, (void **)&refl);
    if (FAILED(hr) || !refl) {
        fb_err_set_hresult(err, cap, "D3DReflect", hr);
        code->lpVtbl->Release(code);
        return 0;
    }
    D3D11_SHADER_DESC sd;
    memset(&sd, 0, sizeof(sd));
    refl->lpVtbl->GetDesc(refl, &sd);

    // One constant buffer (register b0) holding the translator's uniform block.
    int ok = 1;
    int cb_seen = 0;
    int has_time = 0;
    int has_sheet = 0;
    const int pass_has_sheet = sr_pass_sheet(&r->plan, plan) != NULL;
    for (UINT bi = 0; bi < sd.ConstantBuffers && ok; bi++) {
        ID3D11ShaderReflectionConstantBuffer *cb = refl->lpVtbl->GetConstantBufferByIndex(refl, bi);
        if (!cb) {
            continue;
        }
        D3D11_SHADER_BUFFER_DESC bd;
        memset(&bd, 0, sizeof(bd));
        cb->lpVtbl->GetDesc(cb, &bd);
        if (bd.Type != D3D_CT_CBUFFER) {
            continue;
        }
        cb_seen++;
        if (cb_seen > 1) {
            fb_err_set(err, cap, "shader uses more than one constant buffer");
            ok = 0;
            break;
        }
        UINT size = (bd.Size + 15u) & ~15u;
        if (size > SCENE_MAX_CB_BYTES) {
            fb_err_set(err, cap, "shader constants are too large");
            ok = 0;
            break;
        }
        if (size > 0u) {
            D3D11_BUFFER_DESC bdesc;
            memset(&bdesc, 0, sizeof(bdesc));
            bdesc.ByteWidth = size;
            bdesc.Usage = D3D11_USAGE_DYNAMIC;
            bdesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
            bdesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            hr = r->dev->lpVtbl->CreateBuffer(r->dev, &bdesc, NULL, &st->cb);
            if (FAILED(hr) || !st->cb) {
                fb_err_set_hresult(err, cap, "CreateBuffer(cbuffer)", hr);
                ok = 0;
                break;
            }
            st->cb_size = size;
        }
        if (bd.Variables > SCENE_MAX_CBVARS) {
            fb_err_set(err, cap, "shader has too many constants");
            ok = 0;
            break;
        }
        for (UINT vi = 0; vi < bd.Variables && ok; vi++) {
            ID3D11ShaderReflectionVariable *var = cb->lpVtbl->GetVariableByIndex(cb, vi);
            if (!var) {
                continue;
            }
            D3D11_SHADER_VARIABLE_DESC vd;
            memset(&vd, 0, sizeof(vd));
            var->lpVtbl->GetDesc(var, &vd);
            if (!vd.Name) {
                continue;
            }
            SceneVar *sv = &st->vars[st->var_count];
            memset(sv, 0, sizeof(*sv));
            sv->offset = vd.StartOffset;
            sv->size = vd.Size;
            sv->plan_index = -1;
            sv->is_time = strcmp(vd.Name, "g_Time") == 0 ? 1 : 0;
            sv->sheet_mode = 0u;
            if (sv->is_time) {
                has_time = 1;
            } else if (pass_has_sheet && strcmp(vd.Name, "g_Texture0Translation") == 0) {
                sv->sheet_mode = 1u;
                has_sheet = 1;
            } else if (pass_has_sheet && strcmp(vd.Name, "g_Texture0Rotation") == 0) {
                sv->sheet_mode = 2u;
                has_sheet = 1;
            }
            for (uint32_t pi = 0; pi < plan->uniform_count; pi++) {
                if (strcmp(plan->uniforms[pi].name, vd.Name) == 0) {
                    sv->plan_index = (int32_t)pi;
                    break;
                }
            }
            if (sv->offset + sv->size > size) {
                sv->size = vd.StartOffset < size ? size - vd.StartOffset : 0u;
            }
            if (sv->size > 0u) {
                st->var_count++;
            }
        }
    }
    st->cb_static = (has_time || has_sheet) ? 0 : 1;
    if (ok && st->cb && st->cb_static) {
        sr_stage_update_cb(r, st, plan, 0.0);
    }

    // Resource bindings: textures by plan texture name and samplers by register.
    if (ok) {
        for (UINT i = 0; i < sd.BoundResources && ok; i++) {
            D3D11_SHADER_INPUT_BIND_DESC ib;
            memset(&ib, 0, sizeof(ib));
            refl->lpVtbl->GetResourceBindingDesc(refl, i, &ib);
            if (!ib.Name) {
                continue;
            }
            if (ib.Type == D3D_SIT_TEXTURE) {
                if (ib.BindPoint > 15u) {
                    fb_err_set(err, cap, "shader binds a texture above slot 15");
                    ok = 0;
                    break;
                }
                int idx = -1;
                for (uint32_t ti = 0; ti < plan->texture_count; ti++) {
                    if (strcmp(plan->textures[ti].name, ib.Name) == 0) {
                        idx = (int)ti;
                        break;
                    }
                }
                if (idx < 0) {
                    char msg[160];
                    snprintf(msg, sizeof(msg), "shader samples a texture the scene plan does not bind: %.80s", ib.Name);
                    fb_err_set(err, cap, msg);
                    ok = 0;
                    break;
                }
                if (st->bind_count >= SCENE_MAX_BINDS) {
                    fb_err_set(err, cap, "shader binds too many resources");
                    ok = 0;
                    break;
                }
                SceneBind *b = &st->binds[st->bind_count++];
                b->is_sampler = 0u;
                b->bind_point = ib.BindPoint;
                b->texture_index = (uint32_t)idx;
            } else if (ib.Type == D3D_SIT_SAMPLER) {
                if (ib.BindPoint > 15u) {
                    fb_err_set(err, cap, "shader binds a sampler above slot 15");
                    ok = 0;
                    break;
                }
                if (st->bind_count >= SCENE_MAX_BINDS) {
                    fb_err_set(err, cap, "shader binds too many resources");
                    ok = 0;
                    break;
                }
                SceneBind *b = &st->binds[st->bind_count++];
                b->is_sampler = 1u;
                b->bind_point = ib.BindPoint;
                b->texture_index = 0u;
            }
        }
    }

    // Vertex input layout: POSITION float3 and TEXCOORD0 float2 from the quad.
    if (ok && is_vertex) {
        D3D11_INPUT_ELEMENT_DESC elems[8];
        UINT nelems = 0;
        for (UINT i = 0; i < sd.InputParameters && nelems < 8 && ok; i++) {
            D3D11_SIGNATURE_PARAMETER_DESC pd;
            memset(&pd, 0, sizeof(pd));
            refl->lpVtbl->GetInputParameterDesc(refl, i, &pd);
            if (!pd.SemanticName) {
                continue;
            }
            if (strncmp(pd.SemanticName, "SV_", 3) == 0) {
                continue; // system-generated (e.g. SV_VertexID)
            }
            D3D11_INPUT_ELEMENT_DESC e;
            memset(&e, 0, sizeof(e));
            e.SemanticName = pd.SemanticName;
            e.SemanticIndex = pd.SemanticIndex;
            e.InputSlot = 0;
            e.AlignedByteOffset = D3D11_APPEND_ALIGNED_ELEMENT;
            if (strcmp(pd.SemanticName, "POSITION") == 0) {
                e.Format = DXGI_FORMAT_R32G32B32_FLOAT;
                e.AlignedByteOffset = 0;
            } else if (strcmp(pd.SemanticName, "TEXCOORD") == 0 && pd.SemanticIndex == 0) {
                e.Format = DXGI_FORMAT_R32G32_FLOAT;
                e.AlignedByteOffset = 12;
            } else if (strcmp(pd.SemanticName, "COLOR") == 0 && pd.SemanticIndex == 0) {
                e.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
                e.AlignedByteOffset = 20;
            } else {
                char msg[160];
                snprintf(msg, sizeof(msg), "unsupported vertex input %.40s%u", pd.SemanticName, pd.SemanticIndex);
                fb_err_set(err, cap, msg);
                ok = 0;
                break;
            }
            elems[nelems++] = e;
        }
        if (ok) {
            ID3D11InputLayout *layout = NULL;
            hr = r->dev->lpVtbl->CreateInputLayout(r->dev, elems, nelems, bytes, codelen, &layout);
            if (FAILED(hr) || !layout) {
                fb_err_set_hresult(err, cap, "CreateInputLayout", hr);
                ok = 0;
            } else {
                *out_layout = layout;
            }
        }
    }

    refl->lpVtbl->Release(refl);
    code->lpVtbl->Release(code);
    return ok;
}

static ID3D11ShaderResourceView *sr_make_srv_rgba(ID3D11Device *dev, uint32_t w, uint32_t h, const uint8_t *rgba) {
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init;
    memset(&init, 0, sizeof(init));
    init.pSysMem = rgba;
    init.SysMemPitch = w * 4u;
    ID3D11Texture2D *tex = NULL;
    HRESULT hr = dev->lpVtbl->CreateTexture2D(dev, &td, &init, &tex);
    if (FAILED(hr) || !tex) {
        return NULL;
    }
    ID3D11ShaderResourceView *srv = NULL;
    hr = dev->lpVtbl->CreateShaderResourceView(dev, (ID3D11Resource *)tex, NULL, &srv);
    tex->lpVtbl->Release(tex);
    if (FAILED(hr)) {
        return NULL;
    }
    return srv;
}

static int sr_make_blend(ID3D11Device *dev, ID3D11BlendState **out,
                         int enable, D3D11_BLEND src_c, D3D11_BLEND dst_c, D3D11_BLEND_OP op_c,
                         D3D11_BLEND src_a, D3D11_BLEND dst_a, D3D11_BLEND_OP op_a) {
    D3D11_BLEND_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.RenderTarget[0].BlendEnable = enable ? TRUE : FALSE;
    bd.RenderTarget[0].SrcBlend = src_c;
    bd.RenderTarget[0].DestBlend = dst_c;
    bd.RenderTarget[0].BlendOp = op_c;
    bd.RenderTarget[0].SrcBlendAlpha = src_a;
    bd.RenderTarget[0].DestBlendAlpha = dst_a;
    bd.RenderTarget[0].BlendOpAlpha = op_a;
    bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    HRESULT hr = dev->lpVtbl->CreateBlendState(dev, &bd, out);
    return SUCCEEDED(hr) && *out ? 1 : 0;
}

static int sr_make_samplers(SceneRender *r, uint8_t *err, size_t cap) {
    // Mode bit 0 = clamp UVs, bit 1 = nearest filtering.
    D3D11_SAMPLER_DESC sdesc;
    for (int mode = 0; mode < 4; mode++) {
        memset(&sdesc, 0, sizeof(sdesc));
        sdesc.Filter = (mode & 2) ? D3D11_FILTER_MIN_MAG_MIP_POINT
                                  : D3D11_FILTER_MIN_MAG_MIP_LINEAR;
        const D3D11_TEXTURE_ADDRESS_MODE addr = (mode & 1) ? D3D11_TEXTURE_ADDRESS_CLAMP
                                                           : D3D11_TEXTURE_ADDRESS_WRAP;
        sdesc.AddressU = addr;
        sdesc.AddressV = addr;
        sdesc.AddressW = addr;
        sdesc.MaxAnisotropy = 1;
        sdesc.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL;
        sdesc.MinLOD = 0.0f;
        sdesc.MaxLOD = D3D11_FLOAT32_MAX;
        HRESULT hr = r->dev->lpVtbl->CreateSamplerState(r->dev, &sdesc, &r->samplers[mode]);
        if (FAILED(hr) || !r->samplers[mode]) {
            fb_err_set_hresult(err, cap, "CreateSamplerState", hr);
            return 0;
        }
    }
    HRESULT hr;
    D3D11_RASTERIZER_DESC rdesc;
    memset(&rdesc, 0, sizeof(rdesc));
    rdesc.FillMode = D3D11_FILL_SOLID;
    rdesc.CullMode = D3D11_CULL_NONE;
    rdesc.DepthClipEnable = TRUE;
    hr = r->dev->lpVtbl->CreateRasterizerState(r->dev, &rdesc, &r->raster);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, cap, "CreateRasterizerState", hr);
        return 0;
    }
    D3D11_BUFFER_DESC bd;
    memset(&bd, 0, sizeof(bd));
    bd.ByteWidth = sizeof(SR_QUAD);
    bd.Usage = D3D11_USAGE_IMMUTABLE;
    bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
    D3D11_SUBRESOURCE_DATA init;
    memset(&init, 0, sizeof(init));
    init.pSysMem = SR_QUAD;
    hr = r->dev->lpVtbl->CreateBuffer(r->dev, &bd, &init, &r->quad);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, cap, "CreateBuffer(quad)", hr);
        return 0;
    }
    // 0 normal, 1 additive, 2 multiply, 3 screen, 4 lighten, 5 darken, 6 replace.
    int ok = 1;
    ok &= sr_make_blend(r->dev, &r->blends[0], 1, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_INV_SRC_ALPHA,
                        D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
    ok &= sr_make_blend(r->dev, &r->blends[1], 1, D3D11_BLEND_SRC_ALPHA, D3D11_BLEND_ONE,
                        D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD);
    ok &= sr_make_blend(r->dev, &r->blends[2], 1, D3D11_BLEND_DEST_COLOR, D3D11_BLEND_INV_SRC_ALPHA,
                        D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
    ok &= sr_make_blend(r->dev, &r->blends[3], 1, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_COLOR,
                        D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
    ok &= sr_make_blend(r->dev, &r->blends[4], 1, D3D11_BLEND_ONE, D3D11_BLEND_ONE,
                        D3D11_BLEND_OP_MAX, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
    ok &= sr_make_blend(r->dev, &r->blends[5], 1, D3D11_BLEND_ONE, D3D11_BLEND_ONE,
                        D3D11_BLEND_OP_MIN, D3D11_BLEND_ONE, D3D11_BLEND_INV_SRC_ALPHA, D3D11_BLEND_OP_ADD);
    ok &= sr_make_blend(r->dev, &r->blends[6], 0, D3D11_BLEND_ONE, D3D11_BLEND_ZERO,
                        D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD);
    if (!ok) {
        fb_err_set(err, cap, "could not create the scene blend states");
        return 0;
    }
    return 1;
}

static int sr_make_target(SceneRender *r, SceneTarget *t, uint32_t w, uint32_t h, uint32_t format,
                          uint8_t *err, size_t cap) {
    memset(t, 0, sizeof(*t));
    t->w = w;
    t->h = h;
    t->format = format;
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = format == 1u ? DXGI_FORMAT_R8G8_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    HRESULT hr = r->dev->lpVtbl->CreateTexture2D(r->dev, &td, NULL, &t->tex);
    if (FAILED(hr) || !t->tex) {
        fb_err_set_hresult(err, cap, "CreateTexture2D(scene target)", hr);
        return 0;
    }
    hr = r->dev->lpVtbl->CreateRenderTargetView(r->dev, (ID3D11Resource *)t->tex, NULL, &t->rtv);
    if (FAILED(hr) || !t->rtv) {
        fb_err_set_hresult(err, cap, "CreateRenderTargetView", hr);
        return 0;
    }
    hr = r->dev->lpVtbl->CreateShaderResourceView(r->dev, (ID3D11Resource *)t->tex, NULL, &t->srv);
    if (FAILED(hr) || !t->srv) {
        fb_err_set_hresult(err, cap, "CreateShaderResourceView", hr);
        return 0;
    }
    const float zero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    r->ctx->lpVtbl->ClearRenderTargetView(r->ctx, t->rtv, zero);
    return 1;
}

static int sr_cmd_reads_target(const ScenePlanParsed *plan, const SceneCommandPlan *cmd, uint32_t target) {
    if (cmd->kind == 0u) {
        const ScenePassPlan *pp = &plan->passes[cmd->pass];
        for (uint32_t i = 0; i < pp->texture_count; i++) {
            if (pp->textures[i].kind == 1u && pp->textures[i].index == target) {
                return 1;
            }
        }
        return 0;
    }
    if (cmd->kind == 1u || cmd->kind == 3u || cmd->kind == 2u) {
        return cmd->source == target ? 1 : 0;
    }
    return 0;
}

static int sr_cmd_writes_target(const SceneCommandPlan *cmd, uint32_t target) {
    return cmd->target == target ? 1 : 0;
}

static void sr_plan_fusions(SceneRender *r) {
    const ScenePlanParsed *plan = &r->plan;
    memset(r->cmd_skip, 0, sizeof(r->cmd_skip));
    memset(r->cmd_fused, 0, sizeof(r->cmd_fused));
    memset(r->cmd_fused_blend, 0, sizeof(r->cmd_fused_blend));
    if (plan->target_count == 0u) {
        return;
    }
    const uint32_t canvas_w = plan->targets[0].w;
    const uint32_t canvas_h = plan->targets[0].h;
    const uint32_t canvas_format = plan->targets[0].format;
    for (uint32_t ci = 0; ci + 1u < plan->command_count; ci++) {
        const SceneCommandPlan *cmd = &plan->commands[ci];
        const SceneCommandPlan *comp = &plan->commands[ci + 1u];
        if (cmd->kind != 0u || comp->kind != 2u) {
            continue;
        }
        if (cmd->target == 0u || cmd->target >= plan->target_count) {
            continue;
        }
        if (comp->source != cmd->target || comp->target != 0u) {
            continue;
        }
        if (!(comp->mx == 1.0f && comp->my == 0.0f && comp->nx == 0.0f && comp->ny == 1.0f &&
              comp->tx == 0.0f && comp->ty == 0.0f)) {
            continue;
        }
        if (!(comp->tint[0] == 1.0f && comp->tint[1] == 1.0f && comp->tint[2] == 1.0f &&
              comp->alpha == 1.0f && comp->premul == 0u && comp->blend < 7u)) {
            continue;
        }
        const SceneTargetPlan *src = &plan->targets[cmd->target];
        if (src->w != canvas_w || src->h != canvas_h || src->format != canvas_format) {
            continue;
        }
        if (sr_cmd_reads_target(plan, cmd, 0u)) {
            continue;
        }
        int safe = 1;
        for (uint32_t k = ci + 2u; k < plan->command_count; k++) {
            const SceneCommandPlan *later = &plan->commands[k];
            if (sr_cmd_reads_target(plan, later, cmd->target)) {
                safe = 0;
                break;
            }
            if (sr_cmd_writes_target(later, cmd->target)) {
                break;
            }
        }
        if (!safe) {
            continue;
        }
        r->cmd_fused[ci] = 1u;
        r->cmd_fused_blend[ci] = comp->blend;
        r->cmd_skip[ci + 1u] = 1u;
    }
}

static int sr_render_open(SceneRender *r, const uint8_t *plan_bytes, size_t plan_len,
                          int allow_warp, uint8_t *err, size_t cap) {
    memset(r, 0, sizeof(*r));
    if (!sr_parse_plan(plan_bytes, plan_len, &r->plan, err, cap)) {
        return 0;
    }
    sr_plan_fusions(r);
    if (!sr_load_compiler()) {
        fb_err_set(err, cap, g_compiler_error);
        return 0;
    }
    D3D_FEATURE_LEVEL levels[2] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0 };
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   levels, 2, D3D11_SDK_VERSION, &r->dev, NULL, &r->ctx);
    if ((FAILED(hr) || !r->dev || !r->ctx) && allow_warp) {
        SCENE_REL(r->ctx);
        SCENE_REL(r->dev);
        hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_WARP, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                               levels, 2, D3D11_SDK_VERSION, &r->dev, NULL, &r->ctx);
    }
    if (FAILED(hr) || !r->dev || !r->ctx) {
        fb_err_set_hresult(err, cap, "D3D11CreateDevice", hr);
        sr_render_close(r);
        return 0;
    }

    static const uint8_t white_px[4] = { 255, 255, 255, 255 };
    r->white = sr_make_srv_rgba(r->dev, 1u, 1u, white_px);
    if (!r->white) {
        fb_err_set(err, cap, "could not create the default white texture");
        sr_render_close(r);
        return 0;
    }
    if (!sr_make_samplers(r, err, cap)) {
        sr_render_close(r);
        return 0;
    }

    // Render targets (0 is the scene canvas; the rest are shared scratch / FBOs).
    for (uint32_t ti = 0; ti < r->plan.target_count; ti++) {
        r->target_count = (int)ti + 1;
        if (!sr_make_target(r, &r->targets[ti], r->plan.targets[ti].w, r->plan.targets[ti].h,
                            r->plan.targets[ti].format, err, cap)) {
            sr_render_close(r);
            return 0;
        }
    }

    // Static textures are uploaded once for the whole scene.
    for (uint32_t ti = 0; ti < r->plan.texture_count; ti++) {
        if (!allow_warp && scene_stop_requested()) {
            fb_err_set(err, cap, "scene renderer was stopped while loading textures");
            sr_render_close(r);
            return 0;
        }
        r->static_count = (int)ti + 1;
        r->static_srvs[ti] = sr_make_srv_rgba(r->dev, r->plan.textures[ti].w, r->plan.textures[ti].h,
                                              r->plan.textures[ti].rgba);
        if (!r->static_srvs[ti]) {
            char msg[160];
            snprintf(msg, sizeof(msg), "could not upload scene texture %u", ti);
            fb_err_set(err, cap, msg);
            sr_render_close(r);
            return 0;
        }
    }

    // Compile each pass's two stages. A failed effect group (group >= 1) is skipped as a
    // pass-through so the rest of the scene still draws; a failed base pass (group 0) is fatal.
    for (uint32_t pi = 0; pi < r->plan.pass_count; pi++) {
        if (!allow_warp && scene_stop_requested()) {
            fb_err_set(err, cap, "scene renderer was stopped while loading passes");
            sr_render_close(r);
            return 0;
        }
        const ScenePassPlan *pp = &r->plan.passes[pi];
        SceneCompiledPass *cp = &r->passes[pi];
        r->pass_count = (int)pi + 1;
        if (pp->group != 0u && r->failed_groups[pp->group]) {
            continue;
        }
        char lerr[512];
        lerr[0] = 0;
        uint8_t *ebuf = pp->group == 0u ? err : (uint8_t *)lerr;
        size_t ecap = pp->group == 0u ? cap : sizeof(lerr);
        char name[64];
        snprintf(name, sizeof(name), "pass %u vertex", pi);
        int okpass = sr_stage_build(r, &cp->vs, 1, pp->vs, pp->vs_len, name, pp, &cp->layout, ebuf, ecap);
        if (okpass) {
            snprintf(name, sizeof(name), "pass %u pixel", pi);
            okpass = sr_stage_build(r, &cp->ps, 0, pp->ps, pp->ps_len, name, pp, NULL, ebuf, ecap);
        }
        if (!okpass) {
            if (pp->group == 0u) {
                sr_render_close(r);
                return 0;
            }
            r->failed_groups[pp->group] = 1;
            r->skipped_groups++;
            sr_pass_close(cp);
            continue;
        }
    }

    // Composite pipeline: cheap 2D transform + tint + hardware blend.
    ID3DBlob *cvcode = NULL;
    ID3DBlob *cpcode = NULL;
    if (!sr_compile_stage(SR_COMP_VS, (uint32_t)strlen(SR_COMP_VS), "composite", "vs_5_0", &cvcode, err, cap)) {
        sr_render_close(r);
        return 0;
    }
    if (!sr_compile_stage(SR_COMP_PS, (uint32_t)strlen(SR_COMP_PS), "composite", "ps_5_0", &cpcode, err, cap)) {
        cvcode->lpVtbl->Release(cvcode);
        sr_render_close(r);
        return 0;
    }
    const void *cvb = cvcode->lpVtbl->GetBufferPointer(cvcode);
    SIZE_T cvlen = cvcode->lpVtbl->GetBufferSize(cvcode);
    const void *cpb = cpcode->lpVtbl->GetBufferPointer(cpcode);
    SIZE_T cplen = cpcode->lpVtbl->GetBufferSize(cpcode);
    hr = r->dev->lpVtbl->CreateVertexShader(r->dev, cvb, cvlen, NULL, &r->comp_vs);
    if (SUCCEEDED(hr)) {
        hr = r->dev->lpVtbl->CreatePixelShader(r->dev, cpb, cplen, NULL, &r->comp_ps);
    }
    if (SUCCEEDED(hr)) {
        D3D11_INPUT_ELEMENT_DESC elems[2];
        memset(elems, 0, sizeof(elems));
        elems[0].SemanticName = "POSITION";
        elems[0].Format = DXGI_FORMAT_R32G32B32_FLOAT;
        elems[0].AlignedByteOffset = 0;
        elems[1].SemanticName = "TEXCOORD";
        elems[1].Format = DXGI_FORMAT_R32G32_FLOAT;
        elems[1].AlignedByteOffset = 12;
        hr = r->dev->lpVtbl->CreateInputLayout(r->dev, elems, 2, cvb, cvlen, &r->comp_layout);
    }
    cvcode->lpVtbl->Release(cvcode);
    cpcode->lpVtbl->Release(cpcode);
    if (FAILED(hr) || !r->comp_vs || !r->comp_ps || !r->comp_layout) {
        fb_err_set_hresult(err, cap, "composite shader setup", hr);
        sr_render_close(r);
        return 0;
    }
    // Immutable constant buffer per composite command (no per-frame uploads).
    for (uint32_t ci = 0; ci < r->plan.command_count; ci++) {
        const SceneCommandPlan *cmd = &r->plan.commands[ci];
        if (cmd->kind != 2u) {
            continue;
        }
        float data[20];
        memset(data, 0, sizeof(data));
        data[0] = cmd->mx;
        data[1] = cmd->my;
        data[4] = cmd->nx;
        data[5] = cmd->ny;
        data[8] = cmd->tx;
        data[9] = cmd->ty;
        data[12] = cmd->tint[0];
        data[13] = cmd->tint[1];
        data[14] = cmd->tint[2];
        data[15] = cmd->alpha;
        data[16] = (float)cmd->premul;
        D3D11_BUFFER_DESC cbd;
        memset(&cbd, 0, sizeof(cbd));
        cbd.ByteWidth = sizeof(data);
        cbd.Usage = D3D11_USAGE_IMMUTABLE;
        cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        D3D11_SUBRESOURCE_DATA cinit;
        memset(&cinit, 0, sizeof(cinit));
        cinit.pSysMem = data;
        hr = r->dev->lpVtbl->CreateBuffer(r->dev, &cbd, &cinit, &r->comp_cbs[ci]);
        if (FAILED(hr) || !r->comp_cbs[ci]) {
            fb_err_set_hresult(err, cap, "CreateBuffer(composite)", hr);
            sr_render_close(r);
            return 0;
        }
    }

    // Final cover-fit blit shader.
    ID3DBlob *vcode = NULL;
    ID3DBlob *pcode = NULL;
    if (!sr_compile_stage(SR_BLIT_VS, (uint32_t)strlen(SR_BLIT_VS), "blit", "vs_5_0", &vcode, err, cap)) {
        sr_render_close(r);
        return 0;
    }
    if (!sr_compile_stage(SR_BLIT_PS, (uint32_t)strlen(SR_BLIT_PS), "blit", "ps_5_0", &pcode, err, cap)) {
        vcode->lpVtbl->Release(vcode);
        sr_render_close(r);
        return 0;
    }
    const void *vb = vcode->lpVtbl->GetBufferPointer(vcode);
    SIZE_T vlen = vcode->lpVtbl->GetBufferSize(vcode);
    const void *pb_bytes = pcode->lpVtbl->GetBufferPointer(pcode);
    SIZE_T plen = pcode->lpVtbl->GetBufferSize(pcode);
    hr = r->dev->lpVtbl->CreateVertexShader(r->dev, vb, vlen, NULL, &r->blit_vs);
    if (SUCCEEDED(hr)) {
        hr = r->dev->lpVtbl->CreatePixelShader(r->dev, pb_bytes, plen, NULL, &r->blit_ps);
    }
    if (SUCCEEDED(hr)) {
        D3D11_INPUT_ELEMENT_DESC elems[2];
        memset(elems, 0, sizeof(elems));
        elems[0].SemanticName = "POSITION";
        elems[0].Format = DXGI_FORMAT_R32G32B32_FLOAT;
        elems[0].AlignedByteOffset = 0;
        elems[1].SemanticName = "TEXCOORD";
        elems[1].Format = DXGI_FORMAT_R32G32_FLOAT;
        elems[1].AlignedByteOffset = 12;
        hr = r->dev->lpVtbl->CreateInputLayout(r->dev, elems, 2, vb, vlen, &r->blit_layout);
    }
    vcode->lpVtbl->Release(vcode);
    pcode->lpVtbl->Release(pcode);
    if (FAILED(hr) || !r->blit_vs || !r->blit_ps || !r->blit_layout) {
        fb_err_set_hresult(err, cap, "blit shader setup", hr);
        sr_render_close(r);
        return 0;
    }
    return 1;
}

// ---------------------------------------------------------------------------
// Command execution
// ---------------------------------------------------------------------------

static void sr_clear_srvs(SceneRender *r) {
    ID3D11ShaderResourceView *nulls[16];
    memset(nulls, 0, sizeof(nulls));
    r->ctx->lpVtbl->PSSetShaderResources(r->ctx, 0, 16, nulls);
    r->ctx->lpVtbl->VSSetShaderResources(r->ctx, 0, 16, nulls);
}

static void sr_stage_bind(SceneRender *r, SceneStage *st, const ScenePassPlan *pp,
                          int is_vertex, double time) {
    if (st->cb && !st->cb_static) {
        sr_stage_update_cb(r, st, pp, time);
    }
    for (int i = 0; i < st->bind_count; i++) {
        SceneBind *b = &st->binds[i];
        if (b->is_sampler) {
            ID3D11SamplerState *samp = r->samplers[0];
            for (int ti = 0; ti < st->bind_count; ti++) {
                const SceneBind *tb = &st->binds[ti];
                if (tb->is_sampler || tb->texture_index >= pp->texture_count) {
                    continue;
                }
                const SceneTexPlan *tp = &pp->textures[tb->texture_index];
                if (tp->slot == b->bind_point && tp->sampler < 4u) {
                    samp = r->samplers[tp->sampler];
                    break;
                }
            }
            if (is_vertex) {
                r->ctx->lpVtbl->VSSetSamplers(r->ctx, b->bind_point, 1, &samp);
            } else {
                r->ctx->lpVtbl->PSSetSamplers(r->ctx, b->bind_point, 1, &samp);
            }
            continue;
        }
        ID3D11ShaderResourceView *srv = NULL;
        if (b->texture_index < pp->texture_count) {
            const SceneTexPlan *tp = &pp->textures[b->texture_index];
            if (tp->kind == 0u && tp->index < r->plan.texture_count) {
                srv = r->static_srvs[tp->index];
            } else if (tp->kind == 1u && tp->index < r->plan.target_count) {
                srv = r->targets[tp->index].srv;
            } else if (tp->kind == 2u) {
                srv = r->white;
            }
        }
        if (!srv) {
            continue;
        }
        if (is_vertex) {
            r->ctx->lpVtbl->VSSetShaderResources(r->ctx, b->bind_point, 1, &srv);
        } else {
            r->ctx->lpVtbl->PSSetShaderResources(r->ctx, b->bind_point, 1, &srv);
        }
    }
    if (st->cb) {
        if (is_vertex) {
            r->ctx->lpVtbl->VSSetConstantBuffers(r->ctx, 0, 1, &st->cb);
        } else {
            r->ctx->lpVtbl->PSSetConstantBuffers(r->ctx, 0, 1, &st->cb);
        }
    }
    if (is_vertex) {
        r->ctx->lpVtbl->VSSetShader(r->ctx, st->vs, NULL, 0);
    } else {
        r->ctx->lpVtbl->PSSetShader(r->ctx, st->ps, NULL, 0);
    }
}

static void sr_draw_pass(SceneRender *r, const SceneCommandPlan *cmd, double time,
                         uint32_t target_idx, uint32_t blend_idx) {
    const ScenePassPlan *pp = &r->plan.passes[cmd->pass];
    SceneCompiledPass *cp = &r->passes[cmd->pass];
    SceneTarget *tgt = &r->targets[target_idx];
    sr_clear_srvs(r);
    r->ctx->lpVtbl->OMSetRenderTargets(r->ctx, 1, &tgt->rtv, NULL);
    r->ctx->lpVtbl->OMSetBlendState(r->ctx, r->blends[blend_idx], NULL, 0xFFFFFFFFu);
    D3D11_VIEWPORT vp;
    memset(&vp, 0, sizeof(vp));
    vp.Width = (float)tgt->w;
    vp.Height = (float)tgt->h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    r->ctx->lpVtbl->RSSetViewports(r->ctx, 1, &vp);
    r->ctx->lpVtbl->RSSetState(r->ctx, r->raster);
    r->ctx->lpVtbl->IASetInputLayout(r->ctx, cp->layout);
    r->ctx->lpVtbl->IASetPrimitiveTopology(r->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    UINT stride = (UINT)sizeof(SR_QUAD[0]);
    UINT offset = 0;
    r->ctx->lpVtbl->IASetVertexBuffers(r->ctx, 0, 1, &r->quad, &stride, &offset);
    sr_stage_bind(r, &cp->vs, pp, 1, time);
    sr_stage_bind(r, &cp->ps, pp, 0, time);
    r->ctx->lpVtbl->Draw(r->ctx, 4, 0);
}

static void sr_copy_targets(SceneRender *r, uint32_t src_idx, uint32_t dst_idx) {
    SceneTarget *src = &r->targets[src_idx];
    SceneTarget *dst = &r->targets[dst_idx];
    sr_clear_srvs(r);
    r->ctx->lpVtbl->OMSetRenderTargets(r->ctx, 0, NULL, NULL);
    r->ctx->lpVtbl->CopyResource(r->ctx, (ID3D11Resource *)dst->tex, (ID3D11Resource *)src->tex);
}

static void sr_draw_move(SceneRender *r, const SceneCommandPlan *cmd) {
    sr_copy_targets(r, cmd->source, cmd->target);
}

static void sr_draw_composite(SceneRender *r, const SceneCommandPlan *cmd, int ci) {
    SceneTarget *src = &r->targets[cmd->source];
    SceneTarget *dst = &r->targets[cmd->target];
    sr_clear_srvs(r);
    r->ctx->lpVtbl->OMSetRenderTargets(r->ctx, 1, &dst->rtv, NULL);
    r->ctx->lpVtbl->OMSetBlendState(r->ctx, r->blends[cmd->blend], NULL, 0xFFFFFFFFu);
    D3D11_VIEWPORT vp;
    memset(&vp, 0, sizeof(vp));
    vp.Width = (float)dst->w;
    vp.Height = (float)dst->h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    r->ctx->lpVtbl->RSSetViewports(r->ctx, 1, &vp);
    r->ctx->lpVtbl->RSSetState(r->ctx, r->raster);
    r->ctx->lpVtbl->IASetInputLayout(r->ctx, r->comp_layout);
    r->ctx->lpVtbl->IASetPrimitiveTopology(r->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    UINT stride = (UINT)sizeof(SR_QUAD[0]);
    UINT offset = 0;
    r->ctx->lpVtbl->IASetVertexBuffers(r->ctx, 0, 1, &r->quad, &stride, &offset);
    r->ctx->lpVtbl->VSSetConstantBuffers(r->ctx, 0, 1, &r->comp_cbs[ci]);
    r->ctx->lpVtbl->PSSetConstantBuffers(r->ctx, 0, 1, &r->comp_cbs[ci]);
    r->ctx->lpVtbl->VSSetShader(r->ctx, r->comp_vs, NULL, 0);
    r->ctx->lpVtbl->PSSetShader(r->ctx, r->comp_ps, NULL, 0);
    r->ctx->lpVtbl->PSSetShaderResources(r->ctx, 0, 1, &src->srv);
    r->ctx->lpVtbl->PSSetSamplers(r->ctx, 0, 1, &r->samplers[1]);
    r->ctx->lpVtbl->Draw(r->ctx, 4, 0);
}

static int sr_draw_chain(SceneRender *r, double time) {
    sr_clear_srvs(r);
    r->ctx->lpVtbl->ClearRenderTargetView(r->ctx, r->targets[0].rtv, r->plan.clear);
    const int first_frame = r->frames_drawn == 0;
    r->frames_drawn = 1;
    int copied[SCENE_MAX_GROUPS];
    memset(copied, 0, sizeof(copied));
    int skip_next_comp = 0;
    for (uint32_t ci = 0; ci < r->plan.command_count; ci++) {
        const SceneCommandPlan *cmd = &r->plan.commands[ci];
        if (r->cmd_skip[ci]) {
            if (skip_next_comp) {
                skip_next_comp = 0;
                continue;
            }
        }
        skip_next_comp = 0;
        if (cmd->kind == 2u) {
            sr_draw_composite(r, cmd, (int)ci);
            continue;
        }
        if (cmd->group != 0u && cmd->group < r->plan.group_count &&
            r->failed_groups[cmd->group]) {
            if (!copied[cmd->group]) {
                copied[cmd->group] = 1;
                const SceneGroupPlan *g = &r->plan.groups[cmd->group];
                if (g->input != g->output) {
                    sr_copy_targets(r, g->input, g->output);
                }
            }
            continue;
        }
        if (cmd->kind == 0u) {
            if (r->cmd_fused[ci]) {
                sr_draw_pass(r, cmd, time, 0u, r->cmd_fused_blend[ci]);
                skip_next_comp = 1;
            } else {
                sr_draw_pass(r, cmd, time, cmd->target, 6u);
            }
        } else if (cmd->kind == 1u) {
            sr_draw_move(r, cmd);
        } else if (cmd->kind == 3u) {
            if (first_frame) {
                sr_draw_move(r, cmd);
            }
        }
    }
    HRESULT hr = r->dev->lpVtbl->GetDeviceRemovedReason(r->dev);
    return FAILED(hr) && (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DEVICE_HUNG)
               ? 0
               : 1;
}

// ---------------------------------------------------------------------------
// Monitor outputs: composition swapchain per target
// ---------------------------------------------------------------------------

typedef struct SceneOutput {
    int active;
    uint64_t id;
    HWND hwnd;
    uint32_t out_w;
    uint32_t out_h;
    int present;
    double retry_at;
    IDXGISwapChain1 *sc;
    ID3D11Texture2D *back;
    ID3D11RenderTargetView *rtv;
    FbDCompDevice *dcomp;
    FbDCompTarget *target;
    FbDCompVisual *visual;
    ID3D11Buffer *blit_cb;
    uint64_t frames;
} SceneOutput;

static void sr_output_close(SceneOutput *o) {
    if (o->target && o->visual) {
        (void)o->visual->lpVtbl->SetContent(o->visual, NULL);
        (void)o->target->lpVtbl->SetRoot(o->target, NULL);
        if (o->dcomp) {
            (void)o->dcomp->lpVtbl->Commit(o->dcomp);
        }
    }
    SCENE_REL(o->blit_cb);
    SCENE_REL(o->rtv);
    SCENE_REL(o->back);
    SCENE_REL(o->sc);
    SCENE_REL(o->visual);
    SCENE_REL(o->target);
    SCENE_REL(o->dcomp);
    memset(o, 0, sizeof(*o));
}

static int sr_output_open(SceneRender *r, SceneOutput *o, const FbMfTargetSpec *spec,
                          uint8_t *err, size_t cap) {
    memset(o, 0, sizeof(*o));
    o->active = 1;
    o->id = spec->id;
    o->hwnd = spec->hwnd;
    o->out_w = spec->width;
    o->out_h = spec->height;
    o->present = spec->present ? 1 : 0;
    if (!spec->hwnd || spec->width == 0u || spec->height == 0u) {
        fb_err_set(err, cap, "invalid monitor target dimensions or window");
        return 0;
    }
    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory2 *factory = NULL;
    HRESULT hr = r->dev->lpVtbl->QueryInterface(r->dev, &FB_IID_IDXGIDevice, (void **)&dxgi_dev);
    if (FAILED(hr) || !dxgi_dev) {
        fb_err_set_hresult(err, cap, "ID3D11Device::QueryInterface(IDXGIDevice)", hr);
        goto fail;
    }
    hr = dxgi_dev->lpVtbl->GetAdapter(dxgi_dev, &adapter);
    if (FAILED(hr) || !adapter) {
        fb_err_set_hresult(err, cap, "IDXGIDevice::GetAdapter", hr);
        goto fail;
    }
    hr = adapter->lpVtbl->GetParent(adapter, &FB_IID_IDXGIFactory2, (void **)&factory);
    if (FAILED(hr) || !factory) {
        fb_err_set_hresult(err, cap, "IDXGIAdapter::GetParent(IDXGIFactory2)", hr);
        goto fail;
    }
    DXGI_SWAP_CHAIN_DESC1 desc;
    memset(&desc, 0, sizeof(desc));
    desc.Width = o->out_w;
    desc.Height = o->out_h;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.SampleDesc.Count = 1;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    hr = factory->lpVtbl->CreateSwapChainForComposition(factory, (IUnknown *)r->dev, &desc, NULL, &o->sc);
    if (FAILED(hr)) {
        desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
        hr = factory->lpVtbl->CreateSwapChainForComposition(factory, (IUnknown *)r->dev, &desc, NULL, &o->sc);
    }
    if (FAILED(hr) || !o->sc) {
        fb_err_set_hresult(err, cap, "IDXGIFactory2::CreateSwapChainForComposition", hr);
        goto fail;
    }
    hr = DCompositionCreateDevice2(NULL, &FB_IID_IDCompositionDesktopDevice, (void **)&o->dcomp);
    if (FAILED(hr) || !o->dcomp) {
        fb_err_set_hresult(err, cap, "DCompositionCreateDevice2", hr);
        goto fail;
    }
    hr = o->dcomp->lpVtbl->CreateTargetForHwnd(o->dcomp, o->hwnd, TRUE, &o->target);
    if (FAILED(hr) || !o->target) {
        fb_err_set_hresult(err, cap, "IDCompositionDesktopDevice::CreateTargetForHwnd", hr);
        goto fail;
    }
    hr = o->dcomp->lpVtbl->CreateVisual(o->dcomp, &o->visual);
    if (FAILED(hr) || !o->visual) {
        fb_err_set_hresult(err, cap, "IDCompositionDevice2::CreateVisual", hr);
        goto fail;
    }
    hr = o->visual->lpVtbl->SetContent(o->visual, (IUnknown *)o->sc);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, cap, "IDCompositionVisual::SetContent", hr);
        goto fail;
    }
    hr = o->target->lpVtbl->SetRoot(o->target, o->visual);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, cap, "IDCompositionTarget::SetRoot", hr);
        goto fail;
    }
    hr = o->dcomp->lpVtbl->Commit(o->dcomp);
    if (FAILED(hr)) {
        fb_err_set_hresult(err, cap, "IDCompositionDevice2::Commit", hr);
        goto fail;
    }
    hr = o->sc->lpVtbl->GetBuffer(o->sc, 0, &FB_IID_ID3D11Texture2D, (void **)&o->back);
    if (FAILED(hr) || !o->back) {
        fb_err_set_hresult(err, cap, "IDXGISwapChain1::GetBuffer", hr);
        goto fail;
    }
    hr = r->dev->lpVtbl->CreateRenderTargetView(r->dev, (ID3D11Resource *)o->back, NULL, &o->rtv);
    if (FAILED(hr) || !o->rtv) {
        fb_err_set_hresult(err, cap, "CreateRenderTargetView(back buffer)", hr);
        goto fail;
    }
    // Same cover fit as video: crop the scene to the monitor aspect, centered.
    uint64_t crop[4] = { 0, 0, 0, 0 };
    if (!frame_blood_cover_crop((uint64_t)r->plan.width, (uint64_t)r->plan.height,
                                (uint64_t)o->out_w, (uint64_t)o->out_h,
                                (uint64_t)(uintptr_t)crop) ||
        crop[2] == 0 || crop[3] == 0) {
        fb_err_set(err, cap, "cover crop rectangle calculation failed");
        goto fail;
    }
    float sw = (float)r->plan.width;
    float sh = (float)r->plan.height;
    float uv[4];
    uv[0] = (float)crop[2] / sw;
    uv[1] = (float)crop[3] / sh;
    uv[2] = (float)crop[0] / sw;
    uv[3] = (float)crop[1] / sh;
    D3D11_BUFFER_DESC cbd;
    memset(&cbd, 0, sizeof(cbd));
    cbd.ByteWidth = 16u;
    cbd.Usage = D3D11_USAGE_IMMUTABLE;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    D3D11_SUBRESOURCE_DATA cinit;
    memset(&cinit, 0, sizeof(cinit));
    cinit.pSysMem = uv;
    hr = r->dev->lpVtbl->CreateBuffer(r->dev, &cbd, &cinit, &o->blit_cb);
    if (FAILED(hr) || !o->blit_cb) {
        fb_err_set_hresult(err, cap, "CreateBuffer(blit)", hr);
        goto fail;
    }
    SCENE_REL(factory);
    SCENE_REL(adapter);
    SCENE_REL(dxgi_dev);
    return 1;

fail:
    SCENE_REL(factory);
    SCENE_REL(adapter);
    SCENE_REL(dxgi_dev);
    sr_output_close(o);
    return 0;
}

// Returns 1 presented, 0 output failed (dropped), -1 device lost.
static int sr_present_output(SceneRender *r, SceneOutput *o) {
    ID3D11ShaderResourceView *srv = r->targets[0].srv;
    ID3D11RenderTargetView *target = o->rtv;
    sr_clear_srvs(r);
    r->ctx->lpVtbl->OMSetRenderTargets(r->ctx, 1, &target, NULL);
    r->ctx->lpVtbl->OMSetBlendState(r->ctx, r->blends[6], NULL, 0xFFFFFFFFu);
    D3D11_VIEWPORT vp;
    memset(&vp, 0, sizeof(vp));
    vp.Width = (float)o->out_w;
    vp.Height = (float)o->out_h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    r->ctx->lpVtbl->RSSetViewports(r->ctx, 1, &vp);
    r->ctx->lpVtbl->RSSetState(r->ctx, r->raster);
    r->ctx->lpVtbl->IASetInputLayout(r->ctx, r->blit_layout);
    r->ctx->lpVtbl->IASetPrimitiveTopology(r->ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    UINT stride = (UINT)sizeof(SR_QUAD[0]);
    UINT offset = 0;
    r->ctx->lpVtbl->IASetVertexBuffers(r->ctx, 0, 1, &r->quad, &stride, &offset);
    r->ctx->lpVtbl->VSSetConstantBuffers(r->ctx, 0, 1, &o->blit_cb);
    r->ctx->lpVtbl->VSSetShader(r->ctx, r->blit_vs, NULL, 0);
    r->ctx->lpVtbl->PSSetShader(r->ctx, r->blit_ps, NULL, 0);
    r->ctx->lpVtbl->PSSetShaderResources(r->ctx, 0, 1, &srv);
    r->ctx->lpVtbl->PSSetSamplers(r->ctx, 0, 1, &r->samplers[1]);
    r->ctx->lpVtbl->Draw(r->ctx, 4, 0);
    HRESULT hr = o->sc->lpVtbl->Present(o->sc, 0, 0);
    if (FAILED(hr)) {
        if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
            return -1;
        }
        hr = r->dev->lpVtbl->GetDeviceRemovedReason(r->dev);
        if (FAILED(hr) && (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET)) {
            return -1;
        }
        return 0;
    }
    o->frames++;
    return 1;
}


// ---------------------------------------------------------------------------
// Playback worker (mirrors mf.c's thread, pause, release and target lifecycle)
// ---------------------------------------------------------------------------

typedef struct SceneTargetFailure {
    uint64_t id;
    HWND hwnd;
    uint32_t width;
    uint32_t height;
    uint32_t count;
} SceneTargetFailure;

typedef struct ScenePlayback {
    SceneRender render;
    SceneOutput outputs[FB_MAX_TARGETS];
    int output_count;
    SceneTargetFailure failures[FB_MAX_TARGETS];
    int failure_count;
} ScenePlayback;

typedef struct FbSceneState {
    SRWLOCK lock;
    HANDLE thread;
    DWORD ui_thread;
    HANDLE stop_event;
    HANDLE wake_event;
    HANDLE plan_file;
    volatile LONG stop_req;
    volatile LONG paused;
    volatile LONG release_req;
    uint8_t error[256];
    int error_runtime;
    uint32_t generation;
    uint32_t next_generation;
    double saved_time;
    FbMfTargetSpec target_specs[FB_MAX_TARGETS];
    int target_count;
    uint32_t target_epoch;
    uint32_t applied_epoch;
    int running;
} FbSceneState;

static FbSceneState g_scene;

enum {
    SCENE_PLAY_STOP = 0,
    SCENE_PLAY_RELEASE = 1,
    SCENE_PLAY_LOST = 2,
    SCENE_PLAY_FATAL = 3,
    SCENE_PLAY_SYNC = 4,
};

enum {
    SCENE_EXIT_STOP = 0,
    SCENE_EXIT_RELEASED = 1,
    SCENE_EXIT_START_FAILED = 2,
    SCENE_EXIT_ERROR = 3,
};

static double scene_now_sec(void) {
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

static int scene_stop_requested(void) {
    return InterlockedCompareExchange(&g_scene.stop_req, 0, 0) != 0;
}

static int scene_pause_requested(void) {
    return InterlockedCompareExchange(&g_scene.paused, 0, 0) != 0;
}

static int scene_release_requested(void) {
    return InterlockedCompareExchange(&g_scene.release_req, 0, 0) != 0;
}

static void scene_post_event(UINT event_code, uint32_t generation) {
    DWORD tid = 0;
    AcquireSRWLockShared(&g_scene.lock);
    tid = g_scene.ui_thread;
    ReleaseSRWLockShared(&g_scene.lock);
    if (tid != 0) {
        (void)PostThreadMessageW(tid, FB_WM_VIDEO_EVENT, (WPARAM)event_code, (LPARAM)(uintptr_t)generation);
    }
}

static void scene_publish_error(const uint8_t *text, int runtime) {
    AcquireSRWLockExclusive(&g_scene.lock);
    size_t i = 0;
    if (text) {
        while (text[i] != 0 && i + 1 < sizeof(g_scene.error)) {
            g_scene.error[i] = text[i];
            i++;
        }
    }
    g_scene.error[i] = 0;
    g_scene.error_runtime = runtime;
    ReleaseSRWLockExclusive(&g_scene.lock);
}

static void scene_playback_close(ScenePlayback *pb) {
    for (int i = 0; i < pb->output_count; i++) {
        sr_output_close(&pb->outputs[i]);
    }
    pb->output_count = 0;
    sr_render_close(&pb->render);
}

static int scene_targets_pending(uint32_t applied_epoch) {
    int pending = 0;
    AcquireSRWLockShared(&g_scene.lock);
    pending = g_scene.target_epoch != applied_epoch ? 1 : 0;
    ReleaseSRWLockShared(&g_scene.lock);
    return pending;
}

static void scene_snapshot_targets(FbMfTargetSpec *specs, int *count, uint32_t *epoch) {
    AcquireSRWLockShared(&g_scene.lock);
    *count = g_scene.target_count;
    *epoch = g_scene.target_epoch;
    for (int i = 0; i < *count && i < FB_MAX_TARGETS; i++) {
        specs[i] = g_scene.target_specs[i];
    }
    ReleaseSRWLockShared(&g_scene.lock);
}

static SceneTargetFailure *scene_failure_find(ScenePlayback *pb, uint64_t id) {
    for (int i = 0; i < pb->failure_count; i++) {
        if (pb->failures[i].id == id) {
            return &pb->failures[i];
        }
    }
    return NULL;
}

static uint32_t scene_failure_record(ScenePlayback *pb, uint64_t id, HWND hwnd, uint32_t width, uint32_t height) {
    SceneTargetFailure *f = scene_failure_find(pb, id);
    if (!f) {
        if (pb->failure_count >= FB_MAX_TARGETS) {
            return SCENE_TARGET_RETRY_MAX + 1u;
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

static int scene_failure_blocked(ScenePlayback *pb, const FbMfTargetSpec *spec) {
    SceneTargetFailure *f = scene_failure_find(pb, spec->id);
    if (!f) {
        return 0;
    }
    if (f->hwnd != spec->hwnd || f->width != spec->width || f->height != spec->height) {
        return 0;
    }
    return f->count > SCENE_TARGET_RETRY_MAX ? 1 : 0;
}

static void scene_failure_reset(ScenePlayback *pb, uint64_t id) {
    SceneTargetFailure *f = scene_failure_find(pb, id);
    if (f) {
        f->count = 0;
    }
}

static int scene_reconcile_outputs(ScenePlayback *pb, uint32_t *applied_epoch,
                                   uint8_t *err, size_t cap, uint32_t generation) {
    FbMfTargetSpec specs[FB_MAX_TARGETS];
    int count = 0;
    uint32_t epoch = 0;
    scene_snapshot_targets(specs, &count, &epoch);
    if (epoch == *applied_epoch) {
        return 1;
    }
    if (count <= 0 || count > FB_MAX_TARGETS) {
        fb_err_set(err, cap, "no monitor targets to update");
        return 0;
    }
    SceneOutput next[FB_MAX_TARGETS];
    memset(next, 0, sizeof(next));
    int next_count = 0;
    int used[FB_MAX_TARGETS];
    memset(used, 0, sizeof(used));
    int had_failure = 0;
    for (int i = 0; i < count; i++) {
        int match = -1;
        for (int j = 0; j < pb->output_count; j++) {
            SceneOutput *o = &pb->outputs[j];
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
        for (int j = 0; j < pb->output_count; j++) {
            SceneOutput *o = &pb->outputs[j];
            if (!used[j] && o->active && o->id == specs[i].id) {
                sr_output_close(o);
                used[j] = 1;
                break;
            }
        }
        if (scene_failure_blocked(pb, &specs[i])) {
            continue;
        }
        if (!sr_output_open(&pb->render, &next[next_count], &specs[i], err, cap)) {
            scene_failure_record(pb, specs[i].id, specs[i].hwnd, specs[i].width, specs[i].height);
            had_failure = 1;
            continue;
        }
        scene_failure_reset(pb, specs[i].id);
        next_count++;
    }
    for (int j = 0; j < pb->output_count; j++) {
        if (!used[j]) {
            sr_output_close(&pb->outputs[j]);
        }
    }
    memset(pb->outputs, 0, sizeof(pb->outputs));
    for (int i = 0; i < next_count; i++) {
        pb->outputs[i] = next[i];
    }
    pb->output_count = next_count;
    *applied_epoch = epoch;
    AcquireSRWLockExclusive(&g_scene.lock);
    g_scene.applied_epoch = epoch;
    ReleaseSRWLockExclusive(&g_scene.lock);
    if (had_failure) {
        scene_post_event(FB_VIDEO_EVENT_TARGET_CHECK, generation);
    }
    scene_post_event(FB_VIDEO_EVENT_TARGETS, generation);
    return 1;
}

static int scene_wait_while_paused(uint32_t applied_epoch) {
    for (;;) {
        if (scene_stop_requested()) {
            return SCENE_PLAY_STOP;
        }
        if (scene_release_requested()) {
            return SCENE_PLAY_RELEASE;
        }
        if (scene_targets_pending(applied_epoch)) {
            return SCENE_PLAY_SYNC;
        }
        if (!scene_pause_requested()) {
            return SCENE_PLAY_FATAL; // resumed
        }
        HANDLE waits[2];
        waits[0] = g_scene.stop_event;
        waits[1] = g_scene.wake_event;
        if (!waits[0] || !waits[1]) {
            Sleep(10);
            continue;
        }
        (void)WaitForMultipleObjects(2, waits, FALSE, INFINITE);
    }
}

static int scene_mark_ready(uint32_t generation) {
    AcquireSRWLockExclusive(&g_scene.lock);
    int was = g_scene.running;
    g_scene.running = 2; // running and ready
    ReleaseSRWLockExclusive(&g_scene.lock);
    (void)was;
    scene_post_event(FB_VIDEO_EVENT_READY, generation);
    return 1;
}

static int scene_open_all(ScenePlayback *pb, const uint8_t *plan, size_t plan_len,
                          const FbMfTargetSpec *specs, int spec_count,
                          uint8_t *err, size_t cap) {
    memset(pb, 0, sizeof(*pb));
    if (spec_count <= 0 || spec_count > FB_MAX_TARGETS) {
        fb_err_set(err, cap, "invalid monitor target count");
        return 0;
    }
    if (!sr_render_open(&pb->render, plan, plan_len, 0, err, cap)) {
        return 0;
    }
    for (int i = 0; i < spec_count; i++) {
        if (!sr_output_open(&pb->render, &pb->outputs[pb->output_count], &specs[i], err, cap)) {
            scene_failure_record(pb, specs[i].id, specs[i].hwnd, specs[i].width, specs[i].height);
            continue;
        }
        pb->output_count++;
    }
    return 1;
}

static void scene_trim_working_set(void) {
    (void)SetProcessWorkingSetSize(GetCurrentProcess(), (SIZE_T)-1, (SIZE_T)-1);
}

static int scene_play(ScenePlayback *pb, double *time_inout, int *ready_posted,
                      uint8_t *err, size_t cap, int *attempts, uint32_t generation,
                      uint32_t *applied_epoch) {
    HANDLE htimer = CreateWaitableTimerExW(NULL, NULL, 0x00000002u /* HIGH_RESOLUTION */, TIMER_ALL_ACCESS);
    int ready = *ready_posted;
    int result = SCENE_PLAY_FATAL;
    double next_frame = scene_now_sec();
    double last_draw = next_frame;
    int last_draw_valid = 1;
    double no_output_since = -1.0;
    double stable_since = -1.0;
    double smooth_since = -1.0;
    int trim_done = 0;
    uint8_t local_err[256];
    memset(local_err, 0, sizeof(local_err));

    for (;;) {
        if (scene_stop_requested()) {
            result = SCENE_PLAY_STOP;
            break;
        }
        if (scene_release_requested()) {
            result = SCENE_PLAY_RELEASE;
            break;
        }
        if (scene_targets_pending(*applied_epoch)) {
            if (!scene_reconcile_outputs(pb, applied_epoch, local_err, sizeof(local_err), generation)) {
                if (err && cap > 0) {
                    size_t n = sizeof(local_err) - 1u;
                    if (n > cap - 1u) {
                        n = cap - 1u;
                    }
                    memcpy(err, local_err, n);
                    err[n] = 0;
                }
                result = SCENE_PLAY_FATAL;
                break;
            }
        }
        if (pb->output_count == 0) {
            double now_out = scene_now_sec();
            if (no_output_since < 0.0) {
                no_output_since = now_out;
                scene_post_event(FB_VIDEO_EVENT_TARGET_CHECK, generation);
            } else if (now_out - no_output_since > SCENE_ALL_OUTPUTS_FAILED_SEC) {
                fb_err_set(err, cap, "every scene output failed");
                result = SCENE_PLAY_FATAL;
                break;
            }
            HANDLE waits[2];
            waits[0] = g_scene.stop_event;
            waits[1] = g_scene.wake_event;
            if (waits[0] && waits[1]) {
                (void)WaitForMultipleObjects(2, waits, FALSE, 50);
            } else {
                Sleep(50);
            }
            continue;
        }
        no_output_since = -1.0;
        if (ready && scene_pause_requested()) {
            int w = scene_wait_while_paused(*applied_epoch);
            if (w == SCENE_PLAY_SYNC) {
                continue;
            }
            if (w != SCENE_PLAY_FATAL) {
                result = w;
                break;
            }
            // A pause interrupts the smooth stretch needed before the one-time trim.
            if (!trim_done) {
                smooth_since = -1.0;
            }
            last_draw = scene_now_sec();
            last_draw_valid = 1;
            next_frame = last_draw;
            continue;
        }
        int present_n = 0;
        for (int i = 0; i < pb->output_count; i++) {
            // The first frame is drawn even on a covered monitor, as in mf.c:
            // without it READY is never posted and the manager times out.
            if (pb->outputs[i].active && (!ready || pb->outputs[i].present)) {
                present_n++;
            }
        }
        if (present_n == 0) {
            HANDLE waits[2];
            waits[0] = g_scene.stop_event;
            waits[1] = g_scene.wake_event;
            if (waits[0] && waits[1]) {
                (void)WaitForMultipleObjects(2, waits, FALSE, 50);
            } else {
                Sleep(50);
            }
            last_draw = scene_now_sec();
            last_draw_valid = 1;
            next_frame = last_draw;
            continue;
        }
        double now = scene_now_sec();
        if (ready && now < next_frame) {
            double remain_ms = (next_frame - now) * 1000.0;
            if (remain_ms < 0.0) {
                remain_ms = 0.0;
            }
            HANDLE waits[3];
            DWORD count = 0;
            waits[count++] = g_scene.stop_event;
            waits[count++] = g_scene.wake_event;
            if (htimer) {
                LARGE_INTEGER due;
                due.QuadPart = -(LONGLONG)(remain_ms * 10000.0);
                if (SetWaitableTimer(htimer, &due, 0, NULL, NULL, FALSE)) {
                    waits[count++] = htimer;
                    (void)WaitForMultipleObjects(count, waits, FALSE, INFINITE);
                } else {
                    (void)WaitForMultipleObjects(2, waits, FALSE, (DWORD)(remain_ms > 1.0 ? remain_ms : 1.0));
                }
            } else {
                (void)WaitForMultipleObjects(2, waits, FALSE, (DWORD)(remain_ms > 1.0 ? remain_ms : 1.0));
            }
            continue;
        }
        now = scene_now_sec();
        int late_frame = ready && next_frame < now - SCENE_SMOOTH_LATE_SEC;
        if (last_draw_valid) {
            double dt = now - last_draw;
            if (dt > 0.0) {
                *time_inout += dt;
            }
        }
        last_draw = now;
        last_draw_valid = 1;
        if (!sr_draw_chain(&pb->render, *time_inout)) {
            result = SCENE_PLAY_LOST;
            break;
        }
        int presented = 0;
        int lost = 0;
        int had_fail = 0;
        int dropped_frame = 0;
        for (int i = 0; i < pb->output_count; i++) {
            SceneOutput *o = &pb->outputs[i];
            if (!o->active || (ready && !o->present)) {
                continue;
            }
            if (o->retry_at > now) {
                continue;
            }
            int pr = sr_present_output(&pb->render, o);
            if (pr < 0) {
                lost = 1;
                break;
            }
            if (pr == 0) {
                dropped_frame = 1;
                uint32_t count = scene_failure_record(pb, o->id, o->hwnd, o->out_w, o->out_h);
                if (count > SCENE_TARGET_RETRY_MAX) {
                    sr_output_close(o);
                    had_fail = 1;
                } else {
                    o->retry_at = now + SCENE_OUTPUT_RETRY_SEC;
                }
                continue;
            }
            o->retry_at = 0.0;
            scene_failure_reset(pb, o->id);
            presented++;
        }
        if (lost) {
            result = SCENE_PLAY_LOST;
            break;
        }
        if (had_fail) {
            scene_post_event(FB_VIDEO_EVENT_TARGET_CHECK, generation);
        }
        if (presented > 0) {
            if (attempts && *attempts != 0) {
                if (stable_since < 0.0) {
                    stable_since = now;
                }
                if (now - stable_since >= SCENE_STABLE_SEC) {
                    *attempts = 0;
                    stable_since = -1.0;
                }
            }
            if (!ready) {
                ready = 1;
                *ready_posted = 1;
                scene_mark_ready(generation);
            }
            // Only trim after a smooth stretch: no dropped present and no late frame.
            if (!trim_done && !dropped_frame && !had_fail && !late_frame) {
                if (smooth_since < 0.0) {
                    smooth_since = now;
                }
                if (now - smooth_since >= SCENE_TRIM_SETTLE_SEC) {
                    scene_trim_working_set();
                    trim_done = 1;
                }
            } else if (!trim_done) {
                smooth_since = -1.0;
            }
        } else {
            stable_since = -1.0;
            if (!trim_done) {
                smooth_since = -1.0;
            }
        }
        next_frame = now + SCENE_FRAME_SEC;
        if (next_frame < now - 0.25) {
            next_frame = now + SCENE_FRAME_SEC;
        }
    }
    if (htimer) {
        CloseHandle(htimer);
    }
    return result;
}

static void scene_wait_ms(DWORD ms) {
    HANDLE stop = g_scene.stop_event;
    if (stop) {
        (void)WaitForSingleObject(stop, ms);
    } else {
        Sleep(ms);
    }
}

static void sr_err_copy(uint8_t *dst, size_t cap, const uint8_t *src) {
    if (!dst || cap == 0u) {
        return;
    }
    size_t i = 0;
    if (src) {
        while (i + 1u < cap && src[i] != 0) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = 0;
}

static int scene_map_plan_handle(HANDLE file, HANDLE *map_out,
                                 const uint8_t **view_out, size_t *len_out,
                                 uint8_t *err, size_t cap) {
    *map_out = NULL;
    *view_out = NULL;
    *len_out = 0;
    if (!file || file == INVALID_HANDLE_VALUE) {
        fb_err_set(err, cap, "the scene plan file is closed");
        return 0;
    }
    LARGE_INTEGER size;
    memset(&size, 0, sizeof(size));
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        (uint64_t)size.QuadPart > (uint64_t)SCENE_MAX_PLAN) {
        fb_err_set(err, cap, "the scene plan file has an invalid size");
        return 0;
    }
    HANDLE map = CreateFileMappingW(file, NULL, PAGE_READONLY, 0, 0, NULL);
    if (!map) {
        fb_err_set(err, cap, "the scene plan file cannot be mapped");
        return 0;
    }
    const uint8_t *view = (const uint8_t *)MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0);
    if (!view) {
        CloseHandle(map);
        fb_err_set(err, cap, "the scene plan file cannot be mapped");
        return 0;
    }
    *map_out = map;
    *view_out = view;
    *len_out = (size_t)size.QuadPart;
    return 1;
}

static DWORD WINAPI scene_thread_proc(LPVOID arg) {
    uint32_t generation = (uint32_t)(uintptr_t)arg;
    int co_ok = SUCCEEDED(CoInitializeEx(NULL, COINIT_MULTITHREADED)) ? 1 : 0;
    HANDLE plan_file = NULL;
    double current_time = 0.0;
    uint8_t exit_err[256];
    memset(exit_err, 0, sizeof(exit_err));
    AcquireSRWLockExclusive(&g_scene.lock);
    plan_file = g_scene.plan_file;
    current_time = g_scene.saved_time;
    g_scene.running = 1;
    ReleaseSRWLockExclusive(&g_scene.lock);

    int exit_status = SCENE_EXIT_STOP;
    double exit_time = current_time;
    int exit_time_valid = 0;
    int ready_posted = 0;
    int attempts = 0;

    for (;;) {
        if (scene_stop_requested()) {
            exit_status = SCENE_EXIT_STOP;
            exit_time = current_time;
            exit_time_valid = 1;
            break;
        }
        if (scene_release_requested()) {
            exit_status = SCENE_EXIT_RELEASED;
            exit_time = current_time;
            exit_time_valid = 1;
            break;
        }
        FbMfTargetSpec specs[FB_MAX_TARGETS];
        int spec_count = 0;
        uint32_t spec_epoch = 0;
        scene_snapshot_targets(specs, &spec_count, &spec_epoch);
        uint8_t local[256];
        memset(local, 0, sizeof(local));
        if (!plan_file) {
            fb_err_set(local, sizeof(local), "the scene plan file is missing");
            sr_err_copy(exit_err, sizeof(exit_err), local);
            exit_status = SCENE_EXIT_START_FAILED;
            break;
        }
        // About 0.95 MB of render targets and plans: kept on the heap, not the stack.
        ScenePlayback *pb = (ScenePlayback *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(ScenePlayback));
        if (!pb) {
            fb_err_set(local, sizeof(local), "could not allocate the scene playback state");
            sr_err_copy(exit_err, sizeof(exit_err), local);
            exit_status = ready_posted ? SCENE_EXIT_ERROR : SCENE_EXIT_START_FAILED;
            break;
        }
        HANDLE pmap = NULL;
        const uint8_t *pview = NULL;
        size_t plen = 0;
        int opened = 0;
        if (scene_map_plan_handle(plan_file, &pmap, &pview, &plen, local, sizeof(local))) {
            opened = scene_open_all(pb, pview, plen, specs, spec_count, local, sizeof(local));
            UnmapViewOfFile(pview);
            CloseHandle(pmap);
        }
        if (!opened) {
            HeapFree(GetProcessHeap(), 0, pb);
            if (ready_posted && attempts < SCENE_MAX_REBUILD) {
                attempts++;
                scene_wait_ms(SCENE_REBUILD_WAIT_MS);
                continue;
            }
            sr_err_copy(exit_err, sizeof(exit_err), local);
            exit_status = ready_posted ? SCENE_EXIT_ERROR : SCENE_EXIT_START_FAILED;
            break;
        }
        uint32_t applied_epoch = spec_epoch;
        AcquireSRWLockExclusive(&g_scene.lock);
        g_scene.applied_epoch = applied_epoch;
        ReleaseSRWLockExclusive(&g_scene.lock);
        int play = scene_play(pb, &current_time, &ready_posted, local, sizeof(local),
                              &attempts, generation, &applied_epoch);
        scene_playback_close(pb);
        HeapFree(GetProcessHeap(), 0, pb);
        if (play == SCENE_PLAY_STOP) {
            exit_status = SCENE_EXIT_STOP;
            exit_time = current_time;
            exit_time_valid = 1;
            break;
        }
        if (play == SCENE_PLAY_RELEASE) {
            exit_status = SCENE_EXIT_RELEASED;
            exit_time = current_time;
            exit_time_valid = 1;
            break;
        }
        if (play == SCENE_PLAY_LOST) {
            attempts++;
            if (attempts <= SCENE_MAX_REBUILD) {
                scene_wait_ms(SCENE_REBUILD_WAIT_MS);
                continue;
            }
            fb_err_set(exit_err, sizeof(exit_err),
                       "the graphics device was lost and could not be recreated");
            exit_status = ready_posted ? SCENE_EXIT_ERROR : SCENE_EXIT_START_FAILED;
            break;
        }
        sr_err_copy(exit_err, sizeof(exit_err), local);
        if (exit_err[0] == 0) {
            fb_err_set(exit_err, sizeof(exit_err), "scene rendering failed");
        }
        exit_status = ready_posted ? SCENE_EXIT_ERROR : SCENE_EXIT_START_FAILED;
        break;
    }

    AcquireSRWLockExclusive(&g_scene.lock);
    g_scene.running = 0;
    if (exit_time_valid) {
        g_scene.saved_time = exit_time;
    }
    if (exit_status == SCENE_EXIT_START_FAILED || exit_status == SCENE_EXIT_ERROR) {
        size_t i = 0;
        while (i + 1 < sizeof(g_scene.error) && exit_err[i] != 0) {
            g_scene.error[i] = exit_err[i];
            i++;
        }
        g_scene.error[i] = 0;
        g_scene.error_runtime = exit_status == SCENE_EXIT_ERROR ? 1 : 0;
    }
    ReleaseSRWLockExclusive(&g_scene.lock);

    if (exit_status == SCENE_EXIT_RELEASED) {
        scene_post_event(FB_VIDEO_EVENT_RELEASED, generation);
    } else if (exit_status == SCENE_EXIT_START_FAILED) {
        scene_post_event(FB_VIDEO_EVENT_START_FAILED, generation);
    } else if (exit_status == SCENE_EXIT_ERROR) {
        scene_post_event(FB_VIDEO_EVENT_ERROR, generation);
    }
    if (co_ok) {
        CoUninitialize();
    }
    return 0;
}

static int scene_create_events(void) {
    g_scene.stop_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_scene.wake_event = CreateEventW(NULL, FALSE, FALSE, NULL);
    if (!g_scene.stop_event || !g_scene.wake_event) {
        if (g_scene.stop_event) {
            CloseHandle(g_scene.stop_event);
            g_scene.stop_event = NULL;
        }
        if (g_scene.wake_event) {
            CloseHandle(g_scene.wake_event);
            g_scene.wake_event = NULL;
        }
        return 0;
    }
    return 1;
}

static void scene_clear_events(void) {
    if (g_scene.stop_event) {
        CloseHandle(g_scene.stop_event);
        g_scene.stop_event = NULL;
    }
    if (g_scene.wake_event) {
        CloseHandle(g_scene.wake_event);
        g_scene.wake_event = NULL;
    }
}

static int scene_start_thread(void) {
    g_scene.ui_thread = GetCurrentThreadId();
    InterlockedExchange(&g_scene.stop_req, 0);
    InterlockedExchange(&g_scene.release_req, 0);
    if (!scene_create_events()) {
        return 0;
    }
    AcquireSRWLockExclusive(&g_scene.lock);
    uint32_t next = g_scene.next_generation + 1;
    if (next == 0) {
        next = 1;
    }
    g_scene.next_generation = next;
    g_scene.generation = next;
    g_scene.error[0] = 0;
    g_scene.error_runtime = 0;
    g_scene.running = 1;
    uint32_t generation = next;
    ReleaseSRWLockExclusive(&g_scene.lock);
    HANDLE thread = CreateThread(NULL, SCENE_THREAD_STACK, scene_thread_proc,
                                 (LPVOID)(uintptr_t)generation, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
    if (!thread) {
        AcquireSRWLockExclusive(&g_scene.lock);
        g_scene.generation = 0;
        g_scene.running = 0;
        ReleaseSRWLockExclusive(&g_scene.lock);
        scene_clear_events();
        return 0;
    }
    AcquireSRWLockExclusive(&g_scene.lock);
    g_scene.thread = thread;
    ReleaseSRWLockExclusive(&g_scene.lock);
    return 1;
}

// Asynchronous stop: signal the worker and return at once. The worker may be inside
// a long D3DCompile call, so the UI thread never waits on the thread handle here and
// never terminates it. fb_scene_poll_stopped reaps the handle once it has ended, so a
// new worker generation only starts after the old one finished all of its teardown.
void fb_scene_request_stop(void) {
    AcquireSRWLockExclusive(&g_scene.lock);
    InterlockedExchange(&g_scene.stop_req, 1);
    g_scene.generation = 0;
    ReleaseSRWLockExclusive(&g_scene.lock);
    if (g_scene.stop_event) {
        SetEvent(g_scene.stop_event);
    }
    if (g_scene.wake_event) {
        SetEvent(g_scene.wake_event);
    }
}

// UI thread only. Returns 1 when no worker is alive (reaping a finished handle), 0
// while the old worker is still winding down.
int fb_scene_poll_stopped(void) {
    HANDLE thread = g_scene.thread;
    if (!thread) {
        return 1;
    }
    if (WaitForSingleObject(thread, 0) != WAIT_OBJECT_0) {
        return 0;
    }
    CloseHandle(thread);
    g_scene.thread = NULL;
    scene_clear_events();
    AcquireSRWLockExclusive(&g_scene.lock);
    g_scene.running = 0;
    ReleaseSRWLockExclusive(&g_scene.lock);
    return 1;
}

// Quit path, after the desktop is restored: request stop and wait briefly for the
// worker. Returns 0 when the worker is still stuck (for example in D3DCompile), in
// which case the caller must end the process without touching the scene state.
int fb_scene_shutdown(int wait_ms) {
    fb_scene_request_stop();
    HANDLE thread = g_scene.thread;
    if (thread) {
        DWORD w = WaitForSingleObject(thread, wait_ms > 0 ? (DWORD)wait_ms : 0u);
        if (w != WAIT_OBJECT_0) {
            return 0;
        }
        CloseHandle(thread);
        g_scene.thread = NULL;
        scene_clear_events();
    }
    AcquireSRWLockExclusive(&g_scene.lock);
    g_scene.ui_thread = 0;
    g_scene.saved_time = 0.0;
    g_scene.error[0] = 0;
    g_scene.error_runtime = 0;
    g_scene.target_count = 0;
    g_scene.running = 0;
    ReleaseSRWLockExclusive(&g_scene.lock);
    InterlockedExchange(&g_scene.paused, 0);
    InterlockedExchange(&g_scene.stop_req, 0);
    InterlockedExchange(&g_scene.release_req, 0);
    return 1;
}

int fb_scene_open_start(uint8_t *err, size_t err_len) {
    if (!fb_scene_poll_stopped()) {
        fb_err_set(err, err_len, "the previous scene renderer is still stopping");
        return 0;
    }
    int have_plan = 0;
    int target_count = 0;
    AcquireSRWLockShared(&g_scene.lock);
    have_plan = g_scene.plan_file != NULL ? 1 : 0;
    target_count = g_scene.target_count;
    ReleaseSRWLockShared(&g_scene.lock);
    if (!have_plan) {
        fb_err_set(err, err_len, "the scene plan file is missing");
        return 0;
    }
    if (target_count <= 0) {
        fb_err_set(err, err_len, "no monitor targets for the scene");
        return 0;
    }
    AcquireSRWLockExclusive(&g_scene.lock);
    g_scene.saved_time = 0.0;
    g_scene.error[0] = 0;
    g_scene.error_runtime = 0;
    ReleaseSRWLockExclusive(&g_scene.lock);
    InterlockedExchange(&g_scene.paused, 0);
    if (!scene_start_thread()) {
        fb_err_set(err, err_len, "could not start the scene render thread");
        (void)fb_scene_shutdown(0);
        return 0;
    }
    return 1;
}

int fb_scene_resume(int start_paused, uint8_t *err, size_t err_len) {
    if (!fb_scene_poll_stopped()) {
        fb_err_set(err, err_len, "the previous scene renderer is still stopping");
        return 0;
    }
    int have_plan = 0;
    int target_count = 0;
    AcquireSRWLockShared(&g_scene.lock);
    have_plan = g_scene.plan_file != NULL ? 1 : 0;
    target_count = g_scene.target_count;
    ReleaseSRWLockShared(&g_scene.lock);
    if (!have_plan) {
        fb_err_set(err, err_len, "no scene to resume");
        return 0;
    }
    if (target_count <= 0) {
        fb_err_set(err, err_len, "no monitor targets for the scene");
        return 0;
    }
    InterlockedExchange(&g_scene.paused, start_paused ? 1 : 0);
    if (!scene_start_thread()) {
        fb_err_set(err, err_len, "could not start the scene render thread");
        return 0;
    }
    return 1;
}

void fb_scene_set_paused(int paused) {
    InterlockedExchange(&g_scene.paused, paused ? 1 : 0);
    HANDLE wake = g_scene.wake_event;
    if (wake) {
        SetEvent(wake);
    }
}

int fb_scene_release_paused(void) {
    int running = 0;
    AcquireSRWLockShared(&g_scene.lock);
    running = g_scene.thread != NULL ? 1 : 0;
    ReleaseSRWLockShared(&g_scene.lock);
    if (!running) {
        return 0;
    }
    InterlockedExchange(&g_scene.release_req, 1);
    HANDLE wake = g_scene.wake_event;
    if (wake) {
        SetEvent(wake);
    }
    return 1;
}

uint32_t fb_scene_generation(void) {
    uint32_t generation = 0;
    AcquireSRWLockShared(&g_scene.lock);
    generation = g_scene.generation;
    ReleaseSRWLockShared(&g_scene.lock);
    return generation;
}

void fb_scene_get_error(uint8_t *err, size_t err_len) {
    if (!err || err_len == 0) {
        return;
    }
    AcquireSRWLockShared(&g_scene.lock);
    size_t i = 0;
    while (i + 1 < err_len && g_scene.error[i] != 0) {
        err[i] = g_scene.error[i];
        i++;
    }
    err[i] = 0;
    ReleaseSRWLockShared(&g_scene.lock);
}

int fb_scene_set_targets(const FbMfTargetSpec *specs, int count) {
    if (count < 0 || count > FB_MAX_TARGETS || (count > 0 && !specs)) {
        return 0;
    }
    AcquireSRWLockExclusive(&g_scene.lock);
    g_scene.target_count = count;
    for (int i = 0; i < count; i++) {
        g_scene.target_specs[i] = specs[i];
    }
    for (int i = count; i < FB_MAX_TARGETS; i++) {
        memset(&g_scene.target_specs[i], 0, sizeof(g_scene.target_specs[i]));
    }
    g_scene.target_epoch++;
    if (g_scene.target_epoch == 0) {
        g_scene.target_epoch = 1;
    }
    ReleaseSRWLockExclusive(&g_scene.lock);
    HANDLE wake = g_scene.wake_event;
    if (wake) {
        SetEvent(wake);
    }
    return 1;
}

int fb_scene_targets_applied(void) {
    int applied = 1;
    AcquireSRWLockShared(&g_scene.lock);
    if (g_scene.thread != NULL && g_scene.running &&
        g_scene.applied_epoch != g_scene.target_epoch) {
        applied = 0;
    }
    ReleaseSRWLockShared(&g_scene.lock);
    return applied;
}

// ---------------------------------------------------------------------------
// Steam install discovery and the offscreen render path (tests, diagnostics)
// ---------------------------------------------------------------------------

static int sr_reg_steam_path(HKEY root, const wchar_t *subkey, const wchar_t *value,
                             wchar_t *out, DWORD out_chars) {
    DWORD bytes = out_chars * (DWORD)sizeof(wchar_t);
    DWORD type = 0;
    LONG rc = RegGetValueW(root, subkey, value, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, &type, out, &bytes);
    if (rc != ERROR_SUCCESS || bytes < sizeof(wchar_t)) {
        out[0] = 0;
        return 0;
    }
    return out[0] != 0 ? 1 : 0;
}

int32_t fb_scene_steam_root(uint8_t *out, size_t out_len) {
    if (!out || out_len == 0) {
        return 0;
    }
    out[0] = 0;
    wchar_t wide[1024];
    wide[0] = 0;
    int found = sr_reg_steam_path(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath", wide, 1024u);
    if (!found) {
        found = sr_reg_steam_path(HKEY_LOCAL_MACHINE, L"SOFTWARE\\WOW6432Node\\Valve\\Steam", L"InstallPath", wide, 1024u);
    }
    if (!found) {
        found = sr_reg_steam_path(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Valve\\Steam", L"InstallPath", wide, 1024u);
    }
    if (!found) {
        return 0;
    }
    int n = WideCharToMultiByte(CP_UTF8, 0, wide, -1, (char *)out, (int)(out_len > 0x7FFFFFFFu ? 0x7FFFFFFFu : out_len),
                                NULL, NULL);
    if (n <= 0) {
        out[0] = 0;
        return 0;
    }
    out[out_len - 1] = 0;
    return 1;
}

static wchar_t g_scene_test_temp_dir[32768];
static int g_scene_test_temp_dir_set = 0;

static int scene_plan_temp_dir(wchar_t *out, size_t cap) {
    if (g_scene_test_temp_dir_set && g_scene_test_temp_dir[0]) {
        size_t n = wcslen(g_scene_test_temp_dir);
        if (n + 2u > cap) {
            return 0;
        }
        memcpy(out, g_scene_test_temp_dir, (n + 1u) * sizeof(wchar_t));
        if (n > 0u && out[n - 1u] != L'\\' && out[n - 1u] != L'/') {
            out[n] = L'\\';
            out[n + 1u] = 0;
        }
        return 1;
    }
    DWORD n = GetTempPathW((DWORD)cap, out);
    return n > 0u && (size_t)n < cap;
}

static void scene_sweep_plan_files(void) {
    wchar_t dir[32768];
    if (!scene_plan_temp_dir(dir, sizeof(dir) / sizeof(dir[0]))) {
        return;
    }
    wchar_t pattern[32768];
    int n = 0;
    size_t dlen = wcslen(dir);
    if (dlen + 32u >= sizeof(pattern) / sizeof(pattern[0])) {
        return;
    }
    memcpy(pattern, dir, (dlen + 1u) * sizeof(wchar_t));
    n = swprintf(pattern + dlen, (int)((sizeof(pattern) / sizeof(pattern[0])) - dlen),
                 L"frame-blood-plan-*.plan");
    if (n <= 0) {
        return;
    }
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0u) {
            continue;
        }
        wchar_t full[32768];
        int full_n = swprintf(full, (int)(sizeof(full) / sizeof(full[0])), L"%ls%ls", dir, fd.cFileName);
        if (full_n > 0) {
            (void)DeleteFileW(full);
        }
    } while (FindNextFileW(h, &fd));
    FindClose(h);
}

int32_t fb_scene_test_temp_dir(const uint8_t *path, size_t path_len) {
    if (!path || path_len == 0u) {
        g_scene_test_temp_dir[0] = 0;
        g_scene_test_temp_dir_set = 0;
        return 0;
    }
    if (path_len > 32767u) {
        return -1;
    }
    int wn = MultiByteToWideChar(CP_UTF8, 0, (const char *)path, (int)path_len,
                                 g_scene_test_temp_dir, 32767);
    if (wn <= 0) {
        return -1;
    }
    g_scene_test_temp_dir[wn] = 0;
    g_scene_test_temp_dir_set = 1;
    return 0;
}

int32_t fb_scene_store_plan(const uint8_t *plan, size_t plan_len) {
    if (!plan || plan_len == 0u || plan_len > SCENE_MAX_PLAN) {
        return -1;
    }
    if (g_scene.plan_file) {
        CloseHandle(g_scene.plan_file);
        g_scene.plan_file = NULL;
    }
    scene_sweep_plan_files();
    wchar_t temp[32768];
    if (!scene_plan_temp_dir(temp, sizeof(temp) / sizeof(temp[0]))) {
        return -1;
    }
    wchar_t wpath[32768];
    for (unsigned attempt = 0; attempt < 1000u; attempt++) {
        int written = swprintf(wpath, (int)((sizeof(wpath) / sizeof(wpath[0])) - 1u),
                               L"%lsframe-blood-plan-%lu-%llu-%u.plan", temp,
                               (unsigned long)GetCurrentProcessId(),
                               (unsigned long long)GetTickCount64(), attempt);
        if (written <= 0 || (size_t)written >= (sizeof(wpath) / sizeof(wpath[0])) - 1u) {
            return -1;
        }
        wpath[written] = 0;
        HANDLE file = CreateFileW(wpath, GENERIC_READ | GENERIC_WRITE | DELETE,
                                  0, NULL, CREATE_NEW,
                                  FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
        if (file == INVALID_HANDLE_VALUE) {
            if (GetLastError() != ERROR_FILE_EXISTS && GetLastError() != ERROR_ALREADY_EXISTS) {
                return -1;
            }
            continue;
        }
        size_t done = 0;
        int ok = 1;
        while (done < plan_len) {
            DWORD chunk = (DWORD)((plan_len - done) > 0x1000000u ? 0x1000000u : (plan_len - done));
            DWORD wrote = 0;
            if (!WriteFile(file, plan + done, chunk, &wrote, NULL) || wrote == 0u) {
                ok = 0;
                break;
            }
            done += (size_t)wrote;
        }
        if (!ok) {
            CloseHandle(file);
            return -1;
        }
        AcquireSRWLockExclusive(&g_scene.lock);
        g_scene.plan_file = file;
        ReleaseSRWLockExclusive(&g_scene.lock);
        return 0;
    }
    return -1;
}

// Test tool: returns this test process's working set before and after the same trim the
// scene playback loop performs after a smooth load. Never used by the live path.
int32_t fb_scene_test_trim_measure(uint8_t *report, size_t report_len) {
    PROCESS_MEMORY_COUNTERS_EX pmc;
    memset(&pmc, 0, sizeof(pmc));
    size_t before = 0;
    size_t after = 0;
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc))) {
        before = (size_t)pmc.WorkingSetSize;
    }
    scene_trim_working_set();
    memset(&pmc, 0, sizeof(pmc));
    if (GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS *)&pmc, sizeof(pmc))) {
        after = (size_t)pmc.WorkingSetSize;
    }
    if (report && report_len > 0) {
        snprintf((char *)report, report_len,
                 "working_set_before_kb=%llu working_set_after_kb=%llu",
                 (unsigned long long)(before / 1024u), (unsigned long long)(after / 1024u));
    }
    return 1;
}

int32_t fb_scene_render_offscreen(const uint8_t *plan, size_t plan_len, uint32_t time_bits,
                                  uint32_t step_fps, uint8_t *pixels, size_t pixels_len,
                                  uint8_t *err, size_t err_len) {
    fb_err_clear(err, err_len);
    if (!plan || plan_len == 0 || plan_len > SCENE_MAX_PLAN) {
        fb_err_set(err, err_len, "invalid scene plan");
        return -1;
    }
    // The renderer holds the parsed plan and compiled passes (about 0.9 MB): heap, not stack.
    SceneRender *r = (SceneRender *)HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, sizeof(SceneRender));
    if (!r) {
        fb_err_set(err, err_len, "could not allocate the scene renderer");
        return -1;
    }
    if (!sr_render_open(r, plan, plan_len, 1, err, err_len)) {
        HeapFree(GetProcessHeap(), 0, r);
        return -1;
    }
    uint32_t out_w = r->plan.width;
    uint32_t out_h = r->plan.height;
    uint64_t need = (uint64_t)out_w * (uint64_t)out_h * 4u;
    if (!pixels || (uint64_t)pixels_len < need) {
        fb_err_set(err, err_len, "output buffer is too small");
        sr_render_close(r);
        HeapFree(GetProcessHeap(), 0, r);
        return -1;
    }
    float time = sr_bits_float(time_bits);
    double step_rate = (double)step_fps;
    int draw_ok = 1;
    if (step_rate > 0.0 && step_rate <= 240.0) {
        double dt = 1.0 / step_rate;
        long total_frames = (long)ceil((double)time / dt - 1e-9);
        if (total_frames < 1) {
            total_frames = 1;
        }
        if (total_frames > 1000000) {
            total_frames = 1000000;
        }
        for (long fi = 1; fi <= total_frames; fi++) {
            double t = fi == total_frames ? (double)time : (double)fi * dt;
            if (!sr_draw_chain(r, t)) {
                draw_ok = 0;
                break;
            }
        }
    } else {
        draw_ok = sr_draw_chain(r, (double)time);
    }
    if (!draw_ok) {
        fb_err_set(err, err_len, "rendering the scene passes failed");
        sr_render_close(r);
        HeapFree(GetProcessHeap(), 0, r);
        return -1;
    }
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof(td));
    td.Width = out_w;
    td.Height = out_h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D *staging = NULL;
    HRESULT hr = r->dev->lpVtbl->CreateTexture2D(r->dev, &td, NULL, &staging);
    if (FAILED(hr) || !staging) {
        fb_err_set_hresult(err, err_len, "CreateTexture2D(staging)", hr);
        sr_render_close(r);
        HeapFree(GetProcessHeap(), 0, r);
        return -1;
    }
    r->ctx->lpVtbl->CopyResource(r->ctx, (ID3D11Resource *)staging, (ID3D11Resource *)r->targets[0].tex);
    D3D11_MAPPED_SUBRESOURCE mapped;
    memset(&mapped, 0, sizeof(mapped));
    hr = r->ctx->lpVtbl->Map(r->ctx, (ID3D11Resource *)staging, 0, D3D11_MAP_READ, 0, &mapped);
    if (FAILED(hr) || !mapped.pData) {
        fb_err_set_hresult(err, err_len, "Map(staging)", hr);
        staging->lpVtbl->Release(staging);
        sr_render_close(r);
        HeapFree(GetProcessHeap(), 0, r);
        return -1;
    }
    const uint8_t *src = (const uint8_t *)mapped.pData;
    for (uint32_t y = 0; y < out_h; y++) {
        memcpy(pixels + (size_t)y * (size_t)out_w * 4u, src + (size_t)y * mapped.RowPitch,
               (size_t)out_w * 4u);
    }
    r->ctx->lpVtbl->Unmap(r->ctx, (ID3D11Resource *)staging, 0);
    staging->lpVtbl->Release(staging);
    int skipped = r->skipped_groups;
    sr_render_close(r);
    HeapFree(GetProcessHeap(), 0, r);
    if (skipped > 0) {
        char note[160];
        snprintf(note, sizeof(note),
                 "partial:%d skipped %d effect shader(s) that failed to compile",
                 skipped, skipped);
        fb_err_set(err, err_len, note);
    }
    return 0;
}


