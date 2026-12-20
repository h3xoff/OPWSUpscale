#pragma once
// The part of the NVIDIA NGX D3D11 ABI ("DLSS" API) this mod calls, declared here from its public, documented
// binary interface: values and the parameter-map interface layout only, no NVIDIA headers. OptiScaler exports these
// entry points and implements them with the upscaler the user selects in it (DLSS, FSR 3.1, FSR 4, XeSS...); the mod
// talks only to OptiScaler, never to an NVIDIA runtime.
#include <cstdint>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Resource;
struct ID3D12Resource;

namespace ngx {

using Result = uint32_t;
constexpr Result kSuccess = 0x1;
constexpr Result kFail = 0xBAD00000;
inline bool Succeeded(Result r) { return (r & 0xFFF00000u) != 0xBAD00000u; }

constexpr uint32_t kVersionApi = 0x15;  // NGX API 1.5
constexpr uint32_t kFeatureSuperSampling = 1;

enum FeatureFlags : int {
    kFlagIsHdr = 1 << 0,
    kFlagMvLowRes = 1 << 1,
    kFlagMvJittered = 1 << 2,
    kFlagDepthInverted = 1 << 3,
    kFlagDoSharpening = 1 << 5,
    kFlagAutoExposure = 1 << 6,
};

enum PerfQuality : int { kMaxPerf = 0, kBalanced = 1, kMaxQuality = 2, kUltraPerformance = 3, kUltraQuality = 4,
                         kDlaa = 5 };

struct Handle {
    unsigned int id;
};

// Parameter map. The implementation is the callee's; only the vtable layout matters, and MSVC lays out these
// overloads identically for every compilation of this declaration order (no virtual destructor, by design).
struct Parameter {
    virtual void Set(const char* name, unsigned long long v) = 0;
    virtual void Set(const char* name, float v) = 0;
    virtual void Set(const char* name, double v) = 0;
    virtual void Set(const char* name, unsigned int v) = 0;
    virtual void Set(const char* name, int v) = 0;
    virtual void Set(const char* name, ID3D11Resource* v) = 0;
    virtual void Set(const char* name, ID3D12Resource* v) = 0;
    virtual void Set(const char* name, void* v) = 0;
    virtual Result Get(const char* name, unsigned long long* v) const = 0;
    virtual Result Get(const char* name, float* v) const = 0;
    virtual Result Get(const char* name, double* v) const = 0;
    virtual Result Get(const char* name, unsigned int* v) const = 0;
    virtual Result Get(const char* name, int* v) const = 0;
    virtual Result Get(const char* name, ID3D11Resource** v) const = 0;
    virtual Result Get(const char* name, ID3D12Resource** v) const = 0;
    virtual Result Get(const char* name, void** v) const = 0;
    virtual void Reset() = 0;
};

using D3D11InitExtFn = Result(__cdecl*)(unsigned long long appId, const wchar_t* dataPath, ID3D11Device* device,
                                        uint32_t sdkVersion, const void* featureInfo);
using D3D11GetParamsFn = Result(__cdecl*)(Parameter** out);
using D3D11DestroyParamsFn = Result(__cdecl*)(Parameter* params);
using D3D11CreateFeatureFn = Result(__cdecl*)(ID3D11DeviceContext* ctx, uint32_t feature, Parameter* params,
                                              Handle** out);
using D3D11ReleaseFeatureFn = Result(__cdecl*)(Handle* handle);
using D3D11EvaluateFeatureFn = Result(__cdecl*)(ID3D11DeviceContext* ctx, const Handle* handle, Parameter* params,
                                                void* progressCallback);

// Parameter names.
inline constexpr const char* kWidth = "Width";
inline constexpr const char* kHeight = "Height";
inline constexpr const char* kOutWidth = "OutWidth";
inline constexpr const char* kOutHeight = "OutHeight";
inline constexpr const char* kPerfQualityValue = "PerfQualityValue";
inline constexpr const char* kCreateFlags = "DLSS.Feature.Create.Flags";
inline constexpr const char* kCreationNodeMask = "CreationNodeMask";
inline constexpr const char* kVisibilityNodeMask = "VisibilityNodeMask";
inline constexpr const char* kSuperSamplingAvailable = "SuperSampling.Available";

// EvaluateFeature (SuperSampling). Resources are ID3D11Resource*; OptiScaler hands jitter and MV scale to
// the upscaler as is.
inline constexpr const char* kColor = "Color";
inline constexpr const char* kOutput = "Output";
inline constexpr const char* kDepth = "Depth";
inline constexpr const char* kMotionVectors = "MotionVectors";
inline constexpr const char* kJitterOffsetX = "Jitter.Offset.X";
inline constexpr const char* kJitterOffsetY = "Jitter.Offset.Y";
inline constexpr const char* kMvScaleX = "MV.Scale.X";
inline constexpr const char* kMvScaleY = "MV.Scale.Y";
inline constexpr const char* kReset = "Reset";
inline constexpr const char* kRenderSubrectWidth = "DLSS.Render.Subrect.Dimensions.Width";
inline constexpr const char* kRenderSubrectHeight = "DLSS.Render.Subrect.Dimensions.Height";
inline constexpr const char* kSharpness = "Sharpness";
inline constexpr const char* kPreExposure = "DLSS.Pre.Exposure";
inline constexpr const char* kFrameTimeDeltaMs = "FrameTimeDeltaInMsec";
// OptiScaler extensions read by its FSR backends (OptiScaler.ini [FSR] UseFsrInputValues=true, the default).
inline constexpr const char* kFsrCameraNear = "FSR.cameraNear";
inline constexpr const char* kFsrCameraFar = "FSR.cameraFar";
inline constexpr const char* kFsrFovVertical = "FSR.cameraFovAngleVertical";  // radians

}  // namespace ngx
