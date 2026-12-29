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
#define FB_MGR_HWND_ARG L"--manager-hwnd"
#define FB_MGR_STUB_ARG L"--fb-stub"
#define FB_MGR_CLI_QUIT_MSG (WM_APP + 50u)

#endif
