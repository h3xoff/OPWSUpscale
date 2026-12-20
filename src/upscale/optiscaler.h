#pragma once
// Bridge to OptiScaler (installed separately by the user, e.g. as dxgi.dll): finds the loaded module that exports the
// NGX D3D11 API and talks to it only through that ABI (ngx_abi.h). Nothing of OptiScaler is linked or copied.
#include <cstdint>
#include <optional>
#include <string>

#include "ngx_abi.h"

namespace opwsu {

struct OptiScalerApi {
    void* module = nullptr;
    std::wstring path;
    ngx::D3D11InitExtFn initExt = nullptr;
    ngx::D3D11GetParamsFn getCapabilityParameters = nullptr;
    ngx::D3D11GetParamsFn allocateParameters = nullptr;
    ngx::D3D11DestroyParamsFn destroyParameters = nullptr;
    ngx::D3D11CreateFeatureFn createFeature = nullptr;
    ngx::D3D11ReleaseFeatureFn releaseFeature = nullptr;
    ngx::D3D11EvaluateFeatureFn evaluateFeature = nullptr;
};

// Scans the process's modules (never this DLL) for one exporting the complete NGX D3D11 entry-point set.
std::optional<OptiScalerApi> FindOptiScaler(void* selfModule);

// NGX SuperSampling creation flags for this game: HDR scene color, MVs at render resolution, reverse-Z depth, the
// upscaler's own exposure. MVJittered stays off: the engine removes the camera jitter from its motion vectors.
inline constexpr int kGameCreateFlags =
    ngx::kFlagIsHdr | ngx::kFlagMvLowRes | ngx::kFlagDepthInverted | ngx::kFlagAutoExposure;

}  // namespace opwsu
