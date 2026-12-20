#include "threadstats.h"

#include <windows.h>
#include <tlhelp32.h>

#include <algorithm>
#include <cstdio>

#include "cpuprof.h"

namespace opwsu {

namespace {
using NtQueryInformationThreadFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
constexpr ULONG kThreadQuerySetWin32StartAddress = 9;

int64_t NowUs() {
    LARGE_INTEGER c, f;
    QueryPerformanceCounter(&c);
    QueryPerformanceFrequency(&f);
    return static_cast<int64_t>(c.QuadPart / f.QuadPart * 1'000'000 + c.QuadPart % f.QuadPart * 1'000'000 / f.QuadPart);
}

uint64_t ToU64(const FILETIME& t) { return (static_cast<uint64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; }

// "module.dll+0x1234" for the thread's start routine.
std::string StartLabel(unsigned long tid) {
    static auto query = reinterpret_cast<NtQueryInformationThreadFn>(
        GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationThread"));
    char buf[MAX_PATH + 32];
    std::snprintf(buf, sizeof(buf), "thread %lu", tid);
    HANDLE h = OpenThread(THREAD_QUERY_INFORMATION, FALSE, tid);
    if (!h || !query) {
        if (h) CloseHandle(h);
        return buf;
    }
    void* start = nullptr;
    if (query(h, kThreadQuerySetWin32StartAddress, &start, sizeof(start), nullptr) >= 0 && start) {
        HMODULE m = nullptr;
        wchar_t path[MAX_PATH] = {};
        if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               static_cast<LPCWSTR>(start), &m) &&
            GetModuleFileNameW(m, path, MAX_PATH)) {
            const wchar_t* name = wcsrchr(path, L'\\');
            name = name ? name + 1 : path;
            std::snprintf(buf, sizeof(buf), "%ls+%#llx", name,
                          static_cast<unsigned long long>(static_cast<uint8_t*>(start) - reinterpret_cast<uint8_t*>(m)));
        }
    }
    CloseHandle(h);
    return buf;
}
}  // namespace

void ThreadSampler::SetRole(unsigned long tid, const char* role) {
    if (tid) roles_[tid] = role;
}

std::string ThreadSampler::Label(unsigned long tid, uint64_t created) {
    if (auto r = roles_.find(tid); r != roles_.end()) return r->second;
    CachedLabel& l = labels_[tid];
    if (l.text.empty() || l.created != created) l = {created, StartLabel(tid)};
    return l.text;
}

std::vector<ThreadCpu> ThreadSampler::Sample(unsigned long skipTid) {
    std::vector<ThreadCpu> out;
    if (!cycles_ && cpuprof::Calibrated()) {  // switch units once, at a sample boundary (no delta mixes them)
        cycles_ = true;
        lastCpu_.clear();
        lastProcCycles_ = 0;
    }
    const int64_t now = NowUs();
    const int64_t wallUs = lastUs_ ? now - lastUs_ : 0;
    lastUs_ = now;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
    if (snap == INVALID_HANDLE_VALUE) return out;
    std::unordered_map<unsigned long, CpuMark> cpu;
    THREADENTRY32 te{};
    te.dwSize = sizeof(te);
    const DWORD pid = GetCurrentProcessId();
    for (BOOL ok = Thread32First(snap, &te); ok; ok = Thread32Next(snap, &te)) {
        if (te.th32OwnerProcessID != pid || te.th32ThreadID == skipTid) continue;
        HANDLE h = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, te.th32ThreadID);
        if (!h) continue;
        FILETIME c, e, k, u;
        ULONG64 cycles = 0;
        // CPU time: the thread's cycle count (exact) once cpuprof is calibrated, else the clock-tick sampled times
        if (GetThreadTimes(h, &c, &e, &k, &u)) {
            if (!cycles_)
                cpu[te.th32ThreadID] = {ToU64(c), ToU64(k) + ToU64(u)};
            else if (QueryThreadCycleTime(h, &cycles))
                cpu[te.th32ThreadID] = {ToU64(c), cycles};
        }
        CloseHandle(h);
    }
    CloseHandle(snap);
    totalPct_ = 0;
    ULONG64 proc = 0;  // the whole process (every thread, this one and exited ones included)
    const bool procOk = cycles_ && QueryProcessCycleTime(GetCurrentProcess(), &proc);
    const uint64_t prevProc = lastProcCycles_;
    lastProcCycles_ = procOk ? proc : 0;
    if (wallUs > 0) {
        for (const auto& [tid, t] : cpu) {
            const auto prev = lastCpu_.find(tid);
            if (prev == lastCpu_.end() || prev->second.created != t.created || t.cpu < prev->second.cpu) continue;
            const uint64_t d = t.cpu - prev->second.cpu;
            const double ms = cycles_ ? cpuprof::CyclesToMs(d) : static_cast<double>(d) / 10'000.0;
            const double pct = 100.0 * ms * 1000.0 / static_cast<double>(wallUs);
            if (!procOk) totalPct_ += pct;
            out.push_back({tid, pct, Label(tid, t.created)});
        }
        for (auto it = labels_.begin(); it != labels_.end();)  // forget exited threads
            it = cpu.count(it->first) ? std::next(it) : labels_.erase(it);
        std::sort(out.begin(), out.end(), [](const ThreadCpu& a, const ThreadCpu& b) { return a.corePct > b.corePct; });
        if (procOk && prevProc && proc >= prevProc)
            totalPct_ = 100.0 * cpuprof::CyclesToMs(proc - prevProc) * 1000.0 / static_cast<double>(wallUs);
    }
    lastCpu_ = std::move(cpu);
    return out;
}

}  // namespace opwsu
