#include "perfstats.h"

#include <algorithm>

namespace opwsu {

namespace {
constexpr double kAtCapRatio = 0.97;      // within 3% of the cap counts as "at the cap"
constexpr double kBlockedRatio = 0.25;    // render thread blocked in Present / waiting >= 25% of the frame
constexpr double kThreadBusyPct = 85.0;   // one thread using >= 85% of a core
constexpr double kGainGpuLimited = 15.0;  // A/B: FPS gain at the reduced scale, in %
constexpr double kGainPartly = 5.0;

constexpr double kAboveCapRatio = 1.05;   // a "cap" the frame rate exceeds is not the cap (stale engine value)

bool AtCap(double fps, int targetFps) {
    return targetFps > 0 && fps >= kAtCapRatio * targetFps && fps <= kAboveCapRatio * targetFps;
}
}  // namespace

void PerfWindow::Add(const FrameSample& s) {
    if (s.frameUs <= 0) return;
    if (frames_ == 0) minScale_ = maxScale_ = s.scale;
    ++frames_;
    totalUs_ += s.frameUs;
    worstUs_ = std::max(worstUs_, s.frameUs);
    gpuMin_ += s.gpuMinMs;
    gpuMax_ += s.gpuMaxMs;
    rhi_ += s.rhiMs;
    wait_ += s.waitMs;
    present_ += s.presentMs;
    minScale_ = std::min(minScale_, s.scale);
    maxScale_ = std::max(maxScale_, s.scale);
}

double PerfWindow::fps() const { return totalUs_ > 0 ? frames_ * 1e6 / totalUs_ : 0.0; }
double PerfWindow::avgFrameMs() const { return frames_ ? totalUs_ / 1000.0 / frames_ : 0.0; }
double PerfWindow::avgGpuMinMs() const { return frames_ ? gpuMin_ / frames_ : 0.0; }
double PerfWindow::avgGpuMaxMs() const { return frames_ ? gpuMax_ / frames_ : 0.0; }
double PerfWindow::avgRhiMs() const { return frames_ ? rhi_ / frames_ : 0.0; }
double PerfWindow::avgWaitMs() const { return frames_ ? wait_ / frames_ : 0.0; }
double PerfWindow::avgPresentMs() const { return frames_ ? present_ / frames_ : 0.0; }

const char* BoundName(Bound b) {
    switch (b) {
        case Bound::AtCap: return "at the FPS cap (nothing limits it below the cap)";
        case Bound::BlockedInPresent:
            return "the render thread spends much of the frame blocked in Present: the GPU is behind (GPU-bound; the "
                   "scale A/B test, [Diagnostics] ABTestKey, can confirm)";
        case Bound::NoTiming: return "no single thread is saturated; wait/Present timings unavailable to tell more";
        case Bound::WaitsForRhi:
            return "the render thread spends much of the frame waiting for the RHI Thread to finish the previous one: "
                   "GPU-bound or RHI-bound (the scale A/B test tells which)";
        case Bound::CpuThread: return "CPU-bound: one game thread is saturated";
        case Bound::Unclear:
            return "below the cap, but no thread is saturated and the render thread rarely blocks on the GPU or the "
                   "RHI Thread (synchronization between threads)";
        case Bound::NoData: return "no frames";
    }
    return "?";
}

Bound Diagnose(double fps, double frameMs, const std::optional<FrameTimings>& timings, int targetFps,
               const ThreadLoad* busiest) {
    if (fps <= 0 || frameMs <= 0) return Bound::NoData;
    if (AtCap(fps, targetFps)) return Bound::AtCap;
    if (busiest && busiest->corePct >= kThreadBusyPct) return Bound::CpuThread;
    if (!timings) return Bound::NoTiming;
    if (timings->presentMs >= kBlockedRatio * frameMs && timings->presentMs >= timings->waitMs)
        return Bound::BlockedInPresent;
    if (timings->waitMs >= kBlockedRatio * frameMs) return Bound::WaitsForRhi;
    return Bound::Unclear;
}

const char* AbVerdictText(AbVerdict v) {
    switch (v) {
        case AbVerdict::GpuLimited:
            return "GPU-limited here: rendering fewer pixels raises the FPS, so the upscaling modes will help";
        case AbVerdict::PartlyGpuLimited:
            return "partly GPU-limited: upscaling helps a little; the rest of the limit is CPU-side";
        case AbVerdict::NotGpuLimited:
            return "NOT GPU-limited: fewer pixels did not raise the FPS, so upscaling will not raise it here (CPU-bound)";
        case AbVerdict::AtCap:
            return "already at the FPS cap at native scale: repeat the test where the FPS drops";
        case AbVerdict::Inconclusive: return "inconclusive (too few frames measured)";
    }
    return "?";
}

AbVerdict JudgeAb(double nativeFps, double testFps, int targetFps) {
    if (nativeFps <= 0 || testFps <= 0) return AbVerdict::Inconclusive;
    if (AtCap(nativeFps, targetFps)) return AbVerdict::AtCap;
    if (AtCap(testFps, targetFps) && testFps > nativeFps * 1.01)
        return AbVerdict::GpuLimited;  // fewer pixels reach the cap: the gain is capped, not small
    const double gain = 100.0 * (testFps / nativeFps - 1.0);
    if (gain >= kGainGpuLimited) return AbVerdict::GpuLimited;
    if (gain >= kGainPartly) return AbVerdict::PartlyGpuLimited;
    return AbVerdict::NotGpuLimited;
}

void ScaleAB::Start(int64_t nowUs, int targetFps) {
    active_ = true;
    window_ = 0;
    windowStart_ = nowUs;
    targetFps_ = targetFps;
    frames_[0] = frames_[1] = 0;
    us_[0] = us_[1] = 0;
}

float ScaleAB::OnFrame(int64_t nowUs, int64_t frameUs) {
    if (!active_) return 0.f;
    const int mode = window_ & 1;
    if (nowUs - windowStart_ > settleUs_ && frameUs > 0) {
        ++frames_[mode];
        us_[mode] += frameUs;
    }
    if (nowUs - windowStart_ >= windowUs_) {
        ++window_;
        windowStart_ = nowUs;
        if (window_ >= 2 * cycles_) {
            active_ = false;
            AbResult r;
            r.testScale = test_;
            r.cycles = cycles_;
            r.nativeFrames = frames_[0];
            r.testFrames = frames_[1];
            r.nativeFps = us_[0] > 0 ? frames_[0] * 1e6 / us_[0] : 0.0;
            r.testFps = us_[1] > 0 ? frames_[1] * 1e6 / us_[1] : 0.0;
            r.gainPct = r.nativeFps > 0 ? 100.0 * (r.testFps / r.nativeFps - 1.0) : 0.0;
            r.verdict = (frames_[0] < 30 || frames_[1] < 30) ? AbVerdict::Inconclusive
                                                             : JudgeAb(r.nativeFps, r.testFps, targetFps_);
            result_ = r;
            return 0.f;
        }
    }
    return (window_ & 1) ? test_ : 1.f;
}

std::optional<AbResult> ScaleAB::TakeResult() {
    auto r = result_;
    result_.reset();
    return r;
}

}  // namespace opwsu
