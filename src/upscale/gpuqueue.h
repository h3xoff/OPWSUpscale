#pragma once
// GPU queue (0.10.0): the GPU no longer idles between frames.
//
// After Present the engine reads the GPU timers of the frame it has just presented (FUN_140455CD0, read lag 1) and
// spins until the GPU has finished that frame; only then does it hand the next command list to the RHI Thread. The
// GPU idles from the end of one list until the render thread has woken up, submitted the next list and the RHI Thread
// has issued its first commands: the "GPU gap". Three parts, all on the render thread while the RHI Thread is idle
// (except the release marker, which the RHI Thread executes as a node of the list):
//  - Readback gate (the call at 0x4568B8, after Present): the engine reads a slot only once all three of its queries
//    are done (polled without a flush); otherwise it skips it for this frame through its own skip path (the call
//    returns false). The read lag settles at 2, so the engine never waits. A lag above the target + 1 (frames where
//    the readback did not run) moves R forward.
//  - Pacer (the list submit): the frame's wait moves here.
//      mode 0 (and the ToggleKey's OFF): waits for an EVENT query ended right after the previous list (the game's
//              own pacing: the next list starts once the GPU has finished the previous one);
//      mode 1: waits until the GPU reaches the release marker, an EVENT node appended to the previous list after (or
//              before) the TAA/upscaler, as long as the GPU work after the marker (measured by the GPU pass timers) is
//              at most MaxRunwayMs; otherwise, and in frames without a marker, as mode 0;
//      mode 2: never waits; IDXGIDevice1::SetMaximumFrameLatency bounds the queue (restored when leaving mode 2).
//    The wait sleeps like the CPU savings' GPU-timer wait ([CPU] QuietGpuWait), or spins like the game with it off.
//  - Measurement: a TIMESTAMP_DISJOINT bracket from before Present to the next submit gives the GPU gap.
// A GetData failure on a removed device turns all of it off for the session: the gate passes the engine's call
// through again (moving R back to lag 1 once, so the engine's own wait comes back) and the pacer stops.
#include <cstdint>
#include <optional>

#include "cmdbuf.h"
#include "cpusave.h"

struct ID3D11Device;
struct ID3D11DeviceContext;

namespace opwsu::gpuqueue {

// ---- pure logic (unit tested) ----

enum class Mode : int { Off = 0, EarlyRelease = 1, NoWait = 2 };
enum class Target : int { None, Marker, ListEnd };  // what the pacer waits for
const char* ModeName(Mode m);

constexpr uint32_t kRingMask = 15;  // the engine's ring of 16 GPU-timer slots
// Read lag of slot r once W has been advanced past this frame's slot: 0 = this frame's list (not submitted), 1 = the
// list the GPU has just been given before Present (the game's steady state), 15 = ring full (r == w).
int LagOf(uint32_t w, uint32_t r);
// The lag the gate keeps: 2 for modes 0/1 (one frame later than the game), n + 1 for mode 2 (n = frame latency).
int TargetLag(Mode m, int maxFrameLatency);
// R after the gate's catch-up: a lag above maxLag drops the older slots (reads them never) down to targetLag.
uint32_t ReadIndexAfterDrop(uint32_t w, uint32_t r, int targetLag, int maxLag);
// R for the game's own path again (after a fault): lag 1 (the engine then waits for that slot, as the game does).
uint32_t ReadIndexForGameLag(uint32_t w, uint32_t r);
// The engine may read the slot (all three queries done); lag 0 never.
bool ShouldRead(int lag, bool ready);
Mode Effective(int iniMode, bool bypass, bool latencyAvailable);  // mode 2 without IDXGIDevice1 -> mode 1
// The release marker that last ran (generation ranGen) is the previous list's: list generations count the lists handed
// over through the submit hook; a list submitted another way (the engine's early or synchronous submits) does not
// advance it, so its marker carries the current generation and is not trusted (the pacer waits for the list end).
bool MarkerIsPrevious(uint64_t gen, uint64_t ranGen);
// markerRan: the previous list's release marker ran on the RHI Thread; runwayOk: the GPU work after it is short
// enough; endIssued: the previous list's end event was ended.
Target ChooseTarget(Mode m, bool markerRan, bool runwayOk, bool endIssued);
// GPU ms between two timestamps of one disjoint bracket; nullopt when unusable (clock change, no frequency, reversed,
// over a second).
std::optional<double> GapMs(uint64_t a, uint64_t b, uint64_t frequency, bool disjoint);

// Milliseconds in 0.025 ms bins up to 50 ms (above: counted in the average and the maximum only).
class MsHistogram {
public:
    static constexpr double kBinMs = 0.025;
    static constexpr int kBins = 2000;
    void Add(double ms);
    void Clear();
    uint64_t Count() const { return count_; }
    double Avg() const { return count_ ? sum_ / static_cast<double>(count_) : 0.0; }
    double Max() const { return max_; }
    double Percentile(double p) const;  // centre of the bin holding the p-quantile (0 when empty)

private:
    uint32_t bins_[kBins] = {};
    uint64_t over_ = 0, count_ = 0;
    double sum_ = 0, max_ = 0;
};

// The GPU work left after the release marker, per frame: known once 4 frames of the last 0.5 s were measured; the
// worst of them (the last 16) decides.
class RunwayCheck {
public:
    static constexpr int kHistory = 16, kMinFresh = 4;
    static constexpr int64_t kMaxAgeUs = 500'000;
    void Clear() { count_ = pos_ = 0; }
    void Add(double ms, int64_t nowUs);
    double WorstMs(int64_t nowUs) const;  // -1 = unknown

private:
    struct Entry {
        double ms = 0;
        int64_t at = 0;
    };
    Entry recent_[kHistory] = {};
    int count_ = 0, pos_ = 0;
};

// IDXGIDevice1::SetMaximumFrameLatency bookkeeping: want 0 = the game's (original) value.
class LatencyControl {
public:
    struct Action {
        bool set = false;
        uint32_t value = 0;
    };
    Action Update(uint32_t want, uint32_t original);

private:
    uint32_t applied_ = 0;  // 0 = the original is in effect
};

// The pacer's wait, with its I/O injected (tests: a fake clock and query).
struct WaitIo {
    void* user = nullptr;
    int (*poll)(void* user, bool flush) = nullptr;  // 1 = ready, 0 = not yet, -1 = failed
    int64_t (*now)(void* user) = nullptr;           // microseconds
    void (*sleep)(void* user, int64_t us) = nullptr;
    void (*pause)(void* user) = nullptr;            // between two awake polls
};
struct WaitResult {
    bool ready = false, failed = false, timedOut = false;
    int64_t waitedUs = 0;   // start of the wait -> its end
    int64_t readyAtUs = 0;  // start -> when it became ready (the middle of the sleep it was found after): planner input
    int64_t sleptUs = 0;
    int sleeps = 0, reflushes = 0;
};
constexpr int64_t kReflushUs = 2000;  // awake and not ready this long: one flushing poll
// With a planner: polls without a flush, asleep for most of the expected wait (cpusave::WaitPlanner), one flushing
// poll per 2 ms awake. Without: the game's way (a flushing poll after each pause). Gives up after timeoutUs.
WaitResult QuietWait(const WaitIo& io, cpusave::WaitPlanner* planner, int64_t timeoutUs);

// ---- runtime ----

using PollFn = cpusave::PollFn;  // FUN_14044F6E0
enum Point : int { kBeforeTaa, kAfterTaa };  // where the TAA hook offers the release marker

struct Refs {
    ID3D11Device* const* device = nullptr;
    ID3D11DeviceContext* const* context = nullptr;
    // the readback gate (all set, or no gate: the pacer then never runs, the measurement still does)
    uint32_t* ringW = nullptr;
    uint32_t* ringR = nullptr;
    uint8_t* ringSlots = nullptr;
    PollFn origPoll = nullptr;
    void* const* swapChain = nullptr;  // IDXGISwapChain* global (diagnostics only; may be null)
    GrowFn grow = nullptr;             // command list growth (nullptr: no release marker)
};
// Install time, before the game's threads run (the list submit hook must be installed).
void Init(const Refs& refs, bool measure, uint32_t toggleKey);

// Replaces the call at 0x4568B8 (same signature as FUN_14044F6E0).
bool Gate(void* unused, void** query, void* data, uint32_t size);

struct FrameInput {
    int mode = 1;                // live [GpuQueue] settings
    int maxFrameLatency = 1;
    int releaseAt = 0;
    float maxRunwayMs = 1.f;
    bool quietWait = true;       // [CPU] QuietGpuWait and not switched off by its key
    bool togglePressed = false;  // the ToggleKey
    bool abActive = false;       // a scale or experiment A/B is running (the key is refused)
    double tailMs = -1;          // newest GPU ms from the release point to the list end (-1 = no new frame)
};
// Render thread before Present (RHI Thread idle).
void OnFrame(const FrameInput& in);
// Recording thread, in the TAA hook: appends the release marker to `cb` when `point` is the live release point.
void OnTaa(CmdBuf* cb, int point);
// Render thread around the list submit (RHI Thread idle before it).
void BeforeSubmit();
void AfterSubmit();

struct Stats {
    bool available = false;      // Init ran
    bool gateOn = false;         // the readback gate is installed: pacing possible
    bool markerOn = false;       // the release marker can be recorded
    bool measure = false;        // the gap is measured
    uint32_t toggleKey = 0;      // the ToggleKey in use (0 = none)
    bool active = false;         // queries created, device fine
    bool engaged = false;        // the gate keeps lag 2 and the pacer paces (from the first frame not in mode 0)
    bool bypass = false, faulted = false;
    Mode mode = Mode::Off;       // in effect now
    int releaseAt = 0;
    uint32_t frameLatency = 0;   // set by mode 2 (0 = the game's)
    double runwayMs = -1;        // worst recent GPU ms after the release point (-1 = unknown)
    float maxRunwayMs = 0;
    uint64_t frames = 0;         // list submits
    uint64_t atMarker = 0, atListEnd = 0;
    uint64_t waits = 0, timeouts = 0, sleeps = 0, errors = 0;
    double waitMs = 0, sleptMs = 0;
    uint64_t gateCalls = 0, reads = 0, skips = 0, dropped = 0, unexpected = 0;
    double lagAvg = 0;
    int lagMin = 0, lagMax = 0;
    uint64_t gaps = 0, gapInvalid = 0;
    double gapAvgMs = 0, gapP50Ms = 0, gapP95Ms = 0, gapMaxMs = 0;
};
// Log thread: the window since the previous call.
Stats Take();

// What the HUD shows (render thread; reads only, unlike Take).
struct HudInfo {
    bool usable = false;  // the readback gate is installed and the queue is not off after a failure
    bool on = false;      // a mode other than 0 is in effect (not off by the ToggleKey, Mode is not 0)
};
HudInfo HudState();

}  // namespace opwsu::gpuqueue
