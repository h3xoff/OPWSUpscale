#pragma once
// Phase 7b: CPU savings found by the Phase 7a timelines (each one optional, live-switchable, A/B by key).
//
// 1. GPU-timer wait. After Present the render thread reads the engine's GPU timer queries (FUN_140455CD0), spinning
//    on ID3D11DeviceContext::GetData until the GPU has finished the frame. Every try flushes the context, which
//    keeps the driver's submission threads busy too. When GPU-bound that is ~3.3 ms of one core per frame, plus the
//    driver's share. The three GetData calls of that function are redirected here: the same wait (the thread
//    resumes close to when the query is ready: the sleep ends a margin early), but asleep for most of it: polls
//    without a flush, a high-resolution timer sleep until shortly before the expected end, then polls (as the game).
//    DONOTFLUSH is safe here: the hook only runs after 0x4568B8's flushing poll found the slot's disjoint query done,
//    and that slot's End calls ran in an earlier RHI batch, before Present. (With the GPU queue on, 0x4568B8 is its
//    gate, which lets the engine read a slot only once all three of its queries are done: these polls find them
//    ready, the waits drop to ~0, and the GPU queue's pacer does the frame's wait instead.)
// 2. Asset Manager yield loop. While it has work pending, the streaming thread loops on SwitchToThread (up to
//    ~1 million calls per second during loads). After 1 ms of passes that did nothing (each under 20 us), it sleeps
//    0.1 ms per pass; any pass that takes longer (it worked) ends the streak.
#include <cstdint>

namespace opwsu::cpusave {

// ---- pure logic (unit tested) ----

// When to sleep during the per-frame wait (whose end is unknown). The expected length is the shortest of the frame
// waits of the last 250 ms, zeros included (a frame whose result was already there): any recent frame without a
// wait, or fewer than 4 recent frames, means no sleep. The sleep ends a margin before the expected end (the timer's
// lateness x 1.25 + 150 us; the lateness is the worst recent one, capped at 1 ms, halving every 0.5 s).
class WaitPlanner {
public:
    static constexpr int kHistory = 16;
    static constexpr int64_t kMinSleepUs = 200, kMaxSleepUs = 4000, kMaxAgeUs = 250'000;
    static constexpr int64_t kLateCapUs = 1000, kLateHalfLifeUs = 500'000, kLateStartUs = 500;
    void Reset(int64_t nowUs);
    // Microseconds to sleep now, `elapsedUs` into the frame's wait (0 = poll instead).
    int64_t SleepUs(int64_t elapsedUs, int64_t nowUs) const;
    void WaitDone(int64_t totalUs, int64_t nowUs);  // one per frame, 0 when there was no wait
    void Slept(int64_t askedUs, int64_t actualUs, int64_t nowUs);
    int64_t ExpectUs(int64_t nowUs) const;  // 0 = no sleeping (see above)
    int64_t MarginUs(int64_t nowUs) const;

private:
    struct Entry {
        int64_t us = 0, at = 0;
    };
    Entry recent_[kHistory] = {};
    int count_ = 0, pos_ = 0;
    double late_ = kLateStartUs;
    int64_t lateAt_ = 0;
};

// Asset Manager: sleep instead of yielding once a streak of empty passes (each under 20 us from the end of the
// previous yield/sleep to the next call) lasts 1 ms.
class YieldThrottle {
public:
    static constexpr int64_t kEmptyPassUs = 20, kStreakUs = 1000, kSleepUs = 100;
    bool ShouldSleep(int64_t nowUs);  // on every call, before yielding
    void Done(int64_t nowUs);         // after every yield or sleep

private:
    int64_t start_ = 0, last_ = 0;
};

// ---- runtime ----
using PollFn = bool (*)(void* unused, void** query, void* data, uint32_t size);  // FUN_14044F6E0
using YieldFn = int (*)(uint32_t);                                                // FUN_14046FBA0
// `context` = the engine's global ID3D11DeviceContext* (the one FUN_14044F6E0 reads).
void InitGpuWait(PollFn orig, void* const* context);
void InitAssetYield(YieldFn orig);
bool HookPoll(void* unused, void** query, void* data, uint32_t size);
int HookAssetYield(uint32_t mode);
void SetEnabled(bool gpuWait, bool assetSleep);
// High-resolution timer sleep of the calling thread (falls back to a yield when the timer cannot be created).
void SleepUs(int64_t us);

struct Stats {
    double seconds = 0;  // span since the previous Take (0 on the first call)
    bool gpuWaitAvailable = false, assetAvailable = false;
    bool gpuWaitOn = false, assetSleepOn = false;
    uint64_t polls = 0;       // GetData calls through the hook
    uint64_t waits = 0;       // ... whose first try was not ready
    double waitMs = 0;        // total time in those waits
    double sleptMs = 0;       // of which asleep on the timer
    uint64_t sleeps = 0;
    uint64_t reflushes = 0;   // the game's own GetData (with a flush) after 2 ms not ready (or awake)
    uint64_t reflushHits = 0; // ... that found the result (DONOTFLUSH polls had not seen it)
    uint64_t assetYields = 0, assetSleeps = 0;
};
Stats Take();

}  // namespace opwsu::cpusave
