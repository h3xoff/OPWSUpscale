# OPWSUpscale

**DLSS, FSR 3.1, FSR 4 or XeSS in ONE PIECE WORLD SEEKER, in place of the game's TAA** - as anti-aliasing at full
resolution or as upscaling for more FPS. Plus a smoother GPU queue, lower CPU use and an on-screen hotkey panel.

![OPWSUpscale in ONE PIECE WORLD SEEKER at 3440x1440](docs/images/hero.jpg)

> [!IMPORTANT]
> **OptiScaler is NOT included.** You download, install and configure it yourself; this mod works with any upscaler
> OptiScaler supports (DLSS, FSR 3.1, FSR 4, XeSS). OPWSUpscale hands the game's frames to OptiScaler, and OptiScaler
> runs the upscaler you pick. See [Installation](#installation), step 3.

OPWSUpscale is an in-memory mod: the game's files are never changed, and nothing related to DRM or `steam_api` is
touched. It is the companion of [OPWSFix](https://github.com/h3xoff/OPWSFix) (frame-rate unlock, ultrawide
and high resolutions, mouse camera), whose ASI loader it uses.

## Features

- **An upscaler in place of the game's TAA.** The mod takes the inputs of the game's own TAA (colour, depth, motion
  vectors, camera jitter) and gives them to OptiScaler, which runs DLSS, FSR 3.1, FSR 4, XeSS or another upscaler it
  supports. The game's TAA draw is skipped while the upscaler is on.
- **Native AA or upscaling.** **F11** cycles the modes: Native AA (full resolution, anti-aliasing only), Quality
  (1/1.5), Balanced (1/1.7), Performance (1/2) and Ultra Performance (1/3). Post-processing and the UI stay at full
  resolution, the black outlines keep their full-resolution thickness and the textures keep their full-resolution
  detail (mip bias).
- **F10** switches between the upscaler and the game's TAA at any time, to compare. What you leave set with F10 and
  F11 is saved, so the game starts the way you left it.
- **Safe fallback.** Anything unexpected (OptiScaler missing, a failure, a frame OptiScaler did not write) leaves the
  frame to the game's TAA instead of a broken image.
- **GPU queue.** The game waits for the GPU to finish a frame before it sends the next one, so the GPU idles between
  frames. The mod sends the next frame earlier: about 3-6% more FPS expected where the GPU is the limit, the same
  image.
- **CPU savings.** The render thread sleeps instead of polling while it waits for the GPU (about 3 ms of CPU per frame
  when GPU-bound), and the asset loader stops spinning in empty loops. Same image and FPS, less CPU use.
- **On-screen HUD.** A small panel with the hotkeys of both mods and their state at startup (**Home** shows or hides
  it), and a short notice when a hotkey changes something.
- **Optional quality/performance switches** (`[Experiments]`, off by default, applied live): a shorter sun-shadow
  distance (`ShadowDistance`), SSR, AO or depth of field off, a minimum on-screen object size (`SmallObjectCull`) and
  shorter level-of-detail distances (`LodScale`). They were made to measure what each effect costs, and trade image
  quality for GPU time; see [Configuration](#configuration).

## Comparison

Zoomed crops at 3440x1440 (shown at 125%): the game's TAA, then FSR 4 through OptiScaler as Native AA and in Quality
mode. Any other upscaler OptiScaler supports is used the same way.

![Game TAA vs FSR 4 Native AA vs FSR 4 Quality, zoomed](docs/images/aa-compare.jpg)

Full frame: the game's TAA and FSR 4 Native AA.

![Game TAA vs FSR 4 Native AA, full frame](docs/images/aa-compare-full.jpg)

## On-screen HUD

The panel shows for 10 s once the first 3D scene has rendered; **Home** shows or hides it at any time. With OPWSFix
installed it also lists OPWSFix's keys.

![The startup hotkey panel](docs/images/hud-panel.jpg)

A hotkey press shows a short notice, for example `Upscaler: ON (F10)` or `Upscaler mode: Balanced (F11)`.

![A toggle notice](docs/images/hud-toast.jpg)

## Performance

Measured on the test system (Radeon RX 9070 XT, Ryzen 9 7900, 3440x1440 165 Hz) with FSR 4 through OptiScaler.

| Feature | Result on the test system |
|---|---|
| GPU queue (`[GpuQueue] Mode=1`) | ~+5% FPS where the GPU is the limit (116-124 vs 110-114 FPS); GPU idle time between frames 0.73 -> 0.40 ms |
| CPU savings (`[CPU]`) | Render thread CPU use 64-70% -> 30-37%, same FPS |
| `ShadowDistance=120` | +6% to +8.5% FPS |
| `SmallObjectCull=20` | +0.1% to +3.7% FPS (depends on the scene) |
| `LodScale=1.25` | +0.8% to +2.3% FPS |
| FSR 4 Quality vs the game's TAA | ~112-115 vs ~117 FPS in a heavy scene: slightly **slower** on this GPU |
| FSR 3.1 (`fsr31`, native DX11) vs FSR 4 (`ffx_12`) | ~1.1 ms vs ~1.75 ms per frame for the upscaler pass |

Why the upscaling modes gain little here: most of this game's GPU time is geometry (G-buffer and shadows) that does
not shrink with the render resolution, while the upscaler pass has a fixed cost. On a fast GPU the gain from fewer
pixels is about the cost of the upscaler, so pick the upscaler for its image (Native AA) or test the modes on your PC:
weaker GPUs and higher resolutions gain more.

Where the CPU is the limit, fewer pixels do not raise the FPS.

## Requirements

- **ONE PIECE WORLD SEEKER**, Steam version (build 4402468), on 64-bit Windows 10 or 11.
- **[OPWSFix](https://github.com/h3xoff/OPWSFix)**, or at least the Ultimate ASI Loader it installs as
  `winmm.dll` in the game folder. Installing OPWSFix first is the simple way.
- **[OptiScaler](https://github.com/optiscaler/OptiScaler)**, downloaded and installed by you (see below).
  OPWSUpscale was developed and tested with OptiScaler 10.0.0-pre1, a build from OptiScaler's
  [nightly release](https://github.com/optiscaler/OptiScaler/releases/tag/nightly) (newer nightly builds replace it
  there). The stable releases (0.9.x) were not tested; they have the same NGX interface the mod uses and are expected
  to work, with `Dx11Upscaler=fsr31_12` in place of `ffx_12` for FSR 4 (see the table in step 3). Without OptiScaler
  the upscaler stays off; the GPU queue, CPU savings and HUD still work.
- A GPU that runs the upscaler you pick:

  | Upscaler | GPU |
  |---|---|
  | DLSS | NVIDIA GeForce RTX. DLSS also needs NVIDIA's `nvngx_dlss.dll`, which the game does not ship; see OptiScaler's documentation for where to put it. |
  | FSR 4 | AMD Radeon RX 9000 (RDNA 4). OptiScaler's documentation also lists RDNA 3 desktop GPUs. |
  | FSR 3.1 | Any modern GPU |
  | XeSS | Any modern GPU (through dx11on12, `xess_12`); OptiScaler's native DX11 XeSS (`xess`) is Intel Arc only |

  Tested on the test system: FSR 4 (`Dx11Upscaler=ffx_12`) and FSR 3.1 on a Radeon RX 9070 XT. DLSS goes through the
  same path in OptiScaler but was not tested (no NVIDIA GPU).
- In the game's options: anti-aliasing set to **TAA**. The upscaler takes its inputs from the TAA; with another
  anti-aliasing setting nothing is replaced.

## Installation

Close the game first. `<game folder>` is the folder that contains `OPWS.exe`.

1. **Install OPWSFix** ([instructions](https://github.com/h3xoff/OPWSFix)). It puts the Ultimate ASI Loader
   (`winmm.dll`) into the game folder.
2. **Install OPWSUpscale.** Download `OPWSUpscale-1.0.1.zip` from the
   [releases](https://github.com/h3xoff/OPWSUpscale/releases) and extract it into a folder of its own, **not**
   into the game folder, `scripts\` or `plugins\` (the ASI loader would load the package's copy too). The
   recommended place is a subfolder of the game folder, such as `<game folder>\OPWSUpscale-1.0.1`.
   - **Double-click `install.cmd`** when the extracted `OPWSUpscale-1.0.1` folder is inside the game folder (directly
     or one folder below it), or when the game is in the default Steam library
     (`C:\Program Files (x86)\Steam\steamapps\common`). It then finds the game by itself.
   - **Otherwise** (for example the package is in `Downloads` and the game is in another Steam library), open a
     command prompt in the package folder and pass the game folder:
     ```
     install.cmd "<game folder>"
     ```
   It copies `OPWSUpscale.asi` and `OPWSUpscale.ini` into `<game folder>\scripts\`. On an update your ini is kept and
   the new one is put next to it as `OPWSUpscale.ini.new`.
3. **Install OptiScaler** (not part of this package):
   - Download it from [OptiScaler's releases](https://github.com/optiscaler/OptiScaler/releases) (the tested build
     came from its [nightly release](https://github.com/optiscaler/OptiScaler/releases/tag/nightly); see
     [Requirements](#requirements)) and extract **all** its files into the game folder, next to `OPWS.exe`.
   - Rename `OptiScaler.dll` to **`dxgi.dll`**, or run the setup script that comes with OptiScaler and choose
     `dxgi.dll`. Do **not** choose `winmm.dll`: that name belongs to the ASI loader. Follow
     [OptiScaler's installation guide](https://github.com/optiscaler/OptiScaler/wiki/Installation) for the details.
   - Pick the upscaler in `OptiScaler.ini`, `[Upscalers]` section, key `Dx11Upscaler` (or later in OptiScaler's
     in-game menu, **Insert**):

     | `Dx11Upscaler` | Upscaler |
     |---|---|
     | `ffx_12` | FSR 3.1 or FSR 4 through dx11on12 (OptiScaler 10.0.0 nightly builds; FSR 4 on supported AMD GPUs). Used on the test system. |
     | `fsr31_12` | The same in the stable OptiScaler 0.9.5: dx11on12, FSR 4 on supported AMD GPUs (not tested) |
     | `fsr31` | FSR 3.1, native DX11 |
     | `dlss` | DLSS (NVIDIA RTX; needs NVIDIA's `nvngx_dlss.dll`, which the game does not ship) |
     | `xess_12` | XeSS through dx11on12 |
     | `xess` | XeSS, native DX11 (Intel Arc only) |
     | `fsr22`, `fsr22_12`, `fsr21_12` | Older FSR 2 versions; `auto` = `fsr22` |

     The values differ between OptiScaler versions: the comments in your `OptiScaler.ini` are the reference.
   - **Set `Dxgi=false`** in `OptiScaler.ini`, section `[Spoofing]` (recommended). That turns off OptiScaler's GPU
     spoofing, which reports an NVIDIA GPU to the game and by default is on for AMD and Intel GPUs (see the comments in
     your `OptiScaler.ini`). The game reads the GPU vendor when it creates its device and records its depth prepass
     differently on AMD, so with spoofing on, an AMD GPU may render differently from the tested setup (and the
     `[Experiments] FullPrepass` switch has no effect). The mod calls OptiScaler directly and does not need spoofing.
     All the test-system measurements were taken with `Dxgi=false`. OptiScaler's setup script sets it when you answer
     "No" to the DLSS-inputs question.
   - Also recommended in `OptiScaler.ini`:
     - If you set `LogToFile=true` (`[Log]`) to get `OptiScaler.log`, also set `LogLevel=2` (Info): the default level
       is Trace, which costs time every frame.
     - Leave `UseDelayedInit` (`[Dx11withDx12]`) at its default, `false`.
4. **In the game**, keep the anti-aliasing on **TAA**. About 3 s after the game starts the upscaler turns on. Press
   **Insert** to open OptiScaler's menu: it shows which upscaler runs and lets you switch to another one.

## Uninstall

- Run `uninstall.cmd` from the package folder: by double-click in the same cases as `install.cmd`, otherwise from a
  command prompt as `uninstall.cmd "<game folder>"`. It removes `scripts\OPWSUpscale.asi`, its log and
  `OPWSUpscale.ini.new`. Your `scripts\OPWSUpscale.ini` is kept (delete it by hand if you no longer need it).
  OPWSFix, the ASI loader and OptiScaler are not touched.
- To remove OptiScaler, run the removal script that comes with it, or delete `dxgi.dll`, `OptiScaler.ini`,
  `OptiScaler.log` and the other files and folders it added to the game folder (see
  [OptiScaler's uninstall guide](https://github.com/optiscaler/OptiScaler/wiki/Uninstallation)).
- To remove both mods, uninstall OPWSUpscale first, then OPWSFix.

## Hotkeys

| Key | What it does |
|---|---|
| **F10** | Upscaler on/off (the upscaler or the game's TAA). After an upscaler error, tries again. |
| **F11** | Next mode: Native AA, Quality, Balanced, Performance, Ultra Performance |
| **Home** | Show/hide the HUD panel |

OptiScaler's own keys (not part of this mod): **Insert** opens OptiScaler's menu, **PageUp** shows its FPS overlay
and **PageDown** cycles the overlay's modes. OPWSFix's keys (**F4** mouse camera, **F7** variable timestep) also
appear in the HUD.

The keys react only while the game window has the focus. They can be changed in `scripts\OPWSUpscale.ini`
(`[Upscaler] ToggleKey`, `[Upscaler] ModeKey`, `[HUD] ShowKey`; `none` turns a key off).

What you choose with **F10** (upscaler on/off) and **F11** (mode) is written to `StartOn` and `Mode` in the ini, so
the next start keeps it. `[Upscaler] SaveState=0` turns that off (an ini kept from 1.0.0 has no `SaveState` line
and behaves as `SaveState=1`; add the line to change it).

## Configuration

The settings are in `<game folder>\scripts\OPWSUpscale.ini`; every key is documented in the file. Changes apply at
the next game start, except the settings marked `(live)` in the file, which apply a second or two after you save it.
The highlights:

| Setting | Default | Meaning |
|---|---|---|
| `[Upscaler] Enabled` | `1` | `0` = the mod never touches the image. |
| `[Upscaler] StartOn` | `1` | `0` = start with the game's TAA (F10 turns the upscaler on). F10 updates it (see `SaveState`). |
| `[Upscaler] Mode` | `Quality` | Starting mode: `NativeAA`, `Quality`, `Balanced`, `Performance`, `UltraPerformance`. F11 updates it (see `SaveState`). |
| `[Upscaler] SaveState` | `1` | `1` = what you choose with F10 and F11 is saved to `StartOn` and `Mode` (comments and layout of the file are kept); `0` = they change only when you edit them. |
| `[Upscaler] Sharpness` | `0` | Sharpening handed to the upscaler, 0 to 1. OptiScaler's menu has its own setting too. |
| `[Upscaler] OutlineThinning` | `0.25` | (live) Thins the black outlines more at lower resolutions, 0 to 0.6. |
| `[Upscaler] MipBiasOffset` | `0` | (live) Texture sharpness in upscaling modes: -0.5 or -1 = sharper, more shimmering. |
| `[GpuQueue] Mode` | `1` | (live) `1` = early release of the next frame, `0` = the game's own pacing. |
| `[CPU] QuietGpuWait`, `AssetYieldSleep` | `1` | (live) The CPU savings. |
| `[HUD] Enabled`, `StartupSeconds`, `Position`, `Scale`, `Toasts` | `1`, `10`, `TopLeft`, `0` (auto), `1` | The HUD. |

Optional switches in `[Experiments]` (live; the defaults keep the game's own behaviour). They were made to measure
what each effect costs; the ones the ini marks "measurement only" change the whole scene and are not meant for normal
play:

| Setting | Meaning |
|---|---|
| `ShadowDistance` | Sun shadow distance in metres, 50 to 200 (the game uses 200; `0` = the game's). Shorter = fewer objects in the shadows; distant shadows end sooner. The volumetric fog keeps its range. |
| `ShadowLastSplit` | Where the last shadow cascade ends, 0.3 to 0.95 of the distance (the game uses 0.65; `0` = the game's). |
| `SmallObjectCull` | Minimum on-screen size in pixels for an object to be drawn, 1 to 64 (the game uses 10; `0` = the game's). Measurement only: applies to the whole scene. |
| `LodScale` | Level-of-detail distances times this value, 0.5 to 2 (`0` = the game's). Measurement only. Above 1 = simpler models sooner, and objects that fade with distance vanish closer. |
| `SSR`, `AO`, `DoF` | `0` turns that effect off (only when it is on in the game's options). |

The developer tools (performance log, GPU timers, A/B tests) are off by default; see
[docs/technical.md](docs/technical.md).

## Troubleshooting and FAQ

**Where are the logs?** `<game folder>\scripts\OPWSUpscale.log` (this mod; written again at every start, so copy it
before relaunching), `OptiScaler.log` in the game folder (when OptiScaler's `LogToFile=true`), and OPWSFix's
`scripts\OPWSFix.log`, which also records crashes.

**Which upscaler is running?** OptiScaler decides: its menu (**Insert**) and `OptiScaler.log` show it. When the mod's
part is ready, `OPWSUpscale.log` says `Upscaler: feature created in ... ms`.

**The log says `Upscaler: OptiScaler not found (no loaded module exports the NGX D3D11 API; install it as dxgi.dll)`.**
OptiScaler is missing or not loaded. Check that `dxgi.dll` (the renamed `OptiScaler.dll`) is in the game folder next
to `OPWS.exe`, together with OptiScaler's other files. `install.cmd` also notes when there is no `dxgi.dll`.

**The HUD shows the upscaler as `unavailable` or `error`.** `unavailable`: the upscaler cannot run in this session, and
`OPWSUpscale.log` says why (lines starting with `Upscaler:`). `error`: it stopped or could not be created again;
**F10** tries again. Check that the upscaler selected in OptiScaler is supported by your GPU, for example by picking
FSR 3.1 (`fsr31`) to rule that out.

**Nothing changes when I press F10.** Check that the game's anti-aliasing is TAA, and that the upscaler is not still
`starting` (the first ~3 s). Keys react only while the game window has the focus.

**The game does not start the way I left it with F10/F11.** Check `[Upscaler] SaveState=1` and the log line after
the key press: `Upscaler: saved to the ini for the next start: StartOn=.. Mode=..` or
`Upscaler: could not save the state to the ini - <reason>`. An ini saved as UTF-16 is not changed (save it as UTF-8
or ANSI). If the ini is open in a text editor, reload it there before you save it, or the editor writes the old
values back.

**A short hitch the first time a mode is selected.** With FSR 4 the driver loads another network for the new mode.
With `[InitFlags] DynamicResolution=true` in `OptiScaler.ini` this may go away (FSR 4 then uses a single dynamic
preset; compare the image).

**The game crashes.** With OPWSFix installed, look for the `CRASH` lines in `scripts\OPWSFix.log` (or
`OPWSFix.prev.log` after a relaunch): they name the module. To rule this mod out, run `uninstall.cmd`, or set
`[Upscaler] Enabled=0` to rule out only the upscaler.

**Does it work without OptiScaler?** The upscaler stays off and the game's TAA is used; the GPU queue, CPU savings
and HUD still work.

More log lines and details: [docs/technical.md](docs/technical.md#troubleshooting).

## Building from source

Requirements: Visual Studio 2022 Build Tools with the C++ workload, CMake 3.24 or newer and Ninja (the copies that
come with Visual Studio work). There are no external libraries.

```
set "OPWS_GAME_EXE=<game folder>\OPWS.exe"
build.cmd
package.cmd
```

- `build.cmd` configures, builds Release (`build\OPWSUpscale.asi`) and runs the tests. `OPWS_GAME_EXE` is optional:
  with it the tests also check every signature against the game's exe; without it that test is reported as skipped.
- `package.cmd` builds the release folder and zip in `build\package\`.
- From the source tree, `dist\install.cmd "<game folder>"` installs the freshly built `.asi`.

How it works, every setting and the tests: [docs/technical.md](docs/technical.md). The original design analysis,
with the engine addresses: [docs/architecture.md](docs/architecture.md).

## Licence and credits

Author: [h3xoff](https://github.com/h3xoff). OPWSUpscale is released under the [MIT licence](LICENSE). Third-party material: [THIRD_PARTY.md](THIRD_PARTY.md).

- **[OptiScaler](https://github.com/optiscaler/OptiScaler)** (GPL-3.0) is a separate project. It is **not**
  distributed with, copied into or linked into this mod: OPWSUpscale only calls the NGX exports of the copy you
  installed. All credit for running the upscalers goes to OptiScaler's authors.
- **[Ultimate ASI Loader](https://github.com/ThirteenAG/Ultimate-ASI-Loader)** by ThirteenAG (MIT) loads the mod; it
  is installed by OPWSFix.
- **[font8x8](https://github.com/dhepper/font8x8)** by Daniel Hepper (public domain): the HUD's font.
- DLSS (NVIDIA), FSR (AMD) and XeSS (Intel) belong to their owners. ONE PIECE WORLD SEEKER belongs to its rights
  holders; this is an unofficial mod, not affiliated with or endorsed by them.

*AI-assisted project.*
