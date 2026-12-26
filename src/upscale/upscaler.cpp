#include "upscaler.h"

#include <d3d11_1.h>

#include <atomic>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "cmdbuf.h"
#include "config.h"
#include "d3dutil.h"
#include "hud.h"
#include "inplace.h"
#include "log.h"
#include "memory.h"
#include "optiscaler.h"

namespace opwsu::upscaler {

namespace {

constexpr unsigned long long kAppId = 0x4F505753;  // arbitrary ('OPWS'); OptiScaler only stores it
constexpr int64_t kCreateDelayUs = 3'000'000;      // after the first frame: during the logos
constexpr int kTimerCount = 4;
constexpr int kWatchCount = 4;
constexpr int kStallFrames = 8;         // consecutive frames without upscaler output before falling back
constexpr int kZeroJitterFrames = 60;   // frames without camera jitter while upscaling before saying so
constexpr int64_t kRetryDelayUs = 2'000'000;         // a feature recreation that failed is tried once more after this
// Each "frame left to the TAA" reason is logged the first time, again after these gaps if it still occurs, then never.
constexpr int64_t kSkipLogGapUs[2] = {60'000'000, 600'000'000};
constexpr int kSkipReasons = static_cast<int>(UpscalerSkip::PostSizeMismatch) + 1;
// Written into the output's first pixel before each evaluation; still there afterwards = the upscaler did not write the
// frame (OptiScaler returns success even then). Tiny positive half denormals (~1e-7): if a skipped frame shows it, it
// is a black pixel, nothing the bloom or the auto exposure can pick up. Copies are bit-exact, so the read-back still
// matches.
constexpr uint16_t kSentinel[4] = {0x0001, 0x0002, 0x0003, 0x0004};

enum class State { Off, Waiting, Ready, Failed };

// GPU timestamps around one upscaler node. state: 0 free, 1 taken by a recorded node, 2 issued (results pending).
struct Timer {
    ID3D11Query* disjoint = nullptr;
    ID3D11Query* begin = nullptr;
    ID3D11Query* end = nullptr;
    std::atomic<int> state{0};
};

// Read-back of the output's first pixel after one evaluation. state: 0 free, 1 taken, 2 issued.
struct Watch {
    ID3D11Texture2D* staging = nullptr;
    std::atomic<int> state{0};
};

// Appended to the engine's command list; executed by the RHI Thread.
struct EvalNode {
    NodeHeader header;
    ID3D11Texture2D* color;     // the node owns one reference to each texture
    ID3D11Texture2D* velocity;
    ID3D11Texture2D* depth;
    ID3D11Texture2D* history;
    ID3D11Texture2D* output;
    ngx::Handle* handle;        // alive until no node of its generation is pending (g_pending)
    uint32_t gen;               // feature generation it was recorded with (g_featureGen): stale = not evaluated
    UpscalerFrameParams params;
    Timer* timer;
    Watch* watch;
    bool upscaling;  // render size below the output: the post chain of this frame was recorded for full resolution
    bool taaGated;   // the game's TAA draw of this frame is skipped unless the upscaler has faulted (history[idx] is
                     // ours)
    bool inPlace;    // the post chain reads the output (set at its call, before the list runs): no copy back
};
static_assert(alignof(EvalNode) <= 8, "command-buffer nodes are only 8-byte aligned");

// Put in front of a TAA pass that reads, as its history, an object the last post chain read as the output.
struct SeedNode {
    NodeHeader header;
    ID3D11Texture2D* history;  // the node owns one reference to each texture
    ID3D11Texture2D* output;
};
static_assert(alignof(SeedNode) <= 8, "command-buffer nodes are only 8-byte aligned");

const EngineRefs* g_eng = nullptr;
HMODULE g_self = nullptr;
std::wstring g_dataDir;
float g_sharpness = 0.f;
std::string g_toggleKey, g_modeKey;  // key names for the HUD's toasts
bool g_toggleBound = false;          // [Upscaler] ToggleKey is a key (not none): it retries after a failure
std::string g_retryHint;             // "F10 tries again" / that no key does (log lines of a failure)
std::optional<OptiScalerApi> g_api;

std::atomic<State> g_state{State::Off};
std::atomic<bool> g_on{true};
std::atomic<bool> g_resetNext{true};
std::atomic<bool> g_needRecreate{false};
std::atomic<bool> g_fault{false};    // OptiScaler raised an exception: the upscaler off until the toggle key retries
std::atomic<bool> g_stalled{false};  // the upscaler stopped writing its output: off until the toggle key retries
bool g_upscale = false;              // Phase 4 hooks installed: render scale below 1 allowed
std::atomic<int> g_mode{1};          // UpscalerMode
// [Upscaler] SaveState: the toggle and mode keys' choices written back to StartOn/Mode, so the next start keeps them.
// Written off the present path; each write takes the state current when it runs, so the last one always wins.
bool g_saveState = false;
std::wstring g_iniPath;
std::mutex g_saveMutex;
std::atomic<int> g_pending{0};  // nodes of the current feature generation recorded and not executed yet
// Bumped when the feature is released: a node of an older generation (one that ran later than assumed) never
// evaluates with its released handle and is not counted in g_pending anymore.
std::atomic<uint32_t> g_featureGen{0};

// Feature objects. Written only on the render thread before Present (RHI Thread idle) under g_lock; read by the
// recording thread under g_lock; the RHI node uses what its record captured.
SRWLOCK g_lock = SRWLOCK_INIT;
ngx::Handle* g_handle = nullptr;
ID3D11Texture2D* g_output = nullptr;
ID3D11ShaderResourceView* g_outputSrv = nullptr;  // in-place output: what the post chain reads (recorded by value)
uint32_t g_featW = 0, g_featH = 0;
// Released feature resources a recorded list may still use (the view is copied into the list without a reference):
// kept until the next OnPrePresent, when that list has run.
std::vector<IUnknown*> g_retired;
// Created once and kept for the session; only a device the game recreated releases them (ReleaseDeviceObjects).
ngx::Parameter* g_evalParams = nullptr;  // used only inside nodes (RHI Thread)
ID3DDeviceContextState* g_privateState = nullptr;
ID3D11DeviceContext1* g_ctx1 = nullptr;
// The device CreateOnce made the objects above on (identity only, no reference). Another device later = the game
// recreated its D3D11 device: the upscaler stops for the session instead of mixing objects of two devices. Atomic: the
// recording hooks compare it too (DeviceSwapped).
std::atomic<ID3D11Device*> g_device{nullptr};
bool g_ngxInitialized = false;
Timer g_timers[kTimerCount];
Watch g_watches[kWatchCount];
ID3D11Texture2D* g_sentinel = nullptr;  // 1x1 RGBA16F holding kSentinel

// Render thread only.
int64_t g_firstUs = 0;
bool g_hadFeature = false;  // a feature was created this session: a later creation failure can be retried
bool g_deviceChanged = false;  // the game's device is not the one the upscaler's objects belong to: no retry
int64_t g_retryAtUs = 0;    // the one automatic retry after a failed recreation (0 = none pending)
int g_misses = 0;  // consecutive evaluations that left the sentinel
ModeTarget g_target;
int g_targetMode = -1;
uint32_t g_targetW = 0, g_targetH = 0;
int g_pendingWaits = 0;
constexpr int kMaxPendingWaits = 240;
// Recording thread only.
EvalNode* g_lastNode = nullptr;  // node recorded by the last OnTaa that returned true (until its list runs)
int64_t g_lastTaaUs = 0;
int g_zeroJitter = 0;
// In-place output (recording thread; g_inPlace is set once at install).
bool g_inPlace = false;
inplace::Tracker g_tracker;
EvalNode* g_gatedNode = nullptr;  // this TAA's node, its draw gated (until InPlaceAfterTaa)
EvalNode* g_armedNode = nullptr;  // the node whose post chain may read the output (until PostInput)
alignas(16) uint8_t g_postObj[inplace::kObjSize];  // read by the post chain only during its call
bool g_loggedMismatch = false, g_loggedStale = false, g_loggedSeed = false;
std::atomic<uint64_t> g_inPlaceFrames{0}, g_copiedFrames{0}, g_seeds{0};  // RHI Thread -> TakeStats

// Statistics (g_lock).
uint64_t g_frames = 0, g_skipped = 0, g_gpuSamples = 0;
uint32_t g_lastRenderW = 0, g_lastRenderH = 0;
double g_gpuMsSum = 0;
UpscalerSkip g_lastSkip = UpscalerSkip::None;
// Recording thread: the log lines of each skip reason (count, time of the last one) and its frames so far.
struct SkipLog {
    int lines = 0;
    int64_t lastUs = 0;
    uint64_t frames = 0;
};
SkipLog g_skipLog[kSkipReasons];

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

void Release(ID3D11Texture2D*& t) {
    if (t) t->Release();
    t = nullptr;
}

UpscalerTextureInfo Info(ID3D11Texture2D* t) {
    UpscalerTextureInfo i;
    if (!t) return i;
    D3D11_TEXTURE2D_DESC d;
    t->GetDesc(&d);
    i.width = d.Width, i.height = d.Height, i.format = d.Format, i.mips = d.MipLevels, i.samples = d.SampleDesc.Count;
    i.shaderResource = (d.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
    return i;
}

// ---------------- OptiScaler calls (SEH-guarded, POD arguments) ----------------

struct CreateCall {
    const OptiScalerApi* api;
    ID3D11Device* device;
    ID3D11DeviceContext* context;
    const wchar_t* dataPath;
    bool needInit, needEvalParams;
    uint32_t width, height;
    ngx::Result init, alloc, create, destroy;
    ngx::Handle* handle;
    ngx::Parameter* evalParams;
    DWORD fault;
    const char* step;
};

void CreateSeh(void* arg) {
    auto* c = static_cast<CreateCall*>(arg);
    __try {
        if (c->needInit) {
            c->step = "Init_Ext";
            c->init = c->api->initExt(kAppId, c->dataPath, c->device, ngx::kVersionApi, nullptr);
            if (!ngx::Succeeded(c->init)) return;
        }
        if (c->needEvalParams) {
            c->step = "AllocateParameters(evaluate)";
            c->alloc = c->api->allocateParameters(&c->evalParams);
            if (!ngx::Succeeded(c->alloc) || !c->evalParams) return;
        }
        c->step = "AllocateParameters(create)";
        ngx::Parameter* p = nullptr;
        c->alloc = c->api->allocateParameters(&p);
        if (!ngx::Succeeded(c->alloc) || !p) return;
        p->Set(ngx::kWidth, c->width);
        p->Set(ngx::kHeight, c->height);
        p->Set(ngx::kOutWidth, c->width);
        p->Set(ngx::kOutHeight, c->height);
        p->Set(ngx::kPerfQualityValue, static_cast<int>(ngx::kDlaa));
        p->Set(ngx::kCreateFlags, kGameCreateFlags);
        c->step = "CreateFeature";
        c->create = c->api->createFeature(c->context, ngx::kFeatureSuperSampling, p, &c->handle);
        c->step = "DestroyParameters(create)";
        c->destroy = c->api->destroyParameters(p);
        c->step = "done";
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c->fault = GetExceptionCode();
    }
}

struct ReleaseCall {
    const OptiScalerApi* api;
    ngx::Handle* handle;
    ngx::Result result;
    DWORD fault;
};

void ReleaseSeh(void* arg) {
    auto* c = static_cast<ReleaseCall*>(arg);
    __try {
        c->result = c->api->releaseFeature(c->handle);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c->fault = GetExceptionCode();
    }
}

struct EvalCall {
    const OptiScalerApi* api;
    ID3D11DeviceContext* context;
    ngx::Handle* handle;
    ngx::Parameter* params;
    const EvalNode* node;
    float sharpness;
    ngx::Result result;
    DWORD fault;
    bool watchIssued;
};

// The output keeps the last upscaler image (full resolution): shown again when this frame's evaluation cannot run, so a
// frame recorded for a full-resolution post chain never shows the TAA's render-size image instead.
struct CopyCall {
    ID3D11DeviceContext* context;
    ID3D11Texture2D* dst;
    ID3D11Texture2D* src;
    DWORD fault;
};
void CopySeh(void* arg) {
    auto* c = static_cast<CopyCall*>(arg);
    __try {
        c->context->CopyResource(c->dst, c->src);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c->fault = GetExceptionCode();
    }
}

// Sets the frame's parameters, evaluates the upscaler into the node's output and, when it succeeded, copies the output
// over the TAA's (history[idx]) unless the post chain reads the output in place.
void EvaluateSeh(void* arg) {
    auto* c = static_cast<EvalCall*>(arg);
    __try {
        ngx::Parameter* p = c->params;
        const EvalNode* n = c->node;
        const UpscalerFrameParams& f = n->params;
        p->Set(ngx::kColor, static_cast<ID3D11Resource*>(n->color));
        p->Set(ngx::kMotionVectors, static_cast<ID3D11Resource*>(n->velocity));
        p->Set(ngx::kDepth, static_cast<ID3D11Resource*>(n->depth));
        p->Set(ngx::kOutput, static_cast<ID3D11Resource*>(n->output));
        p->Set(ngx::kJitterOffsetX, f.jitterX);
        p->Set(ngx::kJitterOffsetY, f.jitterY);
        p->Set(ngx::kMvScaleX, f.mvScaleX);
        p->Set(ngx::kMvScaleY, f.mvScaleY);
        p->Set(ngx::kReset, f.reset ? 1 : 0);
        p->Set(ngx::kRenderSubrectWidth, f.renderW);
        p->Set(ngx::kRenderSubrectHeight, f.renderH);
        p->Set(ngx::kSharpness, c->sharpness);
        p->Set(ngx::kPreExposure, 1.f);
        p->Set(ngx::kFrameTimeDeltaMs, f.frameMs);
        p->Set(ngx::kFsrCameraNear, f.cameraNear);
        p->Set(ngx::kFsrCameraFar, f.cameraFar);
        p->Set(ngx::kFsrFovVertical, f.fovY);
        if (n->watch) c->context->CopySubresourceRegion(n->output, 0, 0, 0, 0, g_sentinel, 0, nullptr);
        c->result = c->api->evaluateFeature(c->context, c->handle, p, nullptr);
        if (ngx::Succeeded(c->result)) {
            if (inplace::NodeCopy(n->inPlace, true, true, n->upscaling, n->taaGated) == inplace::Copy::OutputToHistory)
                c->context->CopyResource(n->history, n->output);
            if (n->watch) {
                const D3D11_BOX px{0, 0, 0, 1, 1, 1};
                c->context->CopySubresourceRegion(n->watch->staging, 0, 0, 0, 0, n->output, 0, &px);
                c->watchIssued = true;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        c->fault = GetExceptionCode();
    }
}

// Runs fn on the immediate context inside the private state (cleared afterwards), then puts the game's state back:
// whatever OptiScaler binds never reaches the engine's redundant-state cache. Returns false, without running fn, when
// the state cannot be swapped.
bool InPrivateState(ID3D11DeviceContext* ctx, void (*fn)(void*), void* arg) {
    if (!g_ctx1 || !g_privateState) return false;  // released with the old device (ReleaseDeviceObjects)
    ID3DDeviceContextState* game = nullptr;
    g_ctx1->SwapDeviceContextState(g_privateState, &game);
    if (!game) return false;
    fn(arg);
    ctx->ClearState();
    g_ctx1->SwapDeviceContextState(game, nullptr);
    game->Release();
    return true;
}

std::atomic<bool> g_loggedCopyFault{false};

// The fallback copies run after a failure (often a lost device): a fault there is contained and logged once.
void FallbackCopy(ID3D11DeviceContext* ctx, ID3D11Texture2D* dst, ID3D11Texture2D* src) {
    CopyCall cc{ctx, dst, src, 0};
    InPrivateState(ctx, &CopySeh, &cc);
    if (cc.fault && !g_loggedCopyFault.exchange(true))
        OPWS_LOG("Upscaler: the fallback copy raised an exception (%#lx) - frame left as it is (logged once)",
                 cc.fault);
}

// ---------------- RHI Thread ----------------

void RunEvalNode(void* raw) {
    auto* n = static_cast<EvalNode*>(raw);
    ID3D11DeviceContext* ctx = *g_eng->context;
    bool watchIssued = false;
    const bool stale = n->gen != g_featureGen.load(std::memory_order_acquire);  // its handle was released
    if (ctx && !stale && !g_fault.load(std::memory_order_relaxed)) {
        if (n->timer) {
            ctx->Begin(n->timer->disjoint);
            ctx->End(n->timer->begin);
        }
        EvalCall call{&*g_api, ctx, n->handle, g_evalParams, n, g_sharpness, 0, 0, false};
        // after a failure: history[idx] has no image of this frame unless the TAA drew it (and, in place, a TAA draw
        // a later fault lets through reads it)
        const bool copyOnFailure = inplace::NodeCopy(n->inPlace, true, false, n->upscaling, n->taaGated) ==
                                   inplace::Copy::OutputToHistory;
        if (InPrivateState(ctx, &EvaluateSeh, &call)) {
            watchIssued = call.watchIssued;
            if (call.fault || !ngx::Succeeded(call.result)) {
                g_fault = true;  // the upscaler off until the toggle key retries
                OPWS_LOG("Upscaler: EvaluateFeature %s (%#lx) - upscaler disabled, the game's TAA is used (%s)",
                         call.fault ? "raised an exception" : "failed",
                         call.fault ? call.fault : static_cast<unsigned long>(call.result), g_retryHint.c_str());
                if (copyOnFailure) FallbackCopy(ctx, n->history, n->output);
            } else {
                (n->inPlace ? g_inPlaceFrames : g_copiedFrames).fetch_add(1, std::memory_order_relaxed);
            }
        } else {
            g_fault = true;  // could not isolate: never touch the game's state
            OPWS_LOG("Upscaler: SwapDeviceContextState failed - upscaler disabled");
            // history[idx] still needs an image of this frame (skipped TAA draw, or a post chain recorded for full
            // resolution): CopyResource binds nothing, so it is safe outside the private state
            if (copyOnFailure) {
                CopyCall cc{ctx, n->history, n->output, 0};
                CopySeh(&cc);
            }
        }
        if (n->timer) {
            ctx->End(n->timer->end);
            ctx->End(n->timer->disjoint);
            n->timer->state.store(2, std::memory_order_release);
        }
    } else {
        // recorded before the fault (or with a released feature): keep the post chain's full-resolution input (a
        // gated TAA draw saw the fault and ran, so its history is valid at native scale; in place, the post chain
        // reads that image from the output)
        const inplace::Copy c = inplace::NodeCopy(n->inPlace, false, false, n->upscaling, n->taaGated);
        if (ctx && c == inplace::Copy::OutputToHistory)
            FallbackCopy(ctx, n->history, n->output);
        else if (ctx && c != inplace::Copy::None)
            FallbackCopy(ctx, n->output, n->history);
        if (n->timer) n->timer->state.store(0, std::memory_order_release);
    }
    if (n->watch) n->watch->state.store(watchIssued ? 2 : 0, std::memory_order_release);
    for (ID3D11Texture2D** t : {&n->color, &n->velocity, &n->depth, &n->history, &n->output}) Release(*t);
    if (!stale) g_pending.fetch_sub(1, std::memory_order_acq_rel);
}

// The TAA pass after it reads history[idxBefore] as its history: give it the image the last post chain showed, as
// the 0.9.0 copy did. CopyResource binds nothing: no private state needed.
void RunSeedNode(void* raw) {
    auto* n = static_cast<SeedNode*>(raw);
    if (ID3D11DeviceContext* ctx = *g_eng->context) {
        ctx->CopyResource(n->history, n->output);
        g_seeds.fetch_add(1, std::memory_order_relaxed);
    }
    Release(n->history);
    Release(n->output);
}

// ---------------- render thread (before Present, RHI Thread idle) ----------------

bool HistorySize(uint32_t& w, uint32_t& h) {
    ID3D11Texture2D* t = TextureOf(g_eng->history);
    if (!t) return false;
    const UpscalerTextureInfo i = Info(t);
    t->Release();
    w = i.width, h = i.height;
    return w && h;
}

bool CreateOnce(ID3D11Device* dev, ID3D11DeviceContext* ctx) {
    if (g_privateState) return true;
    ID3D11Device1* dev1 = nullptr;
    if (FAILED(dev->QueryInterface(__uuidof(ID3D11Device1), reinterpret_cast<void**>(&dev1))) ||
        FAILED(ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), reinterpret_cast<void**>(&g_ctx1)))) {
        if (dev1) dev1->Release();
        if (g_ctx1) g_ctx1->Release();
        g_ctx1 = nullptr;
        return false;
    }
    const D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
    const HRESULT hr = dev1->CreateDeviceContextState(0, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device), nullptr,
                                                      &g_privateState);
    dev1->Release();
    if (FAILED(hr)) {
        g_privateState = nullptr;
        g_ctx1->Release();
        g_ctx1 = nullptr;
        return false;
    }
    D3D11_QUERY_DESC qd{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    D3D11_QUERY_DESC qt{D3D11_QUERY_TIMESTAMP, 0};
    for (Timer& t : g_timers)
        if (FAILED(dev->CreateQuery(&qd, &t.disjoint)) || FAILED(dev->CreateQuery(&qt, &t.begin)) ||
            FAILED(dev->CreateQuery(&qt, &t.end)))
            t.state = -1;  // timing unavailable for this slot
    D3D11_TEXTURE2D_DESC d{};
    d.Width = d.Height = d.MipLevels = d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    const D3D11_SUBRESOURCE_DATA init{kSentinel, sizeof(kSentinel), 0};
    if (FAILED(dev->CreateTexture2D(&d, &init, &g_sentinel))) g_sentinel = nullptr;
    d.Usage = D3D11_USAGE_STAGING;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    for (Watch& w : g_watches)
        if (!g_sentinel || FAILED(dev->CreateTexture2D(&d, nullptr, &w.staging))) w.state = -1;
    if (!g_sentinel) OPWS_LOG("Upscaler: output check unavailable (cannot create its textures)");
    g_device.store(dev, std::memory_order_release);
    return true;
}

// The game's device is not the one the upscaler's objects were made on (it recreated it): none of them may be used with
// it. Checked where frames are recorded, so the frame between the swap and OnPrePresent never mixes the two devices.
bool DeviceSwapped() {
    ID3D11Device* const made = g_device.load(std::memory_order_acquire);
    if (!made) return false;  // nothing made yet
    ID3D11Device* const now = *g_eng->device;
    return now && now != made;
}

ID3D11Texture2D* CreateOutput(ID3D11Device* dev, uint32_t w, uint32_t h) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w, d.Height = h, d.MipLevels = 1, d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    d.MiscFlags = D3D11_RESOURCE_MISC_SHARED;  // OptiScaler's D3D12 side then writes it in place (no copy back)
    // Defined (black) content: a fallback copy before the first evaluation must not show garbage.
    const std::vector<uint16_t> zero(static_cast<size_t>(w) * h * 4, 0);
    const D3D11_SUBRESOURCE_DATA init{zero.data(), w * 8, 0};
    ID3D11Texture2D* t = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, &init, &t))) {
        d.MiscFlags = 0;
        if (FAILED(dev->CreateTexture2D(&d, &init, &t))) return nullptr;
    }
    return t;
}

const ModeTarget& CurrentTarget() {
    const int m = g_mode.load(std::memory_order_relaxed);
    if (m != g_targetMode || g_featW != g_targetW || g_featH != g_targetH) {
        g_target = ComputeModeTarget(static_cast<UpscalerMode>(m), g_featW, g_featH);
        g_targetMode = m, g_targetW = g_featW, g_targetH = g_featH;
    }
    return g_target;
}

void LogMode(const char* prefix) {
    const UpscalerMode m = static_cast<UpscalerMode>(g_mode.load());
    const ModeTarget& t = CurrentTarget();
    if (m == UpscalerMode::NativeAA)
        OPWS_LOG("%sUpscaler mode: Native AA (%ux%u)", prefix, g_featW, g_featH);
    else
        OPWS_LOG("%sUpscaler mode: %s (1/%.1f): render %ux%u -> %ux%u, scale %.6f, %u jitter phases", prefix,
                 UpscalerModeName(m), UpscalerModeRatio(m), t.renderW, t.renderH, g_featW, g_featH, t.scale,
                 JitterMaskForScale(t.scale) + 1u);
}

// A creation that fails after a feature existed (a recreation) is not final: the toggle key tries again, and one
// automatic retry follows a failed recreation after a size change.
bool Retryable() { return g_hadFeature && !g_deviceChanged; }

// What retries a failed recreation: the automatic retry when one is armed, the toggle key when it is bound.
std::string RetryNote() {
    if (!Retryable()) return "";
    std::string note;
    if (g_retryAtUs) note = "one automatic retry in " + std::to_string(kRetryDelayUs / 1'000'000) + " s";
    if (g_toggleBound) note += (note.empty() ? "" : "; ") + g_retryHint;
    if (note.empty())
        note = "the upscaler stays off until the game restarts: no automatic retry left and " + g_retryHint;
    return " (" + note + ")";
}

bool Fail(const char* why) {
    g_state = State::Failed;
    OPWS_LOG("Upscaler: %s - the game's TAA stays in use%s", why, RetryNote().c_str());
    return false;
}

bool CreateFeature(uint32_t w, uint32_t h) {
    ID3D11Device* dev = *g_eng->device;
    ID3D11DeviceContext* ctx = *g_eng->context;
    if (!g_api) {
        g_api = FindOptiScaler(g_self);
        if (!g_api)
            return Fail("OptiScaler not found (no loaded module exports the NGX D3D11 API; install it as dxgi.dll)");
    }
    if (!CreateOnce(dev, ctx)) return Fail("ID3D11DeviceContext1 state objects unavailable");
    ID3D11Texture2D* output = CreateOutput(dev, w, h);
    if (!output) return Fail("cannot create the upscaler output texture");

    CreateCall c{};
    c.api = &*g_api;
    c.device = dev;
    c.context = ctx;
    c.dataPath = g_dataDir.c_str();
    c.needInit = !g_ngxInitialized;
    c.needEvalParams = g_evalParams == nullptr;
    c.width = w, c.height = h;
    c.step = "start";
    const int64_t t0 = NowUs();
    if (!InPrivateState(ctx, &CreateSeh, &c)) {
        output->Release();
        return Fail("cannot isolate the pipeline state (SwapDeviceContextState)");
    }
    const double ms = (NowUs() - t0) / 1000.0;
    if (c.needInit && ngx::Succeeded(c.init) && !c.fault) g_ngxInitialized = true;
    if (c.evalParams) g_evalParams = c.evalParams;
    if (c.fault || !ngx::Succeeded(c.create) || !c.handle || !g_evalParams) {
        output->Release();
        if (c.handle) {  // created, then something after it failed: do not leak the D3D12 feature
            ReleaseCall rc{c.api, c.handle, 0, 0};
            InPrivateState(ctx, &ReleaseSeh, &rc);
        }
        OPWS_LOG("Upscaler: creation failed at %s (exception %#lx, Init %#x, Allocate %#x, Create %#x)", c.step,
                 c.fault, c.init, c.alloc, c.create);
        return Fail("no upscaler feature");
    }
    D3D11_TEXTURE2D_DESC od;
    output->GetDesc(&od);
    // in-place output: the same kind of view the engine makes for its history objects (RGBA16F, 2D, one mip)
    ID3D11ShaderResourceView* srv = nullptr;
    if (g_inPlace) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
        sd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        sd.Texture2D.MostDetailedMip = 0;
        sd.Texture2D.MipLevels = 1;
        const HRESULT hr = dev->CreateShaderResourceView(output, &sd, &srv);
        if (FAILED(hr)) {
            srv = nullptr;
            OPWS_LOG("Upscaler: cannot create the output's shader resource view (%#lx) - in-place output off, "
                     "copy used",
                     static_cast<unsigned long>(hr));
        } else {
            OPWS_LOG("Upscaler: output view for the post chain created");
        }
    }
    AcquireSRWLockExclusive(&g_lock);
    g_handle = c.handle;
    g_output = output;
    g_outputSrv = srv;
    g_featW = w, g_featH = h;
    ReleaseSRWLockExclusive(&g_lock);
    g_resetNext = true;
    g_state = State::Ready;
    g_hadFeature = true;
    g_retryAtUs = 0;
    OPWS_LOG("Upscaler: feature created in %.0f ms: output %ux%u (max render size, any mode), flags %#x, output %s; "
             "upscaler %s (toggle key in [Upscaler] ToggleKey). "
             "OptiScaler's overlay (Insert) shows which upscaler runs.",
             ms, w, h, kGameCreateFlags, od.MiscFlags ? "shared (written in place)" : "copied back",
             g_on ? "ON" : "off - the game's TAA");
    LogMode("  ");
    return true;
}

// ctx: the context the feature was made on (the game's, or the old one after the game recreated its device).
void ReleaseFeature(ID3D11DeviceContext* ctx) {
    AcquireSRWLockExclusive(&g_lock);
    ngx::Handle* h = g_handle;
    g_handle = nullptr;
    g_featureGen.fetch_add(1, std::memory_order_acq_rel);  // nodes still recorded with h never evaluate
    // the list recorded this frame (not run yet) may read them: released at the next OnPrePresent
    if (g_output) g_retired.push_back(g_output);
    if (g_outputSrv) g_retired.push_back(g_outputSrv);
    g_output = nullptr;
    g_outputSrv = nullptr;
    g_featW = g_featH = 0;
    ReleaseSRWLockExclusive(&g_lock);
    g_tracker.Invalidate();  // render thread = recording thread; the next output starts black
    if (!h) return;
    if (ctx) ctx->Flush();  // OptiScaler's D3D12 side may wait on a D3D11 fence signal still in the queue
    ReleaseCall rc{&*g_api, h, 0, 0};
    const bool isolated = InPrivateState(ctx, &ReleaseSeh, &rc);
    OPWS_LOG("Upscaler: previous feature %s (%#x%s)", isolated ? "released" : "NOT released (state swap failed)",
             rc.result, rc.fault ? ", exception" : "");
}

// The game recreated its device: the feature and everything CreateOnce made go, so they no longer keep the old
// device (and its memory) alive. The feature is released through the old context (g_ctx1 holds it). The rest is
// retired: a node of the last list recorded with them is stale now (feature generation) and no longer uses them, and
// InPrivateState refuses to run without g_ctx1. The upscaler stays off for the session (Retryable is false).
void ReleaseDeviceObjects() {
    ReleaseFeature(g_ctx1);
    const auto retire = [](auto*& p) {
        if (p) g_retired.push_back(p);
        p = nullptr;
    };
    for (Timer& t : g_timers) {
        t.state.store(-1, std::memory_order_relaxed);
        retire(t.disjoint), retire(t.begin), retire(t.end);
    }
    for (Watch& w : g_watches) {
        w.state.store(-1, std::memory_order_relaxed);
        retire(w.staging);
    }
    retire(g_sentinel);
    retire(g_privateState);
    retire(g_ctx1);
    OPWS_LOG("Upscaler: the objects made on the old device are released");
}

void PollTimers() {
    ID3D11DeviceContext* ctx = *g_eng->context;
    for (Timer& t : g_timers) {
        if (t.state.load(std::memory_order_acquire) != 2) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj;
        UINT64 a = 0, b = 0;
        const UINT f = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        if (ctx->GetData(t.disjoint, &dj, sizeof(dj), f) != S_OK || ctx->GetData(t.begin, &a, sizeof(a), f) != S_OK ||
            ctx->GetData(t.end, &b, sizeof(b), f) != S_OK)
            continue;  // not done yet
        if (!dj.Disjoint && dj.Frequency && b >= a) {
            AcquireSRWLockExclusive(&g_lock);
            g_gpuMsSum += static_cast<double>(b - a) * 1000.0 / static_cast<double>(dj.Frequency);
            ++g_gpuSamples;
            ReleaseSRWLockExclusive(&g_lock);
        }
        t.state.store(0, std::memory_order_release);
    }
}

// A read-back that still holds the sentinel means the upscaler did not write that frame. OptiScaler skips a frame or
// two when it rebuilds its upscaler (menu changes); kStallFrames in a row means it stopped.
void PollWatches() {
    ID3D11DeviceContext* ctx = *g_eng->context;
    for (Watch& w : g_watches) {
        if (w.state.load(std::memory_order_acquire) != 2) continue;
        D3D11_MAPPED_SUBRESOURCE m;
        if (ctx->Map(w.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m) != S_OK) continue;
        const bool missed = std::memcmp(m.pData, kSentinel, sizeof(kSentinel)) == 0;
        ctx->Unmap(w.staging, 0);
        w.state.store(0, std::memory_order_release);
        g_misses = missed ? g_misses + 1 : 0;
        if (g_misses == kStallFrames && !g_stalled.exchange(true))
            OPWS_LOG("Upscaler: OptiScaler produced no image for %d frames in a row - back to the game's TAA (%s; "
                     "OptiScaler.log may say why)",
                     kStallFrames, g_retryHint.c_str());
    }
}

Watch* TakeWatch() {
    for (Watch& w : g_watches) {
        int expected = 0;
        if (w.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) return &w;
    }
    return nullptr;
}

Timer* TakeTimer() {
    for (Timer& t : g_timers) {
        int expected = 0;
        if (t.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) return &t;
    }
    return nullptr;
}

void NoteSkip(UpscalerSkip s, int64_t nowUs) {
    const int i = static_cast<int>(s);
    if (s == UpscalerSkip::None || i >= kSkipReasons) return;
    SkipLog& l = g_skipLog[i];
    ++l.frames;
    constexpr int kRepeats = static_cast<int>(sizeof(kSkipLogGapUs) / sizeof(kSkipLogGapUs[0]));
    if (l.lines > kRepeats || (l.lines > 0 && nowUs - l.lastUs < kSkipLogGapUs[l.lines - 1])) return;
    if (l.lines == 0)
        OPWS_LOG("Upscaler: frame left to the TAA: %s", UpscalerSkipName(s));
    else
        OPWS_LOG("Upscaler: frame left to the TAA: %s - %llu frames so far%s", UpscalerSkipName(s),
                 static_cast<unsigned long long>(l.frames), l.lines == kRepeats ? " (not logged again)" : "");
    l.lastUs = nowUs;
    ++l.lines;
}

}  // namespace

void Init(const EngineRefs& eng, const Config& cfg, HMODULE self, const std::wstring& dataDir, bool upscale) {
    if (!cfg.upscalerEnabled) return;
    g_eng = &eng;
    g_upscale = upscale;
    g_mode = upscale ? cfg.upscalerMode : static_cast<int>(UpscalerMode::NativeAA);
    g_self = self;
    g_dataDir = dataDir;
    g_sharpness = cfg.upscalerSharpness;
    g_toggleKey = KeyName(cfg.upscalerToggleKey);
    g_modeKey = KeyName(cfg.upscalerModeKey);
    g_toggleBound = cfg.upscalerToggleKey != 0;
    g_retryHint = g_toggleBound ? g_toggleKey + " tries again" : "no [Upscaler] ToggleKey to try again";
    g_on = cfg.upscalerStartOn;
    g_saveState = cfg.upscalerSaveState;
    g_iniPath = dataDir + L"OPWSUpscale.ini";
    g_state = State::Waiting;
}

float ForcedScale() {
    if (!g_upscale || g_state.load(std::memory_order_acquire) != State::Ready || !g_on.load() || g_fault.load() ||
        g_stalled.load() || !g_featW || !g_featH || DeviceSwapped())
        return 0.f;
    return CurrentTarget().scale;
}

bool OnTaa(void* recorderSlot, void* colorTex, void* velocityTex, uint16_t resetsBefore) {
    if (g_state.load(std::memory_order_acquire) != State::Ready || !g_on.load(std::memory_order_relaxed) ||
        g_stalled.load(std::memory_order_relaxed) || DeviceSwapped()) {
        g_lastTaaUs = 0;
        g_resetNext = true;
        return false;
    }
    const int64_t now = NowUs();
    const double frameMs = g_lastTaaUs ? (now - g_lastTaaUs) / 1000.0 : 0.0;
    g_lastTaaUs = now;

    uint8_t idx = 0;
    Read(&idx, g_eng->historyIdx);
    ID3D11Texture2D* color = TextureOf(colorTex);
    ID3D11Texture2D* velocity = TextureOf(velocityTex);
    ID3D11Texture2D* depth = TextureOf(g_eng->depthTex);
    ID3D11Texture2D* history = TextureOf(g_eng->history + layout::kTexObjectStride * (idx & 1u));
    UpscalerFrameCheck check;
    check.renderW = g_eng->renderSize[0], check.renderH = g_eng->renderSize[1];
    check.color = Info(color), check.velocity = Info(velocity), check.depth = Info(depth);
    check.history = Info(history);
    check.upscaleAllowed = g_upscale;
    if (g_upscale) {
        void* ldrObj = nullptr;
        Read(&ldrObj, reinterpret_cast<const uint8_t*>(g_eng->ldr));
        ID3D11Texture2D* ldr = TextureOf(ldrObj);
        check.ldr = Info(ldr);
        Release(ldr);
    }
    bool recorded = false;
    g_lastNode = nullptr;

    AcquireSRWLockExclusive(&g_lock);
    check.featureReady = g_handle && g_output && !g_fault.load(std::memory_order_relaxed);
    check.featureW = g_featW, check.featureH = g_featH;
    UpscalerSkip skip = color && velocity && depth && history ? CheckUpscalerFrame(check) : UpscalerSkip::NoFeature;
    if (skip == UpscalerSkip::None) {
        float jx = 0, jy = 0, m5 = 0, camNear = 0, camFar = 0;
        const uint8_t* cam = nullptr;
        Read(&jx, g_eng->jitter);
        Read(&jy, g_eng->jitter + 4);
        Read(&m5, g_eng->viewB + layout::kViewProj + 5 * sizeof(float));
        if (Read(&cam, g_eng->viewB + layout::kViewCamera) && cam) {
            Read(&camNear, cam + layout::kCamNear);
            Read(&camFar, cam + layout::kCamFar);
        }
        // low byte: 0x140A685D0, the TAA's "clear history" flag; the high byte (0x140A685D1) only asks for new
        // constants and is not a reset.
        const bool reset = (resetsBefore & 0xFFu) != 0 || g_resetNext.exchange(false);
        uint8_t* recorder = nullptr;
        CmdBuf* cb = nullptr;
        NodeHeader* node = nullptr;
        if (Read(&recorder, static_cast<const uint8_t*>(recorderSlot)) && recorder &&
            Read(&cb, recorder + layout::kRecorderCmdBuf) && cb)
            node = AppendNode(cb, sizeof(EvalNode), g_eng->grow, &RunEvalNode);
        if (node) {
            auto* n = reinterpret_cast<EvalNode*>(node);
            n->color = color, n->velocity = velocity, n->depth = depth, n->history = history;
            color = velocity = depth = history = nullptr;  // owned by the node now
            g_output->AddRef();
            n->output = g_output;
            n->handle = g_handle;
            n->gen = g_featureGen.load(std::memory_order_relaxed);
            n->params =
                MakeUpscalerFrameParams(jx, jy, check.renderW, check.renderH, m5, camNear, camFar, frameMs, reset);
            n->timer = TakeTimer();
            n->watch = g_sentinel ? TakeWatch() : nullptr;
            g_pending.fetch_add(1, std::memory_order_acq_rel);
            ++g_frames;
            g_lastRenderW = check.renderW, g_lastRenderH = check.renderH;
            recorded = true;
            const bool upscaling = check.renderW < check.featureW || check.renderH < check.featureH;
            n->upscaling = upscaling;
            n->taaGated = false;
            n->inPlace = false;  // until its post chain reads the output (PostInput)
            g_lastNode = n;
            g_zeroJitter = jx == 0.f && jy == 0.f && upscaling ? g_zeroJitter + 1 : 0;
            if (g_zeroJitter == kZeroJitterFrames)
                OPWS_LOG("Upscaler: the game sends no camera jitter (camera state); upscaling is softer until it "
                         "returns");
        } else {
            if (reset) g_resetNext = true;
            skip = UpscalerSkip::NoFeature;
        }
    }
    if (skip != UpscalerSkip::None) {
        g_resetNext = true;  // the upscaler missed this frame (and maybe the game's reset): its history is stale
        ++g_skipped;
        g_lastSkip = skip;
        if (skip == UpscalerSkip::SizeChanged) g_needRecreate = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
    for (ID3D11Texture2D** t : {&color, &velocity, &depth, &history}) Release(*t);
    NoteSkip(skip, now);
    return recorded;
}

void MarkTaaGated() {
    if (g_lastNode) g_lastNode->taaGated = true;
    g_gatedNode = g_lastNode;
    g_lastNode = nullptr;
}

bool TaaDrawNeeded() { return g_fault.load(std::memory_order_acquire); }

void EnableInPlace() { g_inPlace = true; }

void InPlaceSceneStart() {
    if (!g_inPlace) return;
    g_tracker.SceneStart();
    g_armedNode = nullptr;
}

void InPlaceAfterTaa(CmdBuf* cb, void** link0, uint8_t idxBefore, bool want) {
    EvalNode* const gated = g_gatedNode;
    g_gatedNode = nullptr;
    if (!g_inPlace || DeviceSwapped()) return;  // the output belongs to the old device: no seed from it
    AcquireSRWLockShared(&g_lock);
    ID3D11Texture2D* const output = g_output;
    const bool srv = g_outputSrv != nullptr;
    const uint32_t outW = g_featW, outH = g_featH;
    if (output) output->AddRef();  // the seed's reference (released below when there is none)
    ReleaseSRWLockShared(&g_lock);
    if (gated && want && srv && output && gated->output == output) {
        uint8_t idx = 0;
        Read(&idx, g_eng->historyIdx);
        g_tracker.Arm(idx & 1);
        g_armedNode = gated;
        output->Release();
        return;
    }
    // Not in place this frame: the TAA draws (or is skipped by a copy-back node) and reads history[idxBefore].
    const uint8_t* const obj = g_eng->history + layout::kTexObjectStride * (idxBefore & 1u);
    uint8_t copy[inplace::kObjSize];
    ID3D11Texture2D* history = nullptr;
    bool seed = output && opws::SafeCopy(copy, obj, sizeof(copy)) &&
                g_tracker.SeedNeeded(idxBefore & 1, inplace::ReadObj(copy), outW, outH);
    if (seed) {  // CopyResource needs the same size and format
        history = TextureOf(obj);
        const UpscalerTextureInfo hi = Info(history), oi = Info(output);
        seed = history && hi.width == oi.width && hi.height == oi.height && hi.format == oi.format && hi.mips == oi.mips &&
               hi.samples == oi.samples;
    }
    NodeHeader* node = nullptr;
    if (seed && cb) {
        if (link0) {
            node = InsertNode(cb, link0, sizeof(SeedNode), g_eng->grow, &RunSeedNode);
        } else {
            // never seen: the TAA's nodes cannot be found, so the copy lands after its draw (that one frame the TAA
            // blends with an older history)
            node = AppendNode(cb, sizeof(SeedNode), g_eng->grow, &RunSeedNode);
            if (node && !g_loggedSeed)
                OPWS_LOG("Upscaler in-place output: the TAA's nodes were not found - history copied after it "
                         "(logged once)");
            g_loggedSeed = true;
        }
    }
    if (node) {
        auto* n = reinterpret_cast<SeedNode*>(node);
        n->history = history;
        n->output = output;
        return;  // the node owns both references
    }
    Release(history);
    if (output) output->Release();
}

const void* PostInput(const void* obj) {
    if (!g_inPlace) return obj;
    EvalNode* const armed = g_armedNode;
    g_armedNode = nullptr;
    if (DeviceSwapped()) {  // the output's view belongs to the old device: the engine's object
        g_tracker.Invalidate();
        return obj;
    }
    int idx = -1;
    uint8_t copy[inplace::kObjSize] = {};
    inplace::ObjState st;
    if (*g_eng->aaMode == 2) {
        for (int i = 0; i < 2; ++i)
            if (obj == g_eng->history + layout::kTexObjectStride * i) idx = i;
        if (idx >= 0 && opws::SafeCopy(copy, obj, sizeof(copy)))
            st = inplace::ReadObj(copy);
        else
            idx = -1;
    }
    AcquireSRWLockShared(&g_lock);
    ID3D11Texture2D* const output = g_output;
    ID3D11ShaderResourceView* const srv = g_outputSrv;
    const uint32_t outW = g_featW, outH = g_featH;
    ReleaseSRWLockShared(&g_lock);
    const int armedIdx = g_tracker.armed();
    if (!srv || (armedIdx >= 0 && !armed)) {  // no view (or no node to tell): the engine's object, as in 0.9.0
        g_tracker.Invalidate();
        return obj;
    }
    switch (g_tracker.OnPost(idx, st, outW, outH)) {
        case inplace::Post::SubstituteArmed:
            armed->inPlace = true;  // the list has not been submitted yet
            break;
        case inplace::Post::SubstituteStale:
            if (!g_loggedStale)
                OPWS_LOG("Upscaler in-place output: a post chain without a TAA pass re-reads the last upscaler image "
                         "(logged once)");
            g_loggedStale = true;
            break;
        case inplace::Post::Mismatch:
            if (!g_loggedMismatch)
                OPWS_LOG("Upscaler in-place output: post chain got %p, expected history[%d] %p - copying this frame "
                         "(logged once)",
                         obj, armedIdx, static_cast<const void*>(g_eng->history + layout::kTexObjectStride * armedIdx));
            g_loggedMismatch = true;
            return obj;
        case inplace::Post::Keep:
            return obj;
    }
    inplace::BuildPostInput(g_postObj, copy, output, srv);
    return g_postObj;
}

void SaveState() {
    if (!g_saveState) return;
    std::thread([] {
        std::lock_guard<std::mutex> lock(g_saveMutex);
        const bool on = g_on.load();
        std::string mode;
        if (g_upscale)  // with Native AA only (no quality modes) the ini's Mode is kept
            for (const char* c = UpscalerModeName(static_cast<UpscalerMode>(g_mode.load())); *c; ++c)
                if (*c != ' ') mode += *c;
        std::string error;
        if (SaveUpscalerState(g_iniPath, on, g_upscale ? mode.c_str() : nullptr, &error))
            OPWS_LOG("Upscaler: saved to the ini for the next start: StartOn=%d%s%s", on ? 1 : 0,
                     g_upscale ? " Mode=" : "", mode.c_str());
        else
            OPWS_LOG("Upscaler: could not save the state to the ini - %s", error.c_str());
    }).detach();
}

void OnPrePresent(int64_t nowUs, bool togglePressed, bool modePressed) {
    const State st = g_state.load();
    if (st == State::Off) return;
    for (IUnknown* u : g_retired) u->Release();  // retired before the last Present: that list has run
    g_retired.clear();
    if (!g_firstUs) g_firstUs = nowUs;
    if (!g_deviceChanged && DeviceSwapped()) {
        g_deviceChanged = true;
        g_on = false;
        g_retryAtUs = 0;
        Fail("the game recreated its D3D11 device (the upscaler's objects belong to the old one) - off until the game "
             "restarts");
        ReleaseDeviceObjects();
        return;
    }
    if (st == State::Ready) {
        PollTimers();
        PollWatches();
    }
    if (modePressed) {
        if (st == State::Failed && !Retryable()) {
            OPWS_LOG("Upscaler: mode key ignored - upscaler unavailable (see above)");
            hud::Notify("Upscaler mode", "unavailable", g_modeKey);
        } else if (!g_upscale) {
            OPWS_LOG("Upscaler: quality modes unavailable (see the TAA hook lines at the log start) - Native AA only");
            hud::Notify("Upscaler mode", "Native AA only", g_modeKey);
        } else {
            g_mode = static_cast<int>(NextUpscalerMode(static_cast<UpscalerMode>(g_mode.load())));
            SaveState();
            hud::Notify("Upscaler mode", UpscalerModeName(static_cast<UpscalerMode>(g_mode.load())), g_modeKey);
            if (g_featW)
                LogMode(g_on && st == State::Ready ? "" : "(applies when the upscaler is on) ");
            else
                OPWS_LOG("Upscaler mode: %s (applies once the feature exists)",
                         UpscalerModeName(static_cast<UpscalerMode>(g_mode.load())));
        }
    }
    if (togglePressed && st == State::Ready && (g_fault || g_stalled)) {
        g_fault = false, g_stalled = false;
        g_misses = 0;
        g_on = true;
        g_resetNext = true;
        SaveState();
        OPWS_LOG("Upscaler: trying again");
        hud::Notify("Upscaler", "ON", g_toggleKey);
    } else if (togglePressed && st == State::Ready) {
        const bool on = !g_on.load();
        g_on = on;
        if (on) g_resetNext = true;
        SaveState();
        OPWS_LOG("Upscaler: %s", on ? "ON (OptiScaler's overlay, Insert, shows which upscaler runs)"
                                    : "off - the game's TAA");
        hud::Notify("Upscaler", on ? "ON" : "OFF", g_toggleKey);
    } else if (togglePressed && !(st == State::Failed && Retryable())) {
        OPWS_LOG("Upscaler: toggle ignored - %s", st == State::Waiting
                                                      ? "the feature is created a few seconds after start"
                                                      : "upscaler unavailable (see above)");
        hud::Notify("Upscaler", st == State::Waiting ? "starting" : "unavailable", g_toggleKey);
    }
    if (st == State::Waiting && nowUs - g_firstUs >= kCreateDelayUs && *g_eng->device && *g_eng->context) {
        uint32_t w = 0, h = 0;
        if (HistorySize(w, h)) CreateFeature(w, h);
    }
    // A creation that failed after the feature existed (a recreation, e.g. after a resolution change) is not final:
    // the toggle key tries again, and one automatic retry follows a failed recreation.
    if (st == State::Failed && Retryable() && *g_eng->device && *g_eng->context) {
        const bool automatic = g_retryAtUs && nowUs >= g_retryAtUs;
        uint32_t w = 0, h = 0;
        if ((togglePressed || automatic) && HistorySize(w, h)) {
            g_retryAtUs = 0;
            OPWS_LOG("Upscaler: creating the feature again (%s)", automatic ? "automatic retry" : "toggle key");
            const bool created = CreateFeature(w, h);
            if (togglePressed) hud::Notify("Upscaler", !created ? "error" : g_on ? "ON" : "OFF", g_toggleKey);
        } else if (togglePressed) {
            OPWS_LOG("Upscaler: toggle ignored - the game's TAA history is not available yet");
            hud::Notify("Upscaler", "not ready", g_toggleKey);
        }
    }
    // Nodes recorded this frame run after Present, so a frame that needs a recreate (it recorded none) normally sees
    // 0 here. A list the engine dropped would keep the count up forever: after ~2 s assume that and go on. The
    // release bumps the feature generation, so a node that still runs later only releases its references.
    if (st == State::Ready && g_needRecreate.load() && g_pending.load(std::memory_order_acquire) != 0 &&
        ++g_pendingWaits > kMaxPendingWaits) {
        OPWS_LOG("Upscaler: %d command-list node(s) never ran - recreating anyway", g_pending.load());
        g_pending = 0;
    }
    if (st == State::Ready && g_needRecreate.load() && g_pending.load(std::memory_order_acquire) == 0) {
        g_pendingWaits = 0;
        g_needRecreate = false;
        uint32_t w = 0, h = 0;
        if (HistorySize(w, h) && (w != g_featW || h != g_featH)) {
            OPWS_LOG("Upscaler: output size %ux%u -> %ux%u: recreating the feature (short pause)", g_featW, g_featH,
                     w, h);
            ReleaseFeature(*g_eng->context);
            g_retryAtUs = nowUs + kRetryDelayUs;  // armed before the creation so a failure says so; success clears it
            CreateFeature(w, h);
        }
    }
}

Stats TakeStats() {
    Stats s;
    AcquireSRWLockExclusive(&g_lock);
    s.available = g_handle != nullptr;
    s.halted = g_fault.load() || g_stalled.load();
    s.on = g_on.load() && s.available && !s.halted;
    s.mode = static_cast<UpscalerMode>(g_mode.load());
    s.renderW = g_lastRenderW, s.renderH = g_lastRenderH;
    s.outW = g_featW, s.outH = g_featH;
    s.frames = g_frames, s.skipped = g_skipped, s.lastSkip = g_lastSkip;
    s.gpuMs = g_gpuSamples ? g_gpuMsSum / static_cast<double>(g_gpuSamples) : 0.0;
    s.gpuSamples = g_gpuSamples;
    s.inPlaceAvailable = g_inPlace && g_outputSrv;
    s.inPlace = g_inPlaceFrames.exchange(0, std::memory_order_relaxed);
    s.copied = g_copiedFrames.exchange(0, std::memory_order_relaxed);
    s.seeds = g_seeds.exchange(0, std::memory_order_relaxed);
    g_frames = g_skipped = g_gpuSamples = 0;
    g_gpuMsSum = 0;
    g_lastSkip = UpscalerSkip::None;
    ReleaseSRWLockExclusive(&g_lock);
    return s;
}

HudInfo HudState() {
    HudInfo h;
    const State st = g_state.load();
    h.optiScaler = g_api.has_value();
    h.mode = static_cast<UpscalerMode>(g_mode.load());
    if (st == State::Waiting)
        h.state = "starting";
    else if (st == State::Ready)
        h.state = g_fault.load() || g_stalled.load() ? "error" : g_on.load() ? "ON" : "OFF";
    else if (st == State::Failed && Retryable())
        h.state = "error";  // a failed recreation: the automatic retry or the toggle key tries again
    return h;
}

}  // namespace opwsu::upscaler
