# Third-party notices

frame-blood is a modified port of [frame-rust](https://github.com/aliumutidiz/frame-rust)
to the Blood programming language. It is licensed under the GNU General Public
License, version 3 only (GPL-3.0-only; see `LICENSE`).

## frame-rust

- Project: frame-rust, https://github.com/aliumutidiz/frame-rust
- Reference: v3.5.0, commit `01f50678f3bc2fa3439be3e409db7e9bc6feaf45`
- License: GPL-3.0-only
- Copyright: frame-rust Contributors

Code in frame-blood is ported and adapted from frame-rust. Those parts remain
under GPL-3.0-only, and frame-blood as a whole is distributed under the same
license.

## Media Foundation

Muted supported video playback uses Media Foundation, Direct3D 11 and
DirectComposition, components of Windows 10/11 supplied by the operating
system. No Media Foundation or codec binary is distributed in this repository.

## libmpv (optional fallback)

- Project: mpv, https://github.com/mpv-player/mpv (Windows build from
  https://github.com/zhongfly/mpv-winbuild, tag `2026-12-19-af46702b05`)
- License: GNU Lesser General Public License, version 2.1 or later
  (LGPL-2.1-or-later), built with `-Dgpl=false`
- Distribution: `libmpv-2.dll` is **not distributed in this repository**. It is
  optional and dynamically loaded at runtime by `mpv.c` from the directory of
  `frame_blood.exe` using `LoadLibraryExW` with safe search flags only when
  Media Foundation does not play the file (GIF, unsupported formats) or sound
  is requested with `--volume`. It is never loaded for muted video played by
  Media Foundation.
- Expected file: `libmpv-2.dll`, SHA-256
  `cf0c240d16cb0c0761c700e9f1ba0a93f0722b77e2241b6521c1cd625665d069`

### Prior frame-rust contributions (pre-GPLv3 relicensing, through v2.5.0)

Portions of frame-rust created up through release v2.5.0 were originally
contributed under a dual MIT OR Apache-2.0 license and are combined into the
GPL-3.0-only project under the GPLv3-compatible terms of those licenses. The
original copyright and permission notices are preserved below.

MIT License

Copyright (c) 2026 frame-rust Contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in
all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.

Apache License, Version 2.0

Copyright (c) 2026 frame-rust Contributors

Licensed under the Apache License, Version 2.0:
https://www.apache.org/licenses/LICENSE-2.0

## Blood

The executable contains the Blood runtime and standard packages (MIT, Copyright
(c) 2026 Anomaly) and the third-party code they include. Their full texts are in
`licenses/BLOOD-LICENSE.txt` and `licenses/BLOOD-THIRD-PARTY-NOTICES.md`.
