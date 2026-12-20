#include "expab.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace opwsu {

void CopyExperiments(LiveSettings& dst, const LiveSettings& src) {
    dst.shadowDistance = src.shadowDistance;
    dst.shadowLastSplit = src.shadowLastSplit;
    dst.smallObjectCull = src.smallObjectCull;
    dst.ssr = src.ssr;
    dst.ao = src.ao;
    dst.dof = src.dof;
    dst.oceanLevels = src.oceanLevels;
    dst.lodScale = src.lodScale;
    dst.directDraw = src.directDraw;
    dst.fullPrepass = src.fullPrepass;
    dst.stateSort = src.stateSort;
}

LiveSettings GameExperiments() { return LiveSettings{}; }

std::string DescribeExperiments(const LiveSettings& l) {
    std::string s;
    char b[48];
    if (l.shadowDistance > 0.f) std::snprintf(b, sizeof(b), " ShadowDistance=%.0f", l.shadowDistance), s += b;
    if (l.shadowLastSplit > 0.f) std::snprintf(b, sizeof(b), " ShadowLastSplit=%.2f", l.shadowLastSplit), s += b;
    if (l.smallObjectCull > 0.f) std::snprintf(b, sizeof(b), " SmallObjectCull=%g", l.smallObjectCull), s += b;
    if (!l.ssr) s += " SSR=0";
    if (!l.ao) s += " AO=0";
    if (!l.dof) s += " DoF=0";
    if (l.oceanLevels > 0) std::snprintf(b, sizeof(b), " OceanLevels=%d", l.oceanLevels), s += b;
    if (l.lodScale > 0.f) std::snprintf(b, sizeof(b), " LodScale=%g", l.lodScale), s += b;
    if (l.directDraw) s += " DirectDraw=1";
    if (l.fullPrepass) s += " FullPrepass=1";
    if (l.stateSort) s += " StateSort=1";
    return s.empty() ? "none" : s.substr(1);
}

std::vector<ExpVariant> BuildExperimentVariants(const LiveSettings& ini, void (*dropUnavailable)(LiveSettings&)) {
    LiveSettings want = ini;
    if (DescribeExperiments(ini) == "none") {  // nothing set: typical candidates
        want = GameExperiments();
        want.shadowDistance = 150.f;
        want.shadowLastSplit = 0.55f;
        want.lodScale = 1.25f;
        want.ssr = false;
    }
    if (dropUnavailable) dropUnavailable(want);
    const LiveSettings game = GameExperiments();
    std::vector<ExpVariant> v{{"game values", game}};
    const auto add = [&](auto set) {
        LiveSettings e = game;
        set(e);
        v.push_back({DescribeExperiments(e), e});
    };
    if (want.shadowDistance > 0.f) add([&](LiveSettings& e) { e.shadowDistance = want.shadowDistance; });
    if (want.shadowLastSplit > 0.f) add([&](LiveSettings& e) { e.shadowLastSplit = want.shadowLastSplit; });
    if (want.smallObjectCull > 0.f) add([&](LiveSettings& e) { e.smallObjectCull = want.smallObjectCull; });
    if (!want.ssr) add([](LiveSettings& e) { e.ssr = false; });
    if (!want.ao) add([](LiveSettings& e) { e.ao = false; });
    if (!want.dof) add([](LiveSettings& e) { e.dof = false; });
    if (want.oceanLevels > 0) add([&](LiveSettings& e) { e.oceanLevels = want.oceanLevels; });
    if (want.lodScale > 0.f) add([&](LiveSettings& e) { e.lodScale = want.lodScale; });
    if (want.directDraw) add([](LiveSettings& e) { e.directDraw = true; });
    if (want.fullPrepass) add([](LiveSettings& e) { e.fullPrepass = true; });
    if (want.stateSort) add([](LiveSettings& e) { e.stateSort = true; });
    if (v.size() > 2) {
        LiveSettings all = game;
        CopyExperiments(all, want);
        v.push_back({"all together", all});
    }
    return v;
}

void ExperimentAB::Start(std::vector<ExpVariant> variants, int64_t nowUs) {
    run_ = Finished{};
    run_.variants = std::move(variants);
    run_.cycles = cycles_;
    run_.settleUs = settleUs_;
    done_.reset();
    draining_ = false;
    if (run_.variants.size() < 2 || cycles_ < 1 || windowUs_ <= settleUs_) {
        active_ = false;
        return;
    }
    run_.frames.assign(windows(), 0);
    run_.us.assign(windows(), 0);
    active_ = true;
    window_ = 0;
    windowStart_ = nowUs;
}

int ExperimentAB::windows() const {
    const int n = static_cast<int>(run_.variants.size());
    return n < 2 ? 0 : 2 * (n - 1) * cycles_ + 1;  // + the closing game-values window
}

int ExperimentAB::VariantOfWindow(int w) const {
    const int n = static_cast<int>(run_.variants.size());
    if (n < 2 || w < 0) return -1;
    return w % 2 == 0 ? 0 : 1 + (w / 2) % (n - 1);
}

ExperimentAB::Step ExperimentAB::OnFrame(int64_t nowUs, int64_t frameUs, float scale) {
    if (draining_) {  // GPU timings of the last frames are read back a few frames late
        Step s;
        if (nowUs - endUs_ >= settleUs_) {
            draining_ = false;
            done_ = std::move(run_);
            run_ = Finished{};
            s.finished = true;
        }
        return s;
    }
    if (!active_) return {};
    // the frame that just ended belongs to the current window (measured part only)
    if (nowUs - frameUs - windowStart_ >= settleUs_ && frameUs > 0) {
        if (!run_.minScale || scale < run_.minScale) run_.minScale = scale;
        if (scale > run_.maxScale) run_.maxScale = scale;
        ++run_.frames[window_];
        run_.us[window_] += frameUs;
    }
    if (nowUs - windowStart_ >= windowUs_) {
        ++window_;
        windowStart_ = nowUs;
        if (window_ >= windows()) {
            active_ = false;
            draining_ = true;
            endUs_ = nowUs;
            return {};
        }
    }
    Step s;
    s.variant = VariantOfWindow(window_);
    s.tag = nowUs - windowStart_ >= settleUs_ ? window_ : -1;
    return s;
}

std::optional<ExperimentAB::Finished> ExperimentAB::TakeFinished() {
    auto r = std::move(done_);
    done_.reset();
    return r;
}

std::vector<ExpLine> SummarizeExperimentAB(const ExperimentAB::Finished& f, const std::vector<std::string>& labelNames,
                                           size_t maxChanges) {
    const std::vector<ExpWindowGpu>& gpu = f.gpu;
    const int n = static_cast<int>(f.variants.size());
    const int windows = static_cast<int>(f.frames.size());
    std::vector<ExpLine> out;
    if (n < 2 || windows < 2) return out;
    const auto fps = [&](int w) { return f.us[w] > 0 ? 1e6 * static_cast<double>(f.frames[w]) / f.us[w] : 0.0; };
    const bool haveGpu = static_cast<int>(gpu.size()) == windows;
    const size_t labels = labelNames.size();
    for (int v = 1; v < n; ++v) {
        ExpLine line;
        line.name = f.variants[v].name;
        double sumBase = 0, sumVar = 0, sumBaseGpu = 0, sumVarGpu = 0;
        int pairs = 0, gpuPairs = 0;
        std::vector<double> delta(labels, 0.0);
        for (int w = 1; w < windows; w += 2) {
            if (1 + (w / 2) % (n - 1) != v) continue;
            // baseline: mean of the neighbouring game-value windows that have data
            double b = 0;
            int nb = 0;
            for (const int a : {w - 1, w + 1})
                if (a < windows && fps(a) > 0) b += fps(a), ++nb;
            if (!nb || fps(w) <= 0) continue;
            sumBase += b / nb;
            sumVar += fps(w);
            ++pairs;
            if (!haveGpu || !gpu[w].frames) continue;
            double bg = 0;
            std::vector<double> bl(labels, 0.0);
            int ng = 0;
            for (const int a : {w - 1, w + 1}) {
                if (a >= windows || !gpu[a].frames) continue;
                bg += gpu[a].totalMs;
                for (size_t i = 0; i < labels && i < gpu[a].labelMs.size(); ++i) bl[i] += gpu[a].labelMs[i];
                ++ng;
            }
            if (!ng) continue;
            sumBaseGpu += bg / ng;
            sumVarGpu += gpu[w].totalMs;
            for (size_t i = 0; i < labels; ++i)
                delta[i] += (i < gpu[w].labelMs.size() ? gpu[w].labelMs[i] : 0.0) - bl[i] / ng;
            ++gpuPairs;
        }
        if (!pairs) continue;
        line.baseFps = sumBase / pairs;
        line.fps = sumVar / pairs;
        line.gainPct = line.baseFps > 0 ? 100.0 * (line.fps / line.baseFps - 1.0) : 0.0;
        if (gpuPairs) {
            line.gpu = true;
            line.baseGpuMs = sumBaseGpu / gpuPairs;
            line.gpuDeltaMs = (sumVarGpu - sumBaseGpu) / gpuPairs;
            std::vector<std::pair<std::string, double>> ch;
            for (size_t i = 0; i < labels; ++i) {
                const double d = delta[i] / gpuPairs;
                if (std::fabs(d) >= 0.02) ch.push_back({labelNames[i], d});
            }
            std::sort(ch.begin(), ch.end(),
                      [](const auto& a, const auto& b) { return std::fabs(a.second) > std::fabs(b.second); });
            if (ch.size() > maxChanges) ch.resize(maxChanges);
            line.changes = std::move(ch);
        }
        out.push_back(std::move(line));
    }
    return out;
}

}  // namespace opwsu
