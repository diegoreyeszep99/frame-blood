# frame-blood

A live wallpaper engine for Windows, written in the [Blood](https://github.com/anomalyco/blood)
programming language. It is a modified port of
[aliumutidiz/frame-rust](https://github.com/aliumutidiz/frame-rust), pinned to
v3.5.0 (commit `01f5067`). This project is not affiliated with upstream.

## Status

Early work in progress. Static images on the primary monitor are implemented,
not yet verified on a live desktop; video, scenes, settings and the manager are
still to come.

## Usage

```powershell
.\frame_blood.exe --version
.\frame_blood.exe --help
.\frame_blood.exe image <path>
```

`image` decodes and scales the picture to cover the primary monitor with a
centered crop before creating any window. It is intended to show the picture
behind the desktop icons until Ctrl+C or the console is closed, and exiting is
intended to restore the desktop. PNG and JPEG are the primary formats (other
formats from `pkg/image` also decode). Presentation uses DirectComposition
with a one-time WARP D3D11 upload: no GDI painting, swapchain, or per-frame
render loop. Failures print a message to stderr and exit non-zero; argument
errors exit 2.

Running `image` changes the live desktop of the current session. An Explorer
restart is intended to be handled by reattaching or recreating the wallpaper
window while the process keeps running.

## License

[GPL-3.0-only](LICENSE). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)
for the frame-rust attribution and its prior MIT/Apache-2.0 notices. Ported
desktop embedding code carries attribution in `desktop.c` and `target.blood`.

## Requirements

- Windows 10 or 11, x86-64
- Blood 0.0.25 (pinned in `package.blood`)
- Clang 16+; native builds also need `lld-link`, MSVC C++ Build Tools and the Windows SDK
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

`blood build` writes `frame_blood.exe` to the repository root.
