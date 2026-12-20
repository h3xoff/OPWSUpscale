#include "cpusave.h"

#include <windows.h>
#include <d3d11.h>
#include <immintrin.h>

#include <algorithm>
#include <atomic>
#include <cmath>

#include "cpuprof.h"

namespace opwsu::cpusave {

// ---- pure logic ----

void WaitPlanner::Reset(int64_t nowUs) {
    count_ = pos_ = 0;
    late_ = kLateStartUs;
    lateAt_ = nowUs;
}

int64_t WaitPlanner::ExpectUs(int64_t nowUs) const {
    int64_t best = -1;
    int fresh = 0;
    for (int i = 0; i < std::min(count_, kHistory); ++i) {
        const Entry& e = recent_[i];
        if (nowUs - e.at > kMaxAgeUs || e.at > nowUs) continue;
        ++fresh;
        if (best < 0 || e.us < best) best = e.us;
    }
    return fresh >= kHistory / 4 ? best : 0;
}

int64_t WaitPlanner::MarginUs(int64_t nowUs) const {
    const double age = static_cast<double>(std::max<int64_t>(nowUs - lateAt_, 0));
    const double late = late_ * std::exp2(-age / static_cast<double>(kLateHalfLifeUs));
    return static_cast<int64_t>(late * 1.25) + 150;
}

int64_t WaitPlanner::SleepUs(int64_t elapsedUs, int64_t nowUs) const {
    const int64_t expect = ExpectUs(nowUs);
    if (expect <= 0) return 0;
    const int64_t rest = expect - elapsedUs - MarginUs(nowUs);
    return rest >= kMinSleepUs ? std::min(rest, kMaxSleepUs) : 0;
}

void WaitPlanner::WaitDone(int64_t totalUs, int64_t nowUs) {
    recent_[pos_] = {std::max<int64_t>(totalUs, 0), nowUs};
    pos_ = (pos_ + 1) % kHistory;
    if (count_ < kHistory) ++count_;
}

void WaitPlanner::Slept(int64_t askedUs, int64_t actualUs, int64_t nowUs) {
    if (askedUs <= 0 || actualUs < 0) return;
    const double late = static_cast<double>(std::clamp<int64_t>(actualUs - askedUs, 0, kLateCapUs));
    const double cur = (MarginUs(nowUs) - 150) / 1.25;  // the decayed peak now
    if (late >= cur) {
        late_ = late;
        lateAt_ = nowUs;
    }
}

bool YieldThrottle::ShouldSleep(int64_t nowUs) {
    if (!last_ || nowUs - last_ > kEmptyPassUs) start_ = nowUs;  // the pass since the last yield did some work
    return nowUs - start_ >= kStreakUs;
}

void YieldThrottle::Done(int64_t nowUs) { last_ = nowUs; }

// ---- runtime ----

namespace {

PollFn g_origPoll = nullptr;
void* const* g_context = nullptr;
YieldFn g_origYield = nullptr;
std::atomic<bool> g_gpuWaitOn{false}, g_assetSleepOn{false};

// render thread only (FUN_140455CD0 runs there): the planner and the frame being read (3 polls per frame)
WaitPlanner g_planner;
bool g_plannerOn = false;
bool g_frameOpen = false;
int g_frameSmallPolls = 0;
int64_t g_frameWaitStart = 0;  // first not-ready poll of the frame (0 = none yet)
int64_t g_frameWaitEnd = 0;    // when the frame's last wait ended (estimated when found ready right after a sleep)

thread_local YieldThrottle t_throttle;
// One waitable timer per sleeping thread, closed when the thread exits: the static CRT runs thread_local destructors
// from this module's TLS callback at thread exit (a DLL with static TLS still gets its thread notifications;
// DisableThreadLibraryCalls does not stop them).
struct ThreadTimer {
    HANDLE h = nullptr;
    bool tried = false;
    ~ThreadTimer() {
        if (h) CloseHandle(h);
    }
};
thread_local ThreadTimer t_timer;

std::atomic<uint64_t> g_polls{0}, g_waits{0}, g_waitUs{0}, g_sleptUs{0}, g_sleeps{0}, g_reflushes{0}, g_reflushHits{0};
std::atomic<uint64_t> g_assetYields{0}, g_assetSleeps{0};
int64_t g_lastTake = 0;  // log thread only

constexpr int64_t kReflushUs = 2000;  // not ready this long (polling, awake) without a flush: the game's call once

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

// FUN_140455CD0 polls the slot's disjoint query (16 bytes; already found done by 0x4568B8), then its two timestamps
// (8 bytes each). The frame's wait is the not-ready time of the last two.
void FrameEnd(int64_t now) {
    g_planner.WaitDone(g_frameWaitStart ? g_frameWaitEnd - g_frameWaitStart : 0, now);
    g_frameOpen = false;
}
}  // namespace

void SleepUs(int64_t us) {
    ThreadTimer& t = t_timer;
    if (!t.tried) {  // high resolution (Windows 10 1803+), else a normal waitable timer
        t.tried = true;
        t.h = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
        if (!t.h) t.h = CreateWaitableTimerExW(nullptr, nullptr, 0, TIMER_ALL_ACCESS);
    }
    LARGE_INTEGER due;
    due.QuadPart = -us * 10;
    if (t.h && SetWaitableTimerEx(t.h, &due, 0, nullptr, nullptr, nullptr, 0))
        WaitForSingleObject(t.h, INFINITE);
    else
        SwitchToThread();
}

void InitGpuWait(PollFn orig, void* const* context) {
    g_origPoll = orig;
    g_context = context;
}

void InitAssetYield(YieldFn orig) { g_origYield = orig; }

void SetEnabled(bool gpuWait, bool assetSleep) {
    g_gpuWaitOn.store(gpuWait && g_origPoll, std::memory_order_relaxed);
    g_assetSleepOn.store(assetSleep && g_origYield, std::memory_order_relaxed);
}

bool HookPoll(void* unused, void** query, void* data, uint32_t size) {
    auto* ctx = g_context ? static_cast<ID3D11DeviceContext*>(*g_context) : nullptr;
    if (!g_gpuWaitOn.load(std::memory_order_relaxed) || !ctx || !query || !*query) {
        g_plannerOn = false;  // relearn after being off: the waits may have changed meanwhile
        return g_origPoll(unused, query, data, size);
    }
    int64_t now = NowUs();
    if (!g_plannerOn) {
        g_planner.Reset(now);
        g_plannerOn = true;
        g_frameOpen = false;
    }
    if (size == 16) {  // a frame's readback starts
        g_frameOpen = true;
        g_frameSmallPolls = 0;
        g_frameWaitStart = g_frameWaitEnd = 0;
    }
    const bool lastOfFrame = g_frameOpen && size == 8 && ++g_frameSmallPolls == 2;
    g_polls.fetch_add(1, std::memory_order_relaxed);
    auto* q = static_cast<ID3D11Asynchronous*>(*query);
    HRESULT hr = ctx->GetData(q, data, size, D3D11_ASYNC_GETDATA_DONOTFLUSH);
    if (hr == S_OK) {
        if (lastOfFrame) FrameEnd(NowUs());
        return true;
    }
    if (FAILED(hr)) {
        g_frameOpen = false;
        return g_origPoll(unused, query, data, size);
    }
    const int64_t t0 = now;
    if (g_frameOpen && !g_frameWaitStart) g_frameWaitStart = t0;
    const int64_t base = g_frameOpen ? g_frameWaitStart : t0;
    int64_t lastFlush = t0, slept = 0, readyAt = 0;
    bool ok = false;
    for (;;) {
        const int64_t sleep = g_planner.SleepUs(now - base, now);
        int64_t sleptFrom = 0, sleptTo = 0;
        if (sleep > 0) {
            SleepUs(sleep);
            sleptFrom = now;
            sleptTo = NowUs();
            g_planner.Slept(sleep, sleptTo - now, sleptTo);
            slept += sleptTo - now;
            g_sleeps.fetch_add(1, std::memory_order_relaxed);
            lastFlush = sleptTo;  // the safety window counts awake polling only
        } else {
            for (int i = 0; i < 32; ++i) _mm_pause();  // as the game: poll without giving up the core
        }
        hr = ctx->GetData(q, data, size, D3D11_ASYNC_GETDATA_DONOTFLUSH);
        if (hr == S_OK) {
            ok = true;
            // ready at the first poll after a sleep: it became ready somewhere during the sleep. Learning the middle
            // (not the wake) halves an oversleep every frame when the waits get shorter.
            readyAt = sleptTo ? sleptFrom + (sleptTo - sleptFrom) / 2 : NowUs();
            break;
        }
        if (FAILED(hr)) break;
        now = NowUs();
        if (now - lastFlush >= kReflushUs) {  // safety: the game's own call (with a flush)
            lastFlush = now;
            g_reflushes.fetch_add(1, std::memory_order_relaxed);
            if (g_origPoll(unused, query, data, size)) {
                g_reflushHits.fetch_add(1, std::memory_order_relaxed);
                ok = true;
                readyAt = NowUs();
                break;
            }
        }
    }
    now = NowUs();
    g_waits.fetch_add(1, std::memory_order_relaxed);
    g_waitUs.fetch_add(static_cast<uint64_t>(now - t0), std::memory_order_relaxed);
    g_sleptUs.fetch_add(static_cast<uint64_t>(slept), std::memory_order_relaxed);
    if (!ok) {  // a failed device: the game's call, as before
        g_frameOpen = false;
        return g_origPoll(unused, query, data, size);
    }
    if (g_frameOpen) g_frameWaitEnd = readyAt;
    if (lastOfFrame) FrameEnd(now);
    return true;
}

int HookAssetYield(uint32_t mode) {
    g_assetYields.fetch_add(1, std::memory_order_relaxed);
    cpuprof::CountYield(cpuprof::kYieldAsset);
    if (mode != 0 || !g_assetSleepOn.load(std::memory_order_relaxed)) return g_origYield(mode);
    int r = 1;  // SwitchToThread's "another thread ran" (the caller ignores the result)
    if (t_throttle.ShouldSleep(NowUs())) {
        SleepUs(YieldThrottle::kSleepUs);
        g_assetSleeps.fetch_add(1, std::memory_order_relaxed);
    } else {
        r = g_origYield(mode);
    }
    t_throttle.Done(NowUs());
    return r;
}

Stats Take() {
    Stats s;
    const int64_t now = NowUs();
    s.seconds = g_lastTake ? static_cast<double>(now - g_lastTake) / 1e6 : 0.0;
    g_lastTake = now;
    s.gpuWaitAvailable = g_origPoll != nullptr;
    s.assetAvailable = g_origYield != nullptr;
    s.gpuWaitOn = g_gpuWaitOn.load(std::memory_order_relaxed);
    s.assetSleepOn = g_assetSleepOn.load(std::memory_order_relaxed);
    s.polls = g_polls.exchange(0, std::memory_order_relaxed);
    s.waits = g_waits.exchange(0, std::memory_order_relaxed);
    s.waitMs = static_cast<double>(g_waitUs.exchange(0, std::memory_order_relaxed)) / 1000.0;
    s.sleptMs = static_cast<double>(g_sleptUs.exchange(0, std::memory_order_relaxed)) / 1000.0;
    s.sleeps = g_sleeps.exchange(0, std::memory_order_relaxed);
    s.reflushes = g_reflushes.exchange(0, std::memory_order_relaxed);
    s.reflushHits = g_reflushHits.exchange(0, std::memory_order_relaxed);
    s.assetYields = g_assetYields.exchange(0, std::memory_order_relaxed);
    s.assetSleeps = g_assetSleeps.exchange(0, std::memory_order_relaxed);
    return s;
}

}  // namespace opwsu::cpusave
