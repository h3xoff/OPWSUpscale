#pragma once
// Phase 6a.1: automatic A/B of the [Experiments] switches (pure logic, unit-tested). One key press alternates
// windows with the game's own values (A) and one variant (B): A V1 A V2 ... A Vn, `cycles` times, then a closing A
// window, so every variant has an A window on both sides. Each window's
// first `settleUs` is not measured (the switch takes effect at the next scene, effect histories rebuild). A variant
// is compared with the mean of the A windows right before and after it, so a slow drift of the scene cancels out.
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "config.h"

namespace opwsu {

// Per window: GPU ms per frame of each passtimers label, and the frames they cover (0 = no GPU data).
struct ExpWindowGpu {
    uint64_t frames = 0;
    double totalMs = 0;
    std::vector<double> labelMs;
};

struct ExpVariant {
    std::string name;  // e.g. "ShadowDistance=120", "all together", "game values"
    LiveSettings exp;  // only the [Experiments] fields are used
};

// Copies the [Experiments] fields of `src` into `dst` (the other settings are kept).
void CopyExperiments(LiveSettings& dst, const LiveSettings& src);
// The [Experiments] fields at the game's own values.
LiveSettings GameExperiments();
// The switches that are on, e.g. "ShadowDistance=120 SSR=0", or "none".
std::string DescribeExperiments(const LiveSettings& l);
// [0] = the game's values; then one variant per switch set in the ini (each alone) and, with two or more, all of
// them together. With none set: a built-in list (shadows 150 m, last cascade 0.55, SSR off, LOD distances x1.25) and
// all of them together. `dropUnavailable` (optional) turns off, in the wanted set, the switches that cannot apply in
// this game session, so no variant measures a switch that changes nothing.
std::vector<ExpVariant> BuildExperimentVariants(const LiveSettings& ini, void (*dropUnavailable)(LiveSettings&) = nullptr);

class ExperimentAB {
public:
    ExperimentAB(int cycles, int64_t windowUs, int64_t settleUs)
        : cycles_(cycles), windowUs_(windowUs), settleUs_(settleUs) {}
    bool active() const { return active_; }
    // Running, or finished with its result not taken yet: a new run must not start (it would discard the result).
    bool busy() const { return active_ || draining_ || done_.has_value(); }
    void Start(std::vector<ExpVariant> variants, int64_t nowUs);
    void Cancel() { active_ = false; }
    int windows() const;
    int VariantOfWindow(int w) const;  // even windows: 0 (game values)
    const LiveSettings& VariantSettings(int v) const { return run_.variants[v].exp; }  // v from Step::variant
    int64_t TotalUs() const { return static_cast<int64_t>(windows()) * windowUs_; }

    // Per frame, after the frame that took `frameUs` ended. `variant`: index of the variant the next scene must use
    // (-1 = none: the ini's own values); `tag`: the window the next scene's GPU timings belong to (-1 = settling or
    // not running).
    struct Step {
        int variant = -1;
        int tag = -1;
        bool finished = false;  // the result just became available (attach its GPU data with AttachGpu)
    };
    // `scale`: the internal render scale of the frame that just ended (kept per run: a moving scale is reported).
    Step OnFrame(int64_t nowUs, int64_t frameUs, float scale = 1.f);

    struct Finished {
        std::vector<ExpVariant> variants;
        int cycles = 0;
        int64_t settleUs = 0;
        std::vector<uint64_t> frames;  // per window, measured part only
        std::vector<int64_t> us;
        float minScale = 0.f, maxScale = 0.f;  // render scale over the measured frames
        std::vector<ExpWindowGpu> gpu;         // per window (empty: no GPU timings)
    };
    int windowsOfResult() const { return done_ ? static_cast<int>(done_->frames.size()) : 0; }
    void AttachGpu(std::vector<ExpWindowGpu> gpu) {
        if (done_) done_->gpu = std::move(gpu);
    }
    // Available once the last window ended and its GPU timings had time to be read back.
    std::optional<Finished> TakeFinished();

private:
    int cycles_;
    int64_t windowUs_, settleUs_;
    bool active_ = false, draining_ = false;
    int window_ = 0;
    int64_t windowStart_ = 0, endUs_ = 0;
    Finished run_;
    std::optional<Finished> done_;
};


struct ExpLine {
    std::string name;
    double baseFps = 0, fps = 0, gainPct = 0;
    double baseGpuMs = 0, gpuDeltaMs = 0;  // scene start -> list end
    bool gpu = false;                      // GPU figures valid
    std::vector<std::pair<std::string, double>> changes;  // largest per-label GPU changes (ms per frame)
};
// One line per variant (index 1..n-1 of f.variants). f.gpu may be empty (no GPU timings), else one per window.
std::vector<ExpLine> SummarizeExperimentAB(const ExperimentAB::Finished& f, const std::vector<std::string>& labelNames,
                                           size_t maxChanges = 5);

}  // namespace opwsu
