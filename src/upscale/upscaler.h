#pragma once
// Phase 3: the upscaler selected in OptiScaler (through OptiScaler's NGX D3D11 API; DLSS, FSR 3.1, FSR 4, XeSS...) as
// native anti-aliasing, "overlay" mode. The game's TAA still runs; right after the engine records it, a node appended
// to the command list (executed by the RHI Thread on the immediate context) evaluates the upscaler from the TAA's own
// inputs (jittered HDR color, depth, motion vectors) into our RGBA16F texture and copies it over the TAA's output
// (history[idx]), which the rest of the frame displays (0.10.0: or the post chain reads that texture directly, see
// inplace.h). The node runs inside a private device-context state, so the engine's pipeline state and its
// redundant-state cache never see it. The upscaler feature is created once (render thread before Present, RHI Thread
// idle, ~0.6 s) and recreated only when the output size changes. Any unmet condition leaves the frame to the TAA.
#include <windows.h>

#include <cstdint>
#include <string>

#include "config.h"
#include "engine.h"
#include "upscalerparams.h"

namespace opwsu::upscaler {

// `eng` must outlive the process (static). Inert when cfg.upscalerEnabled is false. `upscale`: the Phase 4 hooks are
// installed, so the quality modes (render scale below 1) may be used; otherwise Native AA only.
void Init(const EngineRefs& eng, const Config& cfg, HMODULE self, const std::wstring& dataDir, bool upscale);

// Recording thread, right after the game's dynamic-resolution controller: the engine scale the current mode wants
// (1.0f for Native AA), or 0 when the upscaler will not run (off, not ready, halted, modes unavailable).
float ForcedScale();

// Recording thread, after the original TAA pass was recorded (arguments as in validate::OnTaa). True when the
// upscaler node was recorded: history[idx] will hold the upscaler's full-resolution image, so the post chain must
// read it as such.
bool OnTaa(void* recorderSlot, void* colorTex, void* velocityTex, uint16_t resetsBefore);

// Recording thread, right after OnTaa returned true: the game's TAA draw of that frame was replaced by a gate (see
// TaaDrawNeeded); on a fault, the node then copies the last upscaler image into history[idx] even at native scale.
void MarkTaaGated();
// RHI Thread, in the gate of the game's TAA draw: true when the upscaler has faulted, so the TAA image is needed.
bool TaaDrawNeeded();

// 0.10.0 in-place output ([Upscaler] InPlaceOutput, see inplace.h). Install time, before the game's threads run: the
// post-chain hook is installed, so the output gets a shader resource view the chain can read.
void EnableInPlace();
// Recording thread, at the start of every scene.
void InPlaceSceneStart();
// Recording thread, at the end of the TAA hook (after OnTaa and MarkTaaGated, whatever they returned). idxBefore: the
// history index before the TAA pass; cb/link0: the command buffer and the link where the TAA's nodes start (nullptr
// when unknown or the buffer changed); want: [Upscaler] InPlaceOutput now. Arms the post chain's substitution on a
// gated upscaler frame; otherwise, if the last post chain read the output in place of history[idxBefore], puts a copy
// of the output into it in front of the TAA's nodes.
void InPlaceAfterTaa(CmdBuf* cb, void** link0, uint8_t idxBefore, bool want);
// Recording thread, at the post-chain call (AA mode 2): the object the chain must read (`obj` or a copy of it whose
// texture and SRV are the upscaler output's, valid until the next call).
const void* PostInput(const void* obj);

// Render thread before Present (RHI Thread idle): creates/recreates the feature, toggle and mode keys, reads GPU
// timings and the output check. The toggle key also retries the upscaler after a fault or stall.
void OnPrePresent(int64_t nowUs, bool togglePressed, bool modePressed);

struct Stats {
    bool available = false;  // feature created
    bool on = false;         // the upscaler shown (false: the game's TAA)
    bool halted = false;     // fault or no output: the game's TAA until the toggle key retries
    UpscalerMode mode = UpscalerMode::NativeAA;
    uint32_t renderW = 0, renderH = 0, outW = 0, outH = 0;  // last upscaler frame
    uint64_t frames = 0;     // frames sent to the upscaler in the window
    uint64_t skipped = 0;    // frames left to the TAA while the upscaler was on
    UpscalerSkip lastSkip = UpscalerSkip::None;
    double gpuMs = 0;        // average GPU time of the upscaler node (D3D11 timeline: copies, the upscaler (on D3D12
                             // for the backends OptiScaler runs through dx11on12), copy back unless in place)
    uint64_t gpuSamples = 0;
    bool inPlaceAvailable = false;  // the post-chain hook is installed and the output's view exists
    uint64_t inPlace = 0;    // upscaler frames the post chain read from the output (no copy)
    uint64_t copied = 0;     // upscaler frames copied over the TAA's output (0.9.0 path)
    uint64_t seeds = 0;      // output copies into the TAA's history (upscaler off, skipped or not in place after in
                             // place)
};
Stats TakeStats();

// What the HUD shows (render thread; reads only, unlike TakeStats).
struct HudInfo {
    bool optiScaler = false;            // OptiScaler's NGX module was found
    const char* state = "unavailable";  // "ON", "OFF", "starting" (the feature is created a few seconds after
                                        // start), "error" (halted or a failed recreation: the toggle key tries
                                        // again) or "unavailable"
    UpscalerMode mode = UpscalerMode::NativeAA;
};
HudInfo HudState();

}  // namespace opwsu::upscaler
