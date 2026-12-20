#pragma once
// Phase 0: is the frame rate limited by the GPU or by the CPU? Pure logic (unit-tested): per-frame samples are
// accumulated into log windows, and the scale A/B test compares frames rendered at native and at a reduced
// internal scale. Upscaling can only raise the frame rate where lowering the internal scale does.
#include <cstdint>
#include <optional>
#include <string>

namespace opwsu {

struct FrameSample {
    int64_t frameUs = 0;   // time since the previous frame, measured at the same point (just before Present)
    float gpuMinMs = 0.f;  // engine's own GPU frame time (D3D11 timestamp queries), min/max over its ring
    float gpuMaxMs = 0.f;
    float rhiMs = 0.f;     // engine's RHI Thread playback time (CPU time spent issuing the frame's D3D11 calls)
    float scale = 1.f;     // internal render scale the frame was rendered at
    float waitMs = 0.f;    // render thread blocked waiting for the RHI Thread to finish the previous list
    float presentMs = 0.f; // render thread: Present + GPU query read-back (pre-Present hook -> list submit)
};

class PerfWindow {
public:
    void Add(const FrameSample& s);
    uint64_t frames() const { return frames_; }
    double seconds() const { return totalUs_ / 1e6; }
    double fps() const;
    double avgFrameMs() const;
    double worstFrameMs() const { return worstUs_ / 1000.0; }
    double avgGpuMinMs() const;
    double avgGpuMaxMs() const;
    double avgRhiMs() const;
    double avgWaitMs() const;
    double avgPresentMs() const;
    float minScale() const { return minScale_; }
    float maxScale() const { return maxScale_; }

private:
    uint64_t frames_ = 0;
    int64_t totalUs_ = 0;
    int64_t worstUs_ = 0;
    double gpuMin_ = 0, gpuMax_ = 0, rhi_ = 0, wait_ = 0, present_ = 0;
    float minScale_ = 0.f, maxScale_ = 0.f;
};

struct ThreadLoad {
    std::string label;
    double corePct = 0;  // CPU time / wall time, in % of one core
};

enum class Bound { AtCap, BlockedInPresent, WaitsForRhi, CpuThread, Unclear, NoTiming, NoData };
const char* BoundName(Bound b);

// Render-thread timings per frame (FUN_140456560): waitMs = waiting for the RHI Thread to finish the previous list;
// presentMs = Present (DXGI blocks there when the GPU is frames behind) up to the next submit. Absent when the
// timing hooks are not installed.
struct FrameTimings {
    double waitMs = 0, presentMs = 0;
};
// targetFps: the engine's frame-rate cap (0 = unknown). busiest: the most loaded game thread, if known. The engine's
// own GPU time is not used: it spans GPU idle gaps (it stayed ~7 ms at any render scale in the city), so it cannot
// tell GPU-bound from CPU-bound.
Bound Diagnose(double fps, double frameMs, const std::optional<FrameTimings>& timings, int targetFps,
               const ThreadLoad* busiest);

// ---- scale A/B test ----
enum class AbVerdict { GpuLimited, PartlyGpuLimited, NotGpuLimited, AtCap, Inconclusive };
const char* AbVerdictText(AbVerdict v);

struct AbResult {
    float testScale = 0.f;
    int cycles = 0;
    double nativeFps = 0, testFps = 0, gainPct = 0;
    uint64_t nativeFrames = 0, testFrames = 0;
    AbVerdict verdict = AbVerdict::Inconclusive;
};

AbVerdict JudgeAb(double nativeFps, double testFps, int targetFps);

// Alternates windows forced to scale 1.0 (A) and to the test scale (B), `cycles` times, ignoring the first
// `settleUs` of each window (the new scale takes effect one frame later).
class ScaleAB {
public:
    ScaleAB(float testScale, int cycles, int64_t windowUs, int64_t settleUs)
        : test_(testScale), cycles_(cycles), windowUs_(windowUs), settleUs_(settleUs) {}
    bool active() const { return active_; }
    void Start(int64_t nowUs, int targetFps);
    void Cancel() { active_ = false; }
    // Called once per frame with the duration of the frame that just ended. Returns the scale to force from the
    // next frame on: 0 = none (the game's own scale), otherwise 1.0 or the test scale.
    float OnFrame(int64_t nowUs, int64_t frameUs);
    std::optional<AbResult> TakeResult();

private:
    float test_;
    int cycles_;
    int64_t windowUs_, settleUs_;
    bool active_ = false;
    int window_ = 0;  // 0 .. 2*cycles-1; even = A (native), odd = B (test)
    int64_t windowStart_ = 0;
    int targetFps_ = 0;
    uint64_t frames_[2] = {};
    int64_t us_[2] = {};
    std::optional<AbResult> result_;
};

}  // namespace opwsu
