#pragma once
// Phase 3: the per-frame upscaler inputs and the checks deciding whether a frame can go through the upscaler. Pure
// logic (no Win32/D3D), unit-tested. Conventions (validated in game by Phase 2; NGX's, which OptiScaler hands to the
// upscaler it runs unchanged):
//  * jitter: the engine applies ndc += j; NGX wants pixels with projection offset (2*x/W, -2*y/H), so
//    x = jx * W / 2, y = -jy * H / 2;
//  * motion vectors: prevUV - curUV in render-viewport UV, Y down; NGX wants pixels (current -> previous), so the
//    scale is (+renderW, +renderH);
//  * depth: reverse-Z (DepthInverted), finite far plane.
#include <cstdint>
#include <optional>
#include <string_view>

namespace opwsu {

// DXGI_FORMAT values used here (dxgiformat.h).
inline constexpr uint32_t kFmtR16G16B16A16Float = 10;
inline constexpr uint32_t kFmtR32G8X24Typeless = 19;
inline constexpr uint32_t kFmtR16G16Float = 34;

struct UpscalerTextureInfo {
    uint32_t width = 0, height = 0, format = 0, mips = 0, samples = 0;
    bool shaderResource = false;  // D3D11_BIND_SHADER_RESOURCE (OptiScaler reads every input through an SRV)
};

struct UpscalerFrameCheck {
    bool featureReady = false;
    bool upscaleAllowed = false;          // Phase 4 hooks installed: render size may be below the output size
    uint32_t featureW = 0, featureH = 0;  // upscaler feature: created with max render size = output size
    uint32_t renderW = 0, renderH = 0;    // engine render size this frame (0x140A685D4)
    UpscalerTextureInfo color, velocity, depth, history;
    UpscalerTextureInfo ldr;              // tonemap target: must be output-sized to take the full-res image
};

enum class UpscalerSkip {
    None,
    NoFeature,       // not created yet / failed
    NotNativeScale,  // render size below the output size and upscaling unavailable (Phase 4 hooks missing)
    ScaleOutOfRange, // render size above the output or below 1/4 of it
    SizeChanged,     // output size differs from the feature's: recreate it
    ColorFormat,
    VelocityFormat,
    DepthFormat,
    HistoryFormat,
    PostSizeMismatch,  // the tonemap target is not output-sized (e.g. the game's half-width mode)
};
const char* UpscalerSkipName(UpscalerSkip s);

UpscalerSkip CheckUpscalerFrame(const UpscalerFrameCheck& c);

// ---------------- Phase 4: quality modes ----------------
// Render size = output / ratio per axis (FFX's rounding: truncation). The engine applies ONE scale float to both axes
// (render = trunc(float(full) * s)), so the scale is chosen inside both truncation intervals.
enum class UpscalerMode { NativeAA, Quality, Balanced, Performance, UltraPerformance };
inline constexpr int kUpscalerModeCount = 5;
const char* UpscalerModeName(UpscalerMode m);
double UpscalerModeRatio(UpscalerMode m);  // output / render: 1, 1.5, 1.7, 2, 3
UpscalerMode NextUpscalerMode(UpscalerMode m);  // cycles NativeAA -> ... -> UltraPerformance -> NativeAA
// "NativeAA", "Quality", "Balanced", "Performance", "UltraPerformance" (case-insensitive).
std::optional<UpscalerMode> ParseUpscalerMode(std::wstring_view s);

struct ModeTarget {
    float scale = 1.f;                 // value for the engine scale (1.0f exactly for NativeAA)
    uint32_t renderW = 0, renderH = 0; // what the engine will render with that scale
};
ModeTarget ComputeModeTarget(UpscalerMode m, uint32_t outW, uint32_t outH);
// The engine's render size for a scale: trunc(float(full) * s) (FUN_1401CFE10, cvttss2si).
uint32_t EngineRenderSize(uint32_t full, float scale);

// Halton phase mask for the engine's jitter generator ("and ebx,imm8", sign-extended: at most 0x7F). FSR's guidance,
// used for every upscaler, is ceil(8 * ratio^2) phases; the mask gives the next power of two. 7 (the game's 8
// phases) at native scale.
uint8_t JitterMaskForScale(float scale);

// ---- Phase 5 ----
// The CellLine pass's TAA thickness multiplier as the engine computes it for a render size (FUN_1401DCF80):
// 1 + 0.15 * (1 - saturate((max(w / 1920, h / 1080) - 1) * 4)). With the upscaler the image is shown at the output
// size, so the mod substitutes the value for the output size (1.0 at 3440x1440).
float CellLineTaaMultiplier(uint32_t w, uint32_t h);
// Factor for the outline dot size at a render scale: 1 - thinning * (1 / scale - 1), clamped to [0.35, 1]. The
// strokes snap to render pixels and jitter by whole render pixels, which widens them by about one render pixel.
float OutlineThicknessFactor(float scale, float thinning);
// Texture LOD bias for a render scale: log2(scale) + offset, clamped to [-3, 4] (log2(scale) gives the native
// texture detail; FSR's guidance adds -1). 0 for an invalid scale.
float MipBiasFor(float scale, float offset);

struct UpscalerFrameParams {
    float jitterX = 0, jitterY = 0;    // pixels, NGX convention
    float mvScaleX = 0, mvScaleY = 0;  // pixels per stored unit
    float cameraNear = 0, cameraFar = 0, fovY = 0;  // fovY in radians
    float frameMs = 0;
    uint32_t renderW = 0, renderH = 0;
    bool reset = false;
};

// jx, jy: engine NDC jitter; projM5: P[1][1] of the unjittered projection (1 / tan(fovY / 2)); camNear/camFar from
// the camera (fallbacks 0.1 / 10000 when implausible); frameMs: time since the previous upscaler frame.
UpscalerFrameParams MakeUpscalerFrameParams(float jx, float jy, uint32_t renderW, uint32_t renderH, float projM5,
                                            float camNear, float camFar, double frameMs, bool reset);

}  // namespace opwsu
