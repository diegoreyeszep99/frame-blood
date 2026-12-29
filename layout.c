// SPDX-License-Identifier: GPL-3.0-only
// Monitor enumeration/selection, layout diff, target pending removals and
// image scaling caches. Layout changes run on the UI thread only.

#include "host_internal.h"
#include <shellscalingapi.h>
#include <stdio.h>
#include <string.h>

extern int32_t frame_blood_monitor_select(uint64_t count, uint64_t facts, uint64_t kind,
                                          uint64_t index, uint64_t out, uint64_t out_cap,
                                          uint64_t msg, uint64_t msg_cap);
extern int32_t frame_blood_monitor_diff(uint64_t old_count, uint64_t old_facts,
                                        uint64_t new_count, uint64_t new_facts,
                                        uint64_t out_removed, uint64_t out_changed,
                                        uint64_t out_added, uint64_t out_counts);
extern int32_t frame_blood_primary_monitor_index(uint64_t count, uint64_t facts);
extern int64_t frame_blood_image_scale(uint64_t src_ptr, uint64_t src_len,
                                       uint64_t src_w, uint64_t src_h,
                                       uint64_t dst_w, uint64_t dst_h,
                                       uint64_t out_ptr, uint64_t out_cap);

static FbTarget *g_removing = NULL;
static int g_removing_count = 0;
static int g_removing_cap = 0;

static uint64_t monitor_name_id(const wchar_t *name) {
    uint64_t h = 1469598103934665603ull;
    for (size_t i = 0; name[i] != 0; i++) {
        uint16_t v = (uint16_t)name[i];
        h ^= (uint64_t)(v & 0xFFu);
        h *= 1099511628211ull;
        h ^= (uint64_t)((v >> 8) & 0xFFu);
        h *= 1099511628211ull;
    }
    return h == 0 ? 1 : h;
}

static BOOL CALLBACK fb_monitor_enum_proc(HMONITOR hmon, HDC hdc, LPRECT rect, LPARAM lp) {
    (void)hdc;
    (void)rect;
    MonEnumCtx *ctx = (MonEnumCtx *)(uintptr_t)lp;
    MONITORINFOEXW mi;
    memset(&mi, 0, sizeof(mi));
    mi.cbSize = sizeof(mi);
    if (!GetMonitorInfoW(hmon, &mi)) {
        return TRUE;
    }
    int32_t w = mi.rcMonitor.right - mi.rcMonitor.left;
    int32_t h = mi.rcMonitor.bottom - mi.rcMonitor.top;
    if (w <= 0 || h <= 0 || (uint32_t)w > FB_MAX_DIMENSION || (uint32_t)h > FB_MAX_DIMENSION ||
        (uint64_t)w * (uint64_t)h > FB_MAX_PIXELS) {
        return TRUE;
    }
    ctx->total_count++;
    if (ctx->count >= ctx->cap) {
        return TRUE;
    }
    FbMonInfo *info = &ctx->out[ctx->count];
    memset(info, 0, sizeof(*info));
    info->hmon = hmon;
    info->fact.id = monitor_name_id(mi.szDevice);
    info->fact.left = mi.rcMonitor.left;
    info->fact.top = mi.rcMonitor.top;
    info->fact.width = (uint32_t)w;
    info->fact.height = (uint32_t)h;
    info->fact.dpi = 96;
    UINT dx = 96, dy = 96;
    if (SUCCEEDED(GetDpiForMonitor(hmon, MDT_EFFECTIVE_DPI, &dx, &dy)) && dx > 0) {
        info->fact.dpi = dx;
    }
    info->fact.primary = (mi.dwFlags & MONITORINFOF_PRIMARY) ? 1u : 0u;
    ctx->count++;
    return TRUE;
}

static int enumerate_monitors(FbMonInfo *out, int cap) {
    MonEnumCtx ctx;
    ctx.out = out;
    ctx.cap = cap;
    ctx.count = 0;
    ctx.total_count = 0;
    (void)EnumDisplayMonitors(NULL, NULL, fb_monitor_enum_proc, (LPARAM)(uintptr_t)&ctx);
    if (ctx.total_count > FB_MAX_TARGETS && !g_monitor_overflow_printed) {
        (void)fprintf(stderr, "frame-blood: more than %d monitors detected; extra monitors are ignored\n",
                      FB_MAX_TARGETS);
        fflush(stderr);
        g_monitor_overflow_printed = 1;
    }
    return ctx.count;
}

// Monitor count with the same filtering and cap as --monitor N selection.
int32_t fb_library_monitor_count(void) {
    FbMonInfo buf[FB_MAX_TARGETS];
    return enumerate_monitors(buf, FB_MAX_TARGETS);
}

static void pack_monitor_facts(const FbMonitorFact *facts, int count, int32_t *out) {
    for (int i = 0; i < count; i++) {
        const FbMonitorFact *f = &facts[i];
        int32_t *p = out + i * 10;
        p[0] = (int32_t)(f->id & 0xFFFFu);
        p[1] = (int32_t)((f->id >> 16) & 0xFFFFu);
        p[2] = (int32_t)((f->id >> 32) & 0xFFFFu);
        p[3] = (int32_t)((f->id >> 48) & 0xFFFFu);
        p[4] = f->left;
        p[5] = f->top;
        p[6] = (int32_t)f->width;
        p[7] = (int32_t)f->height;
        p[8] = (int32_t)f->dpi;
        p[9] = (int32_t)f->primary;
    }
}

// Packed monitor facts for the manager: 10 int32 per monitor, returns the count.
int32_t fb_mgr_list_monitors(int32_t *out, size_t max_facts) {
    if (!out || max_facts < 10u) {
        return 0;
    }
    FbMonInfo buf[FB_MAX_TARGETS];
    int n = enumerate_monitors(buf, FB_MAX_TARGETS);
    int cap = (int)(max_facts / 10u);
    if (cap > FB_MAX_TARGETS) {
        cap = FB_MAX_TARGETS;
    }
    if (n > cap) {
        n = cap;
    }
    FbMonitorFact facts[FB_MAX_TARGETS];
    for (int i = 0; i < n; i++) {
        facts[i] = buf[i].fact;
    }
    pack_monitor_facts(facts, n, out);
    return (int32_t)n;
}

// Returns selected input indices in stable order, or a negative error code
// after writing the Blood-formatted error message into msg.
static int select_monitors_blood(const FbMonInfo *mons, int count, uint32_t kind, uint32_t index,
                                 uint64_t *selected, int selected_cap,
                                 uint8_t *msg, size_t msg_cap) {
    if (count <= 0) {
        fb_err_set(msg, msg_cap, "no monitors found");
        return -1;
    }
    FbMonitorFact facts[FB_MAX_TARGETS];
    int n = count > FB_MAX_TARGETS ? FB_MAX_TARGETS : count;
    for (int i = 0; i < n; i++) {
        facts[i] = mons[i].fact;
    }
    int32_t packed[FB_MAX_TARGETS * 10];
    pack_monitor_facts(facts, n, packed);
    if (msg && msg_cap > 0) {
        msg[0] = 0;
    }
    return frame_blood_monitor_select((uint64_t)n, (uint64_t)(uintptr_t)packed,
                                      (uint64_t)kind, (uint64_t)index,
                                      (uint64_t)(uintptr_t)selected, (uint64_t)selected_cap,
                                      (uint64_t)(uintptr_t)msg, (uint64_t)msg_cap);
}

static int primary_monitor_index_blood(const FbMonInfo *mons, int count) {
    if (count <= 0) {
        return -1;
    }
    FbMonitorFact facts[FB_MAX_TARGETS];
    int n = count > FB_MAX_TARGETS ? FB_MAX_TARGETS : count;
    for (int i = 0; i < n; i++) {
        facts[i] = mons[i].fact;
    }
    int32_t packed[FB_MAX_TARGETS * 10];
    pack_monitor_facts(facts, n, packed);
    int32_t idx = frame_blood_primary_monitor_index((uint64_t)n, (uint64_t)(uintptr_t)packed);
    if (idx < 0 || idx >= n) {
        return -1;
    }
    return (int)idx;
}

static void targets_to_facts(FbMonitorFact *out, int *count) {
    int n = 0;
    for (int i = 0; i < g_target_count && i < FB_MAX_TARGETS; i++) {
        FbTarget *t = &g_targets[i];
        if (!t->active) {
            continue;
        }
        out[n].id = t->id;
        out[n].left = t->left;
        out[n].top = t->top;
        out[n].width = t->width;
        out[n].height = t->height;
        out[n].dpi = t->dpi;
        out[n].primary = (uint32_t)(t->primary ? 1 : 0);
        n++;
    }
    *count = n;
}

static int layout_diff_blood(const FbMonitorFact *old_f, int old_count,
                             const FbMonitorFact *new_f, int new_count,
                             uint64_t *removed, int *removed_count,
                             uint64_t *changed, int *changed_count,
                             uint64_t *added, int *added_count) {
    int32_t old_packed[FB_MAX_TARGETS * 10];
    int32_t new_packed[FB_MAX_TARGETS * 10];
    pack_monitor_facts(old_f, old_count, old_packed);
    pack_monitor_facts(new_f, new_count, new_packed);
    uint64_t counts[3] = { 0, 0, 0 };
    if (!frame_blood_monitor_diff((uint64_t)old_count, (uint64_t)(uintptr_t)old_packed,
                                  (uint64_t)new_count, (uint64_t)(uintptr_t)new_packed,
                                  (uint64_t)(uintptr_t)removed, (uint64_t)(uintptr_t)changed,
                                  (uint64_t)(uintptr_t)added, (uint64_t)(uintptr_t)counts)) {
        return 0;
    }
    *removed_count = (int)counts[0];
    *changed_count = (int)counts[1];
    *added_count = (int)counts[2];
    return 1;
}

static FbImageSize *image_size_find(uint32_t w, uint32_t h) {
    for (int i = 0; i < FB_MAX_TARGETS; i++) {
        if (g_image_sizes[i].used && g_image_sizes[i].w == w && g_image_sizes[i].h == h) {
            return &g_image_sizes[i];
        }
    }
    return NULL;
}

static void image_sizes_prune(void) {
    for (int i = 0; i < FB_MAX_TARGETS; i++) {
        FbImageSize *s = &g_image_sizes[i];
        if (!s->used) {
            continue;
        }
        int needed = 0;
        for (int j = 0; j < g_target_count; j++) {
            FbTarget *t = &g_targets[j];
            if (t->active && t->width == s->w && t->height == s->h) {
                needed = 1;
                break;
            }
        }
        if (!needed) {
            if (s->bgra) {
                HeapFree(GetProcessHeap(), 0, s->bgra);
            }
            memset(s, 0, sizeof(*s));
        }
    }
}

void image_sizes_free(void) {
    for (int i = 0; i < FB_MAX_TARGETS; i++) {
        if (g_image_sizes[i].bgra) {
            HeapFree(GetProcessHeap(), 0, g_image_sizes[i].bgra);
        }
        memset(&g_image_sizes[i], 0, sizeof(g_image_sizes[i]));
    }
    g_image_rgba = NULL;
    g_image_len = 0;
    g_image_w = 0;
    g_image_h = 0;
}

int image_size_get(uint32_t w, uint32_t h, FbImageSize **out,
                   uint8_t *err, size_t err_len) {
    FbImageSize *found = image_size_find(w, h);
    if (found) {
        *out = found;
        return 1;
    }
    if (!dimensions_ok_bounds(w, h)) {
        fb_err_set(err, err_len, "monitor dimensions exceed the image limit");
        return 0;
    }
    FbImageSize *slot = NULL;
    for (int i = 0; i < FB_MAX_TARGETS; i++) {
        if (!g_image_sizes[i].used) {
            slot = &g_image_sizes[i];
            break;
        }
    }
    if (!slot) {
        fb_err_set(err, err_len, "too many distinct monitor sizes");
        return 0;
    }
    size_t bytes = (size_t)w * (size_t)h * 4;
    uint8_t *bgra = (uint8_t *)HeapAlloc(GetProcessHeap(), 0, bytes);
    if (!bgra) {
        fb_err_set(err, err_len, "could not allocate the scaled image");
        return 0;
    }
    int64_t scaled = frame_blood_image_scale(
        (uint64_t)(uintptr_t)g_image_rgba, (uint64_t)g_image_len,
        (uint64_t)g_image_w, (uint64_t)g_image_h, (uint64_t)w, (uint64_t)h,
        (uint64_t)(uintptr_t)bgra, (uint64_t)bytes);
    if (scaled != (int64_t)bytes) {
        HeapFree(GetProcessHeap(), 0, bgra);
        fb_err_set(err, err_len, "could not scale the image for the monitor size");
        return 0;
    }
    for (size_t i = 0; i < (size_t)w * (size_t)h; i++) {
        uint8_t r = bgra[i * 4 + 0];
        bgra[i * 4 + 0] = bgra[i * 4 + 2];
        bgra[i * 4 + 2] = r;
        bgra[i * 4 + 3] = 255;
    }
    slot->w = w;
    slot->h = h;
    slot->bgra = bgra;
    slot->len = bytes;
    slot->used = 1;
    *out = slot;
    return 1;
}

static void layout_schedule_pending_tick(void) {
    if (g_observer && IsWindow(g_observer)) {
        SetTimer(g_observer, FB_PENDING_TIMER_ID, FB_PENDING_TICK_MS, NULL);
    }
}

void layout_finish_pending_removals(void) {
    if (g_removing_count <= 0) {
        return;
    }
    if (!fb_mf_targets_applied()) {
        layout_schedule_pending_tick();
        return;
    }
    for (int i = 0; i < g_removing_count; i++) {
        FbTarget *t = &g_removing[i];
        if (t->hwnd && IsWindow(t->hwnd)) {
            DestroyWindow(t->hwnd);
        }
    }
    if (g_removing) {
        HeapFree(GetProcessHeap(), 0, g_removing);
    }
    g_removing = NULL;
    g_removing_count = 0;
    g_removing_cap = 0;
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_PENDING_TIMER_ID);
    }
}

void layout_discard_pending(void) {
    for (int i = 0; i < g_removing_count; i++) {
        FbTarget *t = &g_removing[i];
        if (t->hwnd && IsWindow(t->hwnd)) {
            DestroyWindow(t->hwnd);
        }
    }
    if (g_removing) {
        HeapFree(GetProcessHeap(), 0, g_removing);
    }
    g_removing = NULL;
    g_removing_count = 0;
    g_removing_cap = 0;
    if (g_observer && IsWindow(g_observer)) {
        KillTimer(g_observer, FB_PENDING_TIMER_ID);
    }
}

void layout_defer_removal(const FbTarget *ot) {
    if (!ot->hwnd || !IsWindow(ot->hwnd)) {
        return;
    }
    ShowWindow(ot->hwnd, SW_HIDE);
    if (g_removing_count >= g_removing_cap) {
        int next_cap = g_removing_cap > 0 ? g_removing_cap * 2 : FB_MAX_TARGETS;
        size_t bytes = sizeof(FbTarget) * (size_t)next_cap;
        FbTarget *next = g_removing
            ? (FbTarget *)HeapReAlloc(GetProcessHeap(), 0, g_removing, bytes)
            : (FbTarget *)HeapAlloc(GetProcessHeap(), 0, bytes);
        if (!next) {
            // Out of memory: leave the hidden window to desktop teardown.
            return;
        }
        g_removing = next;
        g_removing_cap = next_cap;
    }
    g_removing[g_removing_count] = *ot;
    g_removing_count++;
    layout_schedule_pending_tick();
}

int layout_pending_count(void) {
    return g_removing_count;
}

static int find_old_target(FbTarget *old, int old_count, uint64_t id) {
    for (int i = 0; i < old_count; i++) {
        if (old[i].active && old[i].id == id) {
            return i;
        }
    }
    return -1;
}

static int apply_selected_layout(const FbMonInfo *mons, int mon_count, const uint64_t *selected,
                                 int sel_count, int initial, uint8_t *err, size_t err_len) {
    if (sel_count <= 0 || sel_count > FB_MAX_TARGETS) {
        fb_err_set(err, err_len, "no monitors selected");
        return 0;
    }
    FbTarget old_targets[FB_MAX_TARGETS];
    int old_count = g_target_count;
    memcpy(old_targets, g_targets, sizeof(old_targets));
    FbMonitorFact old_facts[FB_MAX_TARGETS];
    FbMonitorFact new_facts[FB_MAX_TARGETS];
    int old_fact_count = 0;
    if (!initial) {
        targets_to_facts(old_facts, &old_fact_count);
    }
    for (int i = 0; i < sel_count; i++) {
        const FbMonitorFact *f = &mons[selected[i]].fact;
        new_facts[i] = *f;
    }
    uint64_t diff_removed[FB_MAX_TARGETS];
    uint64_t diff_changed[FB_MAX_TARGETS];
    uint64_t diff_added[FB_MAX_TARGETS];
    int n_removed = 0, n_changed = 0, n_added = 0;
    if (!initial && old_fact_count > 0) {
        if (!layout_diff_blood(old_facts, old_fact_count, new_facts, sel_count,
                               diff_removed, &n_removed, diff_changed, &n_changed,
                               diff_added, &n_added)) {
            fb_err_set(err, err_len, "could not diff the monitor layout");
            return 0;
        }
    }
    FbTarget next[FB_MAX_TARGETS];
    memset(next, 0, sizeof(next));
    int is_new[FB_MAX_TARGETS];
    int size_changed[FB_MAX_TARGETS];
    int rect_changed[FB_MAX_TARGETS];
    int picture_used[FB_MAX_TARGETS];
    memset(picture_used, 0, sizeof(picture_used));
    for (int i = 0; i < sel_count; i++) {
        uint64_t id = new_facts[i].id;
        int oi = find_old_target(old_targets, old_count, id);
        FbMonitorFact m = new_facts[i];
        if (oi >= 0) {
            next[i] = old_targets[oi];
            next[i].active = 1;
            int old_w = (int)next[i].width;
            int old_h = (int)next[i].height;
            int old_left = next[i].left;
            int old_top = next[i].top;
            uint32_t old_dpi = next[i].dpi;
            next[i].hmon = mons[selected[i]].hmon;
            next[i].id = m.id;
            next[i].left = m.left;
            next[i].top = m.top;
            next[i].width = m.width;
            next[i].height = m.height;
            next[i].dpi = m.dpi;
            next[i].primary = m.primary != 0;
            is_new[i] = 0;
            size_changed[i] = (old_w != (int)m.width || old_h != (int)m.height) ? 1 : 0;
            rect_changed[i] = (old_left != m.left || old_top != m.top ||
                               old_w != (int)m.width || old_h != (int)m.height ||
                               old_dpi != m.dpi) ? 1 : 0;
            if (next[i].picture_slot >= 0 && next[i].picture_slot < FB_MAX_TARGETS) {
                picture_used[next[i].picture_slot] = 1;
            }
        } else {
            memset(&next[i], 0, sizeof(next[i]));
            next[i].active = 1;
            next[i].hmon = mons[selected[i]].hmon;
            next[i].id = m.id;
            next[i].left = m.left;
            next[i].top = m.top;
            next[i].width = m.width;
            next[i].height = m.height;
            next[i].dpi = m.dpi;
            next[i].primary = m.primary != 0;
            next[i].picture_slot = -1;
            next[i].present = 1;
            is_new[i] = 1;
            size_changed[i] = 1;
            rect_changed[i] = 1;
        }
    }
    // Release surfaces of removed targets before a new target can reuse their slot.
    if (g_host_kind == FB_HOST_PICTURE) {
        for (int j = 0; j < old_count; j++) {
            FbTarget *ot = &old_targets[j];
            if (!ot->active) {
                continue;
            }
            if (find_old_target(next, sel_count, ot->id) < 0) {
                fb_picture_detach(ot->picture_slot);
            }
        }
    }
    // Allocate free picture slots to new targets without disturbing kept slots.
    for (int i = 0; i < sel_count; i++) {
        if (next[i].picture_slot >= 0) {
            continue;
        }
        int slot = -1;
        for (int s = 0; s < FB_MAX_TARGETS; s++) {
            if (!picture_used[s]) {
                slot = s;
                break;
            }
        }
        if (slot < 0) {
            fb_err_set(err, err_len, "too many monitor targets for pictures");
            return 0;
        }
        picture_used[slot] = 1;
        next[i].picture_slot = slot;
    }

    int mpv_suspended = 0;
    int layout_changes_video_window = 0;
    if (!initial) {
        for (int i = 0; i < sel_count; i++) {
            if (is_new[i] || rect_changed[i]) {
                layout_changes_video_window = 1;
            }
        }
        if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MPV &&
            layout_changes_video_window) {
            (void)fb_mpv_suspend();
            mpv_suspended = 1;
        }
    }

    int created[FB_MAX_TARGETS];
    memset(created, 0, sizeof(created));
    for (int i = 0; i < sel_count; i++) {
        int hwnd_ok = next[i].hwnd && IsWindow(next[i].hwnd) ? 1 : 0;
        if (!hwnd_ok) {
            int visible = target_visible_on_attach(&next[i], 0);
            if (!create_target_window(&next[i], visible, err, err_len)) {
                for (int k = 0; k < i; k++) {
                    if (created[k]) {
                        destroy_target_window(&next[k]);
                    }
                }
                return 0;
            }
            created[i] = 1;
        } else if (rect_changed[i]) {
            int visible = target_visible_on_attach(&next[i], g_content_ready);
            if (!attach_window(next[i].hwnd, &next[i], g_parent, g_insert_after, visible)) {
                fb_err_set_win32(err, err_len, "SetParent/SetWindowPos", GetLastError());
                return 0;
            }
        }
    }

    if (g_host_kind == FB_HOST_PICTURE) {
        for (int i = 0; i < sel_count; i++) {
            if (initial || is_new[i] || size_changed[i]) {
                if (!picture_upload_target(&next[i], err, err_len)) {
                    for (int k = 0; k < sel_count; k++) {
                        if (created[k]) {
                            destroy_target_window(&next[k]);
                        }
                    }
                    return 0;
                }
            }
        }
    }

    // Commit the new target list before the video player is pointed at it.
    memcpy(g_targets, next, sizeof(g_targets));
    g_target_count = sel_count;

    // Hide removed targets immediately. MF targets are parked pending the
    // playback thread's confirmation of the new target epoch; other players
    // (and pictures) have no reference to the old window and destroy it now.
    for (int j = 0; j < old_count; j++) {
        FbTarget *ot = &old_targets[j];
        if (!ot->active) {
            continue;
        }
        if (find_old_target(g_targets, sel_count, ot->id) >= 0) {
            continue;
        }
        if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MF) {
            layout_defer_removal(ot);
        } else {
            destroy_target_window(ot);
        }
    }
    if (g_host_kind == FB_HOST_PICTURE) {
        image_sizes_prune();
    }

    if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MF) {
        if (!host_video_sync_targets()) {
            fb_err_set(err, err_len, "could not update the Media Foundation targets");
            return 0;
        }
        // Destroy pending windows if the player already confirmed the epoch;
        // otherwise the TARGETS event or pending timer finishes later.
        layout_finish_pending_removals();
    }
    if (mpv_suspended) {
        int paused = g_pause_state[0] != FB_PAUSE_MODE_PLAYING ? 1 : 0;
        if (!fb_mpv_resume(primary_target_hwnd(), paused, err, err_len)) {
            return 0;
        }
    }

    if (!initial) {
        int show = 1;
        if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MF) {
            show = (g_content_ready && !g_video_released) ? 1 : 0;
        }
        if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MPV) {
            show = 1;
        }
        if (show) {
            for (int i = 0; i < g_target_count; i++) {
                if (g_targets[i].active && g_targets[i].hwnd) {
                    show_window(g_targets[i].hwnd, g_insert_after);
                }
            }
        } else if (g_host_kind == FB_HOST_VIDEO && g_video_released) {
            for (int i = 0; i < g_target_count; i++) {
                if (g_targets[i].active && g_targets[i].hwnd) {
                    ShowWindow(g_targets[i].hwnd, SW_HIDE);
                }
            }
        }
    }
    return 1;
}

static int enumerate_select_and_apply(int initial, uint8_t *err, size_t err_len) {
    FbMonInfo mons[FB_MAX_TARGETS];
    int mon_count = enumerate_monitors(mons, FB_MAX_TARGETS);
    if (mon_count <= 0) {
        if (initial) {
            fb_err_set(err, err_len, "no monitors found");
            return 0;
        }
        return 1; // transient loss of all monitors (sleep): keep the old layout
    }
    uint64_t selected[FB_MAX_TARGETS];
    uint8_t sel_msg[512];
    memset(sel_msg, 0, sizeof(sel_msg));
    int sel_count = select_monitors_blood(mons, mon_count, g_monitor_kind, g_monitor_index,
                                          selected, FB_MAX_TARGETS, sel_msg, sizeof(sel_msg));
    if (sel_count <= 0) {
        if (initial) {
            fb_err_set(err, err_len, (const char *)sel_msg);
            return 0;
        }
        return 1;
    }
    if (g_host_kind == FB_HOST_VIDEO && g_video_player == FB_PLAYER_MPV) {
        // libmpv fallback stays on the first monitor of its selected set.
        if (sel_count > 1 && !g_fallback_note_printed) {
            (void)fprintf(stderr, "frame-blood: libmpv fallback runs on the first monitor of its set only\n");
            fflush(stderr);
            g_fallback_note_printed = 1;
        }
        sel_count = 1;
    }
    if (initial && (!g_parent || !IsWindow(g_parent))) {
        HWND parent = NULL;
        HWND insert_after = NULL;
        if (!resolve_target(1, &parent, &insert_after)) {
            fb_err_set(err, err_len, "could not find the Explorer desktop window");
            return 0;
        }
        g_parent = parent;
        g_insert_after = insert_after;
    }
    return apply_selected_layout(mons, mon_count, selected, sel_count, initial, err, err_len);
}

void layout_update_tick(void) {
    if (g_host_kind == FB_HOST_NONE || g_target_count <= 0) {
        return;
    }
    if (!g_parent || !IsWindow(g_parent)) {
        HWND p = NULL, ins = NULL;
        if (!resolve_target(0, &p, &ins)) {
            return;
        }
        g_parent = p;
        g_insert_after = ins;
    }
    uint8_t err[256];
    memset(err, 0, sizeof(err));
    (void)enumerate_select_and_apply(0, err, sizeof(err));
    layout_finish_pending_removals();
    desktop_guard_order();
}

int fallback_to_mpv_first(int requested_multi, uint8_t *err, size_t err_len) {
    FbMonInfo mons[FB_MAX_TARGETS];
    int mon_count = enumerate_monitors(mons, FB_MAX_TARGETS);
    uint64_t selected[FB_MAX_TARGETS];
    uint8_t sel_msg[512];
    memset(sel_msg, 0, sizeof(sel_msg));
    int sel_count = select_monitors_blood(mons, mon_count, g_monitor_kind, g_monitor_index,
                                          selected, FB_MAX_TARGETS, sel_msg, sizeof(sel_msg));
    int chosen = -1;
    if (sel_count > 0) {
        chosen = (int)selected[0];
    } else {
        chosen = primary_monitor_index_blood(mons, mon_count);
    }
    if (chosen < 0 || chosen >= mon_count) {
        fb_err_set(err, err_len, "no monitor for the libmpv fallback");
        return 0;
    }
    if ((requested_multi || sel_count > 1) && !g_fallback_note_printed) {
        (void)fprintf(stderr, "frame-blood: libmpv fallback runs on the first monitor of its set only\n");
        fflush(stderr);
        g_fallback_note_printed = 1;
    }
    destroy_all_target_windows(0);
    FbTarget t;
    memset(&t, 0, sizeof(t));
    t.active = 1;
    t.hmon = mons[chosen].hmon;
    t.id = mons[chosen].fact.id;
    t.left = mons[chosen].fact.left;
    t.top = mons[chosen].fact.top;
    t.width = mons[chosen].fact.width;
    t.height = mons[chosen].fact.height;
    t.dpi = mons[chosen].fact.dpi;
    t.primary = mons[chosen].fact.primary != 0;
    t.picture_slot = -1;
    t.present = 1;
    g_targets[0] = t;
    g_target_count = 1;
    g_video_player = FB_PLAYER_MPV;
    if (!create_target_window(&g_targets[0], 1, err, err_len)) {
        g_target_count = 0;
        g_video_player = FB_PLAYER_NONE;
        return 0;
    }
    return 1;
}
