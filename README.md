# frame-blood

A live wallpaper engine for Windows, written in the [Blood](https://github.com/anomalyco/blood)
programming language. It is a modified port of
[aliumutidiz/frame-rust](https://github.com/aliumutidiz/frame-rust), pinned to
v3.5.0 (commit `01f5067`). This project is not affiliated with upstream.

## Status

Early work in progress. Static images work on the primary monitor. Muted video
plays through Windows Media Foundation (built into Windows) with a hardware
decoder, Direct3D 11 video processor and DirectComposition swapchain; libmpv is
now an optional fallback for GIF, formats Media Foundation cannot open and
sound. Video and GIF playback is implemented, not yet verified on a live
desktop; scenes, settings and the manager are still to come.

## Usage

```powershell
.\frame_blood.exe --version
.\frame_blood.exe --help
.\frame_blood.exe image <path>
.\frame_blood.exe video <path> [--volume 0..100] [--no-pause]
```

`image` decodes and scales the picture to cover the primary monitor with a
centered crop before creating any window. It is intended to show the picture
behind the desktop icons until Ctrl+C or the console is closed, and exiting is
intended to restore the desktop. PNG and JPEG are the primary formats (other
formats from `pkg/image` also decode). Presentation uses DirectComposition
with a one-time WARP D3D11 upload: no GDI painting, swapchain, or per-frame
render loop. Failures print a message to stderr and exit non-zero; argument
errors exit 2.

`video` loops a local regular `.mp4`, `.webm`, `.mkv` or animated `.gif` behind
the desktop icons on the primary monitor until Ctrl+C or the console is
closed, muted by default. Muted `.mp4`, `.webm` and `.mkv` files use Media
Foundation: a playback thread owns the source reader, D3D11 device, video
processor and a two-buffer DirectComposition swapchain; the UI thread only
pumps messages and posts startup/error events. libmpv is not loaded when
Media Foundation plays the file. Animated GIFs go straight to libmpv. If
Media Foundation cannot open or decode a file, returns no hardware-decoded
frame, or when `--volume 0..100` enables sound, libmpv is used when
`libmpv-2.dll` is next to `frame_blood.exe` (currently sound is routed to
libmpv for volume and sync; Media Foundation never selects an audio stream
while muted); otherwise frame-blood exits with a message that this format or
sound needs libmpv and points to this README. URLs, network paths, playlists
and other extensions are rejected before any window is created. Media
Foundation reads the file as a byte stream, so it cannot resolve external
references or paths. Exiting stops the playback thread before destroying the
window, including a bounded join while it is reading a sample, and restores
the desktop. Explorer restart recovery works while playing, paused and after
the long-pause release; if the window is destroyed, the player is recreated
at the saved position.

Automatic pause is on by default: the video pauses while a fullscreen or
maximized window covers the wallpaper's monitor, while the session is locked,
or while Windows Battery Saver is active. Windows on other monitors are
ignored. With Media Foundation, pausing stops decoding immediately and keeps
the last frame visible. After 30 seconds of continuous pause its reader and
D3D11 device are released and the window is hidden, so the normal Windows
wallpaper shows instead of black (measured private memory falls to about
40-70 MB after release and near 10 MB once the display driver settles; VRAM
falls from 107 MB to 0). Resume rebuilds at the saved position with paced
discard. libmpv keeps its loaded player while paused (re-creating it leaked
about 120 MB per cycle on Windows) and does not release after the 30 second
pause. Resume happens after about two seconds of clear signals. `--no-pause`
disables all detection and pause. `image` does not pause.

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
stop, fallback and bad-file cases) run when `FRAME_BLOOD_TEST_CLIP` names a
local short video file; without it the probe tests are skipped.
