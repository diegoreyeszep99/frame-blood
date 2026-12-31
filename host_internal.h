// SPDX-License-Identifier: GPL-3.0-only
// Shared state and helpers between desktop.c (hosting, windows, player, pause)
// and layout.c (monitor enumeration/selection, layout diff and application).

#ifndef FB_HOST_INTERNAL_H
#define FB_HOST_INTERNAL_H

#include "fb_internal.h"

#define FB_PENDING_TIMER_ID 4u
#define FB_PENDING_TICK_MS 50u
#define FB_PAUSE_MODE_PLAYING 0u
#define FB_PAUSE_MODE_PAUSED 1u
#define FB_PAUSE_MODE_RELEASED 2u

typedef enum FbHostKind {
    FB_HOST_NONE = 0,
    FB_HOST_PICTURE,
    FB_HOST_VIDEO,
    FB_HOST_SCENE,
} FbHostKind;

typedef enum FbVideoPlayer {
    FB_PLAYER_NONE = 0,
    FB_PLAYER_MF,
    FB_PLAYER_MPV,
    FB_PLAYER_SCENE,
} FbVideoPlayer;

typedef struct FbMonitorFact {
    uint64_t id;
    int32_t left;
    int32_t top;
    uint32_t width;
    uint32_t height;
    uint32_t dpi;
    uint32_t primary;
} FbMonitorFact;

typedef struct FbMonInfo {
    FbMonitorFact fact;
    HMONITOR hmon;
} FbMonInfo;

typedef struct MonEnumCtx {
    FbMonInfo *out;
    int cap;
    int count;
    int total_count;
} MonEnumCtx;

typedef struct FbImageSize {
    uint32_t w;
    uint32_t h;
    uint8_t *bgra;
    size_t len;
    int used;
} FbImageSize;

// Lifecycle of one monitor target (all fields are owned and mutated only by
// the UI thread; the MF playback thread only receives a copy of id/hwnd/width/
// height/present through fb_mf_set_targets):
//   start:     selected; active=1, hwnd created/attached before the first sync.
//   covered:   covered=1/clear_ms drive pause hysteresis; present=0 tells the
//              player to keep the last frame without presenting new ones.
//   released:  g_video_released hides all targets and stops the MF thread;
//              the target remains active so layout updates keep its surface.
//   resumed:   present=1 and g_video_released=0 start a new playback generation.
//   changed:   id kept, geometry/dpi updated, hwnd reattached or recreated.
//   removal pending: a target dropped from the layout while MF may still use
//              its hwnd is hidden and moved to the UI-owned g_removing list;
//              it is destroyed only once fb_mf_targets_applied() confirms the
//              new target epoch (video event or pending timer tick), or after
//              the player thread is joined (cleanup/recovery/fallback).
//   removed:   dropped from g_targets, picture slot detached, pending window
//              destroyed; never left orphaned.
// hwnd, picture_slot, covered/clear_ms/present are UI-thread only; active and
// geometry are read by the UI thread and copied for the player.
typedef struct FbTarget {
    int active;
    uint64_t id;
    HMONITOR hmon;
    int32_t left;
    int32_t top;
    uint32_t width;
    uint32_t height;
    uint32_t dpi;
    int primary;
    HWND hwnd;
    int picture_slot;
    int covered;
    uint64_t clear_ms;
    int present;
} FbTarget;

// Shared host state defined in desktop.c.
extern HWND g_observer;
extern HWND g_parent;
extern HWND g_insert_after;
extern FbHostKind g_host_kind;
extern int g_content_ready;
extern FbTarget g_targets[FB_MAX_TARGETS];
extern int g_target_count;
extern uint32_t g_monitor_kind;
extern uint32_t g_monitor_index;
extern int g_fallback_note_printed;
extern int g_monitor_overflow_printed;
extern const uint8_t *g_image_rgba;
extern size_t g_image_len;
extern uint32_t g_image_w;
extern uint32_t g_image_h;
extern FbImageSize g_image_sizes[FB_MAX_TARGETS];
extern FbVideoPlayer g_video_player;
extern int g_video_released;
extern uint64_t g_pause_state[3];

// Hosting and window helpers defined in desktop.c and used by layout.c/probes.
int register_class(void);
HWND create_top_level_window(const FbTarget *t, int visible);
int attach_window(HWND hwnd, const FbTarget *t, HWND parent, HWND insert_after, int visible);
void show_window(HWND hwnd, HWND insert_after);
int resolve_target(int allow_trigger, HWND *out_parent, HWND *out_insert);
int target_visible_on_attach(const FbTarget *t, int has_content);
int host_video_sync_targets(void);
int host_threaded_player(void);
int host_player_targets_applied(void);
HWND primary_target_hwnd(void);
int dimensions_ok_bounds(uint32_t w, uint32_t h);
int create_target_window(FbTarget *t, int visible, uint8_t *err, size_t err_len);
void destroy_target_window(FbTarget *t);
int picture_upload_target(FbTarget *t, uint8_t *err, size_t err_len);
void destroy_all_target_windows(int detach_picture);

// Layout helpers defined in layout.c and used by desktop.c.
void image_sizes_free(void);
int image_size_get(uint32_t w, uint32_t h, FbImageSize **out,
                   uint8_t *err, size_t err_len);
int enumerate_select_and_apply(int initial, uint8_t *err, size_t err_len);
int fallback_to_mpv_first(int requested_multi, uint8_t *err, size_t err_len);
void layout_update_tick(void);
void layout_finish_pending_removals(void);
void layout_discard_pending(void);
void layout_defer_removal(const FbTarget *t);
int layout_pending_count(void);

#endif
