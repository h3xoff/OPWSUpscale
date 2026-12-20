#include "frame.h"

#include <d3d11.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <string>
#include <vector>

#include "engine.h"
#include "cpuprof.h"
#include "cpusave.h"
#include "enginestats.h"
#include "envpass.h"
#include "expab.h"
#include "experiments.h"
#include "log.h"
#include "nearcode.h"
#include "pattern.h"
#include "upscaler.h"
#include "gpuqueue.h"
#include "hud.h"
#include "memory.h"
#include "mipbias.h"
#include "passtimers.h"
#include "pinned.h"
#include "sigcache.h"
#include "signatures.h"
#include "validate.h"

namespace opwsu::frame {

namespace {

using PrePresentFn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using ControllerFn = void (*)();
using EndNodeFn = uintptr_t (*)(void*);
using TaaFn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using WaitFn = DWORD(WINAPI*)(HANDLE, DWORD);
using SubmitFn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using CompositeFn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
using UploadFn = uintptr_t (*)(uintptr_t, uintptr_t, const void*, uint32_t);
using RebuildFn = void (*)(void*);
// Scene passes used as timing points: all called from FUN_1401AD560, whose outgoing-argument area holds at least
// 8 slots, so forwarding 8 integer arguments is safe whatever each one really takes (none takes floats in xmm0-3).
using PassFn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t, uintptr_t);

EngineRefs g_eng;  // static .data addresses, resolved by signature
Config g_cfg;
HMODULE g_self = nullptr;
std::wstring g_dataDir;
NearPage g_near;

PrePresentFn g_origPrePresent = nullptr;
ControllerFn g_origController = nullptr;
EndNodeFn g_origEndNode = nullptr;
TaaFn g_origTaa = nullptr;
WaitFn g_origWait = nullptr;
SubmitFn g_origSubmit = nullptr;
CompositeFn g_origComposite = nullptr;
UploadFn g_origCellLineUpload = nullptr;
RebuildFn g_origRebuild = nullptr;
PassFn g_origPass[4] = {};
PassFn g_origPostInput = nullptr;  // 0.10.0 upscaler in-place output: the post-chain call (wrapped first, see
                                   // InstallPostInput)
PassFn g_origEnvPass = nullptr;    // 0.11.0: 0x1AEF2C -> FUN_1401B06B0 (or the detail probe's stub in front of it)
PassFn g_origPrepass = nullptr;    // 0.11.0: 0x1AEEE0 -> FUN_1401B0150 (idem)
std::vector<uint32_t> g_probedSites;  // detail-probe sites redirected by InstallDetailProbes (install time only)

std::atomic<float> g_scaleOverride{0.f};  // 0 = the game's own scale
// The game's scale before an A/B test, written back once when the test ends: with dynamic resolution on, the
// controller only steps the scale from its current value and would otherwise stay at the test scale.
std::atomic<float> g_savedScale{1.f};
std::atomic<bool> g_restorePending{false};
std::atomic<DWORD> g_renderTid{0};
std::atomic<bool> g_timersOn{false};
std::atomic<DWORD> g_rhiTid{0};

// Render-thread state; g_lock guards what the log thread reads.
SRWLOCK g_lock = SRWLOCK_INIT;
PerfWindow g_window;
ScaleAB* g_ab = nullptr;
int64_t g_lastUs = 0;
bool g_abKeyDown = false;
// Phase 6a.1: experiment A/B (ExperimentABKey) and quick off/on comparison (ExperimentToggleKey) of the
// [Experiments] switches.
ExperimentAB* g_expAb = nullptr;
bool g_expAbKeyDown = false;
bool g_expToggleKeyDown = false;
bool g_expBypass = false;  // ExperimentToggleKey: the game's values instead of the ini's
bool g_cpuKeyDown = false;
bool g_cpuBypass = false;  // [CPU] ToggleKey: the game's own waits
std::atomic<bool> g_cpuBypassShared{false};
bool g_cpuSaveGpu = false, g_cpuSaveAsset = false;  // installed
std::atomic<bool> g_expBypassShared{false};  // the same, for the log thread
uint32_t g_expAbKey = 0, g_expToggleKey = 0;  // 0 = not available
bool g_validateKeyDown = false;
bool g_upscalerKeyDown = false;
bool g_upscalerModeKeyDown = false;
// What the TAA hook serves (set once at install, before the game's threads run).
bool g_validationOn = false;
bool g_upscalerEnabled = false;
bool g_upscaleOn = false;  // Phase 4 hooks installed
bool g_outlineOn = false;  // Phase 5 hooks installed
bool g_mipBiasOn = false;
bool g_taaGateOn = false;
bool g_postInputOn = false;    // 0.10.0 upscaler in-place output: post-chain hook installed
bool g_inPlaceLogged = true;   // its live switch as last logged (render thread)
bool g_experimentsOn = false;  // Phase 6a
bool g_cpuOn = false;          // Phase 7a CPU timelines (install time)
bool g_engineStatsOn = false;
bool g_envPassOn = false;      // 0.11.0 environment-pass wrapper installed
bool g_gqOn = false;             // 0.10.0 GPU queue installed (list submit hook present)
bool g_gqGateOn = false;         // ... with its readback gate
uint32_t g_gqKey = 0;            // 0 = no key (or equal to another of the mod's keys)
bool g_gqKeyDown = false;
bool g_passReport = false;       // the per-pass GPU report is on (PerfLog=1 and PassTimers=1)
bool g_statsReport = false;      // ... with detail timing points (PassDetail=1): the only lines PipelineStats feeds
bool g_loggedStatsOff = false;  // (startup and log thread only)
bool g_hudOn = false;            // 1.0.0 HUD ([HUD] Enabled=1 and the swap chain found)
bool g_hudKeyDown = false;
bool g_sceneRan = false;       // the scene recorder ran since the last composite (render thread)
std::atomic<DWORD> g_ctrlTid{0};

// Live settings: written by the log thread (ini re-read), copied once per frame by the render thread.
SRWLOCK g_liveLock = SRWLOCK_INIT;
LiveSettings g_liveShared;
LiveSettings g_live;  // render/recording thread copy

// Phase 4 state. Recording thread = render thread (the TAA hook and Present run on the same thread), so plain
// variables: the controller hook, the TAA hook, the composite hook and the pre-Present hook never run concurrently.
bool g_modeForcing = false;      // the upscaler mode's scale is being forced
float g_modeSaved = 1.f;         // the game's scale when forcing began (written back if dynres is on)
bool g_viewBOverridden = false;  // view B's scale set to 1.0 for the post chain of this scene
float g_savedViewBScale = 1.f;
bool g_sceneUpscaled = false;    // the last scene's LDR holds the full-resolution upscaler image (sticky across the
                                 // frames where the engine skips the scene and composites the old LDR again)
void* g_sceneLdr = nullptr;      // LDR resource of that scene (a resize reallocates it: then not ours anymore)
bool g_loggedViewBRestore = false;
uint64_t g_frameCount = 0;
bool g_sceneForced = false;    // this scene renders at the upscaler mode's scale (not the A/B test's, not the game's)
float g_outlineKey = -1.f;     // CellLine constants last forced for (scale * thinning factor); -1 = engine values
bool g_loggedGate = false;
// Render-thread timings (FUN_140456560 runs wait -> pre-Present -> Present -> submit on the render thread).
int64_t g_waitUs = 0;           // this frame's wait for the RHI Thread
int64_t g_presentStartUs = 0;   // pre-Present hook return
int64_t g_lastPresentUs = 0;    // Present + read-back of the previous frame (measured after its sample was taken)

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

bool GameHasFocus() {
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    return pid == GetCurrentProcessId();
}

// True once per press of `vk` while the game window has focus.
bool KeyPressed(uint32_t vk, bool& wasDown) {
    if (!vk) return false;
    const bool down = (GetAsyncKeyState(static_cast<int>(vk)) & 0x8000) != 0 && GameHasFocus();
    const bool pressed = down && !wasDown;
    wasDown = down;
    return pressed;
}

float* ViewBScale() { return reinterpret_cast<float*>(const_cast<uint8_t*>(g_eng.viewB) + layout::kViewScale); }

// View B's scale must be the engine's again before the next scene: FUN_1401B46F0 copies it into the previous-scale
// field that the volumetric fog reprojects with.
void RestoreViewB() {
    if (!g_viewBOverridden) return;
    *ViewBScale() = g_savedViewBScale;
    g_viewBOverridden = false;
}

// The LDR target's D3D11 resource (not referenced): identifies the texture the last scene's tonemap wrote.
void* LdrResource() {
    void *obj = nullptr, *res = nullptr;
    if (opws::SafeCopy(&obj, g_eng.ldr, sizeof(obj)) && obj)
        opws::SafeCopy(&res, static_cast<const uint8_t*>(obj) + layout::kTexResource, sizeof(res));
    return res;
}

// Halton phase count of the engine's jitter (code byte; only FUN_1401CFE80 executes it, on this thread, after the
// controller hook).
void SetJitterMask(uint8_t want) {
    uint8_t* const imm = g_eng.jitterMask + 2;
    const uint8_t cur = *imm;
    if (cur == want) return;
    opws::PatchBytes(imm, {want}, {cur});  // (it flushes the instruction cache)
}

void OnFrame() {
    const int64_t now = NowUs();
    mipbias::Close();  // the composite closes it; a frame without one must not keep the biased samplers
    mipbias::OnPrePresent();
    passtimers::OnPrePresent();
    AcquireSRWLockShared(&g_liveLock);
    g_live = g_liveShared;
    ReleaseSRWLockShared(&g_liveLock);
    passtimers::SetPipelineStats(g_live.pipelineStats && g_statsReport);
    if (g_postInputOn && g_live.upscalerInPlace != g_inPlaceLogged) {
        g_inPlaceLogged = g_live.upscalerInPlace;
        OPWS_LOG("Upscaler in-place output: %s",
                 g_inPlaceLogged ? "on (no per-frame copy)" : "off (copy into the TAA history)");
    }
    if (g_viewBOverridden) {  // the composite did not run this frame (should not happen)
        RestoreViewB();
        if (!g_loggedViewBRestore) OPWS_LOG("Upscaler: view scale restored before Present (composite not seen)");
        g_loggedViewBRestore = true;
    }
    if (!g_renderTid.load(std::memory_order_relaxed)) {
        g_renderTid = GetCurrentThreadId();
        OPWS_LOG("render thread (records the frame and calls Present): id %lu", GetCurrentThreadId());
    }
    const int64_t frameUs = g_lastUs ? now - g_lastUs : 0;
    g_lastUs = now;

    FrameSample s;
    s.frameUs = frameUs;
    s.gpuMinMs = *g_eng.gpuMinMs;
    s.gpuMaxMs = *g_eng.gpuMaxMs;
    s.rhiMs = *g_eng.rhiMs;
    s.scale = *g_eng.scale;
    s.waitMs = static_cast<float>(g_waitUs / 1000.0);
    s.presentMs = static_cast<float>(g_lastPresentUs / 1000.0);
    g_waitUs = 0;
    const bool pressed = KeyPressed(g_cfg.abKey, g_abKeyDown);
    const bool expPressed = KeyPressed(g_expAbKey, g_expAbKeyDown);
    const bool togglePressed = KeyPressed(g_expToggleKey, g_expToggleKeyDown);
    if ((g_cpuSaveGpu || g_cpuSaveAsset) && KeyPressed(g_cfg.cpuToggleKey, g_cpuKeyDown)) {
        if (g_ab->active() || g_expAb->active()) {  // it would change the render thread's waits mid-measurement
            OPWS_LOG("CPU savings: an A/B test is running - press %s after it ends",
                     KeyName(g_cfg.cpuToggleKey).c_str());
        } else {
            g_cpuBypass = !g_cpuBypass;
            g_cpuBypassShared.store(g_cpuBypass, std::memory_order_relaxed);
            OPWS_LOG("CPU savings %s (%s toggles)", g_cpuBypass ? "OFF: the game's own waits" : "ON",
                     KeyName(g_cfg.cpuToggleKey).c_str());
            hud::Notify("CPU savings", g_cpuBypass ? "OFF" : "ON", KeyName(g_cfg.cpuToggleKey));
        }
    }
    cpusave::SetEnabled(g_cpuSaveGpu && g_live.quietGpuWait && !g_cpuBypass,
                        g_cpuSaveAsset && g_live.assetYieldSleep && !g_cpuBypass);

    AcquireSRWLockExclusive(&g_lock);
    g_window.Add(s);
    if (togglePressed) {
        if (g_expAb->active()) {
            OPWS_LOG("experiments off/on: the experiment A/B is running - press %s after it ends",
                     KeyName(g_expToggleKey).c_str());
        } else {
            g_expBypass = !g_expBypass;
            g_expBypassShared.store(g_expBypass, std::memory_order_relaxed);
            OPWS_LOG("experiments %s (%s toggles)",
                     g_expBypass ? "OFF: the game's own values" : ("ON: " + DescribeExperiments(g_live)).c_str(),
                     KeyName(g_expToggleKey).c_str());
            hud::Notify("Experiments", g_expBypass ? "OFF" : "ON", KeyName(g_expToggleKey));
        }
    }
    if (expPressed) {
        if (g_expAb->active()) {
            g_expAb->Cancel();
            passtimers::SetTag(-1);
            OPWS_LOG("experiment A/B cancelled (key pressed again)");
            hud::Notify("Experiment A/B test", "cancelled", KeyName(g_expAbKey));
        } else if (g_expAb->busy()) {
            OPWS_LOG("experiment A/B: finished - its result is written at the next log line");
        } else if (g_ab->active()) {
            OPWS_LOG("experiment A/B: the scale A/B test is running - press %s after it ends",
                     KeyName(g_expAbKey).c_str());
        } else {
            auto variants = BuildExperimentVariants(g_live, &experiments::DropUnavailable);
            std::string names;
            for (size_t i = 1; i < variants.size(); ++i) names += (i > 1 ? ", " : "") + variants[i].name;
            passtimers::ResetTags();
            g_expAb->Start(std::move(variants), now);
            hud::Notify("Experiment A/B test", g_expAb->active() ? "started" : "nothing to test",
                        KeyName(g_expAbKey));
            if (!g_expAb->active())
                OPWS_LOG("experiment A/B: no [Experiments] switch can apply in this session (each one set or tried "
                         "is unavailable here, see the experiments lines at the log start) - nothing started");
            else
                OPWS_LOG("experiment A/B started: %d x (game values, then each of: %s), %d s per window (the first "
                         "second of each is not measured), about %.0f s. Keep the camera and the character still; do "
                         "not press other keys. %s again cancels.",
                         g_cfg.expAbCycles, names.c_str(), g_cfg.expAbWindowSec, g_expAb->TotalUs() / 1e6,
                         KeyName(g_expAbKey).c_str());
        }
    }
    const ExperimentAB::Step es = g_expAb->OnFrame(now, frameUs, s.scale);
    if (es.finished) {  // the GPU timings of every window are read back by now: keep them with the result
        g_expAb->AttachGpu(passtimers::TakeTags(g_expAb->windowsOfResult()));
        OPWS_LOG("experiment A/B finished - result at the next log line");
        hud::Notify("Experiment A/B test", "finished", KeyName(g_expAbKey));
    }
    if (pressed) {
        if (g_expAb->active()) {
            OPWS_LOG("scale A/B: the experiment A/B is running - press %s after it ends", KeyName(g_cfg.abKey).c_str());
        } else if (g_ab->active()) {
            g_ab->Cancel();
            OPWS_LOG("scale A/B test cancelled (key pressed again)");
            hud::Notify("Scale A/B test", "cancelled", KeyName(g_cfg.abKey));
        } else {
            g_savedScale.store(*g_eng.scale, std::memory_order_relaxed);
            g_ab->Start(now, *g_eng.targetFps);
            hud::Notify("Scale A/B test", "started", KeyName(g_cfg.abKey));
            OPWS_LOG("scale A/B test started: %d x (%d s at scale 1.00, then %d s at %.2f); keep the camera and the "
                     "character still. The image gets blurry in the B windows - that is expected.",
                     g_cfg.abCycles, g_cfg.abWindowSec, g_cfg.abWindowSec, g_cfg.abScale);
        }
    }
    const float next = g_ab->OnFrame(now, frameUs);
    if (next == 0.f && g_scaleOverride.load(std::memory_order_relaxed) > 0.f) {
        g_restorePending.store(true, std::memory_order_release);  // test finished or cancelled
        if (!pressed) hud::Notify("Scale A/B test", "finished", KeyName(g_cfg.abKey));
    }
    g_scaleOverride.store(next, std::memory_order_relaxed);
    ReleaseSRWLockExclusive(&g_lock);
    // the [Experiments] values the next scene uses: the A/B window's variant, else the game's (ExperimentToggleKey),
    // else the ini's
    passtimers::SetTag(es.tag);
    if (es.variant >= 0)
        CopyExperiments(g_live, g_expAb->VariantSettings(es.variant));
    else if (g_expBypass)
        CopyExperiments(g_live, GameExperiments());

    ++g_frameCount;
    if (g_validationOn) {
        const bool validatePressed = KeyPressed(g_cfg.validateKey, g_validateKeyDown);
        const bool wasRunning = validate::Running();
        validate::OnPrePresent(g_frameCount, now, validatePressed);
        if (validatePressed)
            hud::Notify("Validation", wasRunning ? "cancelled" : validate::Running() ? "started" : "unavailable",
                        KeyName(g_cfg.validateKey));
    }
    if (g_upscalerEnabled)
        upscaler::OnPrePresent(now, KeyPressed(g_cfg.upscalerToggleKey, g_upscalerKeyDown),
                          KeyPressed(g_cfg.upscalerModeKey, g_upscalerModeKeyDown));
    if (g_hudOn) {  // before the GPU queue: its end-of-frame queries then cover the HUD's copies too
        hud::FrameInput h;
        h.nowUs = now;
        h.showPressed = KeyPressed(g_cfg.hudShowKey, g_hudKeyDown);
        h.hasFocus = &GameHasFocus;
        h.live = &g_live;
        hud::OnFrame(h);
    }
    if (g_gqOn) {  // last: its "end of the previous list" queries come after the mod's own work of this frame
        gpuqueue::FrameInput in;
        in.mode = g_live.gqMode;
        in.maxFrameLatency = g_live.gqMaxFrameLatency;
        in.releaseAt = g_live.gqReleaseAt;
        in.maxRunwayMs = g_live.gqMaxRunwayMs;
        in.quietWait = g_live.quietGpuWait && !g_cpuBypass;
        in.togglePressed = KeyPressed(g_gqKey, g_gqKeyDown);
        in.abActive = g_ab->active() || g_expAb->active();
        passtimers::TakeTailMs(g_live.gqReleaseAt ? passtimers::kTaaStart : passtimers::kUpscalerEnd, &in.tailMs);
        gpuqueue::OnFrame(in);
        if (in.togglePressed && !in.abActive) {  // (the HUD shows it from the next frame on)
            const gpuqueue::HudInfo q = gpuqueue::HudState();
            hud::Notify("GPU queue", !q.usable ? "unavailable" : q.on ? "ON" : "OFF", KeyName(g_gqKey));
        }
    }
}

// The HUD's OPWSUpscale rows: each bound key whose feature is installed, with its state now (render thread; the
// developer tools appear only when their key is bound in the ini).
void OwnHudState(hud::OwnState* out) {
    const auto add = [out](uint32_t vk, const char* label, const char* state) {
        if (vk) out->entries.push_back({KeyName(vk), label, state});
    };
    if (g_upscalerEnabled) {
        const upscaler::HudInfo f = upscaler::HudState();
        const bool unavailable = std::strcmp(f.state, "unavailable") == 0;
        add(g_cfg.upscalerToggleKey, "Upscaler", f.state);
        add(g_cfg.upscalerModeKey, "Upscaler mode", unavailable ? f.state : UpscalerModeName(f.mode));
        out->optiScalerMenu = f.optiScaler;
    }
    if (g_gqOn) {
        const gpuqueue::HudInfo q = gpuqueue::HudState();
        add(g_gqKey, "GPU queue", !q.usable ? "unavailable" : q.on ? "ON" : "OFF");
    }
    if (g_cpuSaveGpu || g_cpuSaveAsset) add(g_cfg.cpuToggleKey, "CPU savings", g_cpuBypass ? "OFF" : "ON");
    add(g_expToggleKey, "Experiments", g_expBypass ? "OFF" : "ON");  // (keys are 0 when unavailable)
    add(g_expAbKey, "Experiment A/B test", g_expAb->active() ? "running" : "start");
    if (g_validationOn) add(g_cfg.validateKey, "Validation", validate::Running() ? "running" : "start");
    add(g_cfg.abKey, "Scale A/B test", g_ab->active() ? "running" : "start");
}

uintptr_t HookPrePresent(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    const uintptr_t r = g_origPrePresent(a, b, c, d);
    if (g_cpuOn) cpuprof::At(cpuprof::kRPrePresentEnd);
    OnFrame();
    if (g_cpuOn) cpuprof::At(cpuprof::kROnFrameEnd);
    g_presentStartUs = NowUs();
    return r;
}

CmdBuf* CurrentCmdBuf(uintptr_t recorderSlot) {
    void* rec = nullptr;
    CmdBuf* cb = nullptr;
    if (!recorderSlot || !opws::SafeCopy(&rec, reinterpret_cast<const void*>(recorderSlot), sizeof(rec)) || !rec ||
        !opws::SafeCopy(&cb, static_cast<const uint8_t*>(rec) + layout::kRecorderCmdBuf, sizeof(cb)))
        return nullptr;
    return cb;
}

// Replaces the TAA's DrawIndexed node: runs the original only when the upscaler has faulted (RHI Thread). Every other
// node the TAA recorded (targets, constants, unbinds) still runs, so the engine's state and caches are exactly as
// usual.
void TaaDrawGate(void* node) {
    if (upscaler::TaaDrawNeeded()) g_eng.drawIndexedExec(node);
}

// The nodes the TAA just recorded (from *link0): exactly one DrawIndexed of the full-screen triangle, directly
// followed by the SRV unbind. Anything else: leave the draw alone (logged once).
bool GateTaaDraw(void** link0) {
    NodeHeader* draw = nullptr;
    int draws = 0, walked = 0;
    for (auto* n = static_cast<NodeHeader*>(*link0); n && walked < 512; n = static_cast<NodeHeader*>(n->next), ++walked)
        if (n->fn == g_eng.drawIndexedExec) draw = n, ++draws;
    uint32_t start = 1, count = 0;
    bool ok = draws == 1 && draw->next && static_cast<NodeHeader*>(draw->next)->fn == g_eng.unbindExec;
    if (ok) {
        std::memcpy(&start, reinterpret_cast<const uint8_t*>(draw) + 0x10, 4);
        std::memcpy(&count, reinterpret_cast<const uint8_t*>(draw) + 0x14, 4);
        ok = start == 0 && count == *g_eng.taaIndexCount;
    }
    if (!ok) {
        if (!g_loggedGate)
            OPWS_LOG("Upscaler: the TAA recorded an unexpected node pattern (%d draws, %d nodes) - "
                     "its draw is not skipped",
                     draws, walked);
        g_loggedGate = true;
        return false;
    }
    draw->fn = &TaaDrawGate;
    return true;
}

// FUN_1401D0D70(?, &recorder, color, linear depth, velocity, previous velocity): records the TAA pass.
uintptr_t HookTaa(uintptr_t a, uintptr_t recorderSlot, uintptr_t color, uintptr_t linearDepth, uintptr_t velocity,
                  uintptr_t prevVelocity) {
    uint16_t resets = 0;  // TAA reset flags (jitter block +0x28/+0x29): the pass clears them, so read them first
    opws::SafeCopy(&resets, g_eng.jitter + layout::kJitReset, sizeof(resets));
    mipbias::Close();  // the TAA and everything after it sample with the engine's own samplers
    passtimers::Mark(passtimers::kTaaStart);
    if (g_gqOn) gpuqueue::OnTaa(CurrentCmdBuf(recorderSlot), gpuqueue::kBeforeTaa);  // ReleaseAt=1 (not walked below)
    uint8_t idxBefore = 0;  // the TAA flips the history index and reads history[idxBefore]
    if (g_postInputOn) opws::SafeCopy(&idxBefore, g_eng.historyIdx, sizeof(idxBefore));
    CmdBuf* const cb = CurrentCmdBuf(recorderSlot);
    void** const link0 = cb ? cb->tailLink : nullptr;
    const uintptr_t r = g_origTaa(a, recorderSlot, color, linearDepth, velocity, prevVelocity);
    passtimers::Mark(passtimers::kTaaEnd);
    auto* const rec = reinterpret_cast<void*>(recorderSlot);
    if (g_validationOn) validate::OnTaa(rec, reinterpret_cast<void*>(color), reinterpret_cast<void*>(velocity), resets);
    const bool upscalerFrame = g_upscalerEnabled && upscaler::OnTaa(rec, reinterpret_cast<void*>(color),
                                                                     reinterpret_cast<void*>(velocity), resets);
    // (the validation copies the TAA's inputs, not its output: it is unaffected by the gate)
    const bool sameList = link0 && CurrentCmdBuf(recorderSlot) == cb;
    if (upscalerFrame && g_taaGateOn && g_live.skipGameTaa && sameList && GateTaaDraw(link0)) upscaler::MarkTaaGated();
    if (g_postInputOn)  // after the gate: a copy it may put before the TAA's nodes is not one of them
        upscaler::InPlaceAfterTaa(CurrentCmdBuf(recorderSlot), sameList ? link0 : nullptr, idxBefore,
                                  g_live.upscalerInPlace);
    passtimers::Mark(passtimers::kUpscalerEnd);
    if (g_gqOn) gpuqueue::OnTaa(CurrentCmdBuf(recorderSlot), gpuqueue::kAfterTaa);  // ReleaseAt=0
    if (upscalerFrame && g_upscaleOn) {
        // history[idx] will hold the upscaler's full-resolution image: the rest of this scene (exposure, bloom,
        // tonemap, screen filter) derives its render-rectangle math at record time from view B's scale, so present 1.0.
        float* const vs = ViewBScale();
        if (*vs != 1.f && !g_viewBOverridden) {
            g_savedViewBScale = *vs;
            *vs = 1.f;
            g_viewBOverridden = true;
        }
        g_sceneUpscaled = true;
        g_sceneLdr = LdrResource();
    }
    return r;
}

DWORD WINAPI HookWait(HANDLE h, DWORD ms) {
    if (g_cpuOn) cpuprof::At(cpuprof::kRWaitStart);
    const int64_t t0 = NowUs();
    const DWORD r = g_origWait(h, ms);
    g_waitUs += NowUs() - t0;
    if (g_cpuOn) cpuprof::At(cpuprof::kRWaitEnd);
    return r;
}

uintptr_t HookSubmit(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    if (g_cpuOn) cpuprof::At(cpuprof::kRQueueWait);
    if (g_gqOn) gpuqueue::BeforeSubmit();  // the GPU queue's pacing wait (RHI Thread idle)
    if (g_presentStartUs) {  // includes that wait, as it included the engine's readback wait it replaces
        g_lastPresentUs = NowUs() - g_presentStartUs;
        g_presentStartUs = 0;
    }
    if (g_cpuOn) cpuprof::At(cpuprof::kRSubmitStart);
    const uintptr_t r = g_origSubmit(a, b, c, d);
    if (g_gqOn) gpuqueue::AfterSubmit();
    if (g_cpuOn) cpuprof::At(cpuprof::kRSubmitEnd);
    return r;
}

// 0x4568B8: the engine's GPU-timer readback decision, replaced by the GPU queue's gate. It is also the CPU timeline's
// "render: readback" stamp of that site (its call probe is not installed there).
bool HookReadbackGate(void* unused, void** query, void* data, uint32_t size) {
    if (g_cpuOn) cpuprof::At(cpuprof::kRReadbackStart);
    return gpuqueue::Gate(unused, query, data, size);
}

// After the game's dynamic-resolution controller, before the jitter/render-size update (FUN_1401CFE80) of the same
// scene. Priority: the A/B test, then the upscaler mode, then the game's own scale. Restores write the game's scale
// back once, and only with dynamic resolution on (off, the controller writes 1.0 itself).
void HookController() {
    if (g_cpuOn) cpuprof::At(cpuprof::kRSceneStart);  // before the controller: it is part of the scene
    g_origController();
    g_ctrlTid.store(GetCurrentThreadId(), std::memory_order_relaxed);
    g_sceneRan = true;
    if (g_hudOn) hud::SceneRendered();  // the first 3D scene starts the HUD's startup panel
    if (g_postInputOn) upscaler::InPlaceSceneStart();
    if (g_experimentsOn) experiments::Restore();  // before the engine's environment apply reads them
    if (g_envPassOn) envpass::SceneStart(g_live.geometryStats && g_cfg.perfLog);
    g_sceneUpscaled = false;  // a new scene: its LDR is render-size until the TAA hook records the upscaler
    const float ab = g_scaleOverride.load(std::memory_order_relaxed);
    const float mode =
        g_upscaleOn && *g_eng.aaMode == 2 && *g_eng.taaSkip == 0 ? upscaler::ForcedScale() : 0.f;
    if (ab > 0.f) {
        *g_eng.scale = ab;
    } else if (mode > 0.f) {
        const bool abPending = g_restorePending.exchange(false, std::memory_order_acquire);
        if (!g_modeForcing) {
            g_modeSaved = abPending ? g_savedScale.load(std::memory_order_relaxed) : *g_eng.scale;
            g_modeForcing = true;
        }
        *g_eng.scale = mode;
    } else if (g_modeForcing) {
        g_modeForcing = false;
        g_restorePending.store(false, std::memory_order_relaxed);
        if (*g_eng.dynresEnabled) *g_eng.scale = g_modeSaved;
    } else if (g_restorePending.exchange(false, std::memory_order_acquire) && *g_eng.dynresEnabled) {
        *g_eng.scale = g_savedScale.load(std::memory_order_relaxed);
    }
    if (g_upscaleOn) SetJitterMask(mode > 0.f ? JitterMaskForScale(*g_eng.scale) : 7);

    passtimers::Mark(passtimers::kSceneStart);
    g_sceneForced = ab <= 0.f && mode > 0.f;
    // CellLine outlines: their constants are uploaded only when dirty; a change of what the mod substitutes must
    // force one (the engine's own test sees only its scale, not the thinning or the switch)
    if (g_outlineOn) {
        const float key = g_sceneForced && g_live.outlineFix
                              ? *g_eng.scale * OutlineThicknessFactor(*g_eng.scale, g_live.outlineThinning) + 2.f
                              : -1.f;
        if (key != g_outlineKey) {
            *g_eng.cellLineDirty = 1;
            g_outlineKey = key;
        }
    }
    if (g_mipBiasOn && g_sceneForced && g_live.mipBias) mipbias::Open(MipBiasFor(*g_eng.scale, g_live.mipBiasOffset));
}

// CellLine (screen-space outline) constant upload, recording thread. In a forced-scale scene the image is shown at the
// output size, so the outline must look as it does there: the TAA thickness multiplier the engine derives from the
// render size becomes the one for the output size, and the dot shrinks by the thinning factor. The engine's own copy
// stays untouched (the data is copied into the command list here).
uintptr_t HookCellLineUpload(uintptr_t cbObj, uintptr_t recorderSlot, const void* src, uint32_t size) {
    if (!g_sceneForced || !g_live.outlineFix || size != layout::kCellLineSize || !src)
        return g_origCellLineUpload(cbObj, recorderSlot, src, size);
    alignas(16) uint8_t buf[layout::kCellLineSize];
    std::memcpy(buf, src, sizeof(buf));
    float mul = 1.f, ts[2];
    std::memcpy(&mul, buf + layout::kCellLineTaaMul, 4);
    std::memcpy(ts, buf + layout::kCellLineThickness, 8);
    if (mul != 1.f) mul = CellLineTaaMultiplier(g_eng.fullSize[0], g_eng.fullSize[1]);  // 1.0: TAA off, engine value
    const float k = OutlineThicknessFactor(*g_eng.scale, g_live.outlineThinning);
    ts[0] *= k, ts[1] *= k;
    std::memcpy(buf + layout::kCellLineTaaMul, &mul, 4);
    std::memcpy(buf + layout::kCellLineThickness, ts, 8);
    return g_origCellLineUpload(cbObj, recorderSlot, buf, size);
}

// The options menu's sampler rebuild (FUN_1404876F0, reached by a tail jump).
void HookRebuild(void* bank) {
    mipbias::BeforeRebuild();
    g_origRebuild(bank);
    mipbias::AfterRebuild();
}

template <int I, int Mark, bool After>
uintptr_t HookPass(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g,
                   uintptr_t h) {
    if (!After) passtimers::Mark(Mark);
    const uintptr_t r = g_origPass[I](a, b, c, d, e, f, g, h);
    if (After) passtimers::Mark(Mark);
    return r;
}

// 0x1AFD13: the post chain FUN_1401DFC20(.., &recorder, .., history[idx]) (AA mode 2), r9 = the TAA's output
// object. Gets the upscaler output instead when the upscaler wrote it this frame (upscaler::PostInput).
uintptr_t HookPostInput(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g,
                        uintptr_t h) {
    const auto in = reinterpret_cast<uintptr_t>(upscaler::PostInput(reinterpret_cast<const void*>(d)));
    return g_origPostInput(a, b, c, in, e, f, g, h);
}

// 0.11.0, 0x1AEF2C: FUN_1401B06B0(&recorder) - G-buffer environment (b5) + characters (b7). Before the call:
// StateSort, the census, DirectDraw's byte; after it: the command walk; the scope's end gives the byte back.
uintptr_t HookEnvPass(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g,
                      uintptr_t h) {
    if (GetCurrentThreadId() != g_ctrlTid.load(std::memory_order_relaxed)) return g_origEnvPass(a, b, c, d, e, f, g, h);
    envpass::EnvScope scope(CurrentCmdBuf(a), g_live);
    const uintptr_t r = g_origEnvPass(a, b, c, d, e, f, g, h);
    scope.Done(CurrentCmdBuf(a));
    return r;
}

// 0.11.0, 0x1AEEE0: FUN_1401B0150(&recorder) - the depth prepass (GeometryStats: the draws it issued).
uintptr_t HookPrepass(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d, uintptr_t e, uintptr_t f, uintptr_t g,
                      uintptr_t h) {
    if (GetCurrentThreadId() != g_ctrlTid.load(std::memory_order_relaxed) || !envpass::PrepassSampled())
        return g_origPrepass(a, b, c, d, e, f, g, h);
    CmdBuf* const cb = CurrentCmdBuf(a);
    void** const link0 = cb ? cb->tailLink : nullptr;
    const uintptr_t r = g_origPrepass(a, b, c, d, e, f, g, h);
    if (link0 && CurrentCmdBuf(a) == cb) envpass::AfterPrepass(link0);
    return r;
}

// FUN_1401B0F50 -> composite FUN_1401D0780: LDR -> main colour target. When the LDR holds the full-resolution upscaler
// image, the composite must take its 1:1 path: it tests 1.0 > scale at record time, so present 1.0 for the call.
// Its tail then advances the TAA's previous scale to 1.0, which is right: history now holds a full-res image.
uintptr_t HookComposite(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    if (g_sceneRan && g_engineStatsOn) enginestats::OnScene(experiments::ShadowDistanceInUse());
    g_sceneRan = false;
    RestoreViewB();
    mipbias::Close();  // a scene that returned before its TAA
    passtimers::Mark(passtimers::kCompositeStart);
    float* const s = g_eng.compositeScale;
    uintptr_t r;
    if (!g_sceneUpscaled || *g_eng.aaMode != 2 || *s >= 1.f || LdrResource() != g_sceneLdr) {
        r = g_origComposite(a, b, c, d);
    } else {
        const float saved = *s;
        *s = 1.f;
        r = g_origComposite(a, b, c, d);
        *s = saved;
    }
    passtimers::Mark(passtimers::kCompositeEnd);
    return r;
}

uintptr_t HookEndNode(void* node) {
    if (!g_rhiTid.load(std::memory_order_relaxed)) {
        g_rhiTid = GetCurrentThreadId();
        OPWS_LOG("RHI Thread (executes the command list on the D3D11 immediate context): id %lu",
                 GetCurrentThreadId());
    }
    passtimers::OnListEnd();
    return g_origEndNode(node);
}

template <typename T>
bool Sig(const opws::ImageInfo& img, const char* name, T* out) {
    const auto r = sigcache::Get(img, name);
    if (!r.ok()) {
        OPWS_LOG("signature %s: %s - not installed", name, r.matches ? "ambiguous" : "not found");
        return false;
    }
    *out = reinterpret_cast<T>(r.address);
    return true;
}

bool Matches(const uint8_t* p, std::initializer_list<uint8_t> bytes) {
    return std::memcmp(p, bytes.begin(), bytes.size()) == 0;
}

// Scene data of the TAA pass (validation and the upscaler); missing ones leave both unavailable, nothing else.
bool ResolveSceneData(const opws::ImageInfo& img) {
    return Sig(img, "view.a", &g_eng.viewA) && Sig(img, "view.b", &g_eng.viewB) &&
           Sig(img, "taa.jitter", &g_eng.jitter) && Sig(img, "taa.depth", &g_eng.depthTex) &&
           Sig(img, "taa.aa_mode", &g_eng.aaMode) && Sig(img, "taa.half_gate", &g_eng.taaSkip) &&
           Sig(img, "cmd.grow", &g_eng.grow) && Sig(img, "taa.history", &g_eng.history) &&
           Sig(img, "taa.history_idx", &g_eng.historyIdx);
}

// Timing points: the wait (call [rip+X] to WaitForSingleObject, redirected through a pointer slot of the near page)
// and the submit call. Optional: without them the wait/Present columns stay 0.
void InstallTimers(const opws::ImageInfo& img) {
    uint8_t *waitCall = nullptr, *submitCall = nullptr;
    if (!Sig(img, "rhi.wait_call", &waitCall) || !Sig(img, "rhi.submit_call", &submitCall)) return;
    uint8_t* const iatSlot = Rel32Target(waitCall, 2, 6);
    uint8_t* const submit = Rel32Target(submitCall, 1, 5);
    const auto* waitApi = reinterpret_cast<const void*>(&WaitForSingleObject);
    void* current = nullptr;
    std::memcpy(&current, iatSlot, sizeof(current));
    if (!Matches(waitCall, {0xFF, 0x15}) || !Matches(submitCall, {0xE8}) || !current) {
        OPWS_LOG("frame timers: unexpected instruction bytes - not installed");
        return;
    }
    if (current != waitApi)
        OPWS_LOG("frame timers: the wait goes to %p, not kernel32 WaitForSingleObject %p (another hook) - chained",
                 current, waitApi);
    g_origWait = reinterpret_cast<WaitFn>(current);
    g_origSubmit = reinterpret_cast<SubmitFn>(submit);
    uint8_t* const slot = g_near.AddPointer(reinterpret_cast<const void*>(&HookWait));
    uint8_t* const jSubmit = g_near.AddJump(reinterpret_cast<const void*>(&HookSubmit));
    if (!slot || !jSubmit || !RedirectRel32(waitCall, 2, 6, iatSlot, slot)) {
        OPWS_LOG("frame timers: cannot patch - not installed");
        return;
    }
    if (!RedirectRel32(submitCall, 1, 5, submit, jSubmit)) {
        RedirectRel32(waitCall, 2, 6, slot, iatSlot);
        OPWS_LOG("frame timers: cannot patch - not installed");
        return;
    }
    g_timersOn = true;
    OPWS_LOG("frame timers installed: RHI wait %p, list submit %p", static_cast<void*>(waitCall),
             static_cast<void*>(submitCall));
}

// Phase 4 hooks: the composite call and the data the scale overrides need. Missing ones: Native AA only.
bool InstallUpscaleHooks(const opws::ImageInfo& img) {
    if (!Sig(img, "composite.call", &g_eng.compositeCall) || !Sig(img, "composite.scale", &g_eng.compositeScale) ||
        !Sig(img, "post.ldr", &g_eng.ldr) || !Sig(img, "taa.jitter_mask", &g_eng.jitterMask))
        return false;
    uint8_t* const thunk = Rel32Target(g_eng.compositeCall, 1, 5);
    if (!Matches(g_eng.compositeCall, {0xE8}) || !Matches(thunk, {0x48, 0x8D, 0x15}) || thunk[7] != 0xE9 ||
        !Matches(g_eng.jitterMask, {0x83, 0xE3, 0x07})) {
        OPWS_LOG("Upscaler modes: unexpected composite/jitter bytes - Native AA only");
        return false;
    }
    uint8_t* const j = g_near.AddJump(reinterpret_cast<const void*>(&HookComposite));
    g_origComposite = reinterpret_cast<CompositeFn>(thunk);
    if (!j || !RedirectRel32(g_eng.compositeCall, 1, 5, thunk, j)) {
        OPWS_LOG("Upscaler modes: cannot patch the composite call - Native AA only");
        return false;
    }
    return true;
}

// Redirects the E8/E9 rel32 at `site` (expected opcode `op`) to `hook`; `orig` receives the original target.
template <typename Fn>
bool RedirectCall(uint8_t* site, uint8_t op, const void* hook, Fn* orig) {
    if (!site || site[0] != op) return false;
    uint8_t* const target = Rel32Target(site, 1, 5);
    uint8_t* const j = g_near.AddJump(hook);
    if (!j) return false;
    *orig = reinterpret_cast<Fn>(target);
    return RedirectRel32(site, 1, 5, target, j);
}

// Phase 6a call probes (render thread only; other threads pass straight through).
void ProbeMark(uint32_t code) {
    const int first = static_cast<int>(code & 0xFF), repeats = static_cast<int>(code >> 8);
    if (repeats > 1)
        passtimers::MarkRepeat(first, repeats);
    else
        passtimers::Mark(first);
}

void ProbeExperiments(uint32_t) {
    if (GetCurrentThreadId() == g_ctrlTid.load(std::memory_order_relaxed)) experiments::Apply(g_live);
}

void ProbeShadowRestore(uint32_t) {
    if (GetCurrentThreadId() == g_ctrlTid.load(std::memory_order_relaxed)) experiments::AfterLightingConstants();
}

// Instance LOD element buffer map/unmap (FUN_1401C0D40, render thread). Four register arguments forwarded as-is.
using InstMapFn = void* (*)(void*, void*, void*, void*);
using InstUnmapFn = void (*)(void*, void*, void*, void*);
InstMapFn g_origInstMap = nullptr;
InstUnmapFn g_origInstUnmap = nullptr;

void* HookInstMap(void* buf, void* cmd, void* a3, void* a4) {
    void* const p = g_origInstMap(buf, cmd, a3, a4);
    if (GetCurrentThreadId() == g_ctrlTid.load(std::memory_order_relaxed)) experiments::InstanceLodMapped(buf, p);
    return p;
}

void HookInstUnmap(void* buf, void* cmd, void* a3, void* a4) {
    if (GetCurrentThreadId() == g_ctrlTid.load(std::memory_order_relaxed)) experiments::InstanceLodUnmapping(buf);
    g_origInstUnmap(buf, cmd, a3, a4);
}

// Phase 7a CPU timeline probes (any thread: cpuprof keeps one owner per line).
void ProbeCpu(uint32_t code) {
    if (code >= pinned::kYieldPass)
        cpuprof::CountYield(static_cast<cpuprof::Yield>(code - pinned::kYieldPass));
    else
        cpuprof::At(static_cast<cpuprof::Stamp>(code));
}

void SceneTaskEnd() { cpuprof::At(cpuprof::kRSceneEnd); }

using MainWaitFn = uintptr_t (*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t);
MainWaitFn g_origMainWait = nullptr;
uintptr_t HookMainWait(uintptr_t a, uintptr_t b, uintptr_t c, uintptr_t d) {
    cpuprof::At(cpuprof::kMWaitStart);
    const uintptr_t r = g_origMainWait(a, b, c, d);
    cpuprof::At(cpuprof::kMLimiterStart);
    return r;
}

// Redirects the pinned call `site` -> `callee` through a probe stub calling probe(code).
bool AddProbe(const opws::ImageInfo& img, uint32_t site, uint32_t callee, NearPage::ProbeFn probe, uint32_t code) {
    if (!pinned::CallMatches(img, site, callee)) return false;
    uint8_t* const target = img.base + callee;
    uint8_t* const stub = g_near.AddProbe(target, probe, code);
    return stub && RedirectRel32(img.base + site, 1, 5, target, stub);
}

// PipelineStats=1 with nothing to report it in: say so once (at startup, or when an ini reload turns it on).
void NoteStatsOff(bool pipelineStats) {
    if (!pipelineStats || g_statsReport || g_loggedStatsOff) return;
    g_loggedStatsOff = true;
    OPWS_LOG("PipelineStats=1 ignored: the statistics are logged with the pass detail lines (needs PerfLog=1, "
             "PassTimers=1 and PassDetail=1)");
}

// Detail timing points inside the passes (pinned to the supported build; each checked before use).
void InstallDetailProbes(const opws::ImageInfo& img) {
    if (img.timeDateStamp != pinned::kBuildTimestamp) {
        OPWS_LOG("GPU pass detail: not the supported game build - off (the per-pass totals still work)");
        return;
    }
    struct Known {
        const char* label;
        int pass, repeats, id;
    };
    std::vector<Known> labels;
    int ok = 0, total = 0;
    std::string missing;
    for (const auto& p : pinned::DetailProbes()) {
        ++total;
        int id = -1;
        for (const auto& k : labels)
            if (std::strcmp(k.label, p.label) == 0 && k.pass == p.pass && k.repeats == p.repeats) id = k.id;
        if (id < 0) {
            id = passtimers::AddLabel(p.label, p.pass, p.repeats);
            if (id >= 0) labels.push_back({p.label, p.pass, p.repeats, id});
        }
        const uint32_t code = static_cast<uint32_t>(id) | static_cast<uint32_t>(p.repeats) << 8;
        if (id >= 0 && id < 256 && AddProbe(img, p.site, p.callee, &ProbeMark, code)) {
            ++ok;
            g_probedSites.push_back(p.site);
        } else {
            missing += std::string(missing.empty() ? "" : ", ") + p.label;
        }
    }
    OPWS_LOG("GPU pass detail: %d/%d timing points installed%s%s", ok, total, missing.empty() ? "" : " - missing: ",
             missing.c_str());
    g_statsReport = g_passReport && ok > 0;
}

// Live A/B switches and engine counters (Phase 6a).
// Phase 6b (each part optional, all pinned and checked): the shadow distance restore before the fog, and the LOD
// distance scale (CPU node cave + GPU instance thresholds).
void InstallPhase6b(const opws::ImageInfo& img) {
    const auto& r = pinned::kShadowRestoreSite;
    if (AddProbe(img, r.site, r.callee, &ProbeShadowRestore, 0))
        experiments::EnableShadowRestore();
    else
        OPWS_LOG("experiments: unexpected bytes at the shadow distance restore point - ShadowDistance off");

    bool cpu = false;
    uint8_t* const ctx = img.base + pinned::kLodContextRva;
    uint8_t* const site = img.base + pinned::kLodCaveSite;
    if (std::memcmp(ctx, pinned::kLodContext, sizeof(pinned::kLodContext)) == 0) {
        uint8_t* const at = g_near.NextAddress();
        const auto code = DistanceScaleCave(at, site + 9, experiments::LodScaleConstant());
        if (!code.empty() && g_near.AddCode(code) == at) {
            const int64_t d = reinterpret_cast<intptr_t>(at) - reinterpret_cast<intptr_t>(site + 5);
            std::vector<uint8_t> jmp = {0xE9, 0, 0, 0, 0, 0x0F, 0x1F, 0x40, 0x00};  // jmp cave; nop (never runs)
            const int32_t disp = static_cast<int32_t>(d);
            std::memcpy(&jmp[1], &disp, 4);
            const std::vector<uint8_t> expect(site, site + 9);
            cpu = d > INT32_MIN && d < INT32_MAX && opws::PatchBytes(site, jmp, expect);
        }
    }
    bool gpu = false;
    const auto leaOk = [&](uint32_t lea) {  // lea rcx,[rip+disp] reaching the element buffer object
        const uint8_t* p = img.base + lea;
        return p[0] == 0x48 && p[1] == 0x8D && p[2] == 0x0D &&
               Rel32Target(p, 3, 7) == pinned::Address(img, "lod.instance_buffer");
    };
    const auto& m = pinned::kInstMapSite;
    const auto& u = pinned::kInstUnmapSite;
    if (cpu && pinned::CallMatches(img, m.site, m.callee) && pinned::CallMatches(img, u.site, u.callee) &&
        leaOk(pinned::kInstMapLea) && leaOk(pinned::kInstUnmapLea)) {
        gpu = RedirectCall(img.base + m.site, 0xE8, reinterpret_cast<const void*>(&HookInstMap), &g_origInstMap);
        if (gpu && !RedirectCall(img.base + u.site, 0xE8, reinterpret_cast<const void*>(&HookInstUnmap),
                                 &g_origInstUnmap)) {
            // never leave the map hook without its unmap: put the original call back
            gpu = false;
            RedirectRel32(img.base + m.site, 1, 5, Rel32Target(img.base + m.site, 1, 5),
                          reinterpret_cast<const void*>(g_origInstMap));
        }
    }
    if (!cpu) OPWS_LOG("experiments: unexpected bytes at the LOD distance code - LodScale off");
    experiments::EnableLod(cpu, gpu);
}

// Scene task end: `call [rax+0C8h]` -> `call cave; nop`, the cave stamps after the scene task returns.
bool PatchSceneCall(const opws::ImageInfo& img) {
    uint8_t* const at = img.base + pinned::kSceneCallRva;
    if (std::memcmp(at, pinned::kSceneCall, sizeof(pinned::kSceneCall)) != 0) return false;
    uint8_t* const site = at + 3;
    const auto code = CallThenNotifyCave(0xC8, &SceneTaskEnd);
    uint8_t* const cave = g_near.NextAddress();
    if (!cave || g_near.AddCode(code) != cave) return false;
    const int64_t d = reinterpret_cast<intptr_t>(cave) - reinterpret_cast<intptr_t>(site + 5);
    if (d <= INT32_MIN || d >= INT32_MAX) return false;
    std::vector<uint8_t> call = {0xE8, 0, 0, 0, 0, 0x90};
    const int32_t disp = static_cast<int32_t>(d);
    std::memcpy(&call[1], &disp, 4);
    const std::vector<uint8_t> expect(site, site + 6);
    return opws::PatchBytes(site, call, expect);
}

// Phase 7b: CPU savings (pinned; each part checked before use, each live-switchable).
void InstallCpuSave(const opws::ImageInfo& img) {
    if (img.timeDateStamp != pinned::kBuildTimestamp) {
        OPWS_LOG("CPU savings: not the supported game build - off");
        return;
    }
    // GPU-timer wait: the poll function must be the one the hook re-implements, its context global verified.
    // The originals are set before any call is redirected.
    if (pinned::GpuWaitBytesOk(img)) {
        cpusave::InitGpuWait(reinterpret_cast<cpusave::PollFn>(img.base + pinned::kQueryPollRva),
                             reinterpret_cast<void* const*>(pinned::Address(img, "d3d.context")));
        int done = 0;
        cpusave::PollFn orig = nullptr;
        for (const uint32_t s : pinned::kGpuWaitSites)
            done += RedirectCall(img.base + s, 0xE8, reinterpret_cast<const void*>(&cpusave::HookPoll), &orig);
        g_cpuSaveGpu = done > 0;
        if (done != 3) OPWS_LOG("CPU savings: GPU-timer wait - only %d/3 calls redirected", done);
    } else {
        OPWS_LOG("CPU savings: unexpected bytes in the GPU-timer wait - QuietGpuWait off");
    }
    // Asset Manager: xor ecx,ecx; call FUN_14046FBA0
    const auto& a = pinned::kAssetYieldSite;
    if (pinned::AssetYieldBytesOk(img)) {
        cpusave::InitAssetYield(reinterpret_cast<cpusave::YieldFn>(img.base + a.callee));
        cpusave::YieldFn orig = nullptr;
        g_cpuSaveAsset =
            RedirectCall(img.base + a.site, 0xE8, reinterpret_cast<const void*>(&cpusave::HookAssetYield), &orig);
        if (!g_cpuSaveAsset) cpusave::InitAssetYield(nullptr);
    }
    if (!g_cpuSaveAsset) OPWS_LOG("CPU savings: unexpected bytes at the Asset Manager loop - AssetYieldSleep off");
    cpusave::SetEnabled(g_cpuSaveGpu && g_cfg.live.quietGpuWait, g_cpuSaveAsset && g_cfg.live.assetYieldSleep);
    OPWS_LOG("CPU savings: GPU-timer wait %s, Asset Manager yield sleep %s | ToggleKey %s",
             g_cpuSaveGpu ? (g_cfg.live.quietGpuWait ? "ON" : "ready (QuietGpuWait=0)") : "unavailable",
             g_cpuSaveAsset ? (g_cfg.live.assetYieldSleep ? "ON" : "ready (AssetYieldSleep=0)") : "unavailable",
             KeyName(g_cfg.cpuToggleKey).c_str());
}

// 0.10.0: the GPU queue (pinned; needs the list submit hook; the release marker needs the TAA hook). The gate's byte
// checks do not look at the CPU savings' call sites, so it does not matter which of the two is installed first; the
// CPU timeline probes come after it (the gate replaces the probe of its site).
void InstallGpuQueue(const opws::ImageInfo& img) {
    if (!g_timersOn.load(std::memory_order_relaxed)) {
        OPWS_LOG("GPU queue: no list submit hook - unavailable (the game's pacing)");
        return;
    }
    gpuqueue::Refs refs;
    refs.device = g_eng.device;
    refs.context = g_eng.context;
    refs.swapChain = reinterpret_cast<void* const*>(pinned::Address(img, "d3d.swapchain"));
    if (g_origTaa && g_eng.grow) refs.grow = g_eng.grow;
    const auto& site = pinned::kReadbackGateSite;
    const bool bytesOk = pinned::ReadbackGateBytesOk(img);
    if (bytesOk) {  // the originals are set before the call is redirected
        refs.ringW = reinterpret_cast<uint32_t*>(pinned::Address(img, "gq.ring_w"));
        refs.ringR = reinterpret_cast<uint32_t*>(pinned::Address(img, "gq.ring_r"));
        refs.ringSlots = pinned::Address(img, "gq.ring_slots");
        refs.origPoll = reinterpret_cast<gpuqueue::PollFn>(img.base + site.callee);
    }
    g_gqKey = g_cfg.gqToggleKey;  // (a key equal to another of the mod's keys was unbound by the config)
    gpuqueue::Init(refs, g_cfg.gqMeasure, g_gqKey);
    if (bytesOk) {
        gpuqueue::PollFn orig = nullptr;
        g_gqGateOn = RedirectCall(img.base + site.site, 0xE8, reinterpret_cast<const void*>(&HookReadbackGate), &orig);
        if (!g_gqGateOn) {
            refs.ringW = refs.ringR = nullptr;
            refs.ringSlots = nullptr;
            refs.origPoll = nullptr;
            refs.grow = nullptr;
            gpuqueue::Init(refs, g_cfg.gqMeasure, g_gqKey);
        }
    }
    g_gqOn = true;
    const bool runwayKnown = passtimers::Enabled();
    const auto& l = g_cfg.live;
    if (!g_gqGateOn)
        OPWS_LOG("GPU queue: %s the GPU-timer readback - unavailable (the game's pacing); gap timer %s",
                 bytesOk ? "cannot patch" : "unexpected bytes at", g_cfg.gqMeasure ? "on" : "off");
    else
        OPWS_LOG("GPU queue: readback gate installed (rva %#x), pacing at the list submit, release marker %s; gap timer "
                 "%s | Mode %d, MaxFrameLatency %d, ReleaseAt %d, MaxRunwayMs %.2f, ToggleKey %s",
                 site.site,
                 !refs.grow     ? "unavailable (no TAA hook): mode 1 waits for the list end (no gain)"
                 : !runwayKnown ? "unusable without the GPU timers (engine data not found): mode 1 waits for the "
                                  "list end (no gain)"
                                : "after/before the TAA/upscaler (ReleaseAt)",
                 g_cfg.gqMeasure ? "on" : "off", l.gqMode, l.gqMaxFrameLatency, l.gqReleaseAt, l.gqMaxRunwayMs,
                 KeyName(g_gqKey).c_str());
}

// Phase 7a: CPU timelines (some render-thread stamps are in the frame hooks; the rest, the main thread's and the
// yield counters are call probes or a cave, pinned to the supported build).
void InstallCpuProbes(const opws::ImageInfo& img) {
    if (!g_cfg.cpuDetail || !g_cfg.perfLog) return;
    if (img.timeDateStamp != pinned::kBuildTimestamp) {
        OPWS_LOG("CPU timeline: not the supported game build - main thread and yield counters off");
    } else {
        int ok = 0;
        // the Asset Manager yields are counted by its hook when installed, otherwise by a probe
        std::vector<pinned::Probe> probes = pinned::CpuProbes();
        if (!g_cpuSaveAsset) probes.push_back(pinned::kAssetYieldSite);
        for (const auto& p : probes) {
            if (g_gqGateOn && p.site == pinned::kReadbackGateSite.site) {  // the gate stamps it
                OPWS_LOG("CPU timeline: %s (rva %#x) is stamped by the GPU queue gate", p.label, p.site);
                ++ok;
            } else if (AddProbe(img, p.site, p.callee, &ProbeCpu, static_cast<uint32_t>(p.pass)))
                ++ok;
            else
                OPWS_LOG("CPU timeline: unexpected bytes at %s (rva %#x) - skipped", p.label, p.site);
        }
        int total = static_cast<int>(probes.size()) + 2;
        const auto& w = pinned::kMainWaitSite;
        if (pinned::CallMatches(img, w.site, w.callee) &&
            RedirectCall(img.base + w.site, 0xE8, reinterpret_cast<const void*>(&HookMainWait), &g_origMainWait))
            ++ok;
        else
            OPWS_LOG("CPU timeline: unexpected bytes at %s - skipped", w.label);
        if (PatchSceneCall(img))
            ++ok;
        else
            OPWS_LOG("CPU timeline: unexpected bytes at the scene task call - 'record scene' includes the wait for main");
        OPWS_LOG("CPU timeline: %d/%d probes installed (render, main, yield loops)", ok, total);
    }
    g_cpuOn = true;  // the render thread's stamps (frame hooks)
    passtimers::SetCpuCycles(true);
}

// The call at `site` still reaches `callee` directly, or through the detail probe installed on it (AddProbe checked
// the same E8 + callee before it redirected the site).
bool SiteCallsOrProbes(const opws::ImageInfo& img, uint32_t site, uint32_t callee) {
    return pinned::CallMatches(img, site, callee) ||
           std::find(g_probedSites.begin(), g_probedSites.end(), site) != g_probedSites.end();
}

// 0.11.0: the environment pass and the depth prepass calls, wrapped (after the detail probes, so they still mark).
void InstallEnvPass(const opws::ImageInfo& img) {
    const auto& s = pinned::kEnvPassCall;
    g_envPassOn = SiteCallsOrProbes(img, s.site, s.callee) &&
                  RedirectCall(img.base + s.site, 0xE8, reinterpret_cast<const void*>(&HookEnvPass), &g_origEnvPass);
    if (!g_envPassOn)
        OPWS_LOG("experiments: unexpected bytes at the environment pass call - DirectDraw, StateSort and the geometry "
                 "stats n/a");
    const auto& q = pinned::kPrepassCall;
    const bool pre = g_envPassOn && SiteCallsOrProbes(img, q.site, q.callee) &&
                     RedirectCall(img.base + q.site, 0xE8, reinterpret_cast<const void*>(&HookPrepass), &g_origPrepass);
    if (g_envPassOn && !pre)
        OPWS_LOG("geometry stats: unexpected bytes at the prepass call - prepass draw count n/a");
    envpass::Init(img, g_envPassOn, pre);
}

void InstallPhase6(const opws::ImageInfo& img) {
    if (img.timeDateStamp != pinned::kBuildTimestamp) {
        OPWS_LOG("experiments / engine counters: not the supported game build - off");
        return;
    }
    experiments::Init(img);
    const auto& s = pinned::kExperimentsSite;
    g_experimentsOn = AddProbe(img, s.site, s.callee, &ProbeExperiments, 0);
    if (!g_experimentsOn) OPWS_LOG("experiments: unexpected bytes at their call site - off");
    // keys: only when the switches work (a key equal to another of the mod's keys was unbound by the config)
    if (g_experimentsOn) {
        g_expAbKey = g_cfg.expAbKey;
        g_expToggleKey = g_cfg.expToggleKey;
        if (g_expAbKey || g_expToggleKey)
            OPWS_LOG("experiments: A/B key %s, off/on key %s", KeyName(g_expAbKey).c_str(),
                     KeyName(g_expToggleKey).c_str());
    }
    if (g_experimentsOn) {
        InstallPhase6b(img);
        InstallEnvPass(img);
        experiments::LogAvailability();
    }
    if (g_cfg.engineStats && g_cfg.perfLog && g_upscaleOn) {  // sampled in the composite hook (Phase 4)
        enginestats::Init(img);
        g_engineStatsOn = true;
    } else if (g_cfg.engineStats) {
        OPWS_LOG("engine counters: off (%s)",
                 !g_cfg.perfLog ? "they are logged with the perf block: PerfLog=0"
                                : "they are sampled by the upscaler hooks: [Upscaler] Enabled=0 or the upscaling modes "
                                  "are unavailable");
    }
}

// GPU timing points. The coarse marks in the always-installed hooks (scene start, TAA/upscaler, composite, list end)
// run whenever the engine data resolves, whatever the diagnostics say: the GPU queue's early release (mode 1) needs the
// GPU time from its marker to the list end. The per-pass report (four more scene points, the detail probes and the
// log lines) is the diagnostic part: [Diagnostics] PerfLog=1 and PassTimers=1.
void InstallPassTimers(const opws::ImageInfo& img) {
    if (!Sig(img, "rec.slot", &g_eng.recorderSlot) || (!g_eng.grow && !Sig(img, "cmd.grow", &g_eng.grow))) {
        OPWS_LOG("GPU timers: engine data not found - off");
        return;
    }
    passtimers::Init(g_eng, true);
    g_passReport = g_cfg.perfLog && g_cfg.passTimers;
    if (!g_passReport) return;
    struct Site {
        const char* sig;
        const void* hook;
    };
    const Site sites[4] = {
        {"pass.prepass_call", reinterpret_cast<const void*>(&HookPass<0, passtimers::kPrepassEnd, true>)},
        {"pass.gbuffer_call", reinterpret_cast<const void*>(&HookPass<1, passtimers::kShadowEnd, false>)},
        {"pass.lighting_call", reinterpret_cast<const void*>(&HookPass<2, passtimers::kGbufferEnd, false>)},
        {"pass.post_call", reinterpret_cast<const void*>(&HookPass<3, passtimers::kPostEnd, true>)},
    };
    int ok = 0;
    for (int i = 0; i < 4; ++i)
        if (Sig(img, sites[i].sig, &g_eng.passCalls[i]) && RedirectCall(g_eng.passCalls[i], 0xE8, sites[i].hook, &g_origPass[i]))
            ++ok;
    OPWS_LOG("GPU pass timers installed (%d/4 scene points; the others merge into the next pass)", ok);
    if (g_cfg.passDetail) InstallDetailProbes(img);
}

// 0.10.0 upscaler in-place output (pinned): the post-chain call, wrapped before the pass timers wrap it again.
void InstallPostInput(const opws::ImageInfo& img) {
    uint8_t* site = nullptr;
    const char* why = nullptr;
    if (!g_taaGateOn)
        why = "the game's TAA draw cannot be skipped";
    else if (img.timeDateStamp != pinned::kBuildTimestamp)
        why = "other build";
    else if (!Sig(img, "pass.post_call", &site) || site != img.base + pinned::kPostInputSite.site ||
             !pinned::PostInputBytesOk(img) || pinned::Address(img, "post.history") != g_eng.history ||
             pinned::Address(img, "post.history_idx") != g_eng.historyIdx)
        why = "unexpected post-call bytes";
    else if (!pinned::PostConsumersOk(img))
        why = "unexpected post-chain consumers";
    else if (!RedirectCall(site, 0xE8, reinterpret_cast<const void*>(&HookPostInput), &g_origPostInput))
        why = "cannot patch";
    if (why) {
        OPWS_LOG("Upscaler in-place output: unavailable (%s) - the upscaler image is copied into the TAA history "
                 "as before",
                 why);
        return;
    }
    upscaler::EnableInPlace();
    g_postInputOn = true;
    OPWS_LOG("Upscaler in-place output: ready (post-chain call %p; upscaler image passed to the post chain, no "
             "per-frame copy) | InPlaceOutput=%d",
             static_cast<void*>(site), g_live.upscalerInPlace);
}

// Phase 5 image hooks (each optional): CellLine outline constants, material sampler bias, the TAA draw gate.
void InstallPhase5(const opws::ImageInfo& img) {
    if (g_upscaleOn && Sig(img, "cellline.upload", &g_eng.cellLineUpload) &&
        Sig(img, "cellline.dirty", &g_eng.cellLineDirty)) {
        const uint8_t* up = g_eng.cellLineUpload;
        const uint8_t* target = up[0] == 0xE8 ? Rel32Target(up, 1, 5) : nullptr;
        if (target && Matches(target, {0x48, 0x8B, 0xC2, 0x45, 0x8B, 0xC9, 0x48, 0x8B, 0xD1, 0x48, 0x8B, 0x08, 0xE9}) &&
            Matches(up - 23, {0x41, 0xB9, 0x60, 0x00, 0x00, 0x00}))
            g_outlineOn = RedirectCall(g_eng.cellLineUpload, 0xE8, reinterpret_cast<const void*>(&HookCellLineUpload),
                                       &g_origCellLineUpload);
        if (!g_outlineOn) OPWS_LOG("outline fix: unexpected CellLine upload bytes - not installed");
    }
    if (g_upscaleOn && Sig(img, "sampler.bank", &g_eng.samplerBank) &&
        Sig(img, "sampler.rebuild_jmp", &g_eng.samplerRebuildJmp)) {
        mipbias::Init(g_eng);
        g_mipBiasOn = RedirectCall(g_eng.samplerRebuildJmp, 0xE9, reinterpret_cast<const void*>(&HookRebuild),
                                   &g_origRebuild);
        if (!g_mipBiasOn) OPWS_LOG("mip bias: cannot hook the sampler rebuild - not installed");
    }
    uint8_t* tail = nullptr;
    if (g_upscalerEnabled && Sig(img, "taa.draw_tail", &tail)) {
        const uint8_t* drawRec = Rel32Target(tail + 12, 1, 5);
        const uint8_t* unbindRec = Rel32Target(tail + 26, 1, 5);
        if (tail[12] == 0xE8 && tail[26] == 0xE8 && Matches(drawRec + 0x69, {0x48, 0x8D, 0x15}) &&
            Matches(unbindRec + 0x6A, {0x48, 0x8D, 0x0D})) {
            const uint8_t* exec = Rel32Target(drawRec + 0x69, 3, 7);
            if (Matches(exec, {0x48, 0x8B, 0xD1, 0x45, 0x33, 0xC9, 0x48, 0x8B, 0x0D})) {
                g_eng.drawIndexedExec = reinterpret_cast<NodeFn>(const_cast<uint8_t*>(exec));
                g_eng.unbindExec = reinterpret_cast<NodeFn>(Rel32Target(unbindRec + 0x6A, 3, 7));
                g_eng.taaIndexCount = reinterpret_cast<const uint32_t*>(Rel32Target(tail, 3, 7));
                g_taaGateOn = true;
            }
        }
        if (!g_taaGateOn)
            OPWS_LOG("TAA skip: unexpected TAA tail bytes - the game's TAA keeps drawing under the upscaler");
    }
    if (g_upscalerEnabled) InstallPostInput(img);
    OPWS_LOG("Phase 5: outline fix %s, mip bias %s, game TAA skip %s | live settings: SkipGameTaa=%d OutlineFix=%d "
             "OutlineThinning=%.2f MipBias=%d MipBiasOffset=%.2f",
             g_outlineOn ? "ready" : "unavailable", g_mipBiasOn ? "ready" : "unavailable",
             g_taaGateOn ? "ready" : "unavailable", g_live.skipGameTaa, g_live.outlineFix, g_live.outlineThinning,
             g_live.mipBias, g_live.mipBiasOffset);
}

// One hook on the TAA call serves the validation (Phase 2), the upscaler pass (Phase 3) and the GPU queue's release
// marker; always installed (the GPU queue's Mode is live), it changes nothing else by itself.
void InstallTaaHook(const opws::ImageInfo& img) {
    const bool wantValidation = g_cfg.validateKey != 0, wantUpscaler = g_cfg.upscalerEnabled;
    uint8_t* taaCall = nullptr;
    if (!ResolveSceneData(img) || !Sig(img, "taa.call", &taaCall) || !validate::Available(g_eng)) {
        OPWS_LOG("TAA hook: engine data not found - validation and upscaler unavailable");
        return;
    }
    uint8_t* const taa = Rel32Target(taaCall, 1, 5);
    if (!Matches(taaCall, {0xE8}) || !Matches(taa, {0x48, 0x89, 0x5C, 0x24, 0x10, 0x48, 0x89, 0x6C, 0x24, 0x18})) {
        OPWS_LOG("TAA hook: unexpected TAA call bytes - validation and upscaler unavailable");
        return;
    }
    uint8_t* const jTaa = g_near.AddJump(reinterpret_cast<const void*>(&HookTaa));
    g_origTaa = reinterpret_cast<TaaFn>(taa);
    g_validationOn = wantValidation;
    g_upscalerEnabled = wantUpscaler;
    g_upscaleOn = wantUpscaler && InstallUpscaleHooks(img);
    if (wantValidation) validate::Init(g_eng, g_cfg.validatePairs);
    if (wantUpscaler) upscaler::Init(g_eng, g_cfg, g_self, g_dataDir, g_upscaleOn);
    if (!jTaa || !RedirectRel32(taaCall, 1, 5, taa, jTaa)) {
        g_origTaa = nullptr;
        g_validationOn = g_upscalerEnabled = g_upscaleOn = false;
        OPWS_LOG("TAA hook: cannot patch the TAA call - validation and upscaler unavailable");
        return;
    }
    InstallPhase5(img);
    OPWS_LOG("TAA hook installed (call %p): validation key %s; upscaler %s", static_cast<void*>(taaCall),
             KeyName(g_cfg.validateKey).c_str(),
             wantUpscaler ? (g_cfg.upscalerStartOn ? "on at start" : "off at start") : "disabled");
    if (wantUpscaler)
        OPWS_LOG("  Upscaler toggle key: %s; quality modes %s (mode key %s, start %s)",
                 KeyName(g_cfg.upscalerToggleKey).c_str(), g_upscaleOn ? "available" : "UNAVAILABLE - Native AA only",
                 KeyName(g_cfg.upscalerModeKey).c_str(),
                 UpscalerModeName(static_cast<UpscalerMode>(g_cfg.upscalerMode)));
}

// The call target must be the function whose entry the dynres.* signatures match.
bool IsController(const uint8_t* p) {
    const auto pat = opws::ParsePattern(opws::FindSigDef("dynres.enabled")->aob);
    return pat && !opws::Scan(p, pat->size(), *pat, 1).empty();
}

}  // namespace

bool Install(const opws::ImageInfo& img, const Config& cfg, HMODULE self, const std::wstring& dataDir) {
    g_cfg = cfg;
    g_live = g_liveShared = cfg.live;
    g_inPlaceLogged = cfg.live.upscalerInPlace;
    g_self = self;
    g_dataDir = dataDir;
    static ScaleAB ab(cfg.abScale, cfg.abCycles, static_cast<int64_t>(cfg.abWindowSec) * 1'000'000, 1'000'000);
    g_ab = &ab;
    static ExperimentAB expAb(cfg.expAbCycles, static_cast<int64_t>(cfg.expAbWindowSec) * 1'000'000, 1'000'000);
    g_expAb = &expAb;

    uint8_t *presentCall = nullptr, *dynresCall = nullptr, *endNodeLea = nullptr;
    bool ok = Sig(img, "frame.present_call", &presentCall) && Sig(img, "dynres.call", &dynresCall) &&
              Sig(img, "frame.end_node_lea", &endNodeLea) && Sig(img, "gpu.ms_min", &g_eng.gpuMinMs) &&
              Sig(img, "gpu.ms_max", &g_eng.gpuMaxMs) && Sig(img, "rhi.playback_ms", &g_eng.rhiMs) &&
              Sig(img, "dynres.scale", &g_eng.scale) && Sig(img, "dynres.enabled", &g_eng.dynresEnabled) &&
              Sig(img, "dynres.target_fps", &g_eng.targetFps) && Sig(img, "rt.full_size", &g_eng.fullSize) &&
              Sig(img, "rt.render_size", &g_eng.renderSize) && Sig(img, "d3d.device", &g_eng.device) &&
              Sig(img, "d3d.context", &g_eng.context);
    if (!ok) return false;

    // Instruction shapes the redirections rely on.
    uint8_t* const prePresent = Rel32Target(presentCall, 1, 5);
    uint8_t* const ctrl = Rel32Target(dynresCall, 1, 5);
    uint8_t* const endNode = Rel32Target(endNodeLea, 3, 7);
    if (!Matches(presentCall, {0xE8}) || !Matches(dynresCall, {0xE8}) || !Matches(endNodeLea, {0x48, 0x8D, 0x0D}) ||
        !IsController(ctrl) || !Matches(endNode, {0x48, 0x8B, 0x49, 0x10, 0x48, 0x8B, 0x09, 0x48, 0xFF, 0x25})) {
        OPWS_LOG("frame hooks: unexpected instruction bytes - not installed");
        return false;
    }
    if (!g_near.Init(img.base, img.base + 0x1000000)) {
        OPWS_LOG("frame hooks: no free memory near the game image - not installed");
        return false;
    }
    g_origPrePresent = reinterpret_cast<PrePresentFn>(prePresent);
    g_origController = reinterpret_cast<ControllerFn>(ctrl);
    g_origEndNode = reinterpret_cast<EndNodeFn>(endNode);
    uint8_t* const jPresent = g_near.AddJump(reinterpret_cast<const void*>(&HookPrePresent));
    uint8_t* const jCtrl = g_near.AddJump(reinterpret_cast<const void*>(&HookController));
    uint8_t* const jNode = g_near.AddJump(reinterpret_cast<const void*>(&HookEndNode));
    if (!jPresent || !jCtrl || !jNode || !RedirectRel32(presentCall, 1, 5, prePresent, jPresent)) {
        OPWS_LOG("frame hooks: cannot patch - not installed");
        return false;
    }
    if (!RedirectRel32(dynresCall, 1, 5, ctrl, jCtrl)) {
        RedirectRel32(presentCall, 1, 5, jPresent, prePresent);
        OPWS_LOG("frame hooks: cannot patch - not installed");
        return false;
    }
    if (!RedirectRel32(endNodeLea, 3, 7, endNode, jNode))
        OPWS_LOG("frame hooks: RHI Thread marker not installed (statistics are unaffected)");
    OPWS_LOG("frame hooks installed: Present %p, dynamic-resolution controller %p, list end node %p (near page %p)",
             static_cast<void*>(presentCall), static_cast<void*>(dynresCall), static_cast<void*>(endNodeLea),
             static_cast<void*>(jPresent));
    InstallTimers(img);
    InstallTaaHook(img);
    InstallPassTimers(img);
    NoteStatsOff(g_cfg.live.pipelineStats);
    InstallPhase6(img);
    InstallCpuSave(img);
    InstallGpuQueue(img);
    InstallCpuProbes(img);
    hud::Refs hudRefs;
    hudRefs.device = g_eng.device;
    hudRefs.context = g_eng.context;
    hudRefs.swapChain = reinterpret_cast<void* const*>(pinned::Address(img, "d3d.swapchain"));
    hud::Init(g_cfg, hudRefs, g_self, &OwnHudState);
    g_hudOn = hud::Enabled();
    return true;
}

void SetLive(const LiveSettings& live) {
    AcquireSRWLockExclusive(&g_liveLock);
    g_liveShared = live;
    ReleaseSRWLockExclusive(&g_liveLock);
    NoteStatsOff(live.pipelineStats);
}

WindowReport TakeWindow() {
    WindowReport r;
    AcquireSRWLockExclusive(&g_lock);
    r.perf = g_window;
    g_window = PerfWindow{};
    r.abActive = (g_ab && g_ab->active()) || (g_expAb && g_expAb->active());
    ReleaseSRWLockExclusive(&g_lock);
    r.timersOn = g_timersOn.load(std::memory_order_relaxed);
    if (g_eng.targetFps) {
        r.targetFps = *g_eng.targetFps;
        r.dynresOn = *g_eng.dynresEnabled != 0;
        r.fullW = g_eng.fullSize[0];
        r.fullH = g_eng.fullSize[1];
        r.renderW = g_eng.renderSize[0];
        r.renderH = g_eng.renderSize[1];
    }
    return r;
}

std::optional<AbResult> TakeAbResult() {
    AcquireSRWLockExclusive(&g_lock);
    auto r = g_ab ? g_ab->TakeResult() : std::nullopt;
    ReleaseSRWLockExclusive(&g_lock);
    return r;
}

std::optional<ExperimentAB::Finished> TakeExpAbResult() {
    AcquireSRWLockExclusive(&g_lock);
    auto r = g_expAb ? g_expAb->TakeFinished() : std::nullopt;
    ReleaseSRWLockExclusive(&g_lock);
    return r;
}

bool ExperimentsBypassed() { return g_expBypassShared.load(std::memory_order_relaxed); }
bool CpuSavingsBypassed() { return g_cpuBypassShared.load(std::memory_order_relaxed); }

DWORD RenderThreadId() { return g_renderTid.load(); }
DWORD RhiThreadId() { return g_rhiTid.load(); }

}  // namespace opwsu::frame
