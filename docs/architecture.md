# An upscaler in ONE PIECE WORLD SEEKER - feasibility and architecture

> **Note:** this document began as the original **FSR 4 investigation**: the pre-implementation design analysis,
> written when the mod was meant to run FSR 3.1 / FSR 4 through OptiScaler only, so it says "FSR" throughout. It is
> kept for its addresses, reasoning and section numbers (code comments cite them). It is not a description of the
> released mod: [technical.md](technical.md) describes the shipped behaviour, keys and settings, and the
> [README](../README.md) the install. Parts that later work superseded are marked *Historical* instead of being
> rewritten.

## The design as released, in brief

- OPWSUpscale is an **NGX (DLSS API) D3D11 client of OptiScaler**: it finds the loaded module that exports
  `NVSDK_NGX_D3D11_*` (OptiScaler, installed by the user as `dxgi.dll`), creates one super-sampling feature and calls
  `EvaluateFeature` every frame with the inputs of the game's TAA (jittered HDR colour, reverse-Z depth, motion
  vectors, jitter, camera values). The ABI is declared in `src/upscale/ngx_abi.h` without NVIDIA or OptiScaler headers.
- **Which upscaler runs is OptiScaler's choice** (its `Dx11Upscaler` setting or its in-game menu): DLSS, FSR 3.1,
  FSR 4, XeSS... The mod is the same for all of them. Its settings are in the `[Upscaler]` section and the code says
  upscaler (`src/upscale/upscaler.*`, `src/upscale/upscalerparams.*`).
- The rest of the analysis below was done with FSR 4 (OptiScaler's `Dx11Upscaler=ffx_12`, dx11on12) and native
  FSR 3.1 (`fsr31`) in mind. Read "FSR" as "the upscaler" unless a statement is about FSR itself (for example its
  jitter-phase or mip-bias guidance, or the FSR 4 driver provider).

## The original investigation

Result of the static analysis (2026-12-07) of `OPWS.exe` (Steam build 4402468) and of the
OptiScaler source code (commit `7feee0fe`). Addresses are VAs with base `0x140000000`. That OptiScaler commit is the
build published as **10.0.0-pre1** in OptiScaler's nightly release, the version the mod was tested with; the research
below calls it by its development version string, `10.0.0-dev`.

## Facts verified after the research (implementation of Phases 0-1)

- `D3D11CreateDevice` is called with `Flags = 0` (`0x140455EF9`): the device is **not** `SINGLETHREADED`.
  Device at `0x14077D048`, immediate context at `0x14077D058`.
- End of frame in `FUN_140456560`: the render thread hands the list to the RHI Thread with `ResetEvent` +
  `FUN_140455460`. The last node of the list is `FUN_140456540` (`SetEvent`). The render thread then does
  `WaitForSingleObject(INFINITE)` and only then calls `IDXGISwapChain::Present` (`call [rax+40h]` at `0x140456802`).
  **At `0x1404567DD`, right before Present, the immediate context is idle.** That is where the OptiScaler probe runs.
  *Historical: the Phase 1 probe was removed in 1.0.0; the FSR feature is created at this same point.*
- `0x14076C118` is the dynamic-resolution FPS target (int; static default 30; budget = 1000/fps). It is written by the
  command `FUN_1401B2E40`.
- The RHI Thread playback time (`*(float*)(*0x14077D018 + 0x24)`) is copied to `0x14077D094` every frame.
- The engine does not name its threads (the `RaiseException` calls belong to the CRT). The mod identifies the render
  thread by the Present hook and the RHI Thread by the final node of the list.

## Phase 3 implemented (0.3) - FSR 4 as native AA, "overlay" mode

- The original TAA **keeps running**. The hook on the TAA call (`taa.call`) records, right after the pass, a node of
  its own into the command list. The RHI Thread runs that node on the immediate context.
- The node switches to a private `ID3DDeviceContextState` and calls `NVSDK_NGX_D3D11_EvaluateFeature`, which writes to
  an RGBA16F SRV|UAV texture owned by the mod (it tries `MISC_SHARED`). It then does a `CopyResource` from it to
  **history[idx]**, which is the TAA output the tonemap reads; it clears the private state and returns to the game's
  state. The recorder's state cache never sees any of it.
- Addresses: history at `0x140A68318` (2 objects, `+0x60`), index at `0x140A683D8`, taken from the prologue of
  `FUN_1401D0D70` (signatures `taa.history` and `taa.history_idx`). The exe test checks `idx == history + 0xC0`.
- Inputs: RGBA16F color, R16G16F velocity, D32S8 depth (`R32G8X24_TYPELESS`).
  - Creation flags: `IsHDR|MVLowRes|DepthInverted|AutoExposure` = `0x4B`, `PerfQualityValue` = DLAA.
  - Jitter = `(jx*W/2, -jy*H/2)` px; MV scale = `(W, H)`; `Reset` = game flags | toggle | creation.
  - `FSR.cameraNear/Far/FovAngleVertical` come from the camera and from `projB.m[5]`.
- The feature is created before Present (RHI idle), ~3 s after the first frame. It is recreated only when the output
  changes size **and** no node is pending.
- Any exception or failure in Evaluate turns FSR off for the session; the frame keeps the TAA image.
  *Historical: FSR now stays off only until the toggle key retries, and a failed recreation is retried once
  automatically.*
- A scale below 1 still falls back to the TAA. In Phase 4, the FSR output has to go to a full-resolution texture that
  post-processing reads. *Historical: done in Phase 4, below.*
- Expected cost: TAA + dx11on12 copies + FSR 4. FPS drops compared with the TAA alone; the node's GPU time appears in
  the log.

## Phase 4 implemented (0.4) - live quality modes

- **FSR:** one feature created with `Width = OutWidth` (maximum render size). OptiScaler creates the FFX context with
  `maxRenderSize` = output and reads `DLSS.Render.Subrect.Dimensions` on every Evaluate (`FFXFeature.cpp:285-291`,
  `IFeature.cpp:241-298`). Switching modes only changes the game's scale.
- **Scale:** forced in the controller hook (`0x1401AD904`), before `FUN_1401CFE80` (`0x1401AD920`), which computes the
  render size and jitter. The scale is the smallest float for which `trunc(W*s)` and `trunc(H*s)` equal the FFX size on
  both axes. Priority: A/B (F9) > mode > game. When forcing stops, the saved scale is restored once (only with dynamic
  resolution on). *Historical: the A/B test key ([Diagnostics] ABTestKey) is unbound by default since 1.0.0.*
- **Jitter:** the `and ebx,imm8` mask at `0x1401CFEE4` becomes `ceil(8*ratio^2)` rounded up to a power of 2
  (at most `0x7F`; the imm8 is sign-extended). It goes back to 7 when FSR is not active. Validation (F8) reads the
  current mask. *Historical: the validation key ([Validation] ValidateKey) is unbound by default since 1.0.0.*
- **Post-processing:** exposure, bloom, tonemap and the screen filter (`call [0x140A69CB8]`) compute UV and viewport
  at record time from `viewB+0x298` (`0x140A698A8`). After the FSR node, the TAA hook writes 1.0 there. The
  composite (`0x14051D920` -> `FUN_1401B0F50` -> `FUN_1401D0780`) picks the bilinear upscale when
  `1.0 > [0x140A685DC]`: the new hook writes 1.0 during the call and restores it afterwards. The end of the composite
  advances the TAA's "previous scale" (`0x140A685E0`) to 1.0, which lets one fallback frame with the game's TAA
  correctly reproject the full-resolution history. View B's scale is restored at the start of the composite, before
  `FUN_1401B46F0` copies it to `+0x2A4` (previous scale of the volumetric fog).
- **Frames without a scene:** in the frames the game skips (half FPS, `FUN_14051D810`) and in the early exits of
  `FUN_1401AD560`, the game re-composites the old LDR. The "LDR at full resolution" mark persists until the next scene
  and only counts if the LDR resource is the same one (resizing the window reallocates the LDR).
- **Detector:** a sentinel pixel is copied into the output before each Evaluate and read back without blocking. 8
  frames in a row without a write: back to the TAA. Exception in Evaluate: the nodes already recorded copy the last
  FSR output (full resolution), never the TAA in a sub-rectangle.
- **Deferred:** mip bias (recreating samplers that recorded nodes still use = use-after-free risk), skipping the
  game's TAA, reactive mask for particles. *Historical: mip bias and skipping the game's TAA draw were implemented in
  Phase 5 ([Upscaler] MipBias, SkipGameTaa); see [technical.md](technical.md).*

---

> *Historical:* everything below is the original research output, written before any code existed. Where it
> disagrees with the sections above or with [technical.md](technical.md), those win.

## The original research

### Feasibility

Feasible, with medium-high effort. Three points can only be settled by a runtime test.

### Why it is feasible

- The OptiScaler.dll used for this research (nightly build 10.0.0-dev, commit 7feee0fe) exports the whole `NVSDK_NGX_D3D11_*` API. The upscaling path of that API needs neither an NVIDIA GPU nor spoofing.
- With Dx11Upscaler=ffx_12, OptiScaler runs the FFX API on D3D12 through dx11on12. On the RX 9070 XT that gives FSR 4 (the driver's amdxcffx64 provider). With Dx11Upscaler=fsr31 it runs native FSR 3.1 on DX11, without interop.
- The game has no upscaler at all (no nvngx/ffx/xess/FSR strings in the exe). So OptiScaler alone does nothing in OPWS. Our mod has to be the NGX client: it hands over color, depth, MVs and jitter and calls EvaluateFeature.
- The engine already provides everything the upscaler needs:
  - linear pre-tonemap HDR color in RGBA16F, at the TAA call site at 0x1401AFCEF (R8);
  - D32S8 depth at 0x140A68FA0;
  - R16G16F velocity, ping-ponged at 0x140A669C0, with the camera part computed without jitter;
  - Halton(2,3) jitter, already in internal pixels;
  - sub-rectangle rendering with a live scale (0x140A653A4);
  - UI drawn after the composite, at native resolution.

### What still blocks (needs a runtime test)

1. The velocity encoding: unit UV/NDC/pixels, sign, and whether the per-object part includes jitter.
2. The jitter sign in the FFX convention.
3. Making the tonemap, bloom and exposure run at full resolution after FSR. That requires rewriting view B's CB with scale 1.0 and then restoring the "previous scale" fields.

None of the three is a static blocker.

### Caveats

- Rendering is deferred. Recording happens on one thread (probably the scheduler's "Rendering Thread"/worker; to be confirmed) and execution happens on the "RHI Thread", on the immediate context 0x14077D058. So FSR cannot be called inside the TAA hook. It has to go in as a node of its own in the engine's command buffer, or by detouring an executor on the RHI Thread.
- The mod cannot work if the game's AA is not TAA (AntiAliasing=2), because without TAA there is no jitter.
- dx11on12 has a per-frame cost: shared copies, fences and, with D32S8 depth, a DepthTransfer pass. At 165 FPS (6.06 ms per frame), FSR4 as native AA should cost FPS. Two gains are expected: better AA quality than the game's TAA, and GPU headroom in the city, the latter only if the city is GPU-bound.

### Upscaling only helps if the drop in the city is GPU-bound

The engine already measures GPU time with D3D11 queries (min and max in ms at 0x14077D088 and 0x14077D08C). There is also the RHI Thread playback time at `*(float*)(*(0x14077D018)+0x24)`. Cheap tests, before any FSR code:

- (a) A minimal read-only build of the mod (Phase 0): in the city, compare the GPU time with the frame time (8 ms at 125 FPS). If the GPU is close to 8 ms, it is GPU-bound. If it is well below, it is CPU-bound (main thread or serial submission on the RHI Thread).
- (b) Turn on the game's own dynamic resolution (setting.ini Resolution=d100_...) or pin 0x140A653A4 at 0.5. If the city FPS does not rise above ~125, upscaling will not help.
- (c) PresentMon "GPU Busy" or the Adrenalin overlay as confirmation.

### Frame generation

Technically possible through OptiFG (FGInput=upscaler, fed by our EvaluateFeature, swapchain Dx11wDx12SC), but experimental: OptiScaler's own README still says "OptiFG is DX12 only", and the DX11 code received fixes up to 2026-12-07. It stays an optional phase, last.

### Licence

- OptiScaler is GPL-3.0. Our mod calls its DLL through a public ABI (NGX). The user installs OptiScaler separately. The NVSDK_NGX_Parameter vtable is declared by us, without copying OptiScaler headers. So OPWSUpscale can have its own license (the usual GPL gray zone; not legal advice).
- Copying OptiScaler code (for example with_dx12 or Dx11wDx12SC) would force the mod to be GPL-3.0.
- Do not bundle OptiScaler.dll. If it is ever bundled, ship the GPL text with it and offer the source.

### Recommended architecture: a separate mod, OPWSUpscale

#### Repository and build

- Its own repository (OPWSUpscale), with the same conventions as OPWSFix: CMake, C++20, static CRT, /W4, .asi suffix, opws_common/opws_logic and offline tests with signatures_vs_exe.
- It may copy the pattern scanner and the PE helpers from OPWSFix, because they belong to the same author.
- Proposed layout:
  - src/engine/: engine offsets and structs (texture object 0x60, camera 0x248, recorder 0x14077D520, command nodes);
  - src/ngx/: NGX ABI declared by us and the bridge to OptiScaler;
  - src/upscale/: feature lifecycle, resources, jitter/MV conversion, mip bias;
  - src/hooks/: TAA call hook, scale patch, sampler bank hook, post-processing override;
  - tests/.

#### Installation

- Game/scripts/OPWSUpscale.asi and Game/scripts/OPWSUpscale.ini, loaded by the existing winmm.dll (Ultimate ASI Loader), next to OPWSFix.asi.
- OptiScaler is installed by the user as Game/dxgi.dll + OptiScaler.ini + the OptiScaler/ folder. The alternative is scripts/OptiScaler.asi. Never as winmm.dll, because that name is already taken.
- The patched areas do not overlap OPWSFix's (fps, aspect, joystick). Only check whether OPWSFix's aspect patch touches the projection matrix, because the jitter is also written into the projection.

### 1. Input API: NGX D3D11 (the DLSS API) as exported by OptiScaler.dll itself

- Finding the module: EnumProcessModules, looking for the module that exports NVSDK_NGX_D3D11_Init_Ext and NVSDK_NGX_D3D11_EvaluateFeature. Do not rely on GetModuleHandle("dxgi.dll"), because the real dxgi is loaded too. Fallback: LoadLibraryW(L"nvngx.dll"), which OptiScaler's hook redirects to itself.
- If it is not found, the mod stays inert, with a log line, and the game keeps the original TAA.
- Lazy initialization, at the first node run on the RHI Thread:
  - Init_Ext(appId, writable path, device 0x14077D048, 0x15, null);
  - AllocateParameters;
  - CreateFeature(immediate ctx, SuperSampling=1, ...) with:
    - Width/Height = render size;
    - OutWidth/OutHeight = full size (0x140A685C4/C8);
    - Flags = IsHDR | MVLowRes | DepthInverted (per camera +0x110) | AutoExposure.
- Documented OptiScaler ini: Dx11Upscaler=ffx_12, [FSR] UpscalerIndex=auto (gives FSR 4 on RDNA4), DxgiSpoofing=false, FrameGen off.
- Recreate the feature when the full size, the render size or reverse-Z changes. The hook after FUN_1401ACE30 (resize callback) marks the feature dirty.
- Since OptiScaler's CreateFeature returns Success even when it falls back to FSR 2.2, the actual upscaler is confirmed by OptiScaler's log and overlay.

### 2. Where to hook the frame: replace the TAA call at 0x1401AFCEF

- Unique AOB starting at 0x1401AFCE6: 4C 8B CF 4D 8B C6 49 8B D5 E8 ?? ?? ?? ?? 0F B6 05 ...
- Replace the rel32 with our own function with the same ABI:
  - RDX = &0x14077D500;
  - R8 = color object;
  - R9 = linear depth;
  - [rsp+0x28] and [rsp+0x30] = current and previous velocity (on entry).
- On the recording thread, the function:
  - (a) If the mod is off, or the byte 0x140A65352 != 0, or the mode 0x140A68310 != 2, falls through to the original FUN_1401D0D70.
  - (b) Replicates the toggle idx = byte[0x140A683D8] ^= 1. Reads and clears the reset flag 0x140A685D0, which becomes the NGX Reset. Adds a camera-cut heuristic (large jump in the view).
  - (c) Captures a POD snapshot: ID3D11Resource pointers of the color (R8+0x10), the depth (0x140A68FA0+0x10), the current velocity and the output (history `0x140A68318+0x60*idx`); renderSize at 0x140A685D4/D8; full size; jitter at 0x140A685A8/AC; near/far/fov/reverse-Z from `*(0x140A695E0)` (+0x108/+0x10C/+0xE4/+0x110); time delta.
  - (d) Allocates a node {fn=OnRhiUpscale, next=0, payload} in the cmdbuffer `*(0x14077D520+8)`, with the same bump/link as the wrappers (cursor +0x18, end +0x20, growth through FUN_140425380, link at the tail at +8).
  - (e) Invalidates the recorder's state cache in the style of FUN_1404513C0, without swapping the cmdbuffer at +8. That way the engine's next binds are re-emitted.
- On the RHI Thread, `OnRhiUpscale(node*)`:
  - saves the VS/PS/IA/RS/viewport/OM/CS state of the immediate context;
  - unbinds PS and CS SRVs;
  - fills in the parameters and calls EvaluateFeature;
  - does a CopyResource from our output texture to history[idx], of the same size and format;
  - restores the state.
- Alternatives, in case node allocation causes trouble: detour the DrawIndexed executor 0x14044F940, filtering for the TAA node, or intercept the immediate context on the RHI Thread side.
- The actual recording thread should be logged with GetCurrentThreadId in Phase 1.

### 3. Per-frame parameters

- Color = RGBA16F HDR color of the top-left sub-rectangle. Subrect.Base = (0,0) and DLSS.Render.Subrect.Dimensions = renderSize.
- Depth = 0x140A68FA0 (R32G8X24; OptiScaler converts it through DepthTransfer). Later, to avoid the copy: a pass of our own that copies to a shared R32_FLOAT.
- MotionVectors = current velocity. MV.Scale.X/Y and the signs go in the ini, with defaults set by the Phase 2 validation (readback in the mod itself, F8 key).
  - Main hypothesis (shader analysis): prevUV - curUV in render-viewport UV, Y down, so scale = (+renderW, +renderH). Phase 2 confirms or corrects it.
  - The camera part already comes without jitter, which is what FFX expects.
- Jitter in pixels: `jx_px = jx*renderW/2` and `jy_px = -jy*renderH/2`, from 0x140A685A8/AC. The signs stay switchable in the ini until validation.
- FSR.cameraNear/Far/FovAngleVertical come from the live camera. viewSpaceToMetersFactor stays configurable.
- Configurable sharpness (RCAS).
- Pre.Exposure = 1.
- No reactive mask in the MVP.

### 4. Output and post-processing at full resolution

- Our own full-size texture, R16G16B16A16_FLOAT, with BIND_UNORDERED_ACCESS|SHADER_RESOURCE. Optionally MISC_SHARED, so OptiScaler writes directly without a copy back.
- It is copied to history[idx], which is RGBA16F because the byte 0x140A685CC=1. Fallback: R11G11B10 with a shader copy.
- After our node, the tonemap (0x1401DFC20) receives the full-size history. For it and the bloom to read and write at full size, still at record time, right after our node:
  - force 0x140A685DC=1.0 and 0x140A698A8=1.0;
  - force view B (0x140A69610): +0x290 = full size, +0x298 = 1, UV scale/clamp +0x268..+0x274 = 1;
  - rewrite its CB (0x250 bytes starting at obj+0x28) with an update node, or by calling FUN_1401B46F0 again with s=1.
- With 0x140A685DC=1, the composite (0x1401D0780) takes the path without the bilinear upscale.
- After the composite, a hook after FUN_1401D0780 restores the "previous" fields (0x140A685E0, view +0x29C/+0x2A4, 0x140A698B4) to the real render scale. Without that, the 16-phase volumetric TAA and the next frame would reproject wrongly.
- The UI is still drawn after the composite, at native resolution, unchanged.
- Alternative route 4c (fallback if 4b becomes intractable): skip the TAA (R14 = raw color, jitter kept) and run FSR on the tonemapped LDR inside FUN_1401D0780, writing to the back buffer through a UAV texture + CopyResource. It is less invasive but has worse quality: bloom and tonemap stay at internal resolution and jittered, and the input is LDR.

### 5. Forced internal scale

- 11-byte patch at the entry of FUN_1401AD410: mov dword [0x140A653A4], imm32; ret.
- Modes (ini): NativeAA 1.0, Quality 0.667, Balanced 0.588, Performance 0.5, UltraPerf 0.333, or a custom value.
- Require setting.ini Resolution=s100_<W>_<H>, without supersampling (the factor 0x140726964 scales the whole frame, UI included, and is useless here) and AntiAliasing=2.
- Below 0.65 the game has never exercised it, and it needs testing.
- Jitter phases: patch the AND EBX,7 at 0x1401CFEE4 to 0x0F when s >= 0.75 and 0x1F when s < 0.75 (FFX recommends `8*(1/s)^2`). *Historical: the mod uses `ceil(8*(1/s)^2)` rounded up to a power of 2 instead; see "Phase 4 implemented" above.*
- Optional dynamic mode, later: keep the controller with its floor in the ini, create the feature at the maximum size and pass the Subrect per frame.

### 6. Mip bias

- Detour on FUN_1404876F0 (bank of 27 material samplers at 0x140A6BAD0). Before the original, write `*(int*)(bank+8) = round(100*(log2(s) + MipBiasOffset))`, with MipBiasOffset defaulting to -1.0 per AMD's guidance and adjustable in the ini. Example: -158 at s=0.667.
- Materials keep pointers to the slots, so the rebuild applies to all of them.
- Scale changes at runtime only between frames, through the game's own settings-apply path (FUN_1404877B0), so as not to race the RHI Thread.
- *Historical: the mod does it differently. While the scene is recorded, the bank holds biased copies of the game's samplers (MipLODBias set), and the game's own pointers are written back before the TAA, so post-processing and the UI keep bias 0. [Upscaler] MipBiasOffset defaults to 0 (range -2..4).*

### 7. The game's TAA

- It is replaced, not called, while the mod is active.
- The ping-pong histories become the destination of the FSR output.
- The engine's jitter and velocity are reused.
- If the mod fails (OptiScaler missing, invalid feature), it falls through to the original FUN_1401D0D70, without leaving the image black.
- Recommend MotionBlur off: it runs before the upscaler and causes ghosting.

### 8. Frame generation

- Not part of the MVP.
- Optional phase through OptiFG: [FrameGen] FGInput=upscaler, FGOutput=fsrfg, DisableOverlays=false (otherwise it blocks the Steam overlay and Steam Input).
- Pass Opti.Hudless with a full-size texture of our own, filled by a second node after the composite and before the UI.
- Requires a stable base FPS at the cap and a display/VRR of at least 2x the cap. Game speed is proportional to fps/cap.

### 9. Built-in diagnostics

- Log with the engine's GPU time (0x14077D088/08C), the RHI Thread time, the scale and the active upscaler.
- Hotkey to switch FSR/TAA, which allows A/B comparison and measuring cost.
- Debug mode that visualizes the MVs.

### Frame generation summary

Possible, but only as an optional, experimental phase, never in the MVP.

#### What it would look like

- On DX11, OptiScaler has only one FG path: OptiFG with [FrameGen] FGInput=upscaler.
- The DLSSG, FSRFG, FSRFG30 and XeFG inputs are disabled on DX11. NvngxFG requires Streamline 2.0.1 or older, which OPWS does not have.
- The FG data comes exclusively from NVSDK_NGX_D3D11_EvaluateFeature. So the NGX client of the recommended architecture is exactly what feeds OptiFG (MVs, depth, jitter, camera, reset).
- Recommended output: FGOutput=fsrfg. The DLLs are present, and FGIndex auto picks FSR 4 FG on RDNA4.
- XeFG also works, but requires borderless and low-resolution MVs, or native AA.
- DLSSG would require downloading Streamline (OptiScaler/streamline folder) even with Nukem's replacement.
- Flip Meter and Reprojection are not available on DX11.

#### Mechanics

- OptiScaler replaces the game's swapchain with a Dx11wDx12SC: the real DX11 swapchain goes to a hidden window, and a D3D12 FG swapchain sits on the game window.
- OPWS's legacy DISCARD becomes FLIP_DISCARD.
- MSAA, stereo or an unsupported format make it fall back to no FG. The game's R8G8B8A8_UNORM is supported. BufferUsage 0x30 and Flags 2 need validation.
- The settings must be in the ini before the game starts, because the wrapper is chosen when the swapchain is created.
- DisableOverlays=false is mandatory; without it the Steam overlay and Steam Input are blocked.

#### HUD

- Pass the key 'Opti.Hudless' to EvaluateFeature, pointing at a full-size texture of our own (no MSAA).
- It is filled by a second command node after the composite (FUN_1401D0780) and before the UI, and stays intact until Present. OptiScaler copies it at Present.
- The engine's pipelining (wait for list N-1, Present, submit list N) keeps the Evaluate->Present pairing. Without hudless, the HUD ghosts or depends on the experimental HUDFix.

#### Hard limit

- The engine has a fixed step: game speed = real fps / cap. Any drop of the base FPS below the cap slows the game down, and FG does not change the simulation.
- The cost of FG, dx11on12 and vsync at a rate below 2x the cap bring the base FPS down.
- With a 165 Hz monitor, the sensible use would be a cap of ~82 FPS in OPWSFix with 165 FPS output through FG. That adds ~1 frame of latency (AllowedFrameAhead=1), and OPWSFix needs to coordinate the cap.

#### Recommendation

- Only evaluate it after upscaling is stable, and only if Phase 0 shows the game holds the cap with headroom.
- Our mod's Present hooks must not sit in the DXGI implementation. With the wrapper, they would fire on the hidden Present or on the generated Presents.

### Alternatives considered

| Alternative | For | Against |
|---|---|---|
| ALT A (recommended): OPWSUpscale as an NGX D3D11 client of OptiScaler (Dx11Upscaler=ffx_12 -> FSR 4 / FSR 3.1 through dx11on12) | Gives FSR 4 on the RX 9070 XT without us writing D3D12 interop. OptiScaler's upscaler selector and overlay (switching between FSR4/3.1/XeSS, sharpness, debug) come for free. Keeps its own license, because we only talk through the NGX ABI and the user installs OptiScaler. It is the only path that also opens up OptiFG later. | Depends on a nightly build ('10.0.0-dev'). The NGX path as used by a client mod has never been tested at runtime. CreateFeature hides fallbacks (returns Success and falls back to FSR 2.2). The dx11on12 cost and the D32S8 depth copies weigh at 165 FPS. It may break with future OptiScaler versions. |
| ALT B: the same NGX client, but with Dx11Upscaler=fsr31 (OptiScaler's native DX11 FSR 3.1) | Uses no D3D12 interop, so less cost and fewer moving parts. Useful to debug MV, jitter and depth conventions without dx11on12 in the middle, and as a fallback for non-RDNA4 GPUs. The mod's code is identical; only the ini changes. | Does not give FSR 4. Quality is worse in ghosting and disocclusion. |
| ALT C: our own dx11on12 interop + AMD FidelityFX SDK 2.x DX12 (loader/upscaler, MIT), without OptiScaler | No GPL dependency and no nightly dependency. Full control of synchronization and shared resources (resources can be created shared from the start, avoiding copies). | Requires writing about 2 thousand lines from scratch, clean-room (D3D12 device on the same adapter, fences, shared handles, depth conversion). FSR 4 depends on the driver's provider (amdxcffx64), which OptiScaler enables by hooking amdxc64: it is not verified that the official loader offers FSR 4 by itself. The redistribution terms of AMD's signed DLLs need checking. Does not open a path to FG. |
| ALT D: route 4c - skip the TAA and run temporal FSR on the post-tonemap LDR in the composite (FUN_1401D0780) | Less invasive: does not touch view B's CB or the previous-scale fields. Tonemap and bloom do not change. The output goes straight to the back buffer before the UI. | The input is jittered LDR. Bloom, exposure and grading run at internal resolution and before AA, which gives worse quality. Depends on velocity and depth still being valid at composite time (likely, but not verified). Also requires a UAV texture plus a copy to the back buffer. |
| ALT E: spatial FSR 1 (EASU+RCAS) in place of the bilinear stretch of FUN_1401D0810 (route 4a) | Low risk: needs no MVs, jitter or depth, and keeps the game's TAA. Small MIT shaders, no OptiScaler. A good plan B if the MV conventions do not work out. | It is only spatial upscaling on LDR: far inferior to FSR 3/4 and no AA gain. Does not meet the FSR 3/4 request. |
| ALT F: OptiScaler alone, no mod (dxgi.dll + ini) | Zero effort. | Does not work: OPWS calls no upscaler (DLSS, FSR or XeSS), so no OptiScaler input receives frames and OptiFG has no source. Discarded. |

### Proposed phases

| Phase | Contents | Risk |
|---|---|---|
| Phase 0 - GPU vs CPU diagnosis in the city (before any FSR) | A minimal, read-only build of the mod. It logs every second: the engine's GPU time (min/max at 0x14077D088/08C), the frame time, the RHI Thread playback time and the scale 0x140A653A4. Add a test with the scale pinned at 0.5 in the city. Result: a documented decision on whether upscaling is worth it for performance, or only as AA. | Low. The only risk is misreading: the engine's GPU queries have the pipeline's 1-frame latency. So the conclusion should be cross-checked against PresentMon 'GPU Busy'. |
| Phase 1 - Mod skeleton and OptiScaler bridge | Repository OPWSUpscale (CMake, offline signature tests against the exe, ini, log). Includes: AOBs (TAA call, scale controller, AND EBX,7, FUN_1404876F0); finding the OptiScaler module by export; NGX ABI declared by us; test of Init_Ext/AllocateParameters/CreateFeature on the RHI Thread with a log of the chosen upscaler; log of the recording and execution thread ids. Also the guide for installing OptiScaler as dxgi.dll next to the winmm ASI loader and OPWSFix. | Load order: OptiScaler must have finished its DllMain before the first NGX call, which lazy initialization at the first frame solves. There may also be conflicts between OptiScaler's DXGI hook or overlay and OPWSFix, and the device flags (SINGLETHREADED?) need checking. |
| Phase 2 - Validate the input conventions | A RenderDoc capture, or a debug readback in the mod, that settles five things: unit and sign of the velocity and whether the per-object part has jitter; jitter sign; runtime reverse-Z (camera+0x110); actual color format in R8 after motion blur; validity of depth/velocity at the hook point. Result: ini defaults (MvScale, signs) and unit tests of the conversion. | Medium. If the per-object velocity has an odd encoding, camera MVs may have to be regenerated from depth and the matrices (the CB of 0x1401DAB40 shows the way). |
| Phase 3 - FSR as native AA (scale 1.0) replacing the TAA | Includes: hook at 0x1401AFCEF; our own command node in the cmdbuffer; parameter snapshot; EvaluateFeature on the RHI Thread; state save/restore and recorder cache invalidation; copy to history[idx]; automatic fallback to the original TAA. Validate first with native fsr31 and then with ffx_12 (FSR 4). TAA/FSR A/B hotkey and cost measurement. | High in integration. The risks are: corruption of the recorder's state cache; a race on the immediate context; OptiScaler not restoring VS/PS/IA/viewport; feature recreation on resize or alt-tab; dx11on12 cost at 165 FPS. |
| Phase 4 - Real upscaling (scale < 1) with post at full resolution | Includes: controller patch for a fixed scale per mode (Quality/Balanced/Performance/Ultra); jitter phase mask (0x0F/0x1F); sampler bank detour for mip bias; override of 0x140A685DC/0x140A698A8 and of view B with a CB re-upload after the FSR node; restoring the previous-scale fields after the composite. If 4b does not work out, follow the fallback documented as route 4c. | High. The risks are: bloom/auto-exposure (FUN_1401DF500/1401DF6D0) with their own scale; the volumetric TAA and 0x140A698B4 reading the wrong previous scale; artifacts below 0.65, a range the game never exercised; texture shimmer with the mip bias. |
| Phase 5 - Polish | Includes: transparency/reactive mask (particles do not write velocity), through a pass of our own or through Bias.Current.Color.Mask; reset heuristic on camera cuts; exposure texture from the engine's auto-exposure; resources created with MISC_SHARED from the start to avoid copies; optional dynamic mode (controller with Subrect); optional tab in the OptiScaler menu through the MIT plugin_sdk. | Medium. The interaction with OptiScaler changes between nightlies, and the quality of a hand-made mask is uncertain. |
| Phase 6 (optional) - Frame generation through OptiFG | Includes: ini profile (FGInput=upscaler, FGOutput=fsrfg, DisableOverlays=false); Opti.Hudless filled by a node after the composite and before the UI; swapchain validation (DISCARD becoming FLIP_DISCARD, BufferUsage 0x30, Flags 2); FPS cap guide (for example cap 82 for 165 Hz) coordinated with OPWSFix. | Very high. FG on DX11 in OptiScaler is experimental. Game speed drops if the base FPS falls below the cap. FG adds ~1 frame of latency. There may be problems with Steam Input, the overlay and display mode switches. |

### Risks

- Performance: at 165 FPS (6.06 ms), dx11on12 (shared copies, DepthTransfer of D32S8, fences, copy back) plus FSR 4 may cost more than the resolution reduction saves. If the city is CPU-bound, the mod lowers the FPS.
- Deferred rendering on two threads: a mistake in the command node, the bump allocator or the recorder cache invalidation produces corrupted D3D11 state, flicker or a crash. Every D3D, FSR or NGX call must happen on the RHI Thread, in order.
- Unverified MV and jitter conventions (unit, sign, jitter in the per-object part). Wrong values show up as severe ghosting or smearing, with no visible API error.
- Post at full resolution: forcing scale 1.0 only after FSR requires rewriting view B's CB and restoring the previous-scale fields. Missing one consumer (bloom, exposure, temporal volumetrics with 0x140A698B4, composite with 0x140A685E0) causes subtle UV bugs.
- Scales below 0.65 have never been exercised by the game. Half- or quarter-resolution effects (AO, SSR, fog froxels, DOF) get coarser.
- Dependency on a nightly OptiScaler build ('10.0.0-dev', ReleaseDebug). The NGX behaviour and the parameter keys (`FSR.*`, `Opti.Hudless`) may change without notice. Pin and document the supported version.
- Silent OptiScaler fallbacks: CreateFeature returns Success and switches to FSR 2.2 if the FFX DLLs or the FSR 4 provider fail. The actual upscaler has to be checked through the log and the overlay.
- Load order and coexistence: OptiScaler as dxgi.dll plus the winmm ASI loader plus OPWSFix. Check whether OptiScaler's DXGI or overlay hooks conflict with OPWSFix's display or aspect patches, and whether the aspect patch touches the projection matrix where the jitter is written.
- Resize, alt-tab, display mode switches and settings changes in the menu reallocate the RTs (FUN_1401ACE30). The feature and our own textures must be recreated, without holding stale pointers.
- A negative mip bias may cause shimmer on high-frequency textures. Rebuilding the sampler bank outside the settings-apply path may race the RHI Thread.
- Particles and transparencies do not write velocity. Without a reactive or transparency mask, FSR may ghost on them. Motion blur and DOF run before the upscaler.
- Frame generation: experimental on DX11, adds latency, turns off the Steam overlay and Steam Input by default, and any drop of the base FPS below the cap slows the game down, because speed is proportional to fps/cap.
- License: copying any part of OptiScaler (for example the with_dx12 interop or Dx11wDx12SC) makes the mod GPL-3.0. The NGX headers in external/ are NVIDIA proprietary: declare the ABI ourselves.
- FSR 4 requires an Adrenalin driver whose amdxcffx64 has the FSR 4 provider. The minimum version was not verified (believed to be 25.3.1 or newer).

### Unknowns

- Is the drop to ~125 FPS in the city GPU-bound or CPU-bound? Compare the engine's GPU time (0x14077D088/08C) with the frame time, test with 0x140A653A4 pinned at 0.5 (or the game's dynamic resolution on) and cross-check with PresentMon 'GPU Busy'. If it is CPU-bound, FSR is only worth it as AA, not as an FPS gain.
- Encoding of the R16G16F velocity at 0x140A669C0: unit (full-texture UV, viewport UV, NDC or pixels), sign (current->previous or the reverse) and whether the per-object part includes or removes the jitter. Settle it with RenderDoc or a debug readback during a known camera rotation.
- Jitter sign in the FFX convention: `jx_px = jx*renderW/2` and `jy_px = -jy*renderH/2` are proposals. Validate with OptiScaler's overlay or debug and with the stability of a still image.
- Runtime reverse-Z state (byte at `*(0x140A695E0)+0x110`) and the real near/far/fov values during play (the static defaults are 1.0, 1000 and 0.785).
- Which thread records the list (main thread or the 'Rendering Thread' worker in scheduler slot 1) and the D3D11 device creation flags (SINGLETHREADED?). Log GetCurrentThreadId in the hook and read the D3D11CreateDevice arguments at 0x140455EF9.
- Runtime test of OptiScaler as the target of an NGX client mod: do Init_Ext, CreateFeature and EvaluateFeature work with Dx11Upscaler=ffx_12? Does FSR 4.0.x appear in UpscalerIndex on the 9070 XT with the installed driver? Do dxgi.dll, the winmm ASI loader and OPWSFix coexist without conflict?
- Whether the tonemap, bloom and auto-exposure work correctly with the post scale forced to 1.0 after FSR (view B rewritten and CB re-uploaded), and which previous-scale fields need restoring after the composite.
- The actual format of the color arriving in R8 at the TAA call site after motion blur (RGBA16F is expected) and whether the history really is RGBA16F (byte 0x140A685CC=1), which makes a direct CopyResource of the FSR output possible.
- Whether OPWSFix's aspect or FOV patch touches the projection matrix or the camera copied at 0x140A683E0, where the jitter is written. This affects the order and compatibility of the two mods.
