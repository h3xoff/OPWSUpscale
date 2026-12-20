#include "validate.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "d3dutil.h"
#include "log.h"
#include "memory.h"
#include "reproject.h"

namespace opwsu::validate {

namespace {

constexpr uint32_t kCropW = 1024, kCropH = 576;     // centered crop of velocity / color (depth is copied whole)
constexpr int64_t kPairSpacingUs = 500'000;         // between the starts of two pairs
constexpr int64_t kNoTaaTimeoutUs = 3'000'000;      // a run with no TAA pass at all is abandoned
constexpr int64_t kRunTimeoutUs = 30'000'000;
constexpr int kMaxMapRetries = 30;                  // frames to wait for a copy before mapping with a stall
constexpr uint32_t kSampleStep = 4;                 // every 4th pixel of the crop is scored
constexpr double kMovingPx = 1.0;                   // camera motion that makes a frame decisive for the MV test
constexpr uint64_t kStaleFrames = 240;              // a recorded copy that never ran (dropped list): slot freed

enum SlotState : int { kFree = 0, kRecorded = 1, kCopied = 2 };
enum Src { kDepth = 0, kVelocity = 1, kColor = 2, kSrcCount = 3 };

struct Slot {
    std::atomic<int> state{kFree};
    std::atomic<uint32_t> gen{0};  // bumped when a copy that never ran is given up (its late run is then ignored)
    uint64_t recordedFrame = 0;    // g_frame when its copy node was recorded
    ViewSnapshot snap;
    ID3D11Texture2D* staging[kSrcCount] = {};
    D3D11_BOX box{};
    int run = 0, pair = 0, pos = 0;
    int mapRetries = 0;
    DXGI_FORMAT colorFormat = DXGI_FORMAT_UNKNOWN;
};

// Appended to the engine's command list; executed by the RHI Thread on the immediate context.
struct CopyNode {
    NodeHeader header;
    ID3D11Texture2D* src[kSrcCount];  // referenced at record time, released by the node
    ID3D11Texture2D* dst[kSrcCount];  // the slot's staging textures (referenced too: a late node writes live ones)
    D3D11_BOX box;
    Slot* slot;
    uint32_t gen;                     // the slot's generation at record time
    ID3D11DeviceContext* const* context;
};
static_assert(alignof(CopyNode) <= 8, "command-buffer nodes are only 8-byte aligned");

// Raw texels of the crop, copied on the render thread (memcpy only: decoding runs on the analysis thread).
struct FrameCapture {
    ViewSnapshot snap;
    uint32_t left = 0, top = 0, w = 0, h = 0;
    DXGI_FORMAT colorFormat = DXGI_FORMAT_UNKNOWN;
    std::unique_ptr<uint8_t[]> depth, velocity, color;  // 8 (D32S8X24), 4 (RG16F), 8 or 4 bytes per texel
    int run = 0, pair = 0, pos = 0;
    bool endOfRun = false;  // marker: print the summary
};

size_t ColorBytes(DXGI_FORMAT f) { return f == DXGI_FORMAT_R11G11B10_FLOAT ? 4 : 8; }

const EngineRefs* g_eng = nullptr;
int g_pairsPerRun = 8;
Slot g_slots[2];
SRWLOCK g_stagingLock = SRWLOCK_INIT;  // staging textures: created on the recording thread, freed on the render one

// Run state written by the render thread, read by the recording thread.
std::atomic<int> g_run{0};  // id of the active run (0 = none)
std::atomic<int> g_pairsLeft{0};
std::atomic<uint64_t> g_frame{0};
std::atomic<uint32_t> g_taaCalls{0};
std::atomic<DWORD> g_taaTid{0};
// Recording thread only.
int g_recRun = 0, g_pairPos = 0, g_pairNo = 0;
int64_t g_nextPairUs = 0;
// Render thread only.
int g_runCounter = 0;
int64_t g_runStartUs = 0;

// Analysis queue (one worker thread, started on the first run, so the two frames of a pair are processed in order).
std::once_flag g_threadOnce;
std::mutex g_queueMutex;
std::condition_variable g_queueCv;
std::deque<std::unique_ptr<FrameCapture>> g_queue;

int64_t NowUs() {
    static const int64_t freq = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return f.QuadPart;
    }();
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart / freq * 1'000'000 + c.QuadPart % freq * 1'000'000 / freq;
}

template <typename T>
bool Read(T* dst, const uint8_t* src) {
    return opws::SafeCopy(dst, src, sizeof(T));
}

// ---------------- recording thread ----------------

// resets: the TAA reset flags (jitter block +0x28, +0x29) read before the TAA pass, which clears them.
bool ReadSnapshot(ViewSnapshot& s, uint16_t resets) {
    using namespace layout;
    const uint8_t *A = g_eng->viewA, *B = g_eng->viewB, *J = g_eng->jitter;
    uint32_t size[2] = {}, full[2] = {};
    bool ok = Read(&s.invVP, B + kViewInvViewProj) && Read(&s.vpPrev, B + kViewPrevViewProj) &&
              Read(&s.vpCur, B + kViewViewProj) && Read(&s.projA, A + kViewProj) && Read(&s.projB, B + kViewProj) &&
              Read(&size, B + kViewRenderSize) && Read(&full, B + kViewFullSize) && Read(&s.scale, B + kViewScale) &&
              Read(&s.jx, J) && Read(&s.jy, J + 4) && Read(&s.jxPrev, J + kJitPrev) &&
              Read(&s.jyPrev, J + kJitPrev + 4) && Read(&s.jitterCounter, J + kJitCounter) &&
              Read(&s.history16f, J + kJitHistory16f) && Read(&s.jitterEnabled, J + kJitEnable) &&
              Read(&s.aaMode, reinterpret_cast<const uint8_t*>(g_eng->aaMode));
    if (!ok) return false;
    s.resetFlag = static_cast<uint8_t>(resets & 0xFF), s.resetFlag2 = static_cast<uint8_t>(resets >> 8);
    s.renderW = size[0], s.renderH = size[1];
    s.fullW = full[0], s.fullH = full[1];
    s.globalRenderW = g_eng->renderSize[0], s.globalRenderH = g_eng->renderSize[1];
    const uint8_t* cam = nullptr;
    s.camValid = Read(&cam, B + kViewCamera) && cam && Read(&s.reverseZ, cam + kCamReverseZ) &&
                 Read(&s.camNear, cam + kCamNear) && Read(&s.camFar, cam + kCamFar);
    if (g_eng->jitterMask) s.jitterMask = g_eng->jitterMask[2];  // widened by the quality modes
    s.frame = g_frame.load(std::memory_order_relaxed);
    return s.renderW > 0 && s.renderH > 0;
}

// Staging copy target: the whole source (w = 0) or a w x h crop of mip 0.
bool EnsureStaging(ID3D11Texture2D*& st, ID3D11Texture2D* src, uint32_t w, uint32_t h) {
    D3D11_TEXTURE2D_DESC d;
    src->GetDesc(&d);
    if (w) {
        d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1;
    }
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    d.MiscFlags = 0;
    if (st) {
        D3D11_TEXTURE2D_DESC cur;
        st->GetDesc(&cur);
        if (cur.Width == d.Width && cur.Height == d.Height && cur.Format == d.Format && cur.MipLevels == d.MipLevels &&
            cur.ArraySize == d.ArraySize)
            return true;
        st->Release();
        st = nullptr;
    }
    ID3D11Device* dev = *g_eng->device;
    return dev && SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &st));
}

void RunCopyNode(void* p) {  // RHI Thread
    auto* n = static_cast<CopyNode*>(p);
    ID3D11DeviceContext* ctx = *n->context;
    if (ctx) {
        ctx->CopyResource(n->dst[kDepth], n->src[kDepth]);
        ctx->CopySubresourceRegion(n->dst[kVelocity], 0, 0, 0, 0, n->src[kVelocity], 0, &n->box);
        ctx->CopySubresourceRegion(n->dst[kColor], 0, 0, 0, 0, n->src[kColor], 0, &n->box);
    }
    for (ID3D11Texture2D* t : n->src) t->Release();
    for (ID3D11Texture2D* t : n->dst) t->Release();
    if (n->gen == n->slot->gen.load(std::memory_order_acquire))  // not given up meanwhile
        n->slot->state.store(ctx ? kCopied : kFree, std::memory_order_release);
}

void ReleaseAll(ID3D11Texture2D* (&t)[kSrcCount]) {
    for (auto*& x : t)
        if (x) {
            x->Release();
            x = nullptr;
        }
}

const char* FormatProblem(const D3D11_TEXTURE2D_DESC (&d)[kSrcCount]) {
    if (d[kDepth].Format != DXGI_FORMAT_R32G8X24_TYPELESS) return "depth is not R32G8X24";
    if (d[kVelocity].Format != DXGI_FORMAT_R16G16_FLOAT) return "velocity is not R16G16_FLOAT";
    if (d[kColor].Format != DXGI_FORMAT_R16G16B16A16_FLOAT && d[kColor].Format != DXGI_FORMAT_R11G11B10_FLOAT)
        return "TAA color input is neither RGBA16F nor R11G11B10F";
    for (const auto& x : d)
        if (x.SampleDesc.Count != 1) return "multisampled target";
    return nullptr;
}

bool Capture(Slot& slot, void* recorderSlot, void* colorTex, void* velocityTex, uint16_t resets, int run, int pair,
             int pos) {
    ViewSnapshot snap;
    if (!ReadSnapshot(snap, resets)) return false;
    ID3D11Texture2D* src[kSrcCount] = {TextureOf(g_eng->depthTex), TextureOf(velocityTex), TextureOf(colorTex)};
    if (!src[kDepth] || !src[kVelocity] || !src[kColor]) {
        ReleaseAll(src);
        OPWS_LOG("validation: cannot reach the depth/velocity/color textures - run stopped");
        g_pairsLeft = 0;
        return false;
    }
    D3D11_TEXTURE2D_DESC d[kSrcCount];
    for (int i = 0; i < kSrcCount; ++i) src[i]->GetDesc(&d[i]);
    if (const char* bad = FormatProblem(d)) {
        OPWS_LOG("validation: %s (formats %u/%u/%u) - run stopped", bad, d[kDepth].Format, d[kVelocity].Format,
                 d[kColor].Format);
        ReleaseAll(src);
        g_pairsLeft = 0;
        return false;
    }
    // Centered crop of the render rectangle (the scene passes draw into its top-left renderW x renderH).
    const uint32_t maxW = std::min({snap.renderW, d[kVelocity].Width, d[kColor].Width, d[kDepth].Width});
    const uint32_t maxH = std::min({snap.renderH, d[kVelocity].Height, d[kColor].Height, d[kDepth].Height});
    const uint32_t w = std::min(kCropW, maxW), h = std::min(kCropH, maxH);
    D3D11_BOX box;
    box.left = (maxW - w) / 2, box.top = (maxH - h) / 2, box.front = 0;
    box.right = box.left + w, box.bottom = box.top + h, box.back = 1;

    NodeHeader* node = nullptr;
    AcquireSRWLockExclusive(&g_stagingLock);
    if (g_run.load(std::memory_order_acquire) == run &&
        EnsureStaging(slot.staging[kDepth], src[kDepth], 0, 0) &&
        EnsureStaging(slot.staging[kVelocity], src[kVelocity], w, h) &&
        EnsureStaging(slot.staging[kColor], src[kColor], w, h)) {
        uint8_t* recorder = nullptr;
        CmdBuf* cb = nullptr;
        if (Read(&recorder, static_cast<const uint8_t*>(recorderSlot)) && recorder &&
            Read(&cb, recorder + layout::kRecorderCmdBuf) && cb) {
            slot.snap = snap;
            slot.box = box;
            slot.run = run, slot.pair = pair, slot.pos = pos, slot.mapRetries = 0;
            slot.colorFormat = d[kColor].Format;
            node = AppendNode(cb, sizeof(CopyNode), g_eng->grow, &RunCopyNode);
            if (node) {
                auto* n = reinterpret_cast<CopyNode*>(node);
                for (int i = 0; i < kSrcCount; ++i) {
                    n->src[i] = src[i];
                    n->dst[i] = slot.staging[i];
                    n->dst[i]->AddRef();
                }
                n->box = box;
                n->slot = &slot;
                n->gen = slot.gen.load(std::memory_order_relaxed);
                slot.recordedFrame = g_frame.load(std::memory_order_relaxed);
                n->context = g_eng->context;
                slot.state.store(kRecorded, std::memory_order_release);
            }
        }
    }
    ReleaseSRWLockExclusive(&g_stagingLock);
    if (!node) ReleaseAll(src);
    return node != nullptr;
}

// ---------------- render thread ----------------

void Enqueue(std::unique_ptr<FrameCapture> c) {
    {
        std::lock_guard lock(g_queueMutex);
        g_queue.push_back(std::move(c));
    }
    g_queueCv.notify_one();
}

void ReadBack(Slot& slot) {
    ID3D11DeviceContext* ctx = *g_eng->context;
    D3D11_MAPPED_SUBRESOURCE m[kSrcCount] = {};
    int mapped = 0;
    const UINT flags = slot.mapRetries < kMaxMapRetries ? D3D11_MAP_FLAG_DO_NOT_WAIT : 0;
    HRESULT hr = S_OK;
    for (; mapped < kSrcCount; ++mapped) {
        hr = ctx->Map(slot.staging[mapped], 0, D3D11_MAP_READ, flags, &m[mapped]);
        if (FAILED(hr)) break;
    }
    if (mapped < kSrcCount) {
        for (int i = 0; i < mapped; ++i) ctx->Unmap(slot.staging[i], 0);
        if (hr == DXGI_ERROR_WAS_STILL_DRAWING) {
            ++slot.mapRetries;  // the GPU has not reached the copy yet: next frame
            return;
        }
        OPWS_LOG("validation: Map failed (%#lx) - frame skipped", static_cast<unsigned long>(hr));
        slot.state.store(kFree, std::memory_order_release);
        return;
    }
    // ~10 MB of row copies (about 1-2 ms); the staging textures are free again right after.
    auto c = std::make_unique<FrameCapture>();
    c->snap = slot.snap;
    c->left = slot.box.left, c->top = slot.box.top;
    c->w = slot.box.right - slot.box.left, c->h = slot.box.bottom - slot.box.top;
    c->run = slot.run, c->pair = slot.pair, c->pos = slot.pos;
    c->colorFormat = slot.colorFormat;
    const size_t n = static_cast<size_t>(c->w) * c->h, cb = ColorBytes(c->colorFormat);
    c->depth = std::make_unique_for_overwrite<uint8_t[]>(n * 8);
    c->velocity = std::make_unique_for_overwrite<uint8_t[]>(n * 4);
    c->color = std::make_unique_for_overwrite<uint8_t[]>(n * cb);
    for (uint32_t y = 0; y < c->h; ++y) {
        const size_t row = static_cast<size_t>(y) * c->w;
        const auto* d = static_cast<const uint8_t*>(m[kDepth].pData) +
                        static_cast<size_t>(c->top + y) * m[kDepth].RowPitch + static_cast<size_t>(c->left) * 8;
        std::memcpy(c->depth.get() + row * 8, d, static_cast<size_t>(c->w) * 8);
        std::memcpy(c->velocity.get() + row * 4,
                    static_cast<const uint8_t*>(m[kVelocity].pData) + static_cast<size_t>(y) * m[kVelocity].RowPitch,
                    static_cast<size_t>(c->w) * 4);
        std::memcpy(c->color.get() + row * cb,
                    static_cast<const uint8_t*>(m[kColor].pData) + static_cast<size_t>(y) * m[kColor].RowPitch,
                    static_cast<size_t>(c->w) * cb);
    }
    for (int i = 0; i < kSrcCount; ++i) ctx->Unmap(slot.staging[i], 0);
    slot.state.store(kFree, std::memory_order_release);
    Enqueue(std::move(c));
}

bool SlotsIdle() {
    return g_slots[0].state.load(std::memory_order_acquire) == kFree &&
           g_slots[1].state.load(std::memory_order_acquire) == kFree;
}

// Ends the run once nothing is in flight; frees the staging textures (~100 MB at 3440x1440).
bool TryEndRun() {
    AcquireSRWLockExclusive(&g_stagingLock);
    const bool idle = SlotsIdle();
    if (idle) {
        g_run.store(0, std::memory_order_release);
        for (auto& s : g_slots) ReleaseAll(s.staging);
    }
    ReleaseSRWLockExclusive(&g_stagingLock);
    if (idle) {
        auto marker = std::make_unique<FrameCapture>();
        marker->endOfRun = true;
        marker->run = g_runCounter;
        Enqueue(std::move(marker));
    }
    return idle;
}

void AnalysisThread();

void StartRun(int64_t now) {
    if (!Available(*g_eng)) {
        OPWS_LOG("validation: unavailable (signatures did not resolve)");
        return;
    }
    std::call_once(g_threadOnce, [] { std::thread(AnalysisThread).detach(); });
    g_runStartUs = now;
    g_taaCalls = 0;
    g_pairsLeft = g_pairsPerRun;
    g_run.store(++g_runCounter, std::memory_order_release);
    OPWS_LOG("validation run %d started: %d pairs of consecutive frames, one every %.1f s. For the first half, turn "
             "the camera slowly in a circle (left/right AND up/down); then keep the camera and the character "
             "completely still until the summary.",
             g_runCounter, g_pairsPerRun, kPairSpacingUs / 1e6);
}

// ---------------- analysis thread ----------------

constexpr int kHyp = static_cast<int>(MvHypothesis::Count);
constexpr int kAxisVerdicts = 4;

struct RunSummary {
    int frames = 0, resets = 0;
    int decisive[kHyp] = {}, poorFit = 0, ambiguous = 0;
    int ruledOut[kHyp] = {};  // decisive frames for the expected encoding that could tell hypothesis h apart
    double poorErrSum = 0;  // median error of the closest hypothesis on poor-fit frames
    int stillPairs = 0, axis[2][kAxisVerdicts] = {};
    int halton = 0, projA = 0, projB = 0, reverseZOn = 0, reverseZOff = 0, jitterOff = 0;
};

// Decoded crop (analysis thread).
struct Decoded {
    std::vector<float> depth, vx, vy, luma;
};

float Luminance(const uint8_t* texel, DXGI_FORMAT format) {  // log2 of the Rec.709 luminance
    float r, g, b;
    if (format == DXGI_FORMAT_R11G11B10_FLOAT) {
        uint32_t p;
        std::memcpy(&p, texel, 4);
        r = PackedUFloatToFloat(p & 0x7FFu, 6);
        g = PackedUFloatToFloat((p >> 11) & 0x7FFu, 6);
        b = PackedUFloatToFloat(p >> 22, 5);
    } else {
        uint16_t h[3];
        std::memcpy(h, texel, sizeof(h));
        r = HalfToFloat(h[0]), g = HalfToFloat(h[1]), b = HalfToFloat(h[2]);
    }
    const float l = 0.2126f * r + 0.7152f * g + 0.0722f * b;
    return std::isfinite(l) ? std::log2(std::max(l, 1e-4f)) : 0.f;
}

Decoded Decode(const FrameCapture& c) {
    const size_t n = static_cast<size_t>(c.w) * c.h, cb = ColorBytes(c.colorFormat);
    Decoded d;
    d.depth.resize(n), d.vx.resize(n), d.vy.resize(n), d.luma.resize(n);
    for (size_t i = 0; i < n; ++i) {
        std::memcpy(&d.depth[i], c.depth.get() + i * 8, 4);  // D32 of D32S8X24
        uint16_t v[2];
        std::memcpy(v, c.velocity.get() + i * 4, 4);
        d.vx[i] = HalfToFloat(v[0]);
        d.vy[i] = HalfToFloat(v[1]);
        d.luma[i] = Luminance(c.color.get() + i * cb, c.colorFormat);
    }
    return d;
}

const char* AxisSummary(const int (&v)[kAxisVerdicts]) {
    const int match = v[static_cast<int>(AxisVerdict::Matches)], opp = v[static_cast<int>(AxisVerdict::Opposite)];
    const int measured = match + opp + v[static_cast<int>(AxisVerdict::Unclear)];
    if (!measured) return "not measurable (jitter change too small in every still pair)";
    if (match * 2 > measured && match > opp) return "PASS";
    if (opp * 2 > measured && opp > match) return "REVERSED (send this log)";
    return "inconclusive (moving objects in view?)";
}

void LogSummary(int run, const RunSummary& s) {
    if (!s.frames) {
        OPWS_LOG("validation run %d: no frames captured", run);
        return;
    }
    OPWS_LOG("validation run %d summary (%d frames%s):", run, s.frames,
             s.resets ? ", frames with a TAA history reset were left out" : "");
    int best = 0, decisive = 0;
    for (int h = 0; h < kHyp; ++h) {
        decisive += s.decisive[h];
        if (s.decisive[h] > s.decisive[best]) best = h;
    }
    const int moving = decisive + s.poorFit + s.ambiguous;
    const int renderUv = s.decisive[static_cast<int>(MvHypothesis::RenderUv)];
    if (!moving) {
        OPWS_LOG("  motion vectors: inconclusive - the camera did not move (turn it during the first half)");
    } else if (renderUv * 10 >= moving * 8) {
        std::string untested;
        for (int h = 1; h < kHyp; ++h)
            if (!s.ruledOut[h]) {
                untested += untested.empty() ? "" : ", ";
                untested += MvHypothesisName(static_cast<MvHypothesis>(h));
            }
        OPWS_LOG("  motion vectors: PASS - %d of %d frames with camera motion fit 'prev-cur in render UV, Y down' "
                 "(NGX MV scale = +renderW, +renderH)%s%s%s",
                 renderUv, moving, untested.empty() ? "" : ". Not ruled out by this run (no frame told them apart: ",
                 untested.c_str(),
                 untested.empty() ? "" : "; 'Y up' needs the camera tilted, 'full-texture UV' a render scale below 1)");
    } else if (best != static_cast<int>(MvHypothesis::RenderUv) && s.decisive[best] * 2 > moving) {
        OPWS_LOG("  motion vectors: %d of %d moving frames fit '%s', NOT the expected encoding - send this log",
                 s.decisive[best], moving, MvHypothesisName(static_cast<MvHypothesis>(best)));
    } else if (best == static_cast<int>(MvHypothesis::RenderUv) && renderUv * 2 > moving) {
        OPWS_LOG("  motion vectors: mostly the expected encoding (%d of %d moving frames), below the 80%% needed for "
                 "PASS: %d poor fit, %d ambiguous - repeat the run",
                 renderUv, moving, s.poorFit, s.ambiguous);
    } else if (s.poorFit * 2 > moving) {
        OPWS_LOG("  motion vectors: no listed encoding fits (%d of %d moving frames; the closest is off by %.2f px on "
                 "median) - send this log",
                 s.poorFit, moving, s.poorErrSum / s.poorFit);
    } else {
        OPWS_LOG("  motion vectors: inconclusive - %d moving frames: %d decisive (%d expected encoding), %d poor fit, "
                 "%d ambiguous - send this log",
                 moving, decisive, renderUv, s.poorFit, s.ambiguous);
    }
    if (s.stillPairs) {
        OPWS_LOG("  jitter image shift (%d still pairs): X %s [%d match, %d opposite, %d unclear, %d too small], "
                 "Y %s [%d/%d/%d/%d]. PASS on both = the engine applies ndc += jitter, "
                 "NGX jitter = (jx*W/2, -jy*H/2) px",
                 s.stillPairs, AxisSummary(s.axis[0]), s.axis[0][1], s.axis[0][2], s.axis[0][3], s.axis[0][0],
                 AxisSummary(s.axis[1]), s.axis[1][1], s.axis[1][2], s.axis[1][3], s.axis[1][0]);
    } else {
        OPWS_LOG("  jitter image shift: inconclusive - no pair with a still camera (keep it still in the second half)");
    }
    OPWS_LOG("  static checks: Halton jitter %d/%d, jittered projection in view A %d/%d, clean projection in view B "
             "%d/%d, jitter disabled in %d; reverse-Z on in %d, off in %d",
             s.halton, s.frames, s.projA, s.frames, s.projB, s.frames, s.jitterOff, s.reverseZOn, s.reverseZOff);
}

struct Analyzed {
    std::unique_ptr<FrameCapture> capture;
    Decoded data;
};

void AnalyzePair(const Analyzed& a, const Analyzed& b, RunSummary& summary) {
    const FrameCapture &c0 = *a.capture, &c1 = *b.capture;
    const ViewSnapshot& s = c1.snap;
    if (c0.snap.frame + 1 != s.frame || c0.w != c1.w || c0.h != c1.h || c0.left != c1.left || c0.top != c1.top) {
        OPWS_LOG("  pair: frames %llu and %llu are not consecutive / same crop - shift test skipped",
                 static_cast<unsigned long long>(c0.snap.frame), static_cast<unsigned long long>(s.frame));
        return;
    }
    if (c0.snap.resetFlag || c0.snap.resetFlag2 || s.resetFlag || s.resetFlag2) {
        OPWS_LOG("  pair: TAA history reset - shift test skipped");
        return;
    }
    if (!CameraStatic(s)) {
        OPWS_LOG("  pair: camera moved - jitter shift test skipped");
        return;
    }
    const Vec2 expect = ExpectedJitterShiftPx(c0.snap, s);
    const ShiftResult m =
        EstimateShift(a.data.luma, b.data.luma, static_cast<int>(c1.w), static_cast<int>(c1.h));
    ++summary.stillPairs;
    if (!m.ok) {
        ++summary.axis[0][static_cast<int>(AxisVerdict::Unclear)];
        ++summary.axis[1][static_cast<int>(AxisVerdict::Unclear)];
        OPWS_LOG("  pair, still camera: no shift estimate (too little texture?); jitter change predicts (%+.3f, %+.3f) px",
                 expect.x, expect.y);
        return;
    }
    const AxisVerdict vx = ClassifyAxisShift(m.sx, expect.x), vy = ClassifyAxisShift(m.sy, expect.y);
    ++summary.axis[0][static_cast<int>(vx)];
    ++summary.axis[1][static_cast<int>(vy)];
    OPWS_LOG("  pair, still camera: image moved (%+.3f, %+.3f) px, jitter change predicts (%+.3f, %+.3f) px -> X %s, "
             "Y %s (residual %.3f over %zu px)",
             m.sx, m.sy, expect.x, expect.y, AxisVerdictName(vx), AxisVerdictName(vy), m.rmsResidual, m.used);
}

void AnalyzeFrame(const FrameCapture& c, const Decoded& d, RunSummary& summary) {
    const ViewSnapshot& s = c.snap;
    const JitterChecks jc = CheckJitter(s);
    const Vec2 fj = UpscalerJitterPx(s);
    OPWS_LOG("validation %d.%d.%d frame %llu: render %ux%u (global %ux%u) of %ux%u, scale %.2f, AA %d, jitter "
             "%s (%.3f, %.3f px, phase %u), reverse-Z %s, near %.3g far %.3g, reset %u/%u, color %s",
             c.run, c.pair + 1, c.pos, static_cast<unsigned long long>(s.frame), s.renderW, s.renderH,
             s.globalRenderW, s.globalRenderH, s.fullW, s.fullH, s.scale, s.aaMode, s.jitterEnabled ? "on" : "OFF",
             fj.x, fj.y, (s.jitterCounter - 1u) & s.jitterMask, !s.camValid ? "?" : (s.reverseZ ? "on" : "off"), s.camNear,
             s.camFar, s.resetFlag, s.resetFlag2, c.colorFormat == DXGI_FORMAT_R11G11B10_FLOAT ? "R11G11B10F" : "RGBA16F");
    if (s.renderW != s.globalRenderW || s.renderH != s.globalRenderH)
        OPWS_LOG("  note: the scene viewport differs from the size the jitter is divided by");
    OPWS_LOG("  jitter: Halton %s (expected %.6f, %.6f; engine %.6f, %.6f), view A projection %s, view B %s",
             jc.halton ? "ok" : "MISMATCH", jc.haltonX, jc.haltonY, s.jx, s.jy,
             jc.projAJittered ? "jittered (ndc += j)" : "NOT jittered as expected", jc.projBClean ? "clean" : "NOT clean");
    ++summary.frames;
    summary.halton += jc.halton, summary.projA += jc.projAJittered, summary.projB += jc.projBClean;
    summary.jitterOff += s.jitterEnabled ? 0 : 1;
    if (s.camValid) (s.reverseZ ? summary.reverseZOn : summary.reverseZOff)++;
    if (s.resetFlag || s.resetFlag2) {
        ++summary.resets;
        OPWS_LOG("  TAA history reset on this frame (camera cut?) - motion vectors not scored");
        return;
    }
    std::vector<VelocitySample> samples;
    samples.reserve((c.w / kSampleStep + 1) * (c.h / kSampleStep + 1));
    for (uint32_t y = 0; y < c.h; y += kSampleStep)
        for (uint32_t x = 0; x < c.w; x += kSampleStep) {
            const size_t i = static_cast<size_t>(y) * c.w + x;
            samples.push_back({c.left + x, c.top + y, d.depth[i], d.vx[i], d.vy[i]});
        }
    const MvReport r = ScoreVelocity(s, samples);
    const MvFrameVerdict v = ClassifyMv(r, kMovingPx);
    static constexpr const char* kVerdict[] = {"camera still", "decisive", "poor fit", "ambiguous"};
    OPWS_LOG("  MV [%s]: %s", kVerdict[static_cast<int>(v)], DescribeMvReport(r).c_str());
    if (v == MvFrameVerdict::Decisive) {
        ++summary.decisive[static_cast<int>(r.best)];
        if (r.best == MvHypothesis::RenderUv)
            for (int h = 0; h < kHyp; ++h) summary.ruledOut[h] += Distinguishes(r, static_cast<MvHypothesis>(h)) ? 1 : 0;
    }
    if (v == MvFrameVerdict::PoorFit) {
        ++summary.poorFit;
        summary.poorErrSum += r.score[static_cast<int>(r.best)].medianErrPx;
    }
    if (v == MvFrameVerdict::Ambiguous) ++summary.ambiguous;
}

void AnalysisThread() {
    RunSummary summary;
    std::optional<Analyzed> first;  // frame 0 of the current pair
    for (;;) {
        std::unique_ptr<FrameCapture> c;
        {
            std::unique_lock lock(g_queueMutex);
            g_queueCv.wait(lock, [] { return !g_queue.empty(); });
            c = std::move(g_queue.front());
            g_queue.pop_front();
        }
        if (c->endOfRun) {
            LogSummary(c->run, summary);
            summary = RunSummary{};
            first.reset();
            continue;
        }
        Analyzed cur{std::move(c), {}};
        cur.data = Decode(*cur.capture);
        AnalyzeFrame(*cur.capture, cur.data, summary);
        if (cur.capture->pos == 0) {
            first = std::move(cur);
            continue;
        }
        if (first && first->capture->run == cur.capture->run && first->capture->pair == cur.capture->pair)
            AnalyzePair(*first, cur, summary);
        first.reset();
    }
}

}  // namespace

bool Available(const EngineRefs& eng) {
    return eng.viewA && eng.viewB && eng.jitter && eng.depthTex && eng.aaMode && eng.grow && eng.device &&
           eng.context && eng.renderSize;
}

void Init(const EngineRefs& eng, int pairsPerRun) {
    g_eng = &eng;
    g_pairsPerRun = pairsPerRun;
}

void OnTaa(void* recorderSlot, void* colorTex, void* velocityTex, uint16_t resetsBefore) {
    if (!g_eng) return;
    if (!g_taaTid.load(std::memory_order_relaxed)) {
        g_taaTid = GetCurrentThreadId();
        OPWS_LOG("validation: the TAA pass is recorded on thread %lu", GetCurrentThreadId());
    }
    const int run = g_run.load(std::memory_order_acquire);
    if (!run) return;
    g_taaCalls.fetch_add(1, std::memory_order_relaxed);
    if (run != g_recRun) {
        g_recRun = run;
        g_pairPos = g_pairNo = 0;
        g_nextPairUs = 0;
    }
    const int64_t now = NowUs();
    if (g_pairPos == 0) {
        if (g_pairsLeft.load() <= 0 || now < g_nextPairUs) return;
        if (g_slots[0].state.load(std::memory_order_acquire) != kFree ||
            g_slots[1].state.load(std::memory_order_acquire) != kFree)
            return;
        if (Capture(g_slots[0], recorderSlot, colorTex, velocityTex, resetsBefore, run, g_pairNo, 0)) {
            g_pairPos = 1;
            g_nextPairUs = now + kPairSpacingUs;
        }
    } else {  // second frame of the pair: the very next TAA pass
        if (g_slots[1].state.load(std::memory_order_acquire) == kFree)
            Capture(g_slots[1], recorderSlot, colorTex, velocityTex, resetsBefore, run, g_pairNo, 1);
        g_pairPos = 0;
        ++g_pairNo;
        g_pairsLeft.fetch_sub(1);
    }
}

void OnPrePresent(uint64_t frame, int64_t nowUs, bool keyPressed) {
    if (!g_eng) return;
    g_frame.store(frame, std::memory_order_relaxed);
    const bool active = g_run.load(std::memory_order_relaxed) != 0;
    if (keyPressed) {
        if (active) {
            g_pairsLeft = 0;
            OPWS_LOG("validation run %d: cancelled (key pressed again)", g_runCounter);
        } else {
            StartRun(nowUs);
        }
    }
    for (auto& s : g_slots) {
        const int st = s.state.load(std::memory_order_acquire);
        if (st == kCopied) {
            ReadBack(s);
        } else if (st == kRecorded && frame - s.recordedFrame > kStaleFrames) {
            // its command list never ran (dropped): free the slot, so the run can end and release the staging
            // textures; the node keeps its own references and its late run, if any, is ignored
            s.gen.fetch_add(1, std::memory_order_acq_rel);
            s.state.store(kFree, std::memory_order_release);
            OPWS_LOG("validation run %d: a frame copy never ran (its command list was dropped) - frame skipped",
                     g_runCounter);
        }
    }
    if (!g_run.load(std::memory_order_relaxed)) return;
    if (g_pairsLeft.load() > 0) {
        const int64_t age = nowUs - g_runStartUs;
        if (age > kNoTaaTimeoutUs && g_taaCalls.load() == 0) {
            int32_t aa = 0;
            uint8_t skip = 0;
            Read(&aa, reinterpret_cast<const uint8_t*>(g_eng->aaMode));
            if (g_eng->taaSkip) Read(&skip, g_eng->taaSkip);
            OPWS_LOG("validation run %d: the game recorded no TAA pass (AA mode %d, skip flag %u). Set anti-aliasing "
                     "to TAA in the game's options and try again.",
                     g_runCounter, aa, skip);
            g_pairsLeft = 0;
        } else if (age > kRunTimeoutUs) {
            OPWS_LOG("validation run %d: timed out", g_runCounter);
            g_pairsLeft = 0;
        }
    }
    if (g_pairsLeft.load() <= 0) TryEndRun();
}

bool Running() { return g_run.load(std::memory_order_relaxed) != 0; }

}  // namespace opwsu::validate
