#include "upscalerparams.h"

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <string>

namespace opwsu {

namespace {
constexpr float kDefaultNear = 0.1f, kDefaultFar = 10000.f;
constexpr float kDefaultFovY = 1.0471976f;  // 60 degrees
constexpr double kDefaultFrameMs = 1000.0 / 60.0;

bool SingleSampled(const UpscalerTextureInfo& t) { return t.samples == 1; }
}  // namespace

const char* UpscalerSkipName(UpscalerSkip s) {
    switch (s) {
        case UpscalerSkip::None: return "none";
        case UpscalerSkip::NoFeature: return "upscaler feature not ready";
        case UpscalerSkip::NotNativeScale: return "render scale below 1.0 and upscaling unavailable (see the log start)";
        case UpscalerSkip::ScaleOutOfRange: return "render size outside 1/4..1 of the output";
        case UpscalerSkip::PostSizeMismatch: return "the tonemap target is not output-sized";
        case UpscalerSkip::SizeChanged: return "output size changed (upscaler feature being recreated)";
        case UpscalerSkip::ColorFormat: return "scene color is not a single-sample RGBA16F shader resource";
        case UpscalerSkip::VelocityFormat: return "velocity is not a single-sample R16G16F shader resource";
        case UpscalerSkip::DepthFormat: return "depth is not a single-sample R32G8X24 shader resource";
        case UpscalerSkip::HistoryFormat: return "TAA output is not a single-mip, single-sample RGBA16F texture";
    }
    return "?";
}

UpscalerSkip CheckUpscalerFrame(const UpscalerFrameCheck& c) {
    if (!c.featureReady) return UpscalerSkip::NoFeature;
    const UpscalerTextureInfo& h = c.history;
    if (h.format != kFmtR16G16B16A16Float || h.mips != 1 || !SingleSampled(h) || !h.width || !h.height)
        return UpscalerSkip::HistoryFormat;
    if (h.width != c.featureW || h.height != c.featureH) return UpscalerSkip::SizeChanged;
    const bool native = c.renderW == h.width && c.renderH == h.height;
    if (!native) {
        if (!c.upscaleAllowed) return UpscalerSkip::NotNativeScale;
        if (!c.renderW || !c.renderH || c.renderW > h.width || c.renderH > h.height || c.renderW * 4 < h.width ||
            c.renderH * 4 < h.height)
            return UpscalerSkip::ScaleOutOfRange;
        if (c.ldr.width != h.width || c.ldr.height != h.height) return UpscalerSkip::PostSizeMismatch;
    }
    auto covers = [&](const UpscalerTextureInfo& t) { return t.width >= c.renderW && t.height >= c.renderH; };
    if (c.color.format != kFmtR16G16B16A16Float || !c.color.shaderResource || !SingleSampled(c.color) || !covers(c.color))
        return UpscalerSkip::ColorFormat;
    if (c.velocity.format != kFmtR16G16Float || !c.velocity.shaderResource || !SingleSampled(c.velocity) ||
        !covers(c.velocity))
        return UpscalerSkip::VelocityFormat;
    if (c.depth.format != kFmtR32G8X24Typeless || !c.depth.shaderResource || !SingleSampled(c.depth) || !covers(c.depth))
        return UpscalerSkip::DepthFormat;
    return UpscalerSkip::None;
}

UpscalerFrameParams MakeUpscalerFrameParams(float jx, float jy, uint32_t renderW, uint32_t renderH, float projM5,
                                            float camNear, float camFar, double frameMs, bool reset) {
    UpscalerFrameParams p;
    p.renderW = renderW, p.renderH = renderH;
    p.jitterX = static_cast<float>(static_cast<double>(jx) * renderW * 0.5);
    p.jitterY = static_cast<float>(-static_cast<double>(jy) * renderH * 0.5);
    p.mvScaleX = static_cast<float>(renderW);
    p.mvScaleY = static_cast<float>(renderH);
    const double fov = projM5 > 0.f && std::isfinite(projM5) ? 2.0 * std::atan(1.0 / projM5) : 0.0;
    p.fovY = fov > 0.1 && fov < 3.0 ? static_cast<float>(fov) : kDefaultFovY;
    p.cameraNear = std::isfinite(camNear) && camNear > 0.f ? camNear : kDefaultNear;
    p.cameraFar = std::isfinite(camFar) && camFar > p.cameraNear ? camFar : (std::max)(kDefaultFar, p.cameraNear * 10);
    p.frameMs = static_cast<float>(std::isfinite(frameMs) && frameMs > 0.0 && frameMs < 1000.0 ? frameMs
                                                                                                 : kDefaultFrameMs);
    p.reset = reset;
    return p;
}

const char* UpscalerModeName(UpscalerMode m) {
    switch (m) {
        case UpscalerMode::NativeAA: return "Native AA";
        case UpscalerMode::Quality: return "Quality";
        case UpscalerMode::Balanced: return "Balanced";
        case UpscalerMode::Performance: return "Performance";
        case UpscalerMode::UltraPerformance: return "Ultra Performance";
    }
    return "?";
}

double UpscalerModeRatio(UpscalerMode m) {
    switch (m) {
        case UpscalerMode::NativeAA: return 1.0;
        case UpscalerMode::Quality: return 1.5;
        case UpscalerMode::Balanced: return 1.7;
        case UpscalerMode::Performance: return 2.0;
        case UpscalerMode::UltraPerformance: return 3.0;
    }
    return 1.0;
}

UpscalerMode NextUpscalerMode(UpscalerMode m) {
    return static_cast<UpscalerMode>((static_cast<int>(m) + 1) % kUpscalerModeCount);
}

std::optional<UpscalerMode> ParseUpscalerMode(std::wstring_view in) {
    std::wstring s;  // spaces ignored: "Native AA" and "Ultra Performance" (the names the log shows) work too
    for (wchar_t c : in)
        if (c != L' ') s += c;
    static constexpr std::wstring_view kNames[kUpscalerModeCount] = {L"NativeAA", L"Quality", L"Balanced",
                                                                     L"Performance", L"UltraPerformance"};
    for (int i = 0; i < kUpscalerModeCount; ++i) {
        const std::wstring_view n = kNames[i];
        if (n.size() == s.size() && std::equal(n.begin(), n.end(), s.begin(), [](wchar_t a, wchar_t b) {
                return std::towlower(a) == std::towlower(b);
            }))
            return static_cast<UpscalerMode>(i);
    }
    return std::nullopt;
}

uint32_t EngineRenderSize(uint32_t full, float scale) {
    const float v = static_cast<float>(full) * scale;
    return v > 0.f ? static_cast<uint32_t>(v) : 0u;
}

ModeTarget ComputeModeTarget(UpscalerMode m, uint32_t outW, uint32_t outH) {
    ModeTarget t;
    if (m == UpscalerMode::NativeAA || !outW || !outH) {
        t.renderW = outW, t.renderH = outH;
        return t;
    }
    const double r = UpscalerModeRatio(m);
    const uint32_t rw = (std::max)(1u, static_cast<uint32_t>(outW / r));
    const uint32_t rh = (std::max)(1u, static_cast<uint32_t>(outH / r));
    // Smallest float at or above both lower bounds that truncates to (rw, rh) on both axes: the engine's other
    // users of the scale (view UV scale) then match the rendered size as closely as possible.
    float s = static_cast<float>((std::max)(static_cast<double>(rw) / outW, static_cast<double>(rh) / outH));
    for (int i = 0; i < 4096 && (EngineRenderSize(outW, s) < rw || EngineRenderSize(outH, s) < rh); ++i)
        s = std::nextafter(s, 2.f);
    if (EngineRenderSize(outW, s) != rw || EngineRenderSize(outH, s) != rh) {
        s = static_cast<float>(1.0 / r);  // no exact float for both axes: nearest ratio (sizes reported as rendered)
    } else {
        // the start value was rounded to nearest: smaller floats may still truncate to the same size
        for (int i = 0; i < 64; ++i) {
            const float below = std::nextafter(s, 0.f);
            if (EngineRenderSize(outW, below) != rw || EngineRenderSize(outH, below) != rh) break;
            s = below;
        }
    }
    t.scale = s;
    t.renderW = EngineRenderSize(outW, s), t.renderH = EngineRenderSize(outH, s);
    return t;
}

uint8_t JitterMaskForScale(float scale) {
    if (!(scale > 0.f) || scale >= 1.f) return 7;
    const double ratio = 1.0 / scale;
    const double phases = std::ceil(8.0 * ratio * ratio - 1e-6);
    uint32_t p = 8;
    while (p < phases && p < 128) p *= 2;
    return static_cast<uint8_t>(p - 1);
}

float CellLineTaaMultiplier(uint32_t w, uint32_t h) {
    const float m = (std::max)(static_cast<float>(w) / 1920.f, static_cast<float>(h) / 1080.f);
    return 1.f + 0.15f * (1.f - std::clamp((m - 1.f) * 4.f, 0.f, 1.f));
}

float OutlineThicknessFactor(float scale, float thinning) {
    if (!(scale > 0.f) || scale >= 1.f || !(thinning > 0.f)) return 1.f;
    return std::clamp(1.f - thinning * (1.f / scale - 1.f), 0.35f, 1.f);
}

float MipBiasFor(float scale, float offset) {
    if (!(scale > 0.f) || !std::isfinite(offset)) return 0.f;
    return std::clamp(std::log2((std::min)(scale, 1.f)) + offset, -3.f, 4.f);
}

}  // namespace opwsu
