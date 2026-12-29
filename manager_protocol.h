// SPDX-License-Identifier: GPL-3.0-only
// Registered message names shared by the manager window (manager_host.c),
// the wallpaper child observer window (desktop.c) and the test stub (probe.c).

#ifndef FB_MANAGER_PROTOCOL_H
#define FB_MANAGER_PROTOCOL_H

#define FB_MGR_CLASS L"FrameBloodManagerWnd"
#define FB_MGR_MSG_READY_NAME L"FrameBloodManagerReady"
#define FB_MGR_MSG_FAILED_NAME L"FrameBloodManagerFailed"
#define FB_MGR_MSG_PAUSE_NAME L"FrameBloodManagerPause"
#define FB_MGR_MSG_RESUME_NAME L"FrameBloodManagerResume"
#define FB_MGR_MSG_QUIT_NAME L"FrameBloodManagerQuit"
#define FB_MGR_MSG_RELOAD_NAME L"FrameBloodManagerReload"
#define FB_MGR_MSG_STATE_NAME L"FrameBloodManagerState"
#define FB_MGR_REQUEST_QUERY 0u
#define FB_MGR_REQUEST_PAUSE 1u
#define FB_MGR_REQUEST_RESUME 2u
// State reply LPARAM: tag in the high 16 bits, bit 0 paused, bit 1 wallpaper running.
// Unknown requests return 0. Pause/resume are explicit (never toggles) and queued like
// tray events; the reply carries the manager's last published state before the queue
// applies the request, so callers poll again to observe the change.
#define FB_MGR_STATE_REPLY_TAG 0xFB5A0000ULL
#define FB_MGR_HWND_ARG L"--manager-hwnd"
#define FB_MGR_STUB_ARG L"--fb-stub"
#define FB_MGR_CLI_QUIT_MSG (WM_APP + 50u)

#endif
