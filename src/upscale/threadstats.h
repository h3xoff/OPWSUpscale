#pragma once
// Per-thread CPU load of the game process (Phase 0): a thread at ~100% of one core is a CPU bottleneck that
// upscaling cannot remove.
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace opwsu {

struct ThreadCpu {
    unsigned long tid = 0;
    double corePct = 0;  // CPU time / wall time since the previous sample, in % of one core
    std::string label;
};

class ThreadSampler {
public:
    // Known roles, shown instead of the start address.
    void SetRole(unsigned long tid, const char* role);
    // Load of every thread since the previous call, busiest first (the first call only primes and returns empty).
    // `skipTid` (the caller) is left out.
    std::vector<ThreadCpu> Sample(unsigned long skipTid);
    // The whole process in the last Sample, in % of one core (cycle mode; otherwise the sum of the listed threads).
    double TotalPct() const { return totalPct_; }

private:
    // Thread ids are reused by Windows: everything cached per id also keeps the thread's creation time.
    struct CpuMark {
        uint64_t created = 0;
        uint64_t cpu = 0;
    };
    struct CachedLabel {
        uint64_t created = 0;
        std::string text;
    };
    std::string Label(unsigned long tid, uint64_t created);
    std::unordered_map<unsigned long, CpuMark> lastCpu_;
    std::unordered_map<unsigned long, CachedLabel> labels_;
    std::unordered_map<unsigned long, std::string> roles_;
    int64_t lastUs_ = 0;
    double totalPct_ = 0;
    uint64_t lastProcCycles_ = 0;
    bool cycles_ = false;  // CpuMark::cpu holds cycles (QueryThreadCycleTime) rather than 100 ns units
};

}  // namespace opwsu
