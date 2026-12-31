# frame-blood

A live wallpaper engine for Windows, written in the [Blood](https://github.com/anomalyco/blood)
programming language. It is a modified port of
[aliumutidiz/frame-rust](https://github.com/aliumutidiz/frame-rust), pinned to
v3.5.0 (commit `01f5067`). This project is not affiliated with upstream.

## Status

Early work in progress. Static images, video and part of Wallpaper Engine's
scenes (see [Wallpaper Engine scenes](#wallpaper-engine-scenes)) play across one, several
or all monitors (`--monitor all|primary|N|list`, default all), and each monitor
can show a different wallpaper chosen from the library window. Video, muted or
with sound, uses one Windows Media Foundation reader and decoder shared by one
Direct3D 11 video processor and two-buffer DirectComposition swapchain per
monitor, with audio rendered through WASAPI; libmpv is an optional fallback for
GIF and formats Media Foundation cannot open.
Multi-monitor playback, pause and Explorer-restart recovery were verified live
on a two-monitor desktop; a display switch (unplug or Win+P), a fullscreen game,
a locked session and battery saver are verified with hidden-window probes, not
yet live. The tray manager and the library window
with its own `library.json`, file picker, video thumbnails and manager link are
in place. The app icon, the GUI-subsystem build without a console window and
optional start with Windows are also in place. A different wallpaper per
monitor uses one child process and decoder per distinct file.

## Download

Windows 10 or 11, 64-bit. From the
[latest release](https://github.com/diegoreyeszep99/frame-blood/releases/latest)
take the installer (`-setup.exe`, no administrator rights needed) or the
portable `.zip`. Closing the window keeps the wallpaper running; quit from the
tray icon.

The files are not signed, so SmartScreen may warn before the first start and an
antivirus may flag them by mistake. Compare your download with `SHA256SUMS.txt`
in the release, or build it yourself from this repository.
## Usage

```powershell
.\frame_blood.exe                       # manager: tray icon, starts the stored wallpaper
.\frame_blood.exe set <path> [--monitor all|primary|N|list]  # store the wallpaper and tell a running manager
.\frame_blood.exe library               # open the library window
.\frame_blood.exe --version
.\frame_blood.exe --help
.\frame_blood.exe image <path> [--monitor all|primary|N|list]
.\frame_blood.exe video <path> [--monitor all|primary|N|list] [--volume 0..100] [--no-pause]
.\frame_blood.exe scene <project folder> [--monitor all|primary|N|list] [--no-pause]
```

`frame_blood.exe` is a GUI-subsystem program: started from a console it prints
to that console, and started without one it creates no console window.
PowerShell does not wait for it on plain redirection; use
`.\frame_blood.exe --version | Out-Host` to wait and read `$LASTEXITCODE`.

### Manager

With no arguments, `frame_blood.exe` runs a manager with one hidden window and
a tray icon: no other window is created. It is single instance through the
`Local\frame-blood-manager` named mutex; a second start with a console prints
that the manager is already running and exits 0, and a second start without a
console opens (or focuses) the library window instead. The manager retries
adding the tray icon every 2 seconds until Explorer accepts it. The tray
tooltip names the wallpaper, or summarizes "N wallpapers" when several files run.
Right-clicking the tray icon shows "Open library" first, then Pause/Resume and
Quit (English); double-clicking the tray icon also opens the library. Pausing sets
a user-pause cause in the same pause policy as automatic pause: it wins over
automatic resume and still releases the player after 30 seconds. For static
images pause has no visible effect. The library runs as its own process outside
the wallpaper Job Object, single instance through the
`Local\frame-blood-library` named mutex; a second `library` brings the existing
window to the front and exits. Closing the manager leaves the window open, and
it then shows "Not running". The window changes one settings field at a time
under a settings mutex and asks the manager to reload; the manager skips the
restart when nothing changed.

Settings live in `%APPDATA%\frame-blood\settings.json` (JSON, schema `version: 2`):

```json
{"version":2,"default":"C:\\pics\\a.png","wallpapers":{"2":"C:\\vids\\b.mp4"},"volume":50,"muted":true,"auto_pause":true}
```

`wallpapers` maps monitor numbers `"1"`..`"8"` or `"primary"` to paths; a
monitor without an entry uses the `"primary"` entry when it is the primary
monitor, else `default`. The library always writes monitor numbers. Version 1
files are migrated on load (`all` becomes `default`; `N` and `primary` become
map entries) and written back as version 2. Unknown fields are skipped; missing
fields use defaults. A corrupt or invalid file is copied to settings.json.bak
and replaced with defaults with a tray notification naming the .bak file; a
reload with an invalid file keeps the current wallpaper. Writes go
through a temporary file renamed over the target. `set <path>` accepts an
existing local regular file, stores its full path and notifies a running
manager to switch; `--monitor all` sets the default and clears per-monitor
entries while `primary`, `N` or a list write map entries. Without a manager it
only stores the wallpaper and says so. A stored wallpaper that no longer exists
is reported in a tray notification and not started.

The manager runs the wallpaper as a child of the same executable, using the
`image`, `video` or `scene` command plus an internal `--manager-hwnd <handle>` argument.
The child runs without a console window, in a Job Object with
KILL_ON_JOB_CLOSE, with stdout/stderr written directly to
%LOCALAPPDATA%\\frame-blood\\worker-<n>.log (one per wallpaper group, truncated
on each launch). Each distinct wallpaper file is one group with its own monitor
set, child and backoff; the same file on several monitors still uses one child
and one decoder, with sound on every monitor of the set. Switching starts the new
child for that group and
waits until it reports ready (15 s timeout), then asks the old child to quit, so
the desktop never flashes; if the new child fails, the old one keeps running
and a tray notification shows the reason. A retired child that ignores quit is
terminated through its Job Object after 3 s. Crashes restart with backoff
(1 s, 2 s, 4 s); a failure counts whether it came quickly, at the 15 s ready
timeout or after 31 s, and a run of 5 healthy minutes removes one earlier
failure. Four failures stop that wallpaper with a tray notification, then the
manager retries it while the file exists, after 8 s at first and then with
doubling delays of up to 5 minutes, or immediately when the same settings are
re-applied; a normal quit is not a crash. Pause, resume, quit
and shutdown reach every child and close their Job Objects, so no child is left
behind.

The manager and child exchange registered window messages (`FrameBloodManagerReady`,
`FrameBloodManagerFailed`, `FrameBloodManagerPause`, `FrameBloodManagerResume`,
`FrameBloodManagerQuit`, `FrameBloodManagerReload`), validated by the sender's
window handle and process id. `app.ico` holds the red drop icon (`#DC1F3A` on a
transparent ground, filling the frame with a small margin) at 16, 20, 24, 32,
40, 48, 64 and 256 px; regenerate it and a preview PNG at
`%TEMP%\opencode\fb-icon-preview.png` with `powershell -File tools/make_icon.ps1`.
The same icon is embedded in the exe, loaded at the DPI-correct small size for
the tray (and reloaded when Explorer re-adds the tray icon) and set on the
library window.

The exe uses the Windows GUI subsystem, so a process started without a console
creates no console window. At startup `main` attaches to the parent console
when there is one; redirected standard streams keep their handles, and only
missing ones are bound to the console. The manager calls `FreeConsole` before
its event loop and before spawning children, so Ctrl+C in a shell that has
already returned to its prompt cannot stop it; `image` and `video` stay
attached and still stop on Ctrl+C. A manager or library startup failure when no
console is attached shows a message box. In PowerShell, a GUI-subsystem program
is not waited on by plain redirection; pipe its output through a cmdlet such as
`.\frame_blood.exe --version | Out-Host` to wait for it and set `$LASTEXITCODE`
(`0` for success, `2` for argument errors). Redirecting to a file works in both
PowerShell and `cmd.exe`; `cmd.exe` does not wait for a GUI-subsystem program
interactively, so use `start /wait` or a pipe when its exit status matters.

### Wallpaper Engine scenes

If Wallpaper Engine is installed through Steam, "Add Wallpaper Engine" in the
library adds your subscribed scenes and videos with their titles and previews.
"Add folder" adds a single project. Web wallpapers are not supported and are
left out. Scenes use the shaders and materials of your own Wallpaper Engine
installation: frame-blood only reads them, and does not include or copy them.

Scenes are drawn with Direct3D 11 at up to 30 frames per second. Working today:
image layers with their position, colour and blending, effects with one or
several passes, and animated textures. Not working yet: particles, sound, text,
scripts, puppet animation, video textures, audio-reactive effects, bloom, camera
parallax, and 3D or perspective scenes.

The library marks a scene as "Partial" and says why when it finds something it
cannot draw. Most scenes are partial today, many only for lack of particles.
Some lose their main picture, and a scene can still look wrong without being
marked.
### Start with Windows

The library window's Options card has a "Start with Windows" switch, off by
default; its state is read from the registry when the window opens. Turning it
on writes the `frame-blood` value under
`HKCU\Software\Microsoft\Windows\CurrentVersion\Run` with the quoted full path
of `frame_blood.exe` and no arguments; turning it off removes that value. The
registry is the only record: nothing is stored in `settings.json` and the
manager is not notified or restarted. The switch shows on only when the value
is a string equal (ignoring case) to the quoted path of the current executable;
a stale path from another folder, another value type or a malformed value
shows off. Registry errors are returned to the window; on a failed change the
switch goes back and a notice shows the error code. An entry disabled in Task
Manager is still shown as on. To remove the entry by hand, turn the switch off,
or delete the `frame-blood` value from
`HKCU\Software\Microsoft\Windows\CurrentVersion\Run`, for example:
`reg delete "HKCU\Software\Microsoft\Windows\CurrentVersion\Run" /v frame-blood /f`.

`--monitor` applies to `image`, `video`, `scene` and `set`, defaults to `all`, and also
accepts a list such as `1,2` of 1-based monitor numbers. Monitors are
numbered from 1 in a stable order: left to right, then top to bottom, then size
and device id (on a two-monitor layout with the primary at 0,0, the left
monitor at -2560,0 is 1 and the primary is 2). An invalid number prints an error listing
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
`.mp4`, `.webm` and `.mkv` files use Media Foundation: one playback thread owns
one source reader and decoder, one D3D11 device, and per monitor a video
processor with its own cover crop and a two-buffer DirectComposition swapchain.
Present uses sync interval 0 so one monitor's refresh never delays the others,
and the shared QPC clock is independent of monitor refresh rates. The UI thread
only pumps messages and posts startup/error events. With `--volume 0..100`
enabling sound, the same playback thread selects the first audio stream, asks
the reader for 16-bit PCM matching the WASAPI mix format, renders it through a
shared-mode WASAPI event-driven client at the configured volume, starts the
client aligned with the first audio timestamp, and flushes and realigns it on
loop seams and pause. When the audio device cannot be opened, the mix format is
unsupported or the audio stream is rejected (for example an unsupported
codec), one `audio disabled` line is logged and the video keeps playing
silently; the file is not sent to libmpv. libmpv is not loaded when Media
Foundation plays the file. Animated GIFs go straight to libmpv. If Media
Foundation cannot open or decode a file or returns no hardware-decoded frame,
libmpv is used when `libmpv-2.dll` is next to `frame_blood.exe`; the libmpv
fallback runs on the first monitor of its selected set only and prints one line
when more than one monitor was requested. Otherwise frame-blood exits with a
message that this format needs libmpv and points to this README. URLs, network paths, playlists and other extensions are
rejected before any window is created. Media Foundation reads the file as a
byte stream, so it cannot resolve external references or paths. Exiting stops
the playback thread before destroying the windows, including a bounded join
while it is reading a sample, and restores the desktop. Explorer restart
recovery reattaches every window while playing, paused and after the
long-pause release; destroyed windows are recreated and the player resumed at
the saved position.

Automatic pause is on by default and works per monitor (the manager's Pause is
one more pause cause): a covered monitor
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
- `.mp4`, `.webm` and `.mkv` video with or without sound uses Windows Media
  Foundation and WASAPI and needs no extra DLL. Optional: an LGPL build of
  `libmpv-2.dll` placed next to `frame_blood.exe` in the repository root (`*.dll`
  is git-ignored; the DLL is not distributed in this repository) for animated
  GIF and formats Media Foundation cannot open on this machine: use the copy
  installed with frame-rust in its `bin` folder, or download a build from
  [zhongfly/mpv-winbuild](https://github.com/zhongfly/mpv-winbuild),
  tag `2026-12-19-af46702b05`. Expected SHA-256:
  `cf0c240d16cb0c0761c700e9f1ba0a93f0722b77e2241b6521c1cd625665d069`.
  It is LGPL-2.1-or-later and is loaded dynamically at runtime from the
  executable's own directory with safe DLL search flags only when Media
  Foundation did not play the file, and is never loaded for supported video.
  `image`, `--version`, `--help` and supported video work without it; when a
  file needs libmpv and the DLL is missing, frame-blood prints a clear error
  naming libmpv-2.dll and this README.
- The C shim includes `windows.h`, so Clang needs the Windows SDK and MSVC
  headers and import libraries in the process environment; a plain shell does
  not set them, so `blood build` fails to compile the C sources. Start an x64
  Native Tools or Developer PowerShell for Visual Studio, or call the Visual
  Studio (or Build Tools) installation's `VC\Auxiliary\Build\vcvars64.bat`, then
  run `blood check`, `blood lint`, `blood test` and `blood build`.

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

