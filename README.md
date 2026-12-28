# frame-blood

A live wallpaper engine for Windows, written in the [Blood](https://github.com/anomalyco/blood)
programming language. It is a modified port of
[aliumutidiz/frame-rust](https://github.com/aliumutidiz/frame-rust), pinned to
v3.5.0 (commit `01f5067`). This project is not affiliated with upstream.

## Status

Early work in progress. Static images and muted video play across one, several
or all monitors (`--monitor all|primary|N`, default all). Muted video uses one
Windows Media Foundation reader and decoder shared by one Direct3D 11 video
processor and two-buffer DirectComposition swapchain per monitor; libmpv is an
optional fallback for GIF, formats Media Foundation cannot open and sound.
Multi-monitor behavior is verified with hidden-window probes, not yet on a live
multi-monitor desktop; scenes, settings and the manager are still to come.

## Usage

```powershell
.\frame_blood.exe --version
.\frame_blood.exe --help
.\frame_blood.exe image <path> [--monitor all|primary|N]
.\frame_blood.exe video <path> [--monitor all|primary|N] [--volume 0..100] [--no-pause]
```

`--monitor` applies to both commands and defaults to `all`. Monitors are
numbered from 1 in a stable order: left to right, then top to bottom, then size
and device id (on the two-monitor layout here, 1 is the left monitor at
-2560,0 and 2 is the primary at 0,0). An invalid number prints an error listing
the monitors that exist with their size and position.

`image` decodes the picture once and scales it once per distinct selected
monitor size, then uploads one DirectComposition surface per monitor with that
monitor's centered cover crop. It is intended to show the picture behind the
desktop icons until Ctrl+C or the console is closed, and exiting is intended
to restore the desktop. PNG and JPEG are the primary formats (other formats
from `pkg/image` also decode). Presentation uses one-time WARP D3D11 uploads:
no GDI painting, swapchain, or per-frame render loop. Failures print a message
to stderr and exit non-zero; argument errors exit 2.

`video` loops a local regular `.mp4`, `.webm`, `.mkv` or animated `.gif` behind
the desktop icons until Ctrl+C or the console is closed, muted by default.
Muted `.mp4`, `.webm` and `.mkv` files use Media Foundation: one playback
thread owns one source reader and decoder, one D3D11 device, and per monitor a
video processor with its own cover crop and a two-buffer DirectComposition
swapchain. Present uses sync interval 0 so one monitor's refresh never delays
the others, and the shared QPC clock is independent of monitor refresh rates.
The UI thread only pumps messages and posts startup/error events. libmpv is not
loaded when Media Foundation plays the file. Animated GIFs go straight to
libmpv. If Media Foundation cannot open or decode a file, returns no
hardware-decoded frame, or when `--volume 0..100` enables sound, libmpv is
used when `libmpv-2.dll` is next to `frame_blood.exe` (currently sound is
routed to libmpv for volume and sync; Media Foundation never selects an audio
stream while muted); the libmpv fallback runs on the primary monitor only and
prints one line when more than one monitor was requested. Otherwise
frame-blood exits with a message that this format or sound needs libmpv and
points to this README. URLs, network paths, playlists and other extensions are
rejected before any window is created. Media Foundation reads the file as a
byte stream, so it cannot resolve external references or paths. Exiting stops
the playback thread before destroying the windows, including a bounded join
while it is reading a sample, and restores the desktop. Explorer restart
recovery reattaches every window while playing, paused and after the
long-pause release; destroyed windows are recreated and the player resumed at
the saved position.

Automatic pause is on by default and works per monitor: a covered monitor
stops presenting and keeps its last frame while the others continue, and a
monitor which becomes visible again rejoins at the current frame. Decoding
stops only when every selected monitor is covered, or while the session is
locked or Windows Battery Saver is active. With Media Foundation, pausing
stops decoding immediately and keeps the last frame visible. After 30 seconds
with every monitor covered, the reader and D3D11 device are released and all
windows are hidden, so the normal Windows wallpaper shows instead of black
(measured private memory falls to about 40-70 MB after release and near 10 MB
once the display driver settles; VRAM falls from 107 MB to 0 per target).
Resume rebuilds at the saved position with paced discard. libmpv keeps its
loaded player while paused (re-creating it leaked about 120 MB per cycle on
Windows) and does not release after the 30 second pause. Resume happens after
about two seconds of clear signals. `--no-pause` disables all detection and
pause. `image` does not pause.

Display changes while running are debounced, compared with the selected layout
by monitor id (added, removed, changed), and only added, removed or changed
targets are updated. A temporary loss of every monitor (sleep) keeps the
existing layout and player; the program exits only on a real error.

Running `image` or `video` changes the live desktop of the current session.

## License

[GPL-3.0-only](LICENSE). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)
for the frame-rust attribution, libmpv notices and prior MIT/Apache-2.0
notices. Ported desktop and player code carries attribution in `desktop.c`,
`picture.c`, `mpv.c`, `mf.c` and `target.blood`. Media Foundation is a
component of Windows; no additional codec binaries are distributed here.

## Requirements

- Windows 10 or 11, x86-64
- Blood 0.0.25 (pinned in `package.blood`)
- Clang 16+; native builds also need `lld-link`, MSVC C++ Build Tools and the Windows SDK
- Muted `.mp4`, `.webm` and `.mkv` video uses Windows Media Foundation and
  needs no extra DLL. Optional: an LGPL build of `libmpv-2.dll` placed next to
  `frame_blood.exe` in the repository root (`*.dll` is git-ignored; the DLL is
  not distributed in this repository) for animated GIF, formats Media
  Foundation cannot open on this machine, and `--volume` (routed to libmpv):
  use the copy installed with frame-rust in its `bin` folder, or download a
  build from [zhongfly/mpv-winbuild](https://github.com/zhongfly/mpv-winbuild),
  tag `2026-12-19-af46702b05`. Expected SHA-256:
  `cf0c240d16cb0c0761c700e9f1ba0a93f0722b77e2241b6521c1cd625665d069`.
  It is LGPL-2.1-or-later and is loaded dynamically at runtime from the
  executable's own directory with safe DLL search flags only when Media
  Foundation did not play the file, and is never loaded for muted supported
  video. `image`, `--version`, `--help` and muted supported video work without
  it; when a file needs libmpv and the DLL is missing, frame-blood prints a
  clear error naming libmpv-2.dll and this README.
- The C shim includes `windows.h`, so Clang needs the Windows SDK and MSVC
  headers and import libraries in the process environment. Run the commands
  from an x64 Developer PowerShell for VS, or set `INCLUDE` and `LIB` for the
  process, for example:

```powershell
$sdk = 'C:\Program Files (x86)\Windows Kits\10'
$ver = '10.0.26100.0'
$msvc = 'C:\Program Files (x86)\Microsoft Visual Studio\2022\BuildTools\VC\Tools\MSVC\14.44.35207'
$env:INCLUDE = "$sdk\Include\$ver\ucrt;$sdk\Include\$ver\shared;$sdk\Include\$ver\um;$msvc\include"
$env:LIB = "$sdk\Lib\$ver\ucrt\x64;$sdk\Lib\$ver\um\x64;$msvc\lib\x64"
```

## Build and test

```powershell
blood check
blood lint
blood test
blood build
```

`blood build` writes `frame_blood.exe` to the repository root. Hidden-window
libmpv pause and Media Foundation probes (play, loop, pause, release, resume,
stop, fallback, bad-file and multi-monitor one-decoder cases) run when
`FRAME_BLOOD_TEST_CLIP` names a local short video file; without it the probe
tests are skipped.
