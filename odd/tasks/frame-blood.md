# frame-blood

Port of [`aliumutidiz/frame-rust`](https://github.com/aliumutidiz/frame-rust) (live wallpaper engine) to Blood.
Reference pinned at v3.5.0, commit `01f5067`. Upstream moves fast; we do not chase it.

## Specs

- **S1** Own project named `frame-blood`, moving frame-rust to Blood ("pasarlo a blodd-lgan se va a llamar frame-blood").
- **S2** Open source under GPL-3.0-only ("lo quiero que esta abierto entonces no veo problema de usar GPL-3").
- **S3** Improve parts while moving them where Blood allows it ("mejoras en partes que vas a pasar a blood mejor").
  Rule: match upstream behavior first, improve second, with a measurement next to each performance claim.
- **S4** (proposed) Windows 10/11 x86-64 only for now, delivered as small working slices, not a line-by-line port of ~133K lines.
- **S5** Red and black identity that emphasizes "blood" ("el color tiene que ser asi como rojo con negro, hacineod enfasis a blood").
  Applies to the logo, app icon, tray icon, settings window and README. Palette approved with the T5.2 mockup (L52), taken from `blood-lang.org`:
  ground `#0A0A0A`, red `#DC1F3A` for the brand, selection, active state and primary buttons, light red `#F4475F` for small accents, dim red `#4B1A26` for icon tiles, text `#F2F2F2`, secondary text `#A9A9AB`.
  Errors need an icon and a label, because red alone already means "brand" here.
- **S6** Beat frame-rust and Wallpaper Engine on memory ("deberiamos de poder bajar la memoria reserva,da l el de uso , la idea es mejorar contro estos dos").
  Target on the L24 benchmark: private memory below 203 MB and working set below 102 MB, with the same picture quality and no dropped frames.
  Private memory is the number that counts. Trimming the working set only moves pages out of sight, so it never counts as a saving on its own.
- **S7** Automatic pause like the other two programs have ("ponga esto de pausado que tienen los dos").
  Pause when a fullscreen or maximized window covers the wallpaper's monitor, when the session is locked, and in battery saver; same defaults as frame-rust. `--no-pause` turns it off.
  After a longer pause, release the player and its memory, and continue from the same position on resume.

### Out of scope for now

Linux, Live2D, application (`.exe`) wallpapers, playlists, YouTube/streams, self-update, installer, translations.

## Design

| Area | Upstream | frame-blood | Reason |
|---|---|---|---|
| Desktop hosting | Win32 through `windows` crate | Same algorithm; flat Win32 calls and callbacks from Blood, COM in a thin C shim | T0: both work, but hand-counted vtable slots crash without compiler help |
| Static images | WebView2 (a browser) on Windows | `pkg/image` decode, native paint | Improvement: no browser process for a picture |
| Video, GIF | libmpv for video, WebView2 for GIF | libmpv for both | Flat C ABI, no COM; mpv also handles audio output |
| Scene and texture parsers | `pkg`, `scene` crates | Pure Blood package with no FFI and `caps: []` | Improvement: untrusted downloads, fuzzed with `blood test --fuzz` |
| Handles | RAII guards | `linear` types | Improvement: release exactly once, checked by the compiler |
| Scene renderer | wgpu + naga, ~43K lines | wgpu-native through a C shim, small subset first | Largest risk; gated by T7 |
| Scene scripts | QuickJS (rquickjs) | QuickJS C library, only if scenes ship | Workshop scripts are JavaScript, so Lua is not a substitute |
| Web wallpapers | wry + WebView2 | WebView2 through a C shim | COM-heavy |
| Settings UI | WebView2 UI | `pkg/ui` | Already has a Win32/D3D12 host |
| Processes | Manager + one worker per monitor | Same | A crash in a wallpaper does not kill the manager |

### Traps to carry over from upstream

- Create the window top-level, then `SetParent`. Creating it as a child directly fails on Windows 11 24H2.
- 24H2 parents to `Progman` behind `SHELLDLL_DefView`; older builds parent to the sibling `WorkerW`.
- The wallpaper window shares input with Explorer: a blocked message pump freezes desktop clicks.
- Explorer restart (`TaskbarCreated`) destroys the desktop hierarchy; windows must be reattached or recreated.
- Keep the video window visible when attaching mpv, set `stop-screensaver=no`, and drop players before their window.

## Tasks

- [ ] **T0** (S1) Probe Blood on Windows: callbacks, COM vtables, C shim, GUI executable, build times. Throwaway code.
- [x] **T1** (S1, S2) Repo skeleton: git, `LICENSE` (GPL-3.0-only), README with attribution and "modified port" notice, `package.blood`, passing `blood test`.
- [x] **T2** (S1, S3) `frame-blood image.png`: static image behind the desktop icons on one monitor.
  Accept: icons stay on top and clickable; survives an Explorer restart; clean exit restores the desktop.
- [x] **T3** (S1, S3) `frame-blood video.mp4`: looping video and GIF through libmpv.
  Accept: runs one hour without memory growth; RAM, CPU and GPU measured against upstream on the same file and machine.
- [ ] **T4** (S1) Daily use: all monitors, DPI, hotplug, pause on fullscreen, lock and battery.
- [ ] **T5** (S1, S3, S5) Manager: tray icon, minimal `pkg/ui` window, library, start with Windows, worker supervision.
  **First usable release.** Steps, in order:
  - [x] T5.1 Settings file, manager with tray icon (pause, quit), supervised wallpaper process.
  - [x] T5.2 Window in the red and black palette with the library, thumbnails, options and adding files. Accept: matches the approved mockup (L52), including its paused, missing file and empty states.
  - [ ] T5.3 App icon, no console window, optional start with Windows.
  - [ ] T5.4 A different wallpaper on each monitor, chosen from the library window (L60). After T5.3.
- [ ] **T6** (S1, S3) Parsers: `.pkg`, `.tex` (LZ4, DXT1/3/5), `project.json`, `scene.json`.
  Accept: upstream's synthetic test cases ported, output compared with upstream on real files, fuzzed without crashes.
- [ ] **T7** (S1) Scene gate: render one simple scene (image layers, one effect) with wgpu-native.
  Must settle how Wallpaper Engine shaders reach WGSL without naga in Blood. Go/no-go for T8.
- [ ] **T8** (S1) Scenes by feature: effects, particles, text, puppets, scripts. Split into its own document if T7 passes.
- [ ] **T9** (S1) Web wallpapers through WebView2.

Tests first for pure logic (target selection, geometry, pause policy, parsers). Desktop behavior needs a manual checklist.
Risk review on T2, T3, T5 (autostart), T6 and T9.

## Log

- **L1** Original request: "Quiero hacer un proyecto propio, podemos pasar que es frame-rustr y armar el plan para pasarlo a blodd-lgan se va a llamar frame-blood"
- **L2** No repository named `frame-rustr` was found. Identified as `aliumutidiz/frame-rust`; stated to the user, who did not object.
- **L3** User chose open source and GPL-3. Upstream is GPL-3.0-only, so this project uses the same version.
- **L4** User welcomed improvements in the ported parts. See S3.
- **L5** Upstream map read from source, not built. No binary fixtures are committed upstream, only synthetic builders inside tests.
- **L6** Blood 0.0.25 findings, read from docs and source and not yet run: C callbacks (`@c_fn`), function pointer calls (`@indirect`), C shims through `c_sources`. Missing: video decoding, audio output, JavaScript engine, BC texture codecs, tray icon. `pkg/ui` cannot reparent its windows, so wallpapers need their own window code. Windows support is experimental and Blood is pre-alpha: pin the version.
- **L7** User asked for a red and black identity as the project's distinctive look. See S5.
- **L8** User approved the plan and scope (S4 included). T1 starts now; T2 waits for the T0 result.
- **L9** T0 observed: flat Win32 calls, `EnumWindows` with a Blood callback, DXGI COM through `@indirect`, and the same COM call through a C shim all work. Decision: mix (see Design). Not run: GUI subsystem build, exe size, build times. T0 stays open for those.
- **L10** Antivirus: the user reported a Kaspersky detection; its name and path are not known yet. During T0, `ref.exe` and its copy `cref.exe` (throwaway clang builds) were denied execution and later disappeared, and PowerShell launches were denied for a while. No builds or runs until this is settled. No exclusions or workarounds.
- **L11** Release concern from L10: unsigned binaries that attach to the desktop and start with Windows are likely to be flagged. Decide on code signing and vendor false-positive reports before T5 ships.
- **L13** User could not find the Kaspersky alert and chose to continue. Builds resume. Rule: stop at the first antivirus block; never copy, rename, retry or exclude. T2 is not run on the real desktop until the user is told.
- **L14** T2 implemented and reviewed (risk and quality), uncommitted. Reported by the worker: 35 tests pass, check, lint and build clean; the user's 2560x1440 JPEG decodes and scales without a window in 0.36 s. T0 leftovers: exe 1.1 MB, cold build 16 s, warm 8 s, `blood test` 10 s. GUI subsystem build still not run.
- **L15** T2 stays open until the user's live run on Windows build 26300 (26H2, raised desktop path expected). Check: picture behind icons, icons clickable, colors and orientation right, Ctrl+C restores the desktop, then Explorer restart as a separate test.
- **L16** Open question: Explorer recovery no longer sends `0x052C`. On older classic desktops it may fall back to `Progman` instead of a new `WorkerW`. Untested.
- **L17** First live run (build 26300, two monitors): nothing visible. Observed from outside the process: the window is a visible child of `Progman`, directly behind `SHELLDLL_DefView`, right size, alpha 255, and its own DC holds the correct pixels. DWM does not show a GDI-painted layered child there. Upstream only tested that style on a synthetic host and ships DirectComposition. Decision: replace GDI painting with a DirectComposition surface (as in upstream `still_frame.rs`) and drop the GDI path.
- **L18** GDI replaced with a DirectComposition surface (hand-written vtables, slots checked against `dcomp.h`). Second live run: the user confirmed the picture is visible. Measured while showing it: 42 MB working set, 19 MB private, no CPU time added between two samples. No screenshot: the capture tool was paused. First run also left no window behind after Ctrl+C. Still open for T2: icon clicks confirmed by the user, and Explorer restart.
- **L19** The second live run stopped on Ctrl+Break with exit code 0. The user approved the initial local commit and asked to compare frame-blood, frame-rust and Wallpaper Engine during T3: same file, same machine, one at a time, all processes of each program added up.
- **L20** Commits in this repo use the GitHub account `diegoreyeszep99` and its noreply address, set in the repo-local Git config only. The initial commit was rewritten before any publication.
- **L21** The user declined the review of the DirectComposition and timer recovery code, so it has had no independent review.
- **L22** Direction after T3 (S3), approved by the user: try to replace the 99 MB libmpv with the decoders built into Windows (Media Foundation), and play GIF with Blood's own `image` package. Decide with the T3 measurements; libmpv is the baseline.
- **L23** T3 implemented (commit `68ed40f`): 57 tests pass; seen live by the user and in a screenshot, behind the icons; stops in 0.17 s with exit code 0. Files are checked by signature before the desktop is touched, and playlists are refused.
- **L24** Video benchmark, user's PC (RTX 3080 Ti), same 2560x1440 60 fps H.264 file, one program at a time, pause off or not triggered, 20 s samples. Averages (range):
  - frame-blood, 4 runs: private 211 MB (195-237), working set 198 MB, CPU 6.0% of one core (3.4-7.6), GPU 3D 2.0%, VRAM 228 MB.
  - frame-rust 3.5.0, 2 runs: private 203 MB (192-213), working set 102 MB (it trims it), CPU 7.7% (4.6-10.8), GPU 3D 1.8%, VRAM 228 MB, no dropped frames.
  - Wallpaper Engine, 3 runs, `wallpaper64` only: private 232 MB (221-244), working set 190 MB, CPU 5.8% (4.2-7.2), GPU 3D 2.8% (1.4-5.2), VRAM 227 MB. Uses Media Foundation. Its settings window opened during some runs; that memory is excluded, and it distorts GPU clocks and power, so decoder load and watts are not compared.
  - Reading: a tie within the noise. Not measured: frames actually shown by frame-blood and Wallpaper Engine.
- **L25** Still open for T3: one hour without memory growth. Next improvement: Media Foundation trial (L22).
- **L26** Memory investigation, hidden window, same clip, medians at 40 s (private / working set / VRAM): mpv before 223 / 202 / 228 MB; mpv tuned with `hwdec-extra-frames=0` and `swapchain-depth=1` 213 / 190 / 181 MB (applied, `d8f6c67`); minimal Media Foundation probe 166 / 96 / 107 MB. A bare D3D11 device already costs 54 MB private here. Tuned mpv cannot reach S6; Media Foundation can. Its open risks are being tested before it goes into the product.
- **L27** Automatic pause merged (`9c00517`); 71 tests pass. Live check: with a maximized window on the wallpaper's monitor the decoder and 3D load drop to 0%, and playback resumes after it closes. Windows on the other monitor do not pause it. Not checked live: fullscreen game, locked session, battery saver.
- **L28** S7 release after a long pause is not implemented: each release and reopen of libmpv leaves tens of MB to about 100 MB behind, also with plain mpv calls and none of our code. Revisit with Media Foundation.
- **L29** Media Foundation validated in a throwaway probe: GO as the main video path, libmpv optional for what Windows cannot open (GIF fails with `0xC00D36C4`). Private / working set / VRAM: 1440p 154 / 84 / 107 MB, no upward trend over 5 minutes, 0 late frames; 1080p 113 / 80; 4K 224 / 95, so a 4K source still misses the private target. Dropping the reader and the D3D11 device frees memory to about 48 MB with no growth over 6 cycles, and the first frame returns in 0.4-0.75 s, so S7 release is possible on this path. H.264, HEVC, VP9 and AV1 opened in mp4, webm and mkv as tested. Colors match a BT.709 reference.
- **L30** Design: a playback thread owns the reader, the D3D11 device and a two-buffer composition swapchain; the UI thread keeps only the window, messages and observer, and never decodes or presents.
- **L31** Media Foundation path in the product (`55a466c`), 79 tests pass. It plays live without loading libmpv. GIF, sound and unsupported files still use libmpv. The player is released after 30 s of pause (hidden window: about 10 MB private once settled, no growth over 5 cycles) and resumes at the same position.
- **L32** Final benchmark, live desktop, same clip and method as L24 with a 25 s warm-up and without conhost, 2 runs each, averages:
  - frame-blood: private 160 MB, working set 87 MB, VRAM 107 MB, CPU 2.2% of one core (0.5-3.9), GPU 3D 0.5%.
  - frame-rust: private 191 MB, working set 80 MB, VRAM 228 MB, CPU 6.7% (5.0-8.4), GPU 3D 2.3%, no dropped frames.
  - Wallpaper Engine (`wallpaper64` only): private 222 MB, working set 178 MB, VRAM 227 MB. CPU 5.4% and GPU 3D 1.2% from one run only: in the other it had paused.
  - S6: private and VRAM beat both. Working set meets the 102 MB target and beats Wallpaper Engine, but frame-rust measured 80 MB this time because it trims its working set. Decoder load is not compared: it depends on GPU clocks. Not measured: frames shown by frame-blood live, 4K sources.
- **L33** User confirmed live: the Media Foundation video looks right, and with a wallpaper running icons can be dragged and opened. T2 now lacks only the Explorer restart test. The one hour soak for T3 is running.
- **L34** T4 design: one process and one decoder for all monitors, one window and swapchain per monitor. `--monitor all|primary|N`, default `all`. A covered monitor stops presenting; decoding stops when every monitor is covered. The libmpv fallback stays on the primary monitor, because one player per monitor would cost about 200 MB each.
- **L35** One hour soak of `55a466c` on the live desktop (1440p 60 fps, pause off): private 159-163 MB, working set 87 MB falling to 68 MB, VRAM constant at 107 MB, handles 672 falling to 654, stopped in 0.07 s with exit code 0. CPU averaged 7.5% of one core, well above the 2.2% of L32, whose samples were only 20 s: the CPU ranking in L32 is not reliable and needs longer runs with the same clip. T3 is closed.
- **L36** T4 is on branch `feat/multi-monitor` (`1762965`), not merged. In hidden windows a second 1440p monitor adds 30 MB of VRAM and no measurable private memory. The risk review found two defects when a monitor is removed, either of which could end the program; fixes are in progress.
- **L37** Multi-monitor merged (`42c27ee`), 92 tests pass. The user confirmed the video live on both monitors. Live samples with two monitors: private 157-172 MB, working set 86-102 MB. One earlier sample read 353 MB of working set and did not repeat; cause unknown, watch it. Unplugging or switching displays live is not explicitly confirmed yet.
- **L38** Improvement over upstream (S3, S7): coverage must add windows up. Seen live: two windows side by side hid the whole left monitor, but no single one covered it, so the video kept decoding.
- **L39** probe.c (about 2200 lines of test code) ships inside the executable, because Blood 0.0.25 has no test-only C sources. Known, accepted for now.
- **L40** Live Explorer restart, build 26300: the program survived and reattached both windows, but the video stayed hidden. The new `Progman` had no child `WorkerW`, and one created later with `0x052C` appeared in front of our windows. Fix in progress: request the layer before attaching, at first start as well (a fresh boot has the same state), and add upstream's Z-order guard. Requesting the layer and moving our windows back behind the icons by hand made the video visible again, confirmed by the user. This settles L16. T2 stays open until the restart is repeated.
- **L41** Merged (`a7f1d02`), 101 tests pass: the desktop layer is requested before attaching, a Z-order guard runs every second, and coverage adds windows up. Live Explorer restart at 18:11:29 with `frame_blood` running since 18:11:17: both windows came back by themselves in the right order (icons, ours, `WorkerW`). T2 is closed.
- **L42** T4 still needs live confirmation of a display switch (Win+P), a fullscreen game, a locked session and battery saver. T5 starts with a probe of `pkg/ui` on Windows with Blood 0.0.25.
- **L43** T5 probe, Blood 0.0.25: `ui` builds and runs from this kind of project (`ui` and `ui.app` as `.Blood` deps). A manager with only a tray icon uses 3.5 MB private and 13 MB working set, against 2 / 10.7 MB upstream. An open `ui` window uses 177-191 MB private, keeps about 112 MB after it closes and grows 10-15 MB per reopen. `ui.desktop` does not build on Windows, so the file dialog needs our own C code. The stock switch and slider only support light and dark themes; custom palettes need styled controls.
- **L44** T5 architecture: (a) a small manager with the tray icon and settings, without `ui`; (b) the window in its own process, started on demand and gone when closed; (c) the wallpaper as a child process in a Job Object, controlled by a pipe and restarted with backoff if it crashes. One executable with subcommands, GUI subsystem, printing to the parent console when started from one. Settings in `%APPDATA%\frame-blood\settings.json`.
- **L45** T5.1 is written on `feat/manager` but not verified. Its freshly built `frame_blood.exe` (first build with GUI subsystem, tray icon, hidden child processes and a job object) disappeared right after the build, most likely removed by Kaspersky; the detection name is not known. Builds of that branch are stopped until the user reads the Kaspersky report. No exclusions, no variants to dodge the detection. L11 (signing, false-positive report to the vendor) moves ahead of T5.2.
- **L46** Kaspersky's own report confirms L10 and L45. `cref.exe` (T0): `VHO:Trojan.Win32.Convagent.gen`. The manager build: `VHO:Trojan-PSW.Win64.Warden.gen`, twice, by heuristic analysis of the file and before it ever ran. The builds up to T4 were never flagged, only placed in the low restriction group. A false positive is likely, since the file comes from our own source, but it needs the vendor's verdict. The user suspended the antivirus himself to continue T5.1. To do: report the final T5.1 build to Kaspersky, and sign releases.
- **L47** T5.1 finished on `feat/manager`, 122 tests pass; one full read by the lead and one risk review, nothing blocking left. Fixed before release: the manager used 98% of one core as soon as a child ran, because it waited on a pipe handle; now 0.06%. Manager alone: 3.6 MB private, 12.7 MB working set, against 2 / 10.7 upstream. The console subsystem stays until T5.3, because a GUI executable breaks waiting and exit codes in PowerShell. Tested with a stub child only; the live run with a real wallpaper is next.
- **L48** T5.1 live on the user's desktop (`1c51fd6`, 123 tests pass): the manager starts the video on both monitors, and the user confirmed the tray icon's Pause and Resume. First run failed because the settings folder was never created (`std.path.parent` ignores `\`); fixed with a test. Not confirmed yet: switching with `set` while it runs, Quit, tray notifications.
- **L49** Handoff. Next is T5.2, the library window. Decisions for it: separate process started on demand (L43, L44); white text for reading, dark red for fills and borders, bright red only for selection, focus, the primary button's state and the brand, since the probe's red-on-dark-red button text was hard to read; UI text in English. The user has seen a first sketch and has not asked for changes. Before building, show the user a mockup.
- **L50** Working rules agreed along the way: warn the user before a live run and let the user close a running `frame_blood` (it locks the exe; never kill it by name); one checkout for the user, `A:\projects\frame-blood`, with worktrees for agents only; stop when the antivirus removes something, no exclusions or evasion; commits as `diegoreyeszep99`, nothing published yet. The user suspended Kaspersky for T5.1 and was asked to turn it back on; it will probably remove new builds until the false positive (L46) is reported.
- **L51** Later, not started: GIF through Blood's `image` package, sound without libmpv, a 4K comparison, a longer CPU benchmark (L35), a report to Kaspersky, code signing.
- **L52** T5.2 mockup approved by the user ("si me gusta"), after rejecting a first one as clumsy ("quiero algo mas amigable, siempre respetando los colores de blood lang de anomaly pero que no se vea tosco"): `odd/mockups/t5.2-library.html`. The layout is the reference; its sample pictures are not in the repo. Red side rail with filters (all, videos and GIFs, pictures), large current wallpaper with pause, rounded cards, options on the right. Replaces the color rules of L49. Adding files moves from T5.3 to T5.2. Unproven: a custom window frame in `ui` on Windows; the fallback is the standard title bar.
- **L53** T5.2 design, from reading the `ui` 0.0.25 source (nothing built yet). `ui` has no custom window frame on Windows, so the window uses the standard dark title bar (L52 fallback). It also has no color filter, image fit, ellipsis, double click or SVG paths: the paused wallpaper is dimmed only, thumbnails are scaled beforehand, and icons are drawn on a canvas. Order: (a) window, library list and rendering, checked against the mockup; (b) link with the manager; (c) file dialog and video thumbnails.
  (b) Options and wallpaper reuse the existing path: save the settings, then send the reload message. That restarts the wallpaper process, with the old one kept until the new one is ready, so volume is saved when the slider is released. Pause, resume and reading the state use one new message to the manager, with a timeout. The window starts outside the wallpaper's job object. The library list goes in its own `library.json`, because the settings file check resets unknown versions.
- **L54** T5.2 built on `feat/library`, 172 tests pass (rerun by the lead), check and lint clean, exe 3.1 MB. One lead read, one risk review (partial: part of the drawing code and the tests were not read) and one quality review. Fixed before any live run: the file dialog could deadlock with its owner window, the per-monitor buttons never appeared because the monitor count was only set in tests, closing could wait on a long decode, and two windows could overwrite the list. Building `ui` needs the MSVC environment (README). Kaspersky removed nothing during these builds. Not run live yet: the window, the real file dialog, tray opening and high DPI.
- **L55** Handoff. T5.2 merged (`66c1fbc`) and first run live: the user confirmed the window opens and shows the preview. `Add files` does not work: `ui`'s `host_handle()` is a table id, not an HWND, so Windows rejects it as the dialog's owner and the dialog never opens; cancelling could also report a false error. The fix is in progress on `feat/library` in the worktree `%TEMP%\opencode\fb-library`, uncommitted, and must be proven with the real dialog. Then: verify, commit, merge, ask the user to close `frame_blood`, build (`vcvars64.bat` first) and test live Add files, Set as wallpaper, pause matching the tray, monitors 1/2/All, a second double click, and Quit with the window open. T5.2 stays open until the user confirms those. The user was given the steps to report the false positive to Kaspersky (L46); not confirmed as sent.
- **L56** The file dialog fix is merged, 174 tests pass (rerun by the lead). Proven with the real Windows dialog in a throwaway run from a test window: cancel returns nothing, one and two files return their exact paths, the owner window stays responsive, and closing with the dialog open takes 0.35 s. The run also exposed and fixed a 2 s stall on that close. Not proven yet: the click from the real library window. `A:\projects\frame-blood\frame_blood.exe` is still the build before this fix, because the user has it running. Next: the build and live checks listed in L55.
- **L57** Live with the L56 build: the user added all 44 Wallpaper Engine workshop videos of this PC through the real `Add files` dialog (45 items saved in `library.json`), set one and saw it on the desktop. All are H.264, from 640x360 to 3840x2160; 13 are 4K. Playing a 4K 30 fps one on both monitors through Media Foundation: 266 MB private, 101 MB working set, stable over 15 s, so 4K misses the private target of S6 as L29 predicted. Only the one video set as wallpaper is confirmed to play. Still open for T5.2: pause matching the tray, monitors 1/2/All, a second double click, Quit with the window open.
- **L58** 4K benchmark, H.264 3840x2160 30 fps, muted, primary 1440p monitor only, pause off, one program at a time, 3 runs each in rotated order, 25 s warm-up and 60 s samples; playback process only (no manager or tray). Averages (range):
  - frame-blood: private 267 MB (267-268), working set 100 MB, VRAM 201 MB, CPU 3.0% of one core (2.9-3.2), GPU 3D 3.5%, decode 50%, picture visible after 0.43 s (0.43-0.44).
  - frame-rust 3.5.0: private 283 MB (279-290), working set 132 MB (128-140; 27 MB in the warm-up right after it trims), VRAM 471 MB, CPU 5.1% (4.5-5.4), GPU 3D 5.5%, decode 48%, picture visible after 1.17 s (1.10-1.23).
  - Wallpaper Engine: INVALID, to be repeated. It was not playing during any sample (no decoder use; 3 MB private in two runs), with its settings window processes present, so its opening times are not trusted either.
  This settles the CPU doubt of L35 against frame-rust for this clip. Startup is warm (files already cached). The user confirmed Quit closes the manager and wallpaper; the `Not running` text with the window open was not reported.
- **L59** Wallpaper Engine 2.9.0.74 repeated for L58: same 4K clip and monitor, seen playing in screenshots and with decoder use, 3 samples of 60 s in ONE run (not three), taken about 15 minutes after the others and with a Discord stream on the second monitor. `wallpaper64` only, its settings window closed. Averages: private 384 MB, working set 340 MB, VRAM 420 MB, CPU 4.1% of one core (3.9-4.3), GPU 3D 4.2%, decode 44%.
  Its RAM is likely inflated: that run had shown a scene wallpaper first. In L58 a fresh start with only this video, but paused, read 287 MB private, 240 MB working set and the same 420 MB of VRAM. Opening time not measured: its window covered the watched area in L58, and it did not close on a normal close request, so it was not restarted. Forced closes in the benchmark scripts probably triggered the safe mode prompt the user saw; do not force-close it again.
- **L60** T5.2 closed: the user ran the live checks (pause, monitors 1/2/All, second double click, Quit with the window open) and answered "si funciono" for all of them together. New request, for later: "si presiono 1 y pongo un fondo que se ponga alli y si selecciono 2 y pogno otro fonod que sea individual, pero eso ya es como despues". Today one process and one decoder show the same file on every monitor (L34), and settings hold a single wallpaper, so this needs a settings change with migration (the version check resets unknown versions) and one decoder per distinct file. Memory with two different videos must be measured. The same file on all monitors must keep using one decoder.
- **L61** Handoff to a new chat. Next is T5.3: app and tray icon (the red drop of the approved mockup), no console window, optional start with Windows (off by default, switched from the library window); then T5.4. The user decided to report the false positive to Kaspersky later, once there are Git tags and packages, so L46's order changes: a build without a console may be removed again during T5.3, and the rule stays to stop and tell the user. A GUI executable breaks waiting and exit codes in PowerShell (L47): settle that first. T5.3 needs a risk review (autostart).
  Practical: build with the VS 2022 BuildTools `vcvars64.bat` and then `blood build`; the user must Quit `frame_blood` first because it locks the exe. Benchmark scripts are in `%TEMP%\opencode\bench` (`bench4.ps1`; do not reuse its forced close of Wallpaper Engine). Ideas not planned yet: show the Steam title from `project.json` instead of the file name, lower 4K memory (L58), apply volume and sound without restarting the wallpaper.
- **L62** T5.2 was written without loading the `blood` skill; the agents were only told to use `blood guide`. The rule is now in `AGENTS.md`. Before T5.3, give `library*.blood` a short review with the skill loaded and tell the user what is worth changing.
- **L12** T1 delivered, uncommitted. Reported by the worker: 4 tests pass, check and lint clean, exe exit codes correct.
