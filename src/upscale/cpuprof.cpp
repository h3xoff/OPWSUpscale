#include "cpuprof.h"

#include <windows.h>

#include <atomic>

namespace opwsu::cpuprof {

namespace {

constexpr const char* kNames[kStampCount] = {
    "record scene", "wait main (Present kick)", "Present task head", "wait RHI", "pre-Present", "mod OnFrame",
    "Present", "GPU-timer readback", "end of head", "GPU queue wait", "submit", "between frames",
    "pre-update", "game update", "post-update", "wait render scene", "limiter + loop"};
constexpr Line kLineOf[kStampCount] = {kRender, kRender, kRender, kRender, kRender, kRender, kRender, kRender, kRender,
                                       kRender, kRender, kRender, kMain,   kMain,   kMain,   kMain,   kMain};
// A new frame of the line begins here (render: after the submit, one per Present; main: the game frame start).
constexpr Stamp kBoundary[kLineCount] = {kMFrameStart, kRSubmitEnd};

std::atomic<double> g_cycPerMs{0.0};
std::atomic<double> g_qpcPerMs{0.0};

struct LineState {  // the fields after `owner` are written only by the owning thread
    std::atomic<DWORD> owner{0};
    int last = -1;
    int64_t lastQpc = 0;
    uint64_t lastCyc = 0;
};
LineState g_lines[kLineCount];

std::atomic<uint64_t> g_wall[kStampCount];  // QPC ticks
std::atomic<uint64_t> g_cyc[kStampCount];
std::atomic<uint64_t> g_frames[kLineCount];
std::atomic<uint64_t> g_yields[kYieldCount];
std::atomic<DWORD> g_yieldTid[kYieldCount];
int64_t g_lastTake = 0;  // log thread only

int64_t Qpc() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}

double QpcPerMs() {
    double r = g_qpcPerMs.load(std::memory_order_relaxed);
    if (r <= 0) {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        r = static_cast<double>(f.QuadPart) / 1000.0;
        g_qpcPerMs.store(r, std::memory_order_relaxed);
    }
    return r;
}
}  // namespace

const char* YieldName(int y) {
    static constexpr const char* k[kYieldCount] = {"render GPU-timer readback", "Asset Manager", "Addon Manager"};
    return y >= 0 && y < kYieldCount ? k[y] : "?";
}

uint64_t ThreadCycles() {
    ULONG64 c = 0;
    QueryThreadCycleTime(GetCurrentThread(), &c);
    return c;
}

void Calibrate() {
    const double qpcPerMs = QpcPerMs();
    // The cycle clock runs at a constant reference rate; a spin that the scheduler interrupts counts fewer cycles
    // than wall time, so the best of three short spins is the rate.
    double best = 0;
    for (int i = 0; i < 3; ++i) {
        const int64_t q0 = Qpc();
        const uint64_t c0 = ThreadCycles();
        while (Qpc() - q0 < static_cast<int64_t>(20 * qpcPerMs)) {
        }
        const double ms = static_cast<double>(Qpc() - q0) / qpcPerMs;
        const double rate = static_cast<double>(ThreadCycles() - c0) / ms;
        if (rate > best) best = rate;
    }
    g_cycPerMs.store(best, std::memory_order_release);
}

bool Calibrated() { return g_cycPerMs.load(std::memory_order_acquire) > 0; }

double CyclesToMs(uint64_t c) {
    const double r = g_cycPerMs.load(std::memory_order_acquire);
    return r > 0 ? static_cast<double>(c) / r : 0.0;
}

Line LineOf(Stamp s) { return kLineOf[s]; }

void At(Stamp s) {
    if (s < 0 || s >= kStampCount) return;
    const Line line = kLineOf[s];
    LineState& l = g_lines[line];
    const DWORD tid = GetCurrentThreadId();
    DWORD owner = l.owner.load(std::memory_order_relaxed);
    if (!owner) {
        if (s != kBoundary[line]) return;  // start owning at a frame boundary
        l.owner.compare_exchange_strong(owner, tid);
        owner = l.owner.load(std::memory_order_relaxed);
    }
    if (owner != tid) return;
    const int64_t q = Qpc();
    const uint64_t c = ThreadCycles();
    if (l.last >= 0 && q >= l.lastQpc && c >= l.lastCyc) {
        g_wall[l.last].fetch_add(static_cast<uint64_t>(q - l.lastQpc), std::memory_order_relaxed);
        g_cyc[l.last].fetch_add(c - l.lastCyc, std::memory_order_relaxed);
    }
    if (s == kBoundary[line]) g_frames[line].fetch_add(1, std::memory_order_relaxed);
    l.last = s;
    l.lastQpc = q;
    l.lastCyc = c;
}

unsigned long LineOwner(Line line) { return g_lines[line].owner.load(std::memory_order_relaxed); }

void CountYield(Yield y) {
    if (y < 0 || y >= kYieldCount) return;
    g_yields[y].fetch_add(1, std::memory_order_relaxed);
    g_yieldTid[y].store(GetCurrentThreadId(), std::memory_order_relaxed);
}

unsigned long YieldThread(Yield y) {
    return y >= 0 && y < kYieldCount ? g_yieldTid[y].load(std::memory_order_relaxed) : 0;
}

Report Take() {
    Report r;
    uint64_t wall[kStampCount], cyc[kStampCount], yields[kYieldCount];
    for (int i = 0; i < kStampCount; ++i) {
        wall[i] = g_wall[i].exchange(0, std::memory_order_relaxed);
        cyc[i] = g_cyc[i].exchange(0, std::memory_order_relaxed);
    }
    for (int l = 0; l < kLineCount; ++l) r.frames[l] = g_frames[l].exchange(0, std::memory_order_relaxed);
    for (int y = 0; y < kYieldCount; ++y) yields[y] = g_yields[y].exchange(0, std::memory_order_relaxed);
    const double qpcPerMs = QpcPerMs();
    const int64_t now = Qpc();
    const int64_t prev = g_lastTake;
    g_lastTake = now;
    if (!prev) {  // first call: the counts cover an unknown span (startup) - drop them
        for (uint64_t& f : r.frames) f = 0;
        return r;
    }
    r.seconds = static_cast<double>(now - prev) / qpcPerMs / 1000.0;
    for (int y = 0; y < kYieldCount; ++y)
        r.yieldsPerSec[y] = r.seconds > 0 ? static_cast<double>(yields[y]) / r.seconds : 0.0;
    for (int i = 0; i < kStampCount; ++i) {
        const Line l = kLineOf[i];
        if (!r.frames[l]) continue;
        const double n = static_cast<double>(r.frames[l]);
        Segment s{kNames[i], static_cast<double>(wall[i]) / qpcPerMs / n, CyclesToMs(cyc[i]) / n};
        r.frameWallMs[l] += s.wallMs;
        r.frameCpuMs[l] += s.cpuMs;
        (l == kRender ? r.render : r.main).push_back(s);
    }
    return r;
}

}  // namespace opwsu::cpuprof
