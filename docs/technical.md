# OPWSUpscale - technical reference

This is the detailed reference of **OPWSUpscale 1.0.1** for ONE PIECE WORLD SEEKER (Steam build 4402468, PE timestamp
`0x5DD2F17E`): what each feature does and how, every setting, the developer tools, the log lines and the tests. The
[README](../README.md) covers requirements, installation and the everyday use; the original design analysis, with the
engine addresses, is in [architecture.md](architecture.md).

The mod replaces the game's TAA with the upscaler you select in **OptiScaler** (DLSS, FSR 3.1, FSR 4, XeSS...), either
as anti-aliasing at full resolution or with upscaling from a lower internal resolution. The upscaler itself is run by
OptiScaler, which you download and install separately. This mod feeds OptiScaler through the NGX D3D11 API that
OptiScaler exports, passing the colour, depth, motion vectors and jitter of the game's own TAA. OptiScaler's overlay
(**Insert**) shows which upscaler runs and lets you change it.

- The executable is **never changed on disk**. The patches apply only to the running process and are found through
  AOB signatures.
- Nothing related to DRM or `steam_api` is touched.
- It coexists with OPWSFix: the two mods patch different places in the game and share the same ASI loader. When both
  are installed, OPWSUpscale's on-screen HUD also shows OPWSFix's keys.

## What it does

| Feature | How |
|---|---|
| **An upscaler in place of the game's TAA** | Right after the game records its TAA pass, a node of the mod in the command list calls the upscaler (through OptiScaler) with the TAA's own inputs: jittered HDR colour, reverse-Z depth and motion vectors. The rest of the frame (exposure, bloom, tonemap, UI) reads the upscaler's image directly. The node runs in a private pipeline state (`SwapDeviceContextState`), so the engine never sees it. On upscaler frames the TAA draw itself is skipped. **F10** switches between the upscaler and the game's TAA. |
| **Quality modes** | **F11** cycles Native AA -> Quality (1/1.5) -> Balanced (1/1.7) -> Performance (1/2) -> Ultra Performance (1/3) in game. The mod sets the game's render scale for the mode while the upscaler is on, runs post-processing at full resolution, and gives the camera jitter more phases at lower scales (8 at native, 32 in Quality to Performance, 128 in Ultra Performance), as FSR's guidance recommends. |
| **Upscaling fixes** | The black outlines keep the thickness of the full resolution (`OutlineFix`, `OutlineThinning`), and the scene textures use the mip levels of the full resolution (`MipBias`, `MipBiasOffset`). Post-processing and UI are unchanged. |
| **Safe fallback** | Any unmet condition (a format or size the mod does not expect, a failure in OptiScaler, a frame OptiScaler did not write) leaves that frame to the game's TAA. A failed recreation of the upscaler is retried once after 2 s, and F10 tries again. |
| **GPU queue** | The game hands the next frame to the GPU only after the GPU has finished the frame just presented, so the GPU idles between frames. With `[GpuQueue] Mode=1` (the default) the next command list is released as soon as the GPU reaches a marker after the TAA/upscaler, as long as the GPU work after that marker is short (`MaxRunwayMs`). Expected gain: about 3-6% where the GPU is the limit; nothing at the FPS cap. The image is unchanged. |
| **CPU savings** | `[CPU] QuietGpuWait`: the render thread sleeps on a high-resolution timer instead of polling (with a flush each time) until the GPU finishes, which costs the game about 3 ms of CPU per frame when the GPU is the limit. `[CPU] AssetYieldSleep`: the Asset Manager sleeps 0.1 ms per turn in long empty `SwitchToThread` streaks (up to about a million per second). The image and FPS are unchanged. |
| **On-screen HUD** | A panel with the hotkeys of both mods and their state, and a short message (toast) when a hotkey changes something. See [On-screen HUD](#on-screen-hud). |
| **Developer tools** | Performance log, GPU timers per pass and per stage, CPU timeline, A/B tests, measurement switches and an in-game check of the upscaler inputs. All off or unbound by default; see [Developer tools](#developer-tools-off-by-default). |

All performance features (upscaler, GPU queue, CPU savings) work with every diagnostic off.

## Install scripts in detail

The steps are in the [README](../README.md#installation). What the scripts do:

- In a release package, `OPWSUpscale.asi`, `OPWSUpscale.ini` and the scripts sit in one folder. In the source tree the
  scripts and the ini are in `dist\`, and `build.cmd` must run first (it builds `build\OPWSUpscale.asi`, which
  `install.cmd` uses when there is no `.asi` next to it).
- Every script takes the game folder as its first argument. Without it (for example when you double-click the script),
  the script looks for `OPWS.exe` in the current folder, in its own folder, in the two folders above it and in the
  default Steam library (`C:\Program Files (x86)\Steam\steamapps\common\ONE PIECE WORLD SEEKER`), so a package kept as
  a subfolder of the game folder (for example `<game folder>\OPWSUpscale-1.0.1`) needs no argument. Each script stops
  with an error if it cannot find `OPWS.exe`.
- Do not unpack the package into the game folder, `scripts\` or `plugins\`, or into any subfolder of `scripts\` or
  `plugins\`: the ASI loader searches those recursively and would also load the package's own `OPWSUpscale.asi`, so
  `install.cmd` stops there.
- A script started by double-click waits for a key before its window closes (set `OPWS_NOPAUSE=1` to skip that wait).
- `install.cmd` copies `scripts\OPWSUpscale.asi`, and `scripts\OPWSUpscale.ini` when there is none yet. On an update
  your settings are kept; when they differ from the shipped ini, the shipped one is put next to them as
  `scripts\OPWSUpscale.ini.new` and the script says so. Compare the two files: a setting your ini already has keeps
  your value, and a missing one takes its default. The script stops if `winmm.dll` (the ASI loader) is not in the game
  folder, and reminds you when the game folder has no `dxgi.dll` (OptiScaler).
- `uninstall.cmd` removes `scripts\OPWSUpscale.asi`, `scripts\OPWSUpscale.log` and `scripts\OPWSUpscale.ini.new`.
  Your `scripts\OPWSUpscale.ini` is kept. OPWSFix, the ASI loader and OptiScaler are not touched. It warns about an
  `OPWSUpscale.asi` left in the game folder or anywhere under `scripts\` or `plugins\` (an unpacked package), which the
  ASI loader still loads, and reminds you about `winmm.dll` when no ASI plugin is left.

## Hotkeys

The release defaults bind only the player keys:

| Key | Mod | What it does | ini key |
|---|---|---|---|
| **F10** | OPWSUpscale | Upscaler on/off (the upscaler <-> the game's TAA). After an upscaler error, tries again. | `OPWSUpscale.ini` `[Upscaler] ToggleKey` |
| **F11** | OPWSUpscale | Next upscaler mode: Native AA, Quality, Balanced, Performance, Ultra Performance | `OPWSUpscale.ini` `[Upscaler] ModeKey` |
| **F4** | OPWSFix | Direct mouse camera <-> the game's mouse camera | `OPWSFix.ini` `[Mouse] ToggleKey` |
| **F7** | OPWSFix | Variable <-> fixed timestep | `OPWSFix.ini` `[Framerate] ToggleKey` |
| **Home** | OPWSUpscale | Show/hide the HUD hotkey panel | `OPWSUpscale.ini` `[HUD] ShowKey` |

F10, F11 and Home need OPWSUpscale; F4 and F7 need OPWSFix (see its README: F7 works whatever
`VariableTimestep` says and needs `PreciseLimiter=1`, F4 needs `[Mouse] DirectCamera=1`; both are the shipped
defaults). **Insert** opens OptiScaler's own menu: it is an OptiScaler key, not one of these mods.

- A key reacts only while the game window has the focus, once per press.
- F10 is ignored until the upscaler exists (the first ~3 s): the log says so and the toast shows `starting`.
- With `[Upscaler] SaveState=1` (the default), each F10 and F11 change is written to `StartOn` and `Mode` in the ini,
  so the next start keeps it; see [Saving the upscaler state](#saving-the-upscaler-state).
- Key names: `none`, `F1`-`F24`, `Home`, `End`, `Insert`, `Delete`, `PageUp`, `PageDown`, `Pause`, `ScrollLock`,
  `A`-`Z`, `0`-`9`, `Numpad0`-`Numpad9`, or a virtual-key code `0x01`-`0xFE`. `none` (or an empty value) turns a key
  off; `0` is the digit-0 key.
- The keys of `OPWSUpscale.ini` must differ from each other. On a clash the later one in this order is unbound and the
  log warns: `[Upscaler] ToggleKey`, `[Upscaler] ModeKey`, `[HUD] ShowKey`, `[GpuQueue] ToggleKey`, `[CPU] ToggleKey`,
  `ValidateKey`, `ABTestKey`, `ExperimentABKey`, `ExperimentToggleKey`.
- When an OPWSFix key equals one of OPWSUpscale's keys, one press switches both. OPWSFix logs a warning at startup
  when `OPWSUpscale.asi` is in the same folder as `OPWSFix.asi` (the normal install, `scripts\`); OPWSUpscale also
  warns while its HUD reads OPWSFix's state (`[HUD] Enabled=1` with the panel showing or toasts on). Nothing is
  unbound in that case: change one of them.

## On-screen HUD

The HUD is drawn by **OPWSUpscale**. OPWSFix draws nothing: it reports its state through its exported function
`OPWSFix_GetHudState` (defined in [`src/common/opws_hud_api.h`](../src/common/opws_hud_api.h)), and its keys show up in
the HUD when both mods are installed. With OPWSFix alone there is no HUD.

- **Startup panel:** once the first 3D scene has rendered (not over the boot logos), the panel shows for
  `StartupSeconds` (10 s, counting only while the game window has the focus). **Home** hides it early, and shows or
  hides it at any time.
- **Contents:** the title `OPWS mods` with the hint `Home: hide`, then one section per mod:
  - `OPWSUpscale 1.0.1`: `Upscaler` (`ON`, `OFF`, `starting`, `error` or `unavailable`) and `Upscaler mode` (the mode
    name). `error` means the upscaler stopped or its recreation failed and F10 tries again; `unavailable` means the
    upscaler cannot run in this session (the log says why). Which upscaler runs is shown by OptiScaler's overlay.
    The developer tools get a row only when their key is bound.
  - `OPWSFix 1.0.0` (when OPWSFix is loaded): `Variable timestep` (F7), `Direct mouse camera` (F4), and
    `Limiter spin` only when OPWSFix's `SpinToggleKey` is bound.
  - The footer `Insert: OptiScaler menu` when OptiScaler is loaded and the upscaler is enabled.
  - A row appears only for a bound key whose feature is installed in this session. A section without rows is left
    out; when neither mod has one, the panel says `no feature hotkeys in use`.
- **Toasts:** a short message `<label>: <state> (<key>)` for `ToastSeconds` whenever a hotkey of either mod changes
  something, for example `Upscaler: ON (F10)` or `Upscaler mode: Balanced (F11)`. A new toast replaces the old one.
  Toasts come from key presses only: an automatic change (the upscaler falling back to the TAA after an error) shows
  in the panel's state, not as a toast.
- **Look:** opaque plain boxes with an 8x8 bitmap font, no translucency or fades, in a corner of the screen
  (`Position`). The size follows the screen height (`Scale=0`: 1 at 720p, 2 at 1080p, 3 at 1440p, 4 at 2160p). The HUD
  is part of the image, under OptiScaler's own overlay, so screenshots taken while it shows include it.
- **Cost:** nothing is drawn while the panel is hidden and no toast shows. With `Toasts=1`, OPWSFix's state function is
  read once per frame to detect changes (not a D3D call). `Enabled=0` costs nothing.
- The HUD turns itself off for the session, with one log line, on a back buffer it does not support (it needs a
  single-sample 8-bit RGBA or BGRA back buffer on the game's own D3D11 device) or a fault. If the game recreates its
  device, the HUD recreates its textures on the new one and keeps drawing.

`[HUD]` settings (`(live)` = applied while the game runs):

| Key | Default | Meaning |
|---|---|---|
| `Enabled` | `1` | `0` = the HUD is never drawn. |
| `ShowKey` | `Home` | Shows/hides the panel. `none` = no key. |
| `StartupSeconds` | `10` | Startup panel time after the first 3D scene, 0 to 120. `0` = only `ShowKey` shows it. |
| `Position` | `TopLeft` | (live) `TopLeft`, `TopRight`, `BottomLeft` or `BottomRight`. |
| `Scale` | `0` | (live) `0` = automatic from the screen height; 1 to 4 = that size. |
| `Toasts` | `1` | (live) `0` = no toasts. |
| `ToastSeconds` | `2.5` | (live) How long a toast stays, 0.5 to 10 s. |

## Developer tools (off by default)

These are for measurements and bug reports. They are not needed for the performance features. To use one, set its key
or switch in `scripts\OPWSUpscale.ini` and restart the game (settings marked `(live)` in the ini apply without a
restart). Pick keys that are free: F4 and F7 are OPWSFix's, F10, F11 and Home are OPWSUpscale's player keys, Insert,
PageUp, PageDown and End are OptiScaler's (menu, FPS overlay, overlay cycle, frame generation) and F12 is Steam's
screenshot key.

| Setting | Default | What it does |
|---|---|---|
| `[GpuQueue] ToggleKey` | `none` | GPU queue off/on (off = the game's own pacing), to compare the FPS and the `GPU gap between frames` line. |
| `[CPU] ToggleKey` | `none` | Both CPU savings off/on together (the `CPU savings` line shows their effect). |
| `[Diagnostics] ABTestKey` | `none` | Scale A/B test: alternates `ABTestWindowSec` windows at scale 1.00 and at `ABTestScale`, `ABTestCycles` times, and logs `scale A/B result` (whether fewer pixels raise the FPS, so whether upscaling can help there). The image is blurred in the B windows. |
| `[Diagnostics] ExperimentABKey` | `none` | Automatic A/B of the `[Experiments]` switches against the game's values (`experiment A/B result`). |
| `[Diagnostics] ExperimentToggleKey` | `none` | All `[Experiments]` switches off/on at once, to compare the image in the same place. |
| `[Validation] ValidateKey` | `none` | Checks, in the game itself, the motion-vector, jitter and depth conventions the upscaler uses. Reads data only; the image is unchanged. |
| `[Diagnostics] PerfLog` | `0` | Every `LogIntervalSec` (5) s: FPS, render-thread waits, RHI Thread time, the engine's GPU time, render scale, CPU per thread, the upscaler, GPU queue and CPU savings lines, and a verdict (at the cap / GPU-bound / CPU-bound). The other diagnostics are written with this block. |
| `[Diagnostics] PassTimers` | `0` | GPU time per pass (`GPU per pass`) and the time the RHI Thread took to submit each pass (`RHI wall per pass`). Needs `PerfLog=1`. |
| `[Diagnostics] PassDetail` | `0` | About 37 timing points inside the passes (each shadow cascade, prepass, G-buffer, ocean, SSAO, clouds, SSR, lighting, sky, outlines, fog, transparents, DoF, motion blur). Needs `PassTimers=1`. This game build only. |
| `[Diagnostics] EngineStats` | `0` | The engine's object counters and effect state. Needs `PerfLog=1` and `[Upscaler] Enabled=1` (the counters are sampled by the upscaler hooks); otherwise the log says why it is off. |
| `[Diagnostics] CpuDetail` | `0` | Exact CPU time per thread (cycle counters), the render and main thread timelines split into stages, the RHI Thread's CPU time per pass (`RHI CPU per pass`, with `PassTimers=1`), and the game's `SwitchToThread` loops. Needs `PerfLog=1`. |
| `[Diagnostics] PipelineStats` | `0` | (live, needs `PerfLog=1`, `PassTimers=1` and `PassDetail=1`) Triangles and pixels per stage (small GPU cost). |
| `[Diagnostics] GeometryStats` | `0` | (live, needs `PerfLog=1`) Census of the environment pass, sampled 1 scene in 8. |
| `[GpuQueue] Measure` | `0` | The GPU's idle time between command lists (`GPU gap between frames`). Needs `PerfLog=1`. |
| `[Experiments]` | game values | (live) Measurement switches: `ShadowDistance`, `ShadowLastSplit`, `SmallObjectCull`, `SSR`, `AO`, `DoF`, `OceanLevels`, `LodScale`, `DirectDraw`, `FullPrepass`, `StateSort`. Every default is the game's own behaviour. |

Rules: the GPU queue, CPU savings and experiments off/on keys are refused while an A/B test runs, and the two A/B tests
exclude each other (the log says so). With a developer key bound, the HUD panel shows its row.

### Recipes

**Is a place GPU-bound?** Bind `ABTestKey`, stand still where the FPS drops (for example the town), press the key and
wait about 30 s without moving. `scale A/B result` says whether fewer pixels raise the FPS: if they do, the upscaling
modes help there; if not, the CPU is the limit.

**Validation of the upscaler inputs.** Set the game's anti-aliasing to TAA, bind `ValidateKey`, stand where there is
ground and objects near the camera and press the key. For the first ~2 s turn the camera slowly in a circle (sideways
**and** up/down), then leave the camera and the character completely still until the log shows
`validation run 1 summary` (about 5 s in all). Pressing the key again cancels. The `motion vectors` and
`jitter image shift` lines say whether the conventions the upscaler uses are right. A run allocates temporary textures
(about 100 MB of RAM at 3440x1440), released at the end. In an upscaling mode it also checks the motion vectors below
scale 1.

**GPU queue.** With `PerfLog=1` and `Measure=1` and `[GpuQueue] ToggleKey` bound, in a heavy place below the FPS cap:
compare `GPU gap between frames` and the FPS with the queue off and on. With it on, the average gap should drop to
about the cost of Present. The `GPU queue` line shows the mode, how often the release happened at the marker, the GPU
work after it (against `MaxRunwayMs`), the waits and the lag of the engine's GPU timers (`lag 2.00`). If the gap stays
well above its value at the cap, try `ReleaseAt=1` with `MaxRunwayMs=3`.

**Upscaler output without the extra copy.** With `PerfLog=1`, the `Upscaler:` line shows
`(N in place, 0 copied, 0 history seeds)`. With the upscaler on and `SkipGameTaa=1` every frame should be `in place`;
history seeds appear only when F10 turns the upscaler off. To measure, also set `PassTimers=1`, switch
`[Upscaler] InPlaceOutput` between 1 and 0 (live), at least 2 log windows per value, several times, and compare
`upscaler pass GPU` and the `upscaler` and `post` columns of `GPU per pass`.

**Environment pass experiments.** With `PerfLog=1`, `PassTimers=1`, `PassDetail=1` (for the stage lines),
`PipelineStats=1` and `GeometryStats=1` in a heavy, still place, try
`DirectDraw=1`, then `FullPrepass=1`, then `StateSort=1`, each one alone with the experiment A/B key, and read the
`depth prepass` + `G-buffer environment` stages. For `DirectDraw`, also compare the image with `ExperimentToggleKey`
and a screenshot in each state.

## Configuration (`scripts\OPWSUpscale.ini`)

Every key is documented in the file. Changes apply the next time the game starts, except the settings marked
`(live)`: those are read again 1 to 2 s after you save the file with the game running (the log says `ini reloaded`).

- Booleans accept `1/0`, `true/false`, `yes/no`, `on/off`. Decimal numbers accept `.` or `,`.
- Anything after `;` or `#` on a line is a comment.
- A value that cannot be used as written produces a `WARNING` line in the log and keeps the default (a number out of
  range uses the nearest allowed value). Unknown keys are reported as `is not a setting of this version - ignored`.
  Settings under an `[FSR]` section are not read: the log says the section is now `[Upscaler]` and its `StartWithFsr`
  key `StartOn`.
- A missing ini (one `WARNING` line) or a missing line behaves exactly like the shipped file.

| Section | Main keys (default) |
|---|---|
| `[Upscaler]` | `Enabled=1` (`0` = the mod never touches the image), `StartOn=1`, `ToggleKey=F10`, `ModeKey=F11`, `Mode=Quality` (`NativeAA`, `Quality`, `Balanced`, `Performance`, `UltraPerformance`), `Sharpness=0` (handed to the upscaler, 0 to 1), `SaveState=1` (F10 and F11 write `StartOn` and `Mode`; see below). Live: `SkipGameTaa=1`, `InPlaceOutput=1`, `OutlineFix=1`, `OutlineThinning=0.25` (0 to 0.6), `MipBias=1`, `MipBiasOffset=0` (-2 to 4). |
| `[GpuQueue]` | Live: `Mode=1` (0 = the game's pacing, 1 = early release, 2 = no wait, for comparison only), `MaxFrameLatency=1` (1 to 3, mode 2 only), `ReleaseAt=0` (0 = marker after the TAA/upscaler, 1 = before it), `MaxRunwayMs=1.0` (0.1 to 10). `Measure=0`, `ToggleKey=none`. |
| `[CPU]` | Live: `QuietGpuWait=1`, `AssetYieldSleep=1`. `ToggleKey=none`. |
| `[HUD]` | See [On-screen HUD](#on-screen-hud). |
| `[Diagnostics]`, `[Validation]`, `[Experiments]` | Developer tools, off by default: see [Developer tools](#developer-tools-off-by-default). |

The upscaler mode sets the game's render scale while the upscaler is on (the game's dynamic resolution is set aside);
F10 turns the upscaler off and gives the scale back to the game. Render sizes at 3440x1440: Quality 2293x960, Balanced
2023x847, Performance 1720x720, Ultra Performance 1146x480.

### Saving the upscaler state

With `[Upscaler] SaveState=1` (the default; a missing line behaves the same, so an ini kept from 1.0.0 has it on),
the choices made with `ToggleKey` (F10) and `ModeKey` (F11) are written back to the ini, so the game starts the way
it was left. `SaveState=0` restores the 1.0.0 behaviour: `StartOn` and `Mode` change only when you edit them.

- What is written: `StartOn` (`1`/`0`) after each F10 press that switches the upscaler on or off, or that tries again
  after the upscaler stopped (`StartOn=1`); `StartOn` and `Mode` after each F11 press, the mode spelled without spaces
  (`NativeAA`, `Quality`, `Balanced`, `Performance`, `UltraPerformance`); F11 also works, and saves, while the
  upscaler is off or still `starting`. When only Native AA is available (no quality modes in this session), `Mode` is
  left as it is. Ignored presses (F10 while `starting` or `unavailable`, F11 while `unavailable` or with Native AA
  only) and the F10 press that retries a failed recreation write nothing.
- How: the file is read again at each press and changed in place. Only the value of `StartOn` and `Mode` in
  `[Upscaler]` changes; comments (also an inline `;` or `#` comment on those lines), spacing, the other keys, the line
  ends (CRLF or LF) and a UTF-8 BOM are kept. A missing key is added after the last non-blank line of `[Upscaler]`, a
  missing section at the end of the file. The new text goes to `OPWSUpscale.ini.tmp`, which then replaces the ini, so the ini
  is never half-written. A file that already holds those values is not rewritten.
- The write happens off the render thread; with fast presses the last one wins. `StartOn` and `Mode` are not live
  settings, so it does not produce an `ini reloaded` line.
- An ini saved as UTF-16 is left alone (the log says so); save it as UTF-8 or ANSI. If the ini is open in a text
  editor, reload it there before saving it, or the editor writes the old values back.

## Troubleshooting

**Log files:**
- `scripts\OPWSUpscale.log`: this mod. It is written again from scratch at every game start, so copy it before
  relaunching if you want to keep it. Every line is flushed at once, so the log still ends at the last thing the mod
  did when the game closes unexpectedly.
- `OptiScaler.log` in the game folder: OptiScaler (which upscaler it created).
- `scripts\OPWSFix.log` and `scripts\OPWSFix.prev.log`: OPWSFix, which also logs crashes (below).

Useful lines in `OPWSUpscale.log`:
- `OPWSUpscale 1.0.1 | upscaler enabled (start on, toggle key F10, mode Quality, mode key F11, ...) | HUD key Home |
  ...`: the settings in use.
- `WARNING ...`: an ini value that was not used as written, an unknown key, a key clash, or a missing ini.
- `PE timestamp ... is not the supported build` and `signatures: N/M resolved`: see [Compatibility](#compatibility).
- `Upscaler: feature created in ... ms`: the upscaler is ready (about 3 s after the start).
- `Upscaler: OptiScaler not found (no loaded module exports the NGX D3D11 API; install it as dxgi.dll) - the game's
  TAA stays in use`: OptiScaler is missing or not loaded as `dxgi.dll`.
- `Upscaler: frame left to the TAA: <reason>`: why some frames did not go through the upscaler. Each reason is logged
  the first time, then after 1 and 10 more minutes with its frame count if it still occurs, then no more.
- `Upscaler: OptiScaler produced no image for N frames in a row - back to the game's TAA`: press F10 to try again.
- `Upscaler: the game recreated its D3D11 device ...`: the upscaler is off until the game restarts.
- `Upscaler: saved to the ini for the next start: StartOn=1 Mode=Balanced` (`Mode=` is left out when only Native AA
  is available): an F10 or F11 choice was written, or the ini already held it
  ([`SaveState`](#saving-the-upscaler-state)).
- `Upscaler: could not save the state to the ini - <reason>`: the ini was not changed, for example `the ini is saved
  as UTF-16 (save it as UTF-8 or ANSI to let the mod update it)`, `cannot open the ini (error N)`,
  `cannot create OPWSUpscale.ini.tmp (error N)` (a folder that cannot be written) or
  `cannot replace the ini (error N)` (for example a read-only ini).
- `HUD: on | ...`, `HUD: off ([HUD] Enabled=0)` or `HUD: <reason> - HUD off for this session`.
- `HUD: OPWSFix is not loaded ...`, `HUD: OPWSFix.asi is loaded but has no OPWSFix_GetHudState ...` (that OPWSFix
  build is not the matching release: install the matching one) or `HUD: OPWSFix 1.0.0 reports N row(s)`.

**The game closes or crashes.** OPWSUpscale has no crash handler of its own. With OPWSFix installed, look for the
`CRASH unhandled exception` lines in `OPWSFix.log` (or in `OPWSFix.prev.log` if you relaunched): they give the module +
RVA, registers, stack and loaded modules. If the module is `OPWSUpscale.asi` or `dxgi.dll` (OptiScaler), keep those
logs, `OPWSUpscale.log` and `OptiScaler.log`. To rule this mod out, remove `scripts\OPWSUpscale.asi` with
`uninstall.cmd`, or set `[Upscaler] Enabled=0` to rule out the upscaler only.

**The upscaler does not turn on.** Check that the game's anti-aliasing is TAA, that the log has
`Upscaler: feature created`, and that OptiScaler's menu (**Insert**) shows the upscaler you expect and that your GPU
supports it.

**A short hitch the first time a mode is selected.** With FSR 4, the driver switches its network. With
`[InitFlags] DynamicResolution=true` in `OptiScaler.ini` this may go away (FSR 4 then uses a single dynamic preset;
compare the image).

**A key does nothing.** The game window must have the focus. Check the `WARNING` lines (clashes) and, for F10, whether
the upscaler is still `starting`, `error` or `unavailable`.

**The game does not start the way F10/F11 left it.** Check `[Upscaler] SaveState=1` and the `Upscaler: saved to the
ini` or `Upscaler: could not save the state to the ini` line after the press (see
[Saving the upscaler state](#saving-the-upscaler-state)).

## Compatibility

- Made for the Steam build 4402468 (PE timestamp `0x5DD2F17E`). On another build each feature is installed only if its
  signatures and bytes still match; the log says which ones were skipped. Several features (pass detail, CPU savings,
  the GPU queue's readback gate, the in-place upscaler output, the experiments) check the exact bytes of this build.
- **OPWSFix:** made to run together. The two patch different places and share `winmm.dll`; OPWSUpscale's HUD shows
  OPWSFix's keys. Keep both mods at their current releases (the HUD API version is checked and logged; 1.0.1 uses the
  same HUD API as 1.0.0, so OPWSFix 1.0.0 works with it).
- **OptiScaler:** install it as `dxgi.dll` (`winmm.dll` is the ASI loader). This mod only calls OptiScaler's NGX
  exports; the HUD works with OptiScaler's swap-chain wrapper and is drawn under OptiScaler's overlay.
- With the game's supersampling option above 100%, the upscaler modes are relative to the already raised internal
  resolution.
- Known limitations: surfaces drawn with the engine's fixed samplers (not the material sampler bank) do not get the
  mip bias; particles without motion vectors can leave trails in Performance and Ultra Performance.

## Building and tests

`build.cmd` configures, builds Release and runs the tests (`ctest`). The output is `build\OPWSUpscale.asi`.

`build\opwsu_tests.exe --unit` covers:
- the ini parser (values, key names, clash rules, live reload) and the shipped `dist/OPWSUpscale.ini` (equal to the
  code defaults, every key present, no warnings, ASCII);
- the `SaveState` write-back (values changed in place with their comments and spacing, CRLF kept, missing keys and
  sections added, commented-out keys and other sections left alone, a round trip through a file with a UTF-8 BOM,
  a missing file reported as an error);
- the statistics, the CPU/GPU verdict and the A/B logic;
- the chaining of nodes in the engine's command list;
- the validation math: reprojection with a synthetic engine camera, the choice of motion-vector encoding, the sub-pixel
  shift estimate, half and R11G11B10 conversions;
- the upscaler parameters and the quality-mode render sizes;
- the CPU savings and the GPU queue (gate rules, pacing with a fake clock, a simulation of the engine's timer ring in
  each mode, live changes and the failure path);
- the upscaler in-place output (a fake engine object, the post-processing decision, the fallback copies, and a
  simulation that compares, scene by scene, what post-processing shows and what each TAA reads with the copy
  path, in fixed and random sequences with F10, scenes without TAA, failures, recreations and live changes);
- the environment-pass experiments (object sort: key, stability, technique limits; census; command classes; log text;
  the write windows of DirectDraw and FullPrepass);
- the HUD layout and rasterizer.

`build\opwsu_tests.exe --exe "<game folder>\OPWS.exe"` checks the game exe:
- every signature resolves to a single match at its documented RVA;
- the instruction forms the hooks depend on: Present after `WaitForSingleObject`, the final node = `SetEvent`, and the
  call that leads to the dynamic-resolution controller;
- the layout used by the validation (view B + 0x168/0x280 against the sky pass, the jitter block and its flags, the TAA
  call arguments, the list growth function, the wait through the IAT and the submit);
- the GPU queue gate: bytes, branches and globals of the timer readback (`0x456805`-`0x4569C9`), the ring geometry and
  query types, and that the check passes with the `QuietGpuWait` calls already redirected;
- the in-place upscaler output: the post-processing call block (`0x1AFCA7`-`0x1AFD18`), the four functions that
  receive the object (hashes, every use of it, the SRV writes), that nothing there is relocated or touched by another
  hook of the mod, the install order, and the creation of the TAA history;
- the environment pass: the two calls, the vendor test and its single call, the 30 m cut of the AMD prepass, the hashes
  of the functions involved, the readers and writers of the cull flag, and that a different byte turns each switch
  "n/a".

The ctest run reports the exe test as skipped (not failed) when the exe is not at the configured path
(`OPWS_GAME_EXE`). Run it after any game update.

## Credits and licences

See the [README](../README.md#licence-and-credits) and [THIRD_PARTY.md](../THIRD_PARTY.md).
