// SPDX-License-Identifier: GPL-3.0-only
// Win32 host for the frame-blood manager: hidden tray window, tray icon and
// menu, child processes in Job Objects, captured stderr log and message pump.
// Supervision decisions live in manager.blood.

#include "fb_internal.h"
#include "manager_protocol.h"
#include <shellapi.h>
#include <stdio.h>
#include <string.h>

#define FB_MGR_MAX_CHILDREN 8
#define FB_MGR_LOG_CAP 65536u
#define FB_MGR_EVENT_CAP 256
#define FB_MGR_TRAY_CB (WM_APP + 2u)
#define FB_MGR_TRAY_ID 1u
#define FB_MGR_EVENT_MENU_PAUSE 1u
#define FB_MGR_EVENT_MENU_QUIT 2u
#define FB_MGR_EVENT_CHILD_READY 3u
#define FB_MGR_EVENT_CHILD_FAILED 4u
#define FB_MGR_EVENT_CHILD_EXITED 5u
#define FB_MGR_EVENT_RELOAD 6u

typedef struct FbMgrEvent {
    uint32_t code;
    uint64_t a;
    uint64_t b;
} FbMgrEvent;

typedef struct FbMgrChild {
    int used;
    uint64_t token;
    DWORD pid;
    HANDLE job;
    HANDLE process;
    HWND observer;
    int ready;
    int failed;
    int exit_queued;
    HANDLE pipe_read;
    HANDLE log_file;
    uint64_t log_written;
} FbMgrChild;

static HWND g_mgr_hwnd;
static HINSTANCE g_mgr_hinst;
static int g_mgr_class_registered;
static UINT g_msg_ready;
static UINT g_msg_failed;
static UINT g_msg_pause;
static UINT g_msg_resume;
static UINT g_msg_quit;
static UINT g_msg_reload;
static UINT g_msg_taskbar;
static HANDLE g_single_mutex;
static HANDLE g_done_event;
static int g_console_handler_installed;
static int g_tray_added;
static int g_tray_wanted;
static int g_tray_paused;
static NOTIFYICONDATAW g_tray_nid;
static HICON g_tray_icon;
static FbMgrEvent g_events[FB_MGR_EVENT_CAP];
static int g_event_head;
static int g_event_count;
static FbMgrChild g_children[FB_MGR_MAX_CHILDREN];
static uint64_t g_next_token = 1u;

void fb_mgr_forget_child(uint64_t token);
static BOOL WINAPI mgr_console_ctrl(DWORD ctrl_type);
static int32_t fb_mgr_remove_tray_internal(void);

static void push_event(uint32_t code, uint64_t a, uint64_t b) {
    if (g_event_count >= FB_MGR_EVENT_CAP) {
        return;
    }
    int at = (g_event_head + g_event_count) % FB_MGR_EVENT_CAP;
    g_events[at].code = code;
    g_events[at].a = a;
    g_events[at].b = b;
    g_event_count++;
}

static void remove_events_for_token(uint64_t token) {
    int out = 0;
    for (int i = 0; i < g_event_count; i++) {
        FbMgrEvent ev = g_events[(g_event_head + i) % FB_MGR_EVENT_CAP];
        int child_event = ev.code == FB_MGR_EVENT_CHILD_READY || ev.code == FB_MGR_EVENT_CHILD_FAILED ||
                          ev.code == FB_MGR_EVENT_CHILD_EXITED;
        if (child_event && ev.a == token) {
            continue;
        }
        g_events[(g_event_head + out) % FB_MGR_EVENT_CAP] = ev;
        out++;
    }
    g_event_count = out;
}

static wchar_t *utf8_to_wide(const uint8_t *src, size_t len) {
    if (!src) {
        return NULL;
    }
    int need = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, NULL, 0);
    if (need <= 0) {
        return NULL;
    }
    wchar_t *out = (wchar_t *)HeapAlloc(GetProcessHeap(), 0, ((size_t)need + 1u) * sizeof(wchar_t));
    if (!out) {
        return NULL;
    }
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, (const char *)src, (int)len, out, need);
    out[need] = 0;
    return out;
}

static int64_t wide_to_utf8_out(const wchar_t *src, int src_len, uint8_t *out, size_t cap) {
    if (!out || cap == 0 || !src) {
        return -1;
    }
    int need = WideCharToMultiByte(CP_UTF8, 0, src, src_len, NULL, 0, NULL, NULL);
    if (need <= 0 || (size_t)need + 1u > cap) {
        return -1;
    }
    int got = WideCharToMultiByte(CP_UTF8, 0, src, src_len, (char *)out, (int)cap, NULL, NULL);
    if (got <= 0) {
        return -1;
    }
    out[got] = 0;
    return (int64_t)got;
}

static void copy_utf8_to_wide_fixed(const uint8_t *src, size_t len, wchar_t *dst, size_t cap) {
    if (!dst || cap == 0) {
        return;
    }
    dst[0] = 0;
    wchar_t *tmp = utf8_to_wide(src, len);
    if (!tmp) {
        return;
    }
    lstrcpynW(dst, tmp, (int)cap);
    HeapFree(GetProcessHeap(), 0, tmp);
}

static FbMgrChild *find_child_by_token(uint64_t token) {
    for (int i = 0; i < FB_MGR_MAX_CHILDREN; i++) {
        if (g_children[i].used && g_children[i].token == token) {
            return &g_children[i];
        }
    }
    return NULL;
}

static FbMgrChild *find_child_by_pid(DWORD pid) {
    if (pid == 0) {
        return NULL;
    }
    for (int i = 0; i < FB_MGR_MAX_CHILDREN; i++) {
        if (g_children[i].used && !g_children[i].exit_queued && g_children[i].pid == pid) {
            return &g_children[i];
        }
    }
    return NULL;
}

static int tray_add_internal(void) {
    if (!g_mgr_hwnd) {
        return 0;
    }
    if (!g_tray_icon) {
        g_tray_icon = LoadIconW(g_mgr_hinst, MAKEINTRESOURCEW(1));
        if (!g_tray_icon) {
            g_tray_icon = LoadIconW(NULL, IDI_APPLICATION);
        }
    }
    g_tray_nid.cbSize = sizeof(g_tray_nid);
    g_tray_nid.hWnd = g_mgr_hwnd;
    g_tray_nid.uID = FB_MGR_TRAY_ID;
    g_tray_nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    g_tray_nid.uCallbackMessage = FB_MGR_TRAY_CB;
    g_tray_nid.hIcon = g_tray_icon;
    BOOL ok = Shell_NotifyIconW(NIM_ADD, &g_tray_nid);
    g_tray_added = ok ? 1 : 0;
    return g_tray_added;
}

static void show_tray_menu(HWND hwnd) {
    HMENU menu = CreatePopupMenu();
    if (!menu) {
        return;
    }
    AppendMenuW(menu, MF_STRING, 1u, g_tray_paused ? L"Resume" : L"Pause");
    AppendMenuW(menu, MF_SEPARATOR, 0u, NULL);
    AppendMenuW(menu, MF_STRING, 2u, L"Quit");
    SetForegroundWindow(hwnd);
    POINT pt;
    GetCursorPos(&pt);
    UINT cmd = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON | TPM_NONOTIFY,
                              pt.x, pt.y, 0, hwnd, NULL);
    PostMessageW(hwnd, WM_NULL, 0, 0);
    DestroyMenu(menu);
    if (cmd == 1u) {
        push_event(FB_MGR_EVENT_MENU_PAUSE, 0u, 0u);
    } else if (cmd == 2u) {
        push_event(FB_MGR_EVENT_MENU_QUIT, 0u, 0u);
    }
}

static void child_message_to_event(UINT msg, WPARAM wp, int failed) {
    HWND child_hwnd = (HWND)wp;
    DWORD pid = 0;
    if (!child_hwnd || !IsWindow(child_hwnd)) {
        return;
    }
    if (GetWindowThreadProcessId(child_hwnd, &pid) == 0 || pid == 0) {
        return;
    }
    FbMgrChild *rec = find_child_by_pid(pid);
    if (!rec) {
        return;
    }
    if (failed) {
        if (!rec->failed) {
            rec->failed = 1;
            if (rec->observer == NULL) {
                rec->observer = child_hwnd;
            }
            push_event(FB_MGR_EVENT_CHILD_FAILED, rec->token, 0u);
        }
    } else {
        if (!rec->ready) {
            rec->ready = 1;
            rec->observer = child_hwnd;
            push_event(FB_MGR_EVENT_CHILD_READY, rec->token, 0u);
        }
    }
    (void)msg;
}

static LRESULT CALLBACK mgr_wnd_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (g_msg_taskbar != 0u && msg == g_msg_taskbar) {
        if (g_tray_wanted) {
            (void)tray_add_internal();
        }
        return 0;
    }
    if (g_msg_reload != 0u && msg == g_msg_reload) {
        push_event(FB_MGR_EVENT_RELOAD, 0u, 0u);
        return 0;
    }
    if (g_msg_ready != 0u && msg == g_msg_ready) {
        child_message_to_event(msg, wp, 0);
        return 0;
    }
    if (g_msg_failed != 0u && msg == g_msg_failed) {
        child_message_to_event(msg, wp, 1);
        return 0;
    }
    switch (msg) {
        case FB_MGR_TRAY_CB:
            if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
                show_tray_menu(hwnd);
            }
            return 0;
        case FB_MGR_CLI_QUIT_MSG:
            push_event(FB_MGR_EVENT_MENU_QUIT, 0u, 0u);
            return 0;
        case WM_CLOSE:
            push_event(FB_MGR_EVENT_MENU_QUIT, 0u, 0u);
            return 0;
        case WM_QUERYENDSESSION:
            return TRUE;
        case WM_ENDSESSION:
            if (wp != 0u) {
                push_event(FB_MGR_EVENT_MENU_QUIT, 0u, 0u);
            }
            return 0;
        default:
            return DefWindowProcW(hwnd, msg, wp, lp);
    }
}

static void register_manager_messages(void) {
    if (g_msg_ready == 0u) {
        g_msg_ready = RegisterWindowMessageW(FB_MGR_MSG_READY_NAME);
        g_msg_failed = RegisterWindowMessageW(FB_MGR_MSG_FAILED_NAME);
        g_msg_pause = RegisterWindowMessageW(FB_MGR_MSG_PAUSE_NAME);
        g_msg_resume = RegisterWindowMessageW(FB_MGR_MSG_RESUME_NAME);
        g_msg_quit = RegisterWindowMessageW(FB_MGR_MSG_QUIT_NAME);
        g_msg_reload = RegisterWindowMessageW(FB_MGR_MSG_RELOAD_NAME);
        g_msg_taskbar = RegisterWindowMessageW(L"TaskbarCreated");
    }
}

int32_t fb_mgr_init(void) {
    if (g_mgr_hwnd) {
        return 1;
    }
    register_manager_messages();
    g_mgr_hinst = GetModuleHandleW(NULL);
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = mgr_wnd_proc;
    wc.hInstance = g_mgr_hinst;
    wc.lpszClassName = FB_MGR_CLASS;
    if (!RegisterClassExW(&wc) && GetLastError() != ERROR_CLASS_ALREADY_EXISTS) {
        return 0;
    }
    g_mgr_class_registered = 1;
    g_mgr_hwnd = CreateWindowExW(WS_EX_TOOLWINDOW, FB_MGR_CLASS, L"frame-blood manager",
                                 WS_OVERLAPPED, 0, 0, 0, 0, NULL, NULL, g_mgr_hinst, NULL);
    if (!g_mgr_hwnd) {
        UnregisterClassW(FB_MGR_CLASS, g_mgr_hinst);
        g_mgr_class_registered = 0;
        return 0;
    }
    g_done_event = CreateEventW(NULL, TRUE, FALSE, NULL);
    g_event_head = 0;
    g_event_count = 0;
    g_tray_added = 0;
    g_tray_wanted = 0;
    g_tray_paused = 0;
    g_tray_icon = NULL;
    memset(&g_tray_nid, 0, sizeof(g_tray_nid));
    return 1;
}

static int32_t fb_mgr_remove_tray_internal(void) {
    if (g_tray_added && g_mgr_hwnd) {
        (void)Shell_NotifyIconW(NIM_DELETE, &g_tray_nid);
    }
    g_tray_added = 0;
    g_tray_wanted = 0;
    return 1;
}

void fb_mgr_cleanup(void) {
    (void)fb_mgr_remove_tray_internal();
    for (int i = 0; i < FB_MGR_MAX_CHILDREN; i++) {
        if (g_children[i].used) {
            uint64_t token = g_children[i].token;
            fb_mgr_forget_child(token);
        }
    }
    if (g_done_event) {
        SetEvent(g_done_event);
    }
    if (g_mgr_hwnd) {
        DestroyWindow(g_mgr_hwnd);
        g_mgr_hwnd = NULL;
    }
    if (g_mgr_class_registered) {
        UnregisterClassW(FB_MGR_CLASS, g_mgr_hinst);
        g_mgr_class_registered = 0;
    }
    if (g_console_handler_installed) {
        SetConsoleCtrlHandler(mgr_console_ctrl, FALSE);
        g_console_handler_installed = 0;
    }
    if (g_single_mutex) {
        CloseHandle(g_single_mutex);
        g_single_mutex = NULL;
    }
    if (g_done_event) {
        CloseHandle(g_done_event);
        g_done_event = NULL;
    }
    if (g_tray_icon) {
        if (g_tray_icon != LoadIconW(NULL, IDI_APPLICATION)) {
            DestroyIcon(g_tray_icon);
        }
        g_tray_icon = NULL;
    }
    g_event_head = 0;
    g_event_count = 0;
}

uint64_t fb_mgr_hwnd(void) {
    return (uint64_t)(uintptr_t)g_mgr_hwnd;
}

int64_t fb_mgr_self_path(uint8_t *out, size_t cap) {
    wchar_t wbuf[4096];
    DWORD n = GetModuleFileNameW(NULL, wbuf, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])));
    if (n == 0 || n >= sizeof(wbuf) / sizeof(wbuf[0])) {
        return -1;
    }
    return wide_to_utf8_out(wbuf, (int)n, out, cap);
}

int64_t fb_mgr_full_path(const uint8_t *path, size_t path_len, uint8_t *out, size_t cap) {
    wchar_t *wp = utf8_to_wide(path, path_len);
    if (!wp) {
        return -1;
    }
    wchar_t wbuf[4096];
    DWORD n = GetFullPathNameW(wp, (DWORD)(sizeof(wbuf) / sizeof(wbuf[0])), wbuf, NULL);
    HeapFree(GetProcessHeap(), 0, wp);
    if (n == 0 || n >= sizeof(wbuf) / sizeof(wbuf[0])) {
        return -1;
    }
    return wide_to_utf8_out(wbuf, (int)n, out, cap);
}

int32_t fb_mgr_acquire_single(const uint8_t *name, size_t name_len) {
    wchar_t *wname = utf8_to_wide(name, name_len);
    if (!wname) {
        return -1;
    }
    HANDLE h = CreateMutexW(NULL, FALSE, wname);
    HeapFree(GetProcessHeap(), 0, wname);
    if (!h) {
        return -1;
    }
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        CloseHandle(h);
        return 0;
    }
    g_single_mutex = h;
    return 1;
}

void fb_mgr_release_single(void) {
    if (g_single_mutex) {
        CloseHandle(g_single_mutex);
        g_single_mutex = NULL;
    }
}

int32_t fb_mgr_tray_add(const uint8_t *tooltip, size_t tooltip_len) {
    if (!g_mgr_hwnd) {
        return 0;
    }
    copy_utf8_to_wide_fixed(tooltip, tooltip_len, g_tray_nid.szTip, 128);
    g_tray_wanted = 1;
    return tray_add_internal();
}

int32_t fb_mgr_tray_remove(void) {
    return fb_mgr_remove_tray_internal();
}

int32_t fb_mgr_tray_tooltip(const uint8_t *tooltip, size_t tooltip_len) {
    if (!g_mgr_hwnd) {
        return 0;
    }
    copy_utf8_to_wide_fixed(tooltip, tooltip_len, g_tray_nid.szTip, 128);
    if (!g_tray_added) {
        return 0;
    }
    g_tray_nid.uFlags = NIF_TIP;
    return Shell_NotifyIconW(NIM_MODIFY, &g_tray_nid) ? 1 : 0;
}

int32_t fb_mgr_tray_notify(const uint8_t *title, size_t title_len, const uint8_t *text, size_t text_len) {
    if (!g_tray_added || !g_mgr_hwnd) {
        return 0;
    }
    copy_utf8_to_wide_fixed(title, title_len, g_tray_nid.szInfoTitle, 64);
    copy_utf8_to_wide_fixed(text, text_len, g_tray_nid.szInfo, 256);
    g_tray_nid.uFlags = NIF_INFO;
    g_tray_nid.dwInfoFlags = NIIF_INFO;
    return Shell_NotifyIconW(NIM_MODIFY, &g_tray_nid) ? 1 : 0;
}

void fb_mgr_set_paused(uint32_t paused) {
    g_tray_paused = paused != 0u ? 1 : 0;
}

static void drain_pipe(FbMgrChild *rec) {
    if (!rec || !rec->pipe_read) {
        return;
    }
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(rec->pipe_read, NULL, 0, NULL, &avail, NULL)) {
            DWORD err = GetLastError();
            if (err == ERROR_BROKEN_PIPE || err == ERROR_INVALID_HANDLE) {
                CloseHandle(rec->pipe_read);
                rec->pipe_read = NULL;
            }
            return;
        }
        if (avail == 0) {
            return;
        }
        char buf[1024];
        DWORD want = avail > (DWORD)sizeof(buf) ? (DWORD)sizeof(buf) : avail;
        DWORD got = 0;
        if (!ReadFile(rec->pipe_read, buf, want, &got, NULL) || got == 0) {
            return;
        }
        if (rec->log_file && rec->log_written < FB_MGR_LOG_CAP) {
            uint64_t room = FB_MGR_LOG_CAP - rec->log_written;
            DWORD n = (uint64_t)got < room ? got : (DWORD)room;
            DWORD wrote = 0;
            if (WriteFile(rec->log_file, buf, n, &wrote, NULL)) {
                rec->log_written += wrote;
            }
        }
    }
}

int32_t fb_mgr_wait(uint32_t timeout_ms) {
    if (!g_mgr_hwnd) {
        return 0;
    }
    HANDLE handles[FB_MGR_MAX_CHILDREN * 2];
    DWORD n_handles = 0;
    for (int i = 0; i < FB_MGR_MAX_CHILDREN; i++) {
        FbMgrChild *rec = &g_children[i];
        if (!rec->used || rec->exit_queued) {
            continue;
        }
        if (rec->process) {
            handles[n_handles++] = rec->process;
        }
        if (rec->pipe_read) {
            handles[n_handles++] = rec->pipe_read;
        }
    }
    if (timeout_ms > 10000u) {
        timeout_ms = 10000u;
    }
    (void)MsgWaitForMultipleObjectsEx(n_handles, n_handles ? handles : NULL, (DWORD)timeout_ms,
                                      QS_ALLINPUT, MWMO_INPUTAVAILABLE);
    MSG msg;
    while (PeekMessageW(&msg, NULL, 0u, 0u, PM_REMOVE)) {
        if (msg.message == WM_QUIT) {
            push_event(FB_MGR_EVENT_MENU_QUIT, 0u, 0u);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    for (int i = 0; i < FB_MGR_MAX_CHILDREN; i++) {
        FbMgrChild *rec = &g_children[i];
        if (!rec->used || rec->exit_queued) {
            continue;
        }
        drain_pipe(rec);
        if (rec->process && WaitForSingleObject(rec->process, 0u) == WAIT_OBJECT_0) {
            drain_pipe(rec);
            if (rec->pipe_read) {
                CloseHandle(rec->pipe_read);
                rec->pipe_read = NULL;
            }
            if (rec->log_file) {
                CloseHandle(rec->log_file);
                rec->log_file = NULL;
            }
            DWORD code = 0;
            if (!GetExitCodeProcess(rec->process, &code)) {
                code = 1;
            }
            rec->exit_queued = 1;
            push_event(FB_MGR_EVENT_CHILD_EXITED, rec->token, (uint64_t)code);
        }
    }
    return g_event_count > 0 ? 1 : 0;
}

int32_t fb_mgr_pop_event(uint32_t *code, uint64_t *a, uint64_t *b) {
    if (!code || !a || !b || g_event_count <= 0) {
        return 0;
    }
    FbMgrEvent ev = g_events[g_event_head];
    g_event_head = (g_event_head + 1) % FB_MGR_EVENT_CAP;
    g_event_count--;
    *code = ev.code;
    *a = ev.a;
    *b = ev.b;
    return 1;
}

int64_t fb_mgr_spawn(const uint8_t *cmd, size_t cmd_len, const uint8_t *log_path, size_t log_len) {
    if (!g_mgr_hwnd || !cmd || cmd_len == 0 || !log_path || log_len == 0) {
        return 0;
    }
    int slot = -1;
    for (int i = 0; i < FB_MGR_MAX_CHILDREN; i++) {
        if (!g_children[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return 0;
    }
    wchar_t *wcmd = utf8_to_wide(cmd, cmd_len);
    wchar_t *wlog = utf8_to_wide(log_path, log_len);
    if (!wcmd || !wlog) {
        if (wcmd) HeapFree(GetProcessHeap(), 0, wcmd);
        if (wlog) HeapFree(GetProcessHeap(), 0, wlog);
        return 0;
    }
    SECURITY_ATTRIBUTES sa;
    memset(&sa, 0, sizeof(sa));
    sa.nLength = sizeof(sa);
    sa.bInheritHandle = TRUE;
    HANDLE pipe_read = NULL;
    HANDLE pipe_write = NULL;
    HANDLE log_file = NULL;
    HANDLE job = NULL;
    PROCESS_INFORMATION pi;
    memset(&pi, 0, sizeof(pi));
    int ok = 0;
    if (!CreatePipe(&pipe_read, &pipe_write, &sa, 0)) {
        goto done;
    }
    (void)SetHandleInformation(pipe_read, HANDLE_FLAG_INHERIT, 0);
    log_file = CreateFileW(wlog, GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
    if (log_file == INVALID_HANDLE_VALUE) {
        log_file = NULL;
        goto done;
    }
    job = CreateJobObjectW(NULL, NULL);
    if (!job) {
        goto done;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits;
    memset(&limits, 0, sizeof(limits));
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits))) {
        goto done;
    }
    HANDLE nul = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    STARTUPINFOW si;
    memset(&si, 0, sizeof(si));
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = nul == INVALID_HANDLE_VALUE ? NULL : nul;
    si.hStdOutput = pipe_write;
    si.hStdError = pipe_write;
    BOOL created = CreateProcessW(NULL, wcmd, NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &si, &pi);
    if (nul != INVALID_HANDLE_VALUE && nul) {
        CloseHandle(nul);
    }
    if (!created) {
        const char *msg = "frame-blood: could not start the wallpaper process\n";
        DWORD wrote = 0;
        if (log_file) {
            (void)WriteFile(log_file, msg, (DWORD)strlen(msg), &wrote, NULL);
        }
        goto done;
    }
    if (!AssignProcessToJobObject(job, pi.hProcess)) {
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hProcess);
        CloseHandle(pi.hThread);
        goto done;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    CloseHandle(pipe_write);
    pipe_write = NULL;
    FbMgrChild *rec = &g_children[slot];
    memset(rec, 0, sizeof(*rec));
    rec->used = 1;
    rec->token = g_next_token++;
    rec->pid = pi.dwProcessId;
    rec->job = job;
    rec->process = pi.hProcess;
    rec->pipe_read = pipe_read;
    rec->log_file = log_file;
    job = NULL;
    pipe_read = NULL;
    log_file = NULL;
    ok = 1;
done:
    if (pipe_read) CloseHandle(pipe_read);
    if (pipe_write) CloseHandle(pipe_write);
    if (log_file) CloseHandle(log_file);
    if (job) CloseHandle(job);
    if (!ok && pi.hProcess) CloseHandle(pi.hProcess);
    HeapFree(GetProcessHeap(), 0, wcmd);
    HeapFree(GetProcessHeap(), 0, wlog);
    if (ok) {
        return (int64_t)g_children[slot].token;
    }
    return 0;
}

uint32_t fb_mgr_child_pid(uint64_t token) {
    FbMgrChild *rec = find_child_by_token(token);
    return rec ? (uint32_t)rec->pid : 0u;
}

int32_t fb_mgr_control(uint64_t token, uint32_t command) {
    FbMgrChild *rec = find_child_by_token(token);
    if (!rec || !rec->observer || !IsWindow(rec->observer)) {
        return 0;
    }
    UINT msg = 0;
    if (command == 0u) {
        msg = g_msg_pause;
    } else if (command == 1u) {
        msg = g_msg_resume;
    } else if (command == 2u) {
        msg = g_msg_quit;
    }
    if (msg == 0u) {
        return 0;
    }
    return PostMessageW(rec->observer, msg, (WPARAM)g_mgr_hwnd, 0) ? 1 : 0;
}

void fb_mgr_forget_child(uint64_t token) {
    FbMgrChild *rec = find_child_by_token(token);
    if (!rec) {
        return;
    }
    if (rec->process && WaitForSingleObject(rec->process, 0u) != WAIT_OBJECT_0) {
        if (rec->job) {
            (void)TerminateJobObject(rec->job, 1u);
        }
        (void)WaitForSingleObject(rec->process, 500u);
    }
    if (rec->pipe_read) {
        CloseHandle(rec->pipe_read);
        rec->pipe_read = NULL;
    }
    if (rec->log_file) {
        CloseHandle(rec->log_file);
        rec->log_file = NULL;
    }
    if (rec->job) {
        CloseHandle(rec->job);
        rec->job = NULL;
    }
    if (rec->process) {
        CloseHandle(rec->process);
        rec->process = NULL;
    }
    remove_events_for_token(token);
    memset(rec, 0, sizeof(*rec));
}

int32_t fb_mgr_process_alive(uint32_t pid) {
    if (pid == 0u) {
        return 0;
    }
    HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)pid);
    if (!h) {
        return 0;
    }
    DWORD code = 0;
    BOOL ok = GetExitCodeProcess(h, &code);
    CloseHandle(h);
    return (ok && code == STILL_ACTIVE) ? 1 : 0;
}

int32_t fb_mgr_notify_running(void) {
    register_manager_messages();
    HWND hwnd = FindWindowW(FB_MGR_CLASS, NULL);
    if (!hwnd) {
        return 0;
    }
    return PostMessageW(hwnd, g_msg_reload, 0u, 0u) ? 1 : 0;
}

int32_t fb_mgr_console_attach(void) {
    if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
        return 0;
    }
    HANDLE hout = GetStdHandle(STD_OUTPUT_HANDLE);
    if (!hout || hout == INVALID_HANDLE_VALUE || GetFileType(hout) == FILE_TYPE_UNKNOWN) {
        HANDLE c = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (c != INVALID_HANDLE_VALUE) {
            SetStdHandle(STD_OUTPUT_HANDLE, c);
        }
    }
    HANDLE herr = GetStdHandle(STD_ERROR_HANDLE);
    if (!herr || herr == INVALID_HANDLE_VALUE || GetFileType(herr) == FILE_TYPE_UNKNOWN) {
        HANDLE c = CreateFileW(L"CONOUT$", GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (c != INVALID_HANDLE_VALUE) {
            SetStdHandle(STD_ERROR_HANDLE, c);
        }
    }
    HANDLE hin = GetStdHandle(STD_INPUT_HANDLE);
    if (!hin || hin == INVALID_HANDLE_VALUE || GetFileType(hin) == FILE_TYPE_UNKNOWN) {
        HANDLE c = CreateFileW(L"CONIN$", GENERIC_READ | GENERIC_WRITE,
                               FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING, 0, NULL);
        if (c != INVALID_HANDLE_VALUE) {
            SetStdHandle(STD_INPUT_HANDLE, c);
        }
    }
    return 1;
}

static BOOL WINAPI mgr_console_ctrl(DWORD ctrl_type) {
    if (ctrl_type == CTRL_C_EVENT || ctrl_type == CTRL_BREAK_EVENT ||
        ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_LOGOFF_EVENT ||
        ctrl_type == CTRL_SHUTDOWN_EVENT) {
        if (g_mgr_hwnd) {
            PostMessageW(g_mgr_hwnd, FB_MGR_CLI_QUIT_MSG, 0u, 0u);
        }
        if (ctrl_type == CTRL_CLOSE_EVENT || ctrl_type == CTRL_LOGOFF_EVENT ||
            ctrl_type == CTRL_SHUTDOWN_EVENT) {
            if (g_done_event) {
                (void)WaitForSingleObject(g_done_event, 4000u);
            }
        }
        return TRUE;
    }
    return FALSE;
}

int32_t fb_mgr_console_ctrl_install(void) {
    if (g_console_handler_installed) {
        return 1;
    }
    if (SetConsoleCtrlHandler(mgr_console_ctrl, TRUE)) {
        g_console_handler_installed = 1;
        return 1;
    }
    return 0;
}
