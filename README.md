# frame-blood

A live wallpaper engine for Windows, written in the [Blood](https://github.com/anomalyco/blood)
programming language. It is a modified port of
[aliumutidiz/frame-rust](https://github.com/aliumutidiz/frame-rust), pinned to
v3.5.0 (commit `01f5067`). This project is not affiliated with upstream.

## Status

Early work in progress. Static images work on the primary monitor. Video and
animated GIF playback is implemented, not yet verified on a live desktop;
scenes, settings and the manager are still to come.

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
closed, muted by default. `--volume 0..100` enables sound at that volume.
URLs, network paths, playlists and other extensions are rejected before any
window is created. Playback uses libmpv attached to our embedded window with
Direct3D 11; exiting is intended to destroy the player before the window and
restore the desktop. Explorer restart is intended to recreate the window and
player if the window is destroyed.

Automatic pause is on by default: the video pauses while a fullscreen or
maximized window covers the wallpaper's monitor, while the session is locked,
or while Windows Battery Saver is active. Windows on other monitors are
ignored. Pausing keeps the loaded player and frees no memory (re-creating it
leaked about 120 MB per cycle in libmpv on Windows), and resumes after about
two seconds of clear signals. `--no-pause` disables all detection and pause.
`image` does not pause.

Running `image` or `video` changes the live desktop of the current session.

## License

[GPL-3.0-only](LICENSE). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)
for the frame-rust attribution, libmpv notices and prior MIT/Apache-2.0
notices. Ported desktop and player code carries attribution in `desktop.c`,
`picture.c`, `mpv.c` and `target.blood`.

## Requirements

- Windows 10 or 11, x86-64
- Blood 0.0.25 (pinned in `package.blood`)
- Clang 16+; native builds also need `lld-link`, MSVC C++ Build Tools and the Windows SDK
- Video needs an LGPL build of `libmpv-2.dll` placed next to `frame_blood.exe`
  in the repository root (`*.dll` is git-ignored; the DLL is not distributed
  in this repository): use the copy installed with frame-rust in its `bin`
  folder, or download a build from
  [zhongfly/mpv-winbuild](https://github.com/zhongfly/mpv-winbuild), tag
  `2026-12-19-af46702b05`. Expected SHA-256:
  `cf0c240d16cb0c0761c700e9f1ba0a93f0722b77e2241b6521c1cd625665d069`.
  It is LGPL-2.1-or-later and is loaded dynamically at runtime from the
  executable's own directory with safe DLL search flags. `image`, `--version`
  and `--help` work without it; a missing DLL prints a clear error naming the
  file and this README.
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

`blood build` writes `frame_blood.exe` to the repository root. The hidden-window
libmpv pause probe runs when `FRAME_BLOOD_TEST_CLIP` names a local short video
file; without it the probe test is skipped.
