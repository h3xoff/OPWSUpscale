#include "gpuqueue.h"

#include <windows.h>
#include <d3d11.h>
#include <dxgi.h>
#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cstring>

#include "config.h"
#include "log.h"

namespace opwsu::gpuqueue {

// ---- pure logic ----

const char* ModeName(Mode m) {
    switch (m) {
        case Mode::Off: return "OFF (the game's pacing)";
        case Mode::EarlyRelease: return "1 early release";
        case Mode::NoWait: return "2 no wait";
    }
    return "?";
}

int LagOf(uint32_t w, uint32_t r) { return static_cast<int>((w - 1 - r) & kRingMask); }

int TargetLag(Mode m, int maxFrameLatency) {
    return m == Mode::NoWait ? std::clamp(maxFrameLatency, 1, 3) + 1 : 2;
}

uint32_t ReadIndexAfterDrop(uint32_t w, uint32_t r, int targetLag, int maxLag) {
    return LagOf(w, r) > maxLag ? (w - 1 - static_cast<uint32_t>(targetLag)) & kRingMask : r & kRingMask;
}

uint32_t ReadIndexForGameLag(uint32_t w, uint32_t r) { return LagOf(w, r) > 1 ? (w - 2) & kRingMask : r & kRingMask; }

bool ShouldRead(int lag, bool ready) { return lag >= 1 && ready; }

Mode Effective(int iniMode, bool bypass, bool latencyAvailable) {
    if (bypass) return Mode::Off;
    const Mode m = static_cast<Mode>(std::clamp(iniMode, 0, 2));
    return m == Mode::NoWait && !latencyAvailable ? Mode::EarlyRelease : m;
}

bool MarkerIsPrevious(uint64_t gen, uint64_t ranGen) { return gen > 0 && ranGen == gen - 1; }

Target ChooseTarget(Mode m, bool markerRan, bool runwayOk, bool endIssued) {
    if (m == Mode::NoWait) return Target::None;
    if (m == Mode::EarlyRelease && markerRan && runwayOk) return Target::Marker;
    return endIssued ? Target::ListEnd : Target::None;
}

std::optional<double> GapMs(uint64_t a, uint64_t b, uint64_t frequency, bool disjoint) {
    if (disjoint || !frequency || b < a) return std::nullopt;
    const double ms = static_cast<double>(b - a) * 1000.0 / static_cast<double>(frequency);
    if (ms > 1000.0) return std::nullopt;
    return ms;
}

void MsHistogram::Add(double ms) {
    if (!(ms >= 0)) return;
    const double bin = ms / kBinMs;
    if (bin < kBins)
        ++bins_[static_cast<int>(bin)];
    else
        ++over_;
    ++count_;
    sum_ += ms;
    max_ = std::max(max_, ms);
}

void MsHistogram::Clear() { *this = MsHistogram{}; }

double MsHistogram::Percentile(double p) const {
    if (!count_) return 0.0;
    const double want = std::clamp(p, 0.0, 1.0) * static_cast<double>(count_);
    const uint64_t rank = std::max<uint64_t>(1, static_cast<uint64_t>(want + 0.999999));  // ceil, at least 1
    uint64_t seen = 0;
    for (int i = 0; i < kBins; ++i) {
        seen += bins_[i];
        if (seen >= rank) return (i + 0.5) * kBinMs;
    }
    return max_;  // in the overflow
}

void RunwayCheck::Add(double ms, int64_t nowUs) {
    recent_[pos_] = {ms, nowUs};
    pos_ = (pos_ + 1) % kHistory;
    if (count_ < kHistory) ++count_;
}

double RunwayCheck::WorstMs(int64_t nowUs) const {
    double worst = -1;
    int fresh = 0;
    for (int i = 0; i < count_; ++i) {
        const Entry& e = recent_[i];
        if (nowUs - e.at > kMaxAgeUs || e.at > nowUs) continue;
        ++fresh;
        worst = std::max(worst, e.ms);
    }
    return fresh >= kMinFresh ? worst : -1;
}

LatencyControl::Action LatencyControl::Update(uint32_t want, uint32_t original) {
    if (want == 0) {
        if (!applied_) return {};
        applied_ = 0;
        return {true, original};
    }
    if (applied_ == want) return {};
    applied_ = want;
    return {true, want};
}

WaitResult QuietWait(const WaitIo& io, cpusave::WaitPlanner* planner, int64_t timeoutUs) {
    WaitResult r;
    const bool flushEach = planner == nullptr;  // the game's way
    const int64_t t0 = io.now(io.user);
    int p = io.poll(io.user, flushEach);
    int64_t now = t0, lastFlush = t0;
    while (p == 0) {
        if (now - t0 >= timeoutUs) {
            r.timedOut = true;
            break;
        }
        int64_t sleptFrom = 0, sleptTo = 0;
        const int64_t sleep = planner ? std::min(planner->SleepUs(now - t0, now), t0 + timeoutUs - now) : 0;
        if (sleep > 0) {
            io.sleep(io.user, sleep);
            sleptFrom = now;
            sleptTo = io.now(io.user);
            planner->Slept(sleep, sleptTo - sleptFrom, sleptTo);
            r.sleptUs += sleptTo - sleptFrom;
            ++r.sleeps;
            lastFlush = sleptTo;  // the safety window counts awake polling only
        } else {
            io.pause(io.user);
        }
        p = io.poll(io.user, flushEach);
        now = io.now(io.user);
        if (p > 0) {
            // found right after a sleep: it became ready somewhere during the sleep (learning the middle, not the
            // wake, halves an oversleep every frame when the waits get shorter)
            r.readyAtUs = (sleptTo ? sleptFrom + (sleptTo - sleptFrom) / 2 : now) - t0;
        } else if (p == 0 && !flushEach && now - lastFlush >= kReflushUs) {
            lastFlush = now;
            ++r.reflushes;
            p = io.poll(io.user, true);
            now = io.now(io.user);
            if (p > 0) r.readyAtUs = now - t0;
        }
    }
    r.ready = p > 0;
    r.failed = p < 0;
    r.waitedUs = now - t0;
    return r;
}

// ---- runtime ----

namespace {

constexpr int kSets = 8;                  // per-list query sets (indexed by list generation)
constexpr int64_t kPaceTimeoutUs = 100'000;
constexpr uint64_t kNoGen = ~0ull;
constexpr uint64_t kStaleGens = 240;      // a closed gap set never read back is recycled after this many lists

Refs g_refs;
bool g_inited = false;
bool g_measure = false;
bool g_gateOn = false, g_markerOn = false;
uint32_t g_key = 0;

// Render thread (the gate, OnFrame, the TAA hook and the submit hooks all run on it).
bool g_created = false, g_createFailed = false;
ID3D11Device* g_dev = nullptr;
uint64_t g_gen = 0;             // lists handed to the RHI Thread through the submit hook so far
Mode g_mode = Mode::Off;        // in effect
bool g_engaged = false;         // the gate keeps its lag and the pacer paces (once any mode but 0 was in effect)
bool g_bypass = false;          // the ToggleKey's OFF
bool g_faulted = false;
bool g_restoreLag = false;      // the gate moves R back to lag 1 at its next call (after a fault)
int g_releaseAt = 0;
bool g_runwayOk = false;
double g_runwayMs = -1;
float g_maxRunwayMs = 1.f;
bool g_quiet = true;
bool g_plannersFresh = false;
RunwayCheck g_runway;
cpusave::WaitPlanner g_planner[2];  // one per target (marker, list end): their waits differ
LatencyControl g_latCtl;
IDXGIDevice1* g_dxgi = nullptr;
UINT g_latOriginal = 3;
uint32_t g_latNow = 0;
bool g_loggedTimeout = false, g_loggedError = false;

struct Marker {
    ID3D11Query* q = nullptr;
    std::atomic<uint64_t> ranGen{kNoGen};  // RHI Thread: the generation whose marker ended q last
};
Marker g_marker[kSets];
ID3D11Query* g_endEvt[kSets] = {};
uint64_t g_endGen[kSets];

struct GapSet {
    ID3D11Query* dj = nullptr;
    ID3D11Query* a = nullptr;  // before Present: the GPU has finished the previous list
    ID3D11Query* b = nullptr;  // right before the next list
    int state = 0;             // 0 free, 1 open (A ended), 2 closed (read back pending)
    uint64_t closedGen = 0;
};
GapSet g_gap[kSets];
int g_gapOpen = -1, g_gapNext = 0;

struct MarkerNode {
    NodeHeader header;
    int slot;
    uint64_t gen;
};
static_assert(alignof(MarkerNode) <= 8);

// Log thread's window, under g_lock.
SRWLOCK g_lock = SRWLOCK_INIT;
struct Acc {
    Stats s;               // counters and the status published every frame
    uint64_t lagSum = 0;
    MsHistogram gap;
};
Acc g_acc;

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

ID3D11DeviceContext* Ctx() { return g_refs.context ? *g_refs.context : nullptr; }

void** SlotQuery(uint32_t r) {
    return reinterpret_cast<void**>(g_refs.ringSlots + (r & kRingMask) * 0x30 + 0x10);
}

// A failed GetData counts as a device loss only when the device says so (anything else: that poll is not ready).
bool DeviceLost(HRESULT hr) {
    if (SUCCEEDED(hr)) return false;
    ID3D11Device* dev = g_refs.device ? *g_refs.device : nullptr;
    return !dev || FAILED(dev->GetDeviceRemovedReason());
}

// Off for the session: the gate gives the engine its own path back (lag 1 at its next call), the pacer stops.
void Fault(const char* what, HRESULT hr) {
    if (g_faulted) return;
    g_faulted = true;
    g_restoreLag = g_engaged;
    g_engaged = false;
    if (FAILED(hr))
        OPWS_LOG("GPU queue: %s (%#x) - off until restart (the game's own path)", what, static_cast<unsigned>(hr));
    else
        OPWS_LOG("GPU queue: %s - off until restart (the game's own path)", what);
}

void NoteError(HRESULT hr) {
    AcquireSRWLockExclusive(&g_lock);
    ++g_acc.s.errors;
    ReleaseSRWLockExclusive(&g_lock);
    if (!g_loggedError) OPWS_LOG("GPU queue: GetData returned %#x with the device fine - ignored (logged once)",
                                 static_cast<unsigned>(hr));
    g_loggedError = true;
}

// RHI Thread: the release marker.
void RunMarker(void* raw) {
    auto* n = static_cast<MarkerNode*>(raw);
    ID3D11DeviceContext* ctx = Ctx();
    if (!ctx) return;
    ctx->End(g_marker[n->slot].q);
    g_marker[n->slot].ranGen.store(n->gen, std::memory_order_release);
}

bool CreateQueries(ID3D11Device* dev) {
    const D3D11_QUERY_DESC ev{D3D11_QUERY_EVENT, 0}, ts{D3D11_QUERY_TIMESTAMP, 0},
        dj{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    bool ok = true;
    for (int i = 0; i < kSets; ++i) {
        ok = ok && SUCCEEDED(dev->CreateQuery(&ev, &g_marker[i].q)) && SUCCEEDED(dev->CreateQuery(&ev, &g_endEvt[i]));
        if (g_measure)
            ok = ok && SUCCEEDED(dev->CreateQuery(&dj, &g_gap[i].dj)) && SUCCEEDED(dev->CreateQuery(&ts, &g_gap[i].a)) &&
                 SUCCEEDED(dev->CreateQuery(&ts, &g_gap[i].b));
        g_endGen[i] = kNoGen;
    }
    if (!ok) OPWS_LOG("GPU queue: cannot create the queries - off (the game's pacing)");
    return ok;  // (on failure the created ones are leaked: once, at startup)
}

// Mode 2's frame latency control; the swap chain's description is logged once (a waitable swap chain would ignore
// the device's latency).
void InitLatency(ID3D11Device* dev) {
    HRESULT hr = dev->QueryInterface(__uuidof(IDXGIDevice1), reinterpret_cast<void**>(&g_dxgi));
    if (SUCCEEDED(hr) && g_dxgi && FAILED(hr = g_dxgi->GetMaximumFrameLatency(&g_latOriginal))) {
        g_dxgi->Release();
        g_dxgi = nullptr;
    }
    if (!g_dxgi) {
        OPWS_LOG("GPU queue: no IDXGIDevice1 (%#x) - mode 2 unavailable, mode 1 used", static_cast<unsigned>(hr));
        return;
    }
    DXGI_SWAP_CHAIN_DESC desc{};
    auto* sc = g_refs.swapChain ? static_cast<IDXGISwapChain*>(*g_refs.swapChain) : nullptr;
    const bool haveDesc = sc && SUCCEEDED(sc->GetDesc(&desc));
    OPWS_LOG("GPU queue: maximum frame latency %u (the game's); swap chain %seffect %u, flags %#x%s", g_latOriginal,
             haveDesc ? "" : "n/a, ", desc.SwapEffect, desc.Flags,
             desc.Flags & DXGI_SWAP_CHAIN_FLAG_FRAME_LATENCY_WAITABLE_OBJECT
                 ? " - WARNING: a waitable swap chain ignores the device's frame latency (mode 2 unbounded)"
                 : "");
}

void ApplyLatency(uint32_t want) {
    if (!g_dxgi) return;
    const auto a = g_latCtl.Update(want, g_latOriginal);
    if (!a.set) return;
    const HRESULT hr = g_dxgi->SetMaximumFrameLatency(a.value);
    g_latNow = want;
    if (want)
        OPWS_LOG("GPU queue: maximum frame latency %u (the game's: %u)%s", a.value, g_latOriginal,
                 FAILED(hr) ? " - FAILED" : "");
    else
        OPWS_LOG("GPU queue: maximum frame latency restored to %u%s", a.value, FAILED(hr) ? " - FAILED" : "");
}

// Gap sets: read the closed ones, close one the submit never reached, open this frame's.
void MeasureGap(ID3D11DeviceContext* ctx) {
    constexpr UINT f = D3D11_ASYNC_GETDATA_DONOTFLUSH;
    for (GapSet& s : g_gap) {
        if (s.state != 2) continue;
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        UINT64 a = 0, b = 0;
        HRESULT hr = ctx->GetData(s.dj, &dj, sizeof(dj), f);
        if (hr == S_OK && (hr = ctx->GetData(s.a, &a, sizeof(a), f)) == S_OK) hr = ctx->GetData(s.b, &b, sizeof(b), f);
        if (FAILED(hr)) {
            if (DeviceLost(hr)) return Fault("GetData failed (device removed?)", hr);
            NoteError(hr);
        }
        if (hr != S_OK) {
            if (g_gen - s.closedGen > kStaleGens) s.state = 0;
            continue;
        }
        s.state = 0;
        const auto ms = GapMs(a, b, dj.Frequency, dj.Disjoint != FALSE);
        AcquireSRWLockExclusive(&g_lock);
        if (ms)
            g_acc.gap.Add(*ms);
        else
            ++g_acc.s.gapInvalid;
        ReleaseSRWLockExclusive(&g_lock);
    }
    if (g_gapOpen >= 0) {  // the previous frame did not reach the submit hook: close its bracket unread
        ctx->End(g_gap[g_gapOpen].dj);
        g_gap[g_gapOpen].state = 0;
        g_gapOpen = -1;
    }
    GapSet& s = g_gap[g_gapNext];
    if (s.state != 0) return;  // the GPU is 8 lists behind: this frame is not measured
    ctx->Begin(s.dj);
    ctx->End(s.a);
    s.state = 1;
    g_gapOpen = g_gapNext;
    g_gapNext = (g_gapNext + 1) % kSets;
}

// The pacer's I/O on the real context.
struct PaceIo {
    ID3D11DeviceContext* ctx;
    ID3D11Query* q;
    HRESULT hr;
};

int PacePoll(void* user, bool flush) {
    auto* io = static_cast<PaceIo*>(user);
    BOOL done = FALSE;
    io->hr = io->ctx->GetData(io->q, &done, sizeof(done), flush ? 0 : D3D11_ASYNC_GETDATA_DONOTFLUSH);
    return io->hr == S_OK ? 1 : FAILED(io->hr) ? -1 : 0;
}
int64_t PaceNow(void*) { return NowUs(); }
void PaceSleep(void*, int64_t us) { cpusave::SleepUs(us); }
void PacePause(void*) {
    for (int i = 0; i < 32; ++i) _mm_pause();  // as the game: poll without giving up the core
}

}  // namespace

void Init(const Refs& refs, bool measure, uint32_t toggleKey) {
    g_refs = refs;
    g_measure = measure;
    g_key = toggleKey;
    g_gateOn = refs.ringW && refs.ringR && refs.ringSlots && refs.origPoll;
    g_markerOn = g_gateOn && refs.grow;  // only the pacer uses it
    g_inited = refs.device && refs.context;
    AcquireSRWLockExclusive(&g_lock);
    g_acc.s.available = g_inited;
    g_acc.s.gateOn = g_gateOn;
    g_acc.s.markerOn = g_markerOn;
    g_acc.s.measure = g_measure;
    g_acc.s.toggleKey = toggleKey;
    ReleaseSRWLockExclusive(&g_lock);
}

bool Gate(void* unused, void** query, void* data, uint32_t size) {
    uint32_t* const ringW = g_refs.ringW;
    uint32_t* const ringR = g_refs.ringR;
    const uint32_t w = *ringW & kRingMask;
    uint32_t r = *ringR & kRingMask;
    if (!g_engaged) {  // the game's own path
        if (g_restoreLag) {  // once, after a fault: back to lag 1, where the engine waits for its slot itself
            g_restoreLag = false;
            const uint32_t nr = ReadIndexForGameLag(w, r);
            if (query == SlotQuery(r) && nr != r) {
                *ringR = nr;
                query = SlotQuery(nr);
            }
        }
        return g_refs.origPoll(unused, query, data, size);
    }
    if (query != SlotQuery(r)) {  // not the slot the ring says (should not happen): the engine's call
        AcquireSRWLockExclusive(&g_lock);
        ++g_acc.s.unexpected;
        ReleaseSRWLockExclusive(&g_lock);
        return g_refs.origPoll(unused, query, data, size);
    }
    const int target = TargetLag(g_mode, static_cast<int>(g_latNow));
    const uint32_t nr = ReadIndexAfterDrop(w, r, target, target + 1);
    int dropped = 0;
    if (nr != r) {  // frames without a readback let the lag grow: skip the oldest slots (only R is written)
        dropped = LagOf(w, r) - target;
        *ringR = nr;
        r = nr;
        query = SlotQuery(r);
    }
    const int lag = LagOf(w, r);
    bool ready = false;
    if (lag >= 1) {
        // All three, because FUN_140455CD0 reads all three and spins on any that is not done. No flush needed: their
        // End calls ran in an earlier list, which ended with the engine's Flush node, and Present flushed too.
        ID3D11DeviceContext* ctx = Ctx();
        auto** slot = reinterpret_cast<ID3D11Asynchronous**>(g_refs.ringSlots + r * 0x30);
        uint64_t ts[2] = {};
        D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
        constexpr UINT f = D3D11_ASYNC_GETDATA_DONOTFLUSH;
        HRESULT hr = ctx->GetData(slot[2], &dj, sizeof(dj), f);
        if (hr == S_OK && (hr = ctx->GetData(slot[0], &ts[0], 8, f)) == S_OK) hr = ctx->GetData(slot[1], &ts[1], 8, f);
        if (FAILED(hr)) {
            if (DeviceLost(hr)) {
                Fault("GetData failed (device removed?)", hr);
                g_restoreLag = false;  // this call already takes the game's path for this slot
                *ringR = ReadIndexForGameLag(w, r);
                return g_refs.origPoll(unused, SlotQuery(*ringR), data, size);
            }
            NoteError(hr);
        }
        ready = hr == S_OK;
        if (ready && data) std::memcpy(data, &dj, std::min<size_t>(size, sizeof(dj)));
    }
    const bool read = ShouldRead(lag, ready);
    AcquireSRWLockExclusive(&g_lock);
    Stats& s = g_acc.s;
    if (!s.gateCalls || lag < s.lagMin) s.lagMin = lag;
    if (!s.gateCalls || lag > s.lagMax) s.lagMax = lag;
    ++s.gateCalls;
    g_acc.lagSum += static_cast<uint64_t>(lag);
    s.dropped += static_cast<uint64_t>(dropped);
    ++(read ? s.reads : s.skips);
    ReleaseSRWLockExclusive(&g_lock);
    return read;  // false: the engine's skip path (R unchanged, read next frame)
}

void OnFrame(const FrameInput& in) {
    if (!g_inited) return;
    const int64_t now = NowUs();
    ID3D11Device* const dev = *g_refs.device;
    ID3D11DeviceContext* const ctx = Ctx();
    if (!g_created && !g_createFailed && dev && ctx) {
        g_created = CreateQueries(dev);
        g_createFailed = !g_created;
        g_dev = dev;
        if (g_created && g_gateOn) InitLatency(dev);
    }
    if (g_created && dev != g_dev && !g_faulted) Fault("the D3D11 device changed", S_OK);

    if (in.togglePressed) {
        if (in.abActive) {
            OPWS_LOG("GPU queue: an A/B test is running - press %s after it ends", KeyName(g_key).c_str());
        } else {
            g_bypass = !g_bypass;
            const char* why = !(g_created && g_gateOn) ? " - no effect: unavailable (see the startup lines)"
                              : g_faulted               ? " - no effect: off after a failure"
                              : in.mode == 0            ? " - no effect while Mode=0"
                                                        : "";
            OPWS_LOG("GPU queue %s (%s toggles)%s",
                     g_bypass ? "OFF: the game's pacing (waits for the frame just presented)" : "ON",
                     KeyName(g_key).c_str(), g_bypass ? "" : why);
        }
    }
    const bool usable = g_created && g_gateOn && !g_faulted;
    const Mode want = usable ? Effective(in.mode, g_bypass, g_dxgi != nullptr) : Mode::Off;
    if (want != Mode::Off) g_engaged = usable;
    if (want != g_mode) {
        OPWS_LOG("GPU queue: mode %s -> %s%s", ModeName(g_mode), ModeName(want),
                 in.abActive ? " (during an A/B run)" : "");
        g_mode = want;
    }
    if (in.releaseAt != g_releaseAt) {
        g_releaseAt = in.releaseAt;
        g_runway.Clear();
    }
    if (in.tailMs >= 0) g_runway.Add(in.tailMs, now);
    g_runwayMs = g_runway.WorstMs(now);
    g_maxRunwayMs = in.maxRunwayMs;
    g_runwayOk = g_markerOn && g_runwayMs >= 0 && g_runwayMs <= in.maxRunwayMs;
    if (in.quietWait != g_quiet) g_plannersFresh = false;  // relearn after the spin
    g_quiet = in.quietWait;
    ApplyLatency(g_mode == Mode::NoWait ? static_cast<uint32_t>(std::clamp(in.maxFrameLatency, 1, 3)) : 0);

    AcquireSRWLockExclusive(&g_lock);
    Stats& s = g_acc.s;
    s.active = g_created && !g_faulted;
    s.engaged = g_engaged;
    s.bypass = g_bypass;
    s.faulted = g_faulted;
    s.mode = g_mode;
    s.releaseAt = g_releaseAt;
    s.frameLatency = g_latNow;
    s.runwayMs = g_runwayMs;
    s.maxRunwayMs = g_maxRunwayMs;
    ReleaseSRWLockExclusive(&g_lock);

    if (!g_created || g_faulted || !ctx) return;
    if (g_gateOn && g_gen > 0) {  // the RHI Thread has issued the previous list: the game's pacing waits for this
        const int k = static_cast<int>((g_gen - 1) % kSets);
        ctx->End(g_endEvt[k]);
        g_endGen[k] = g_gen - 1;
    }
    if (g_measure) MeasureGap(ctx);
}

void OnTaa(CmdBuf* cb, int point) {
    if (!g_created || g_faulted || !g_markerOn || !cb || point != (g_releaseAt ? kBeforeTaa : kAfterTaa)) return;
    if (NodeHeader* h = AppendNode(cb, sizeof(MarkerNode), g_refs.grow, &RunMarker)) {
        auto* n = reinterpret_cast<MarkerNode*>(h);
        n->slot = static_cast<int>(g_gen % kSets);  // a second scene of the same list: its later End wins
        n->gen = g_gen;
    }
}

void BeforeSubmit() {
    if (!g_created || g_faulted) return;
    ID3D11DeviceContext* const ctx = Ctx();
    if (!ctx) return;
    Target t = Target::None;
    WaitResult r;
    if (g_engaged && g_gen > 0) {
        const uint64_t prev = g_gen - 1;
        const int k = static_cast<int>(prev % kSets);
        t = ChooseTarget(g_mode, MarkerIsPrevious(g_gen, g_marker[k].ranGen.load(std::memory_order_acquire)),
                         g_runwayOk, g_endGen[k] == prev);
        if (t != Target::None) {
            PaceIo io{ctx, t == Target::Marker ? g_marker[k].q : g_endEvt[k], S_OK};
            cpusave::WaitPlanner* planner = nullptr;
            if (g_quiet) {
                if (!g_plannersFresh) {
                    for (auto& p : g_planner) p.Reset(NowUs());
                    g_plannersFresh = true;
                }
                planner = &g_planner[t == Target::Marker ? 0 : 1];
            }
            const WaitIo wio{&io, &PacePoll, &PaceNow, &PaceSleep, &PacePause};
            r = QuietWait(wio, planner, kPaceTimeoutUs);
            if (planner) {
                if (r.ready)
                    planner->WaitDone(r.readyAtUs, NowUs());
                else
                    g_plannersFresh = false;  // timed out or failed: relearn
            }
            if (r.failed) {
                if (DeviceLost(io.hr)) {
                    Fault("GetData failed (device removed?)", io.hr);
                    return;
                }
                NoteError(io.hr);
            }
            if (r.timedOut && !g_loggedTimeout)
                OPWS_LOG("GPU queue: the wait for the previous frame timed out after %lld ms (logged once; minimized "
                         "or GPU hung?)",
                         static_cast<long long>(kPaceTimeoutUs / 1000));
            g_loggedTimeout = g_loggedTimeout || r.timedOut;
        }
    }
    if (g_gapOpen >= 0) {
        GapSet& s = g_gap[g_gapOpen];
        ctx->End(s.b);
        ctx->End(s.dj);
        s.state = 2;
        s.closedGen = g_gen;
        g_gapOpen = -1;
    }
    AcquireSRWLockExclusive(&g_lock);
    Stats& s = g_acc.s;
    ++s.frames;
    s.atMarker += t == Target::Marker ? 1 : 0;
    s.atListEnd += t == Target::ListEnd ? 1 : 0;
    s.waits += r.waitedUs > 0 ? 1 : 0;
    s.timeouts += r.timedOut ? 1 : 0;
    s.sleeps += static_cast<uint64_t>(r.sleeps);
    s.waitMs += static_cast<double>(r.waitedUs) / 1000.0;
    s.sleptMs += static_cast<double>(r.sleptUs) / 1000.0;
    ReleaseSRWLockExclusive(&g_lock);
}

void AfterSubmit() { ++g_gen; }

Stats Take() {
    AcquireSRWLockExclusive(&g_lock);
    Stats r = g_acc.s;
    const uint64_t lagSum = g_acc.lagSum;
    r.gaps = g_acc.gap.Count();
    r.gapAvgMs = g_acc.gap.Avg();
    r.gapP50Ms = g_acc.gap.Percentile(0.5);
    r.gapP95Ms = g_acc.gap.Percentile(0.95);
    r.gapMaxMs = g_acc.gap.Max();
    // keep the status, clear the counters
    Stats& s = g_acc.s;
    s.frames = s.atMarker = s.atListEnd = s.waits = s.timeouts = s.sleeps = s.errors = 0;
    s.waitMs = s.sleptMs = 0;
    s.gateCalls = s.reads = s.skips = s.dropped = s.unexpected = 0;
    s.lagMin = s.lagMax = 0;
    s.gapInvalid = 0;
    g_acc.lagSum = 0;
    g_acc.gap.Clear();
    ReleaseSRWLockExclusive(&g_lock);
    r.lagAvg = r.gateCalls ? static_cast<double>(lagSum) / static_cast<double>(r.gateCalls) : 0.0;
    return r;
}

HudInfo HudState() {
    HudInfo h;
    h.usable = g_inited && g_gateOn && !g_faulted && !g_createFailed;
    h.on = g_mode != Mode::Off;
    return h;
}

}  // namespace opwsu::gpuqueue
