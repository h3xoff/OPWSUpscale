#pragma once
// Phase 2: checks of the engine's motion-vector and jitter conventions against its own camera matrices. Pure logic
// (no Win32/D3D), unit-tested with a synthetic camera; validate.cpp feeds it read-back pixels.
//
// Engine conventions under test (static analysis, docs/architecture.md):
//  * Matrices: 16 floats, row-major in memory, clip = M * [p, 1] (mul(M, v)_i = sum_j M[4i+j] * v[j]).
//  * View B (unjittered): invVP of the current frame, VP of the previous frame. View A: jittered projection.
//  * Jitter: NDC offsets (jx, jy) = ((2*h2(i)-1)/renderW, (2*h3(i)-1)/renderH), ndc += (jx, jy).
//  * Velocity (R16G16_FLOAT): prevUV - curUV in render-viewport UV (Y down), jitter removed on both ends.
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace opwsu {

struct Mat4 {
    float m[16] = {};
};
struct Vec2 {
    double x = 0, y = 0;
};

float HalfToFloat(uint16_t h);
// Unsigned small float of R11G11B10_FLOAT (5-bit exponent, `mantissaBits` = 6 or 5, no sign).
float PackedUFloatToFloat(uint32_t bits, int mantissaBits);
// Radical inverse (Halton) of i in `base`, as the engine computes it (index 0 -> 0).
double Halton(uint32_t i, uint32_t base);

// CPU state captured on the recording thread at the TAA call (before the end-of-frame previous-VP copy).
struct ViewSnapshot {
    Mat4 invVP;      // view B +0x168: inverse(ViewProj) of this frame, unjittered
    Mat4 vpPrev;     // view B +0x1B8: ViewProj of the previous frame, unjittered
    Mat4 vpCur;      // view B +0xA8
    Mat4 projA;      // view A +0x68: jittered projection
    Mat4 projB;      // view B +0x68
    float jx = 0, jy = 0, jxPrev = 0, jyPrev = 0;  // engine jitter globals (NDC)
    uint32_t jitterCounter = 0;                     // already incremented for this frame
    uint32_t jitterMask = 7;                        // Halton phase mask in use (7 = the game's 8 phases)
    uint32_t renderW = 0, renderH = 0;              // view B +0x290
    uint32_t globalRenderW = 0, globalRenderH = 0;  // 0x140A685D4 (what the jitter divides by)
    uint32_t fullW = 0, fullH = 0;                  // view B +0x288
    float scale = 1.f;
    bool camValid = false;
    uint8_t reverseZ = 0;  // camera +0x110
    float camNear = 0, camFar = 0;
    int32_t aaMode = 0;
    uint8_t jitterEnabled = 0, history16f = 0, resetFlag = 0, resetFlag2 = 0;
    uint64_t frame = 0;  // pre-Present count when captured
};

// Expected velocity (render UV, prev - cur, Y down) of the surface seen at pixel (x, y) (pixel centers at +0.5) with
// device depth d, under the engine conventions above. jitterSign: +1 removes the jitter as the engine does
// (ndc - j), 0 ignores it. Composed in homogeneous space, so points at infinity (sky with an infinite far plane)
// work. nullopt: point behind the previous camera or degenerate.
std::optional<Vec2> ExpectedVelocity(const ViewSnapshot& s, double x, double y, float d, double jitterSign = 1.0);

// One read-back pixel.
struct VelocitySample {
    uint32_t x = 0, y = 0;  // render-viewport pixel
    float depth = 0;        // device depth
    float vx = 0, vy = 0;   // stored velocity
};

// Interpretations of the stored value, each mapped to "render UV, prev - cur, Y down".
enum class MvHypothesis {
    RenderUv,        // expected encoding
    Negated,         // cur - prev
    YFlipped,        // Y up
    FullTextureUv,   // UV of the whole (output-size) texture
    Pixels,          // render pixels
    Ndc,             // NDC delta (Y up, x2)
    Jittered,        // RenderUv but the jitter difference left in
    NotWritten,      // stored value ~0: velocity not written for static pixels, or the wrong/cleared texture
    Count
};
const char* MvHypothesisName(MvHypothesis h);

struct MvScore {
    double medianErrPx = 0;
    double within025 = 0;  // fraction of samples within 0.25 px
    size_t samples = 0;
};

struct MvReport {
    size_t samples = 0, skySamples = 0;
    double cameraMotionPx = 0;  // median |expected| in render pixels
    MvScore score[static_cast<int>(MvHypothesis::Count)];
    // Median distance (px) between each hypothesis' and the best one's prediction error vectors: below ~0.25 px the
    // two predict the same for this frame (full-texture UV at native scale, Y up during a level turn), so this frame
    // cannot tell them apart.
    double separationPx[static_cast<int>(MvHypothesis::Count)] = {};
    MvHypothesis best = MvHypothesis::RenderUv;
    MvScore skyBest;  // the best hypothesis on sky pixels only (written by the sky pass)
};

// Scores every hypothesis. Sky = depth at the far plane (0 with reverse-Z, 1 otherwise).
MvReport ScoreVelocity(const ViewSnapshot& s, const std::vector<VelocitySample>& samples);

// What one frame says about the encoding. A frame is decisive only if the camera moved, the best hypothesis fits
// (median error <= 0.5 px, >= 50% of samples within 0.25 px) and no distinguishable hypothesis is within 0.25 px of
// it. Hypotheses this frame cannot tell apart from the best (Distinguishes() false) are not rivals.
enum class MvFrameVerdict { Still, Decisive, PoorFit, Ambiguous };
MvFrameVerdict ClassifyMv(const MvReport& r, double minMotionPx = 1.0);
bool Distinguishes(const MvReport& r, MvHypothesis h);

// Global sub-pixel translation between two images (Lucas-Kanade, Gauss-Newton with bilinear warping and outlier
// rejection): finds s with b(p) ~= a(p - s), i.e. image content moved by +s pixels from a to b.
struct ShiftResult {
    bool ok = false;
    double sx = 0, sy = 0;
    double rmsResidual = 0;
    size_t used = 0;
};
ShiftResult EstimateShift(const std::vector<float>& a, const std::vector<float>& b, int w, int h, int iterations = 10);

// Pixel shift of the rasterized image from frame `prev` to frame `cur` caused by the jitter change, if the engine
// applies ndc += j (Y down in pixels).
Vec2 ExpectedJitterShiftPx(const ViewSnapshot& prev, const ViewSnapshot& cur);
// Per-axis comparison of a measured shift with the expected one (an axis whose expected shift is below
// `minPx` cannot be judged).
enum class AxisVerdict { TooSmall, Matches, Opposite, Unclear };
AxisVerdict ClassifyAxisShift(double measured, double expected, double minPx = 0.2);
const char* AxisVerdictName(AxisVerdict v);
// Whether the camera did not move between the two frames' views (vpCur vs vpPrev of `cur`).
bool CameraStatic(const ViewSnapshot& cur, double tolerance = 1e-5);

// Static jitter checks of one snapshot.
struct JitterChecks {
    bool halton = false;        // (jx, jy) == Halton((counter-1) & 7) / render size
    bool projAJittered = false; // projA[0][2] == -jx and projA[1][2] == -jy (ndc += j)
    bool projBClean = false;    // projB[0][2] == projB[1][2] == 0
    double haltonX = 0, haltonY = 0;
};
JitterChecks CheckJitter(const ViewSnapshot& s);

// NGX inputs implied by the engine conventions: jitter in pixels of the render viewport (renderW x renderH).
Vec2 UpscalerJitterPx(const ViewSnapshot& s);

std::string DescribeMvReport(const MvReport& r);

}  // namespace opwsu
