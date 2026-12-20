#include "reproject.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>

namespace opwsu {

namespace {

struct V4 {
    double x, y, z, w;
};

V4 Mul(const Mat4& m, const V4& v) {
    auto e = [&](int r, int c) { return static_cast<double>(m.m[4 * r + c]); };
    V4 o;
    o.x = e(0, 0) * v.x + e(0, 1) * v.y + e(0, 2) * v.z + e(0, 3) * v.w;
    o.y = e(1, 0) * v.x + e(1, 1) * v.y + e(1, 2) * v.z + e(1, 3) * v.w;
    o.z = e(2, 0) * v.x + e(2, 1) * v.y + e(2, 2) * v.z + e(2, 3) * v.w;
    o.w = e(3, 0) * v.x + e(3, 1) * v.y + e(3, 2) * v.z + e(3, 3) * v.w;
    return o;
}

double Median(std::vector<double>& v) {
    if (v.empty()) return 0.0;
    const size_t mid = v.size() / 2;
    std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(mid), v.end());
    return v[mid];
}

MvScore Score(std::vector<double>& errs) {
    MvScore s;
    s.samples = errs.size();
    if (errs.empty()) return s;
    size_t in = 0;
    for (double e : errs) in += e <= 0.25 ? 1 : 0;
    s.within025 = static_cast<double>(in) / static_cast<double>(errs.size());
    s.medianErrPx = Median(errs);
    return s;
}

float Bilinear(const std::vector<float>& img, int w, double x, double y) {
    const int x0 = static_cast<int>(std::floor(x)), y0 = static_cast<int>(std::floor(y));
    const double fx = x - x0, fy = y - y0;
    const float* r0 = img.data() + static_cast<size_t>(y0) * w + x0;
    const float* r1 = r0 + w;
    return static_cast<float>((r0[0] * (1 - fx) + r0[1] * fx) * (1 - fy) + (r1[0] * (1 - fx) + r1[1] * fx) * fy);
}

}  // namespace

float HalfToFloat(uint16_t h) {  // bit-exact, no library calls
    const uint32_t sign = static_cast<uint32_t>(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x3FFu;
    uint32_t bits;
    if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);  // inf / NaN
    } else if (exp != 0) {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    } else if (mant == 0) {
        bits = sign;
    } else {  // subnormal half: normalize (value = mant * 2^-24)
        uint32_t e = 113;
        while (!(mant & 0x400u)) {
            mant <<= 1;
            --e;
        }
        bits = sign | (e << 23) | ((mant & 0x3FFu) << 13);
    }
    return std::bit_cast<float>(bits);
}

float PackedUFloatToFloat(uint32_t bits, int mantissaBits) {
    const uint32_t mant = bits & ((1u << mantissaBits) - 1u);
    const int exp = static_cast<int>((bits >> mantissaBits) & 0x1Fu);
    if (exp == 31) return mant ? std::numeric_limits<float>::quiet_NaN() : std::numeric_limits<float>::infinity();
    if (exp == 0) return std::ldexp(static_cast<float>(mant), -14 - mantissaBits);
    return std::ldexp(static_cast<float>(mant | (1u << mantissaBits)), exp - 15 - mantissaBits);
}

double Halton(uint32_t i, uint32_t base) {
    double f = 1.0, r = 0.0;
    while (i > 0) {
        f /= base;
        r += f * (i % base);
        i /= base;
    }
    return r;
}

std::optional<Vec2> ExpectedVelocity(const ViewSnapshot& s, double x, double y, float d, double jitterSign) {
    if (!s.renderW || !s.renderH) return std::nullopt;
    const double ndcX = (x + 0.5) / s.renderW * 2.0 - 1.0 - jitterSign * s.jx;
    const double ndcY = 1.0 - (y + 0.5) / s.renderH * 2.0 - jitterSign * s.jy;
    // Homogeneous world point; no division, so w ~ 0 (a point at infinity) stays usable. Its overall sign is fixed by
    // the current camera: the surface is in front of it (clip w > 0).
    V4 world = Mul(s.invVP, {ndcX, ndcY, static_cast<double>(d), 1.0});
    if (Mul(s.vpCur, world).w < 0) world = {-world.x, -world.y, -world.z, -world.w};
    const V4 p = Mul(s.vpPrev, world);
    if (!(p.w > 1e-12 * (std::fabs(p.x) + std::fabs(p.y) + std::fabs(p.z) + 1e-300))) return std::nullopt;
    const double px = p.x / p.w, py = p.y / p.w;
    if (!std::isfinite(px) || !std::isfinite(py)) return std::nullopt;
    return Vec2{(px - ndcX) * 0.5, -(py - ndcY) * 0.5};
}

const char* MvHypothesisName(MvHypothesis h) {
    switch (h) {
        case MvHypothesis::RenderUv: return "render-UV prev-cur, Y down";
        case MvHypothesis::Negated: return "negated (cur-prev)";
        case MvHypothesis::YFlipped: return "Y up";
        case MvHypothesis::FullTextureUv: return "full-texture UV";
        case MvHypothesis::Pixels: return "pixels";
        case MvHypothesis::Ndc: return "NDC";
        case MvHypothesis::Jittered: return "jitter left in";
        case MvHypothesis::NotWritten: return "~0 (not written / wrong texture)";
        case MvHypothesis::Count: break;
    }
    return "?";
}

MvReport ScoreVelocity(const ViewSnapshot& s, const std::vector<VelocitySample>& samples) {
    MvReport r;
    constexpr int kN = static_cast<int>(MvHypothesis::Count);
    std::vector<double> errs[kN], skyErrs[kN], motion;
    std::vector<Vec2> resid[kN];  // per sample: (candidate - expected) in px
    const double rW = s.renderW, rH = s.renderH;
    const double fullX = s.renderW ? static_cast<double>(s.fullW) / s.renderW : 1.0;
    const double fullY = s.renderH ? static_cast<double>(s.fullH) / s.renderH : 1.0;
    const Vec2 jitterDelta{(s.jxPrev - s.jx) * 0.5, -(s.jyPrev - s.jy) * 0.5};
    for (const auto& smp : samples) {
        if (!std::isfinite(smp.depth) || !std::isfinite(smp.vx) || !std::isfinite(smp.vy)) continue;
        const auto e = ExpectedVelocity(s, smp.x, smp.y, smp.depth);
        if (!e) continue;
        const bool sky = s.camValid ? (s.reverseZ ? smp.depth <= 0.f : smp.depth >= 1.f)
                                    : (smp.depth <= 0.f || smp.depth >= 1.f);
        ++r.samples;
        r.skySamples += sky ? 1 : 0;
        motion.push_back(std::hypot(e->x * rW, e->y * rH));
        const double vx = smp.vx, vy = smp.vy;
        auto add = [&](MvHypothesis h, Vec2 cand, Vec2 exp) {
            const Vec2 d{(cand.x - exp.x) * rW, (cand.y - exp.y) * rH};
            const double err = std::hypot(d.x, d.y);
            resid[static_cast<int>(h)].push_back(d);
            errs[static_cast<int>(h)].push_back(err);
            if (sky) skyErrs[static_cast<int>(h)].push_back(err);
        };
        add(MvHypothesis::RenderUv, {vx, vy}, *e);
        add(MvHypothesis::Negated, {-vx, -vy}, *e);
        add(MvHypothesis::YFlipped, {vx, -vy}, *e);
        add(MvHypothesis::FullTextureUv, {vx * fullX, vy * fullY}, *e);
        add(MvHypothesis::Pixels, {rW > 0 ? vx / rW : 0, rH > 0 ? vy / rH : 0}, *e);
        add(MvHypothesis::Ndc, {vx * 0.5, -vy * 0.5}, *e);
        add(MvHypothesis::Jittered, {vx, vy}, {e->x + jitterDelta.x, e->y + jitterDelta.y});
        add(MvHypothesis::NotWritten, {vx, vy}, {0.0, 0.0});
    }
    r.cameraMotionPx = Median(motion);
    double bestErr = 1e300;
    for (int h = 0; h < kN; ++h) {
        r.score[h] = Score(errs[h]);
        if (r.score[h].samples && r.score[h].medianErrPx < bestErr) {
            bestErr = r.score[h].medianErrPx;
            r.best = static_cast<MvHypothesis>(h);
        }
    }
    r.skyBest = Score(skyErrs[static_cast<int>(r.best)]);
    const auto& rb = resid[static_cast<int>(r.best)];
    std::vector<double> sep;
    for (int h = 0; h < kN; ++h) {
        if (resid[h].size() != rb.size()) continue;
        sep.clear();
        for (size_t i = 0; i < rb.size(); ++i) sep.push_back(std::hypot(resid[h][i].x - rb[i].x, resid[h][i].y - rb[i].y));
        r.separationPx[h] = Median(sep);
    }
    return r;
}

bool Distinguishes(const MvReport& r, MvHypothesis h) {
    return h != r.best && r.score[static_cast<int>(h)].samples && r.separationPx[static_cast<int>(h)] >= 0.25;
}

MvFrameVerdict ClassifyMv(const MvReport& r, double minMotionPx) {
    if (!r.samples || r.cameraMotionPx < minMotionPx) return MvFrameVerdict::Still;
    const MvScore& b = r.score[static_cast<int>(r.best)];
    if (b.medianErrPx > 0.5 || b.within025 < 0.5) return MvFrameVerdict::PoorFit;
    for (int h = 0; h < static_cast<int>(MvHypothesis::Count); ++h)
        if (Distinguishes(r, static_cast<MvHypothesis>(h)) && r.score[h].medianErrPx < b.medianErrPx + 0.25)
            return MvFrameVerdict::Ambiguous;
    return MvFrameVerdict::Decisive;
}

ShiftResult EstimateShift(const std::vector<float>& a, const std::vector<float>& b, int w, int h, int iterations) {
    ShiftResult res;
    constexpr int kMargin = 8;
    constexpr double kMaxShift = 4.0;
    constexpr double kMinGradient2 = 1e-6;  // below: half-float / log2 quantization noise
    constexpr double kTexture2 = 1e-4;      // |gradient| >= 0.01 log2 units per pixel
    constexpr double kMinThreshold = 1e-3;  // log2-luminance units
    constexpr double kMaxGradientRatio = 8.0;
    constexpr double kMinEigenRatio = 0.02;
    if (w <= 2 * kMargin + 2 || h <= 2 * kMargin + 2 || a.size() != static_cast<size_t>(w) * h || b.size() != a.size())
        return res;
    std::vector<float> gx(a.size(), 0.f), gy(a.size(), 0.f);
    for (int y = 1; y < h - 1; ++y)
        for (int x = 1; x < w - 1; ++x) {
            const size_t i = static_cast<size_t>(y) * w + x;
            gx[i] = 0.5f * (a[i + 1] - a[i - 1]);
            gy[i] = 0.5f * (a[i + w] - a[i - w]);
        }
    // Each iteration: residuals of the textured pixels at the current shift, a robust threshold from their median
    // (3 sigma via MAD; from the first iteration, so aliased edges that jump a whole pixel with the jitter, animated
    // objects and particles never steer the solution), then one Gauss-Newton step on the inliers.
    // Hard edges (aliased geometry before TAA, a clamped dark area meeting a lit one) are steps a linear model cannot
    // follow: their gradient spans the step, so pixels next to one look like perfect matches with a huge weight. Only
    // textured pixels with a gradient up to kMaxGradientRatio x the median are used.
    // The median is taken over textured pixels only: smooth sky or fog covering most of the crop must not pull the
    // cap down onto the real texture.
    double maxGradient2 = 0;
    {
        std::vector<double> g2;
        for (int y = kMargin; y < h - kMargin; ++y)
            for (int x = kMargin; x < w - kMargin; ++x) {
                const size_t i = static_cast<size_t>(y) * w + x;
                const double m = static_cast<double>(gx[i]) * gx[i] + static_cast<double>(gy[i]) * gy[i];
                if (m >= kTexture2) g2.push_back(m);
            }
        if (g2.size() < 64) return res;  // no texture to measure
        maxGradient2 = Median(g2) * kMaxGradientRatio * kMaxGradientRatio;
    }
    struct Px {
        float r, g0, g1;
    };
    std::vector<Px> px;
    std::vector<double> absRes;
    double sx = 0, sy = 0;
    for (int it = 0; it < iterations; ++it) {
        px.clear();
        absRes.clear();
        for (int y = kMargin; y < h - kMargin; ++y)
            for (int x = kMargin; x < w - kMargin; ++x) {
                const double qx = x - sx, qy = y - sy;
                const double g0 = Bilinear(gx, w, qx, qy), g1 = Bilinear(gy, w, qx, qy);
                // flat pixels carry no shift information; they also must not drive the threshold to 0
                const double g2 = g0 * g0 + g1 * g1;
                if (g2 < kMinGradient2 || g2 > maxGradient2) continue;
                const double r = b[static_cast<size_t>(y) * w + x] - Bilinear(a, w, qx, qy);
                px.push_back({static_cast<float>(r), static_cast<float>(g0), static_cast<float>(g1)});
                absRes.push_back(std::fabs(r));
            }
        const double threshold = std::max(3.0 * 1.4826 * Median(absRes), kMinThreshold);
        double h00 = 0, h01 = 0, h11 = 0, b0 = 0, b1 = 0, ss = 0;
        size_t used = 0;
        for (const Px& p : px) {
            if (std::fabs(p.r) > threshold) continue;
            h00 += static_cast<double>(p.g0) * p.g0;
            h01 += static_cast<double>(p.g0) * p.g1;
            h11 += static_cast<double>(p.g1) * p.g1;
            b0 += static_cast<double>(p.g0) * p.r;
            b1 += static_cast<double>(p.g1) * p.r;
            ss += static_cast<double>(p.r) * p.r;
            ++used;
        }
        // Both directions must be constrained (aperture problem: a ramp or parallel stripes only fix one).
        const double half = 0.5 * (h00 + h11), dev = std::sqrt(0.25 * (h00 - h11) * (h00 - h11) + h01 * h01);
        const double det = h00 * h11 - h01 * h01;
        if (!(det > 1e-12) || used < 64 || !(half - dev > kMinEigenRatio * (half + dev))) return res;
        const double dx = -(h11 * b0 - h01 * b1) / det;
        const double dy = -(h00 * b1 - h01 * b0) / det;
        sx = std::clamp(sx + dx, -kMaxShift, kMaxShift);
        sy = std::clamp(sy + dy, -kMaxShift, kMaxShift);
        res.rmsResidual = std::sqrt(ss / static_cast<double>(used));
        res.used = used;
        if (it >= 3 && std::fabs(dx) < 1e-5 && std::fabs(dy) < 1e-5) break;
    }
    res.ok = std::fabs(sx) < kMaxShift && std::fabs(sy) < kMaxShift;
    res.sx = sx;
    res.sy = sy;
    return res;
}

Vec2 ExpectedJitterShiftPx(const ViewSnapshot& prev, const ViewSnapshot& cur) {
    return {(static_cast<double>(cur.jx) - prev.jx) * cur.renderW * 0.5,
            -(static_cast<double>(cur.jy) - prev.jy) * cur.renderH * 0.5};
}

AxisVerdict ClassifyAxisShift(double measured, double expected, double minPx) {
    if (!(std::fabs(expected) >= minPx)) return AxisVerdict::TooSmall;
    const double ratio = measured / expected;
    if (ratio > 0.5 && ratio < 1.5) return AxisVerdict::Matches;
    if (ratio < -0.5 && ratio > -1.5) return AxisVerdict::Opposite;
    return AxisVerdict::Unclear;
}

const char* AxisVerdictName(AxisVerdict v) {
    switch (v) {
        case AxisVerdict::TooSmall: return "too small";
        case AxisVerdict::Matches: return "matches";
        case AxisVerdict::Opposite: return "OPPOSITE";
        case AxisVerdict::Unclear: return "unclear";
    }
    return "?";
}

bool CameraStatic(const ViewSnapshot& cur, double tolerance) {
    for (int i = 0; i < 16; ++i) {
        const double a = cur.vpCur.m[i], b = cur.vpPrev.m[i];
        if (std::fabs(a - b) > tolerance * (1.0 + std::fabs(a))) return false;
    }
    return true;
}

JitterChecks CheckJitter(const ViewSnapshot& s) {
    JitterChecks c;
    const uint32_t i = (s.jitterCounter - 1u) & s.jitterMask;
    if (s.globalRenderW && s.globalRenderH) {
        c.haltonX = (2.0 * Halton(i, 2) - 1.0) / s.globalRenderW;
        c.haltonY = (2.0 * Halton(i, 3) - 1.0) / s.globalRenderH;
        c.halton = std::fabs(s.jx - c.haltonX) < 1e-7 && std::fabs(s.jy - c.haltonY) < 1e-7;
    }
    c.projAJittered = std::fabs(s.projA.m[2] + s.jx) < 1e-7 && std::fabs(s.projA.m[6] + s.jy) < 1e-7;
    c.projBClean = std::fabs(s.projB.m[2]) < 1e-7 && std::fabs(s.projB.m[6]) < 1e-7;
    return c;
}

Vec2 UpscalerJitterPx(const ViewSnapshot& s) {
    return {static_cast<double>(s.jx) * s.renderW * 0.5, -static_cast<double>(s.jy) * s.renderH * 0.5};
}

std::string DescribeMvReport(const MvReport& r) {
    char buf[160];
    std::string out;
    std::snprintf(buf, sizeof(buf), "%zu samples (%zu sky), camera motion %.2f px; best: %s (median %.3f px, %.0f%% "
                  "within 0.25 px)",
                  r.samples, r.skySamples, r.cameraMotionPx, MvHypothesisName(r.best),
                  r.score[static_cast<int>(r.best)].medianErrPx, 100.0 * r.score[static_cast<int>(r.best)].within025);
    out = buf;
    if (r.skySamples) {
        std::snprintf(buf, sizeof(buf), "; sky %.3f px", r.skyBest.medianErrPx);
        out += buf;
    }
    out += " | others:";
    for (int h = 0; h < static_cast<int>(MvHypothesis::Count); ++h) {
        if (h == static_cast<int>(r.best) || !r.score[h].samples) continue;
        std::snprintf(buf, sizeof(buf), " %s %.2f;", MvHypothesisName(static_cast<MvHypothesis>(h)),
                      r.score[h].medianErrPx);
        out += buf;
    }
    return out;
}

}  // namespace opwsu
