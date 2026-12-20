#include "passtimers.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>

#include "cmdbuf.h"
#include "cpuprof.h"
#include "log.h"
#include "memory.h"

namespace opwsu::passtimers {

namespace {

constexpr int kSlotCount = 8;
constexpr int kMaxSeq = 80;              // markers per frame
constexpr uint64_t kStaleFrames = 240;   // a slot whose list never ran (dropped) is recycled after this many frames
bool g_cycles = false;  // RHI Thread CPU cycles at each mark (set once at install, [Diagnostics] CpuDetail)

struct Slot {
    ID3D11Query* disjoint = nullptr;
    ID3D11Query* ts[kMaxSeq] = {};
    ID3D11Query* tsEnd = nullptr;
    ID3D11Query* stats[kMaxSeq] = {};
    // Recording thread (before the list runs).
    uint16_t id[kMaxSeq] = {};
    int count = 0;
    bool statsOn = false;
    uint64_t takenFrame = 0;
    int tag = -1;  // experiment A/B window this scene belongs to (-1 = none)
    // RHI Thread (published by state = 2).
    uint8_t ran[kMaxSeq] = {};
    uint8_t statsRan[kMaxSeq] = {};
    int64_t cpu[kMaxSeq] = {};
    int64_t cpuEnd = 0;
    uint64_t cyc[kMaxSeq] = {};  // the RHI Thread's own CPU time (cycles) at the same points
    uint64_t cycEnd = 0;
    int lastStats = -1;
    std::atomic<int> state{0};  // 0 free, 1 recorded (list pending), 2 list ended (read back pending)
};

struct MarkNode {
    NodeHeader header;
    Slot* slot;
    int pos;
};
static_assert(alignof(MarkNode) <= 8);

struct Label {
    char name[40] = {};
    int pass = 0;
    // Report order inside the pass: the coarse label first (block -1), then registration order; the labels of one
    // loop (consecutive AddLabel calls with the same repeats) interleave by iteration: cascade 1, draws 1, cascade 2...
    int block = -1, iteration = 0, member = 0;
};
int g_registered = 0;                                  // AddLabel calls so far
int g_loopBlock = -1, g_loopRepeats = 0, g_loopPass = 0, g_loopMembers = 0;

const EngineRefs* g_eng = nullptr;
bool g_enabled = false;
bool g_created = false;
Slot g_slots[kSlotCount];
std::atomic<Slot*> g_rhiSlot{nullptr};  // slot of the list the RHI Thread is executing

Label g_labels[kMaxLabels];
int g_labelCount = kMarkCount;  // 0..kListEnd are the coarse marks

// Recording/render thread.
std::atomic<DWORD> g_recTid{0};  // thread of the last scene start (other threads' probes are ignored)
Slot* g_cur = nullptr;           // this frame's slot (taken at the scene start)
bool g_closed = false;  // the first scene's range is complete (composite) or a second scene began: no more marks
uint8_t g_occ[kMaxLabels] = {};  // runs of each looping probe in this scene
uint64_t g_frame = 0;
std::atomic<bool> g_statsWanted{false};
bool g_statsReady = false;
bool g_statsFailed = false;  // creating the statistics queries failed: not retried
double g_tailMs[kListEnd] = {};  // per coarse mark: GPU ms to the list end in the newest frame read (render thread)
bool g_tailNew[kListEnd] = {};

SRWLOCK g_lock = SRWLOCK_INIT;
struct Sum {
    double ms = 0, cpu = 0, cyc = 0, ia = 0, cp = 0, ps = 0, cs = 0;
    uint64_t ran = 0, statFrames = 0;
};
uint64_t g_frames = 0;
uint64_t g_statFrames = 0;  // frames measured with pipeline statistics on
double g_total = 0;
Sum g_sum[kMaxLabels];
double g_qpcToMs = 0;

// Experiment A/B windows (tagged scenes), under g_lock; g_tag is the render thread's.
constexpr int kMaxTags = 128;
int g_tag = -1;
struct TagSum {
    uint64_t frames = 0;
    double total = 0;
    double ms[kMaxLabels] = {};
};
TagSum g_tags[kMaxTags];

int64_t Qpc() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}

void RunMark(void* raw) {
    auto* n = static_cast<MarkNode*>(raw);
    ID3D11DeviceContext* ctx = *g_eng->context;
    if (!ctx) return;
    Slot* s = n->slot;
    const int p = n->pos;
    if (p == 0) {
        ctx->Begin(s->disjoint);
        s->lastStats = -1;
        g_rhiSlot.store(s, std::memory_order_release);
    }
    ctx->End(s->ts[p]);
    s->cpu[p] = Qpc();
    s->cyc[p] = g_cycles ? cpuprof::ThreadCycles() : 0;
    s->ran[p] = 1;
    if (s->statsOn) {
        if (s->lastStats >= 0) ctx->End(s->stats[s->lastStats]);
        ctx->Begin(s->stats[p]);
        s->statsRan[p] = 1;
        s->lastStats = p;
    }
}

bool CreateQueries() {
    ID3D11Device* dev = *g_eng->device;
    if (!dev) return false;
    const D3D11_QUERY_DESC dj{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    const D3D11_QUERY_DESC ts{D3D11_QUERY_TIMESTAMP, 0};
    for (Slot& s : g_slots) {
        bool ok = SUCCEEDED(dev->CreateQuery(&dj, &s.disjoint)) && SUCCEEDED(dev->CreateQuery(&ts, &s.tsEnd));
        for (ID3D11Query*& q : s.ts) ok = ok && SUCCEEDED(dev->CreateQuery(&ts, &q));
        if (!ok) {
            OPWS_LOG("GPU pass timers: cannot create the queries - off");
            return false;
        }
    }
    return true;
}

bool CreateStatsQueries() {
    ID3D11Device* dev = *g_eng->device;
    const D3D11_QUERY_DESC st{D3D11_QUERY_PIPELINE_STATISTICS, 0};
    for (Slot& s : g_slots)
        for (ID3D11Query*& q : s.stats)
            if (!q && FAILED(dev->CreateQuery(&st, &q))) {
                OPWS_LOG("GPU pass timers: cannot create the pipeline-statistics queries - statistics off");
                return false;
            }
    return true;
}

void Release(Slot& s) {
    std::memset(s.ran, 0, sizeof(s.ran));
    std::memset(s.statsRan, 0, sizeof(s.statsRan));
    s.count = 0;
    s.state.store(0, std::memory_order_release);
}

void Read(Slot& s) {
    ID3D11DeviceContext* ctx = *g_eng->context;
    const UINT f = D3D11_ASYNC_GETDATA_DONOTFLUSH;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
    if (ctx->GetData(s.disjoint, &dj, sizeof(dj), f) != S_OK) return;  // not done yet
    UINT64 t[kMaxSeq] = {}, tEnd = 0;
    D3D11_QUERY_DATA_PIPELINE_STATISTICS st[kMaxSeq] = {};
    bool ok = !dj.Disjoint && dj.Frequency && s.count > 0 && s.ran[0] &&
              ctx->GetData(s.tsEnd, &tEnd, sizeof(tEnd), f) == S_OK;
    for (int p = 0; ok && p < s.count; ++p) {
        if (s.ran[p]) ok = ctx->GetData(s.ts[p], &t[p], sizeof(t[p]), f) == S_OK;
        if (ok && s.statsRan[p] && ctx->GetData(s.stats[p], &st[p], sizeof(st[p]), f) != S_OK) s.statsRan[p] = 0;
    }
    if (ok) {
        const double toMs = 1000.0 / static_cast<double>(dj.Frequency);
        AcquireSRWLockExclusive(&g_lock);
        int prev = 0;
        for (int p = 1; p <= s.count; ++p) {
            if (p < s.count && !s.ran[p]) continue;
            const UINT64 tp = p < s.count ? t[p] : tEnd;
            const int64_t cp = p < s.count ? s.cpu[p] : s.cpuEnd;
            Sum& sum = g_sum[s.id[prev]];
            if (tp >= t[prev]) sum.ms += static_cast<double>(tp - t[prev]) * toMs;
            if (cp >= s.cpu[prev]) sum.cpu += static_cast<double>(cp - s.cpu[prev]) * g_qpcToMs;
            const uint64_t cy = p < s.count ? s.cyc[p] : s.cycEnd;
            if (cy >= s.cyc[prev]) sum.cyc += cpuprof::CyclesToMs(cy - s.cyc[prev]);
            ++sum.ran;
            if (s.statsRan[prev]) {
                sum.ia += static_cast<double>(st[prev].IAPrimitives);
                sum.cp += static_cast<double>(st[prev].CPrimitives);
                sum.ps += static_cast<double>(st[prev].PSInvocations);
                sum.cs += static_cast<double>(st[prev].CSInvocations);
                ++sum.statFrames;
            }
            prev = p;
        }
        if (tEnd >= t[0]) g_total += static_cast<double>(tEnd - t[0]) * toMs;
        bool tailSeen[kListEnd] = {};
        for (int p = 0; p < s.count; ++p) {
            const int id = s.id[p];
            if (id < kListEnd && s.ran[p] && !tailSeen[id] && tEnd >= t[p]) {  // a coarse mark's first run
                tailSeen[id] = g_tailNew[id] = true;
                g_tailMs[id] = static_cast<double>(tEnd - t[p]) * toMs;
            }
        }
        if (s.tag >= 0 && s.tag < kMaxTags) {
            TagSum& ts = g_tags[s.tag];
            int a = 0;
            for (int p = 1; p <= s.count; ++p) {
                if (p < s.count && !s.ran[p]) continue;
                const UINT64 tp = p < s.count ? t[p] : tEnd;
                if (tp >= t[a]) ts.ms[s.id[a]] += static_cast<double>(tp - t[a]) * toMs;
                a = p;
            }
            if (tEnd >= t[0]) ts.total += static_cast<double>(tEnd - t[0]) * toMs;
            ++ts.frames;
        }
        ++g_frames;
        if (s.statsOn) ++g_statFrames;
        ReleaseSRWLockExclusive(&g_lock);
    }
    Release(s);
}

}  // namespace

const char* PassName(int pass) {
    static constexpr const char* kNames[kMarkCount] = {"",         "prepass", "shadows",   "gbuffer", "lighting", "TAA",
                                                       "upscaler", "post",    "filter",    "composite", "UI"};
    return pass > 0 && pass < kMarkCount ? kNames[pass] : "?";
}

void Init(const EngineRefs& eng, bool enabled) {
    g_eng = &eng;
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_qpcToMs = 1000.0 / static_cast<double>(f.QuadPart);
    g_enabled = enabled && eng.recorderSlot && eng.grow;
    static constexpr const char* kCoarse[kListEnd] = {"prepass", "shadow setup", "instance cull", "lighting setup",
                                                      "TAA",     "upscaler",     "post",           "filter",
                                                      "composite", "UI"};
    for (int k = 0; k < kListEnd; ++k) {
        std::snprintf(g_labels[k].name, sizeof(g_labels[k].name), "%s", kCoarse[k]);
        g_labels[k].pass = k + 1;
    }
}

int AddLabel(const char* name, int pass, int repeats) {
    if (repeats < 1 || g_labelCount + repeats > kMaxLabels || pass < 1 || pass >= kMarkCount) return -1;
    const int first = g_labelCount;
    const int reg = g_registered++;
    int block = reg, member = 0;
    if (repeats > 1 && g_loopBlock >= 0 && repeats == g_loopRepeats && pass == g_loopPass) {
        block = g_loopBlock;  // another label of the same loop
        member = ++g_loopMembers;
    } else if (repeats > 1) {
        g_loopBlock = reg, g_loopRepeats = repeats, g_loopPass = pass, g_loopMembers = 0;
    } else {
        g_loopBlock = -1;
    }
    for (int i = 0; i < repeats; ++i) {
        Label& l = g_labels[g_labelCount++];
        l.block = block;
        l.iteration = i;
        l.member = member;
        if (repeats == 1)
            std::snprintf(l.name, sizeof(l.name), "%s", name);
        else
            std::snprintf(l.name, sizeof(l.name), "%s %d", name, i + 1);
        l.pass = pass;
    }
    return first;
}

void Mark(int id) {
    if (!g_created || id < 0 || id >= g_labelCount) return;
    const DWORD tid = GetCurrentThreadId();
    if (id == kSceneStart) {
        if (g_closed) return;
        if (g_cur) {  // a second scene in the same frame: keep the first range only
            g_closed = true;
            return;
        }
        g_recTid.store(tid, std::memory_order_relaxed);
        for (Slot& s : g_slots) {
            int expected = 0;
            if (s.state.compare_exchange_strong(expected, 1, std::memory_order_acq_rel)) {
                s.count = 0;
                s.statsOn = g_statsReady && g_statsWanted.load(std::memory_order_relaxed);
                s.takenFrame = g_frame;
                s.tag = g_tag;
                g_cur = &s;
                std::memset(g_occ, 0, sizeof(g_occ));
                break;
            }
        }
    } else if (tid != g_recTid.load(std::memory_order_relaxed) || g_closed) {
        return;
    }
    if (!g_cur || id == kListEnd || g_cur->count >= kMaxSeq) return;
    void* rec = nullptr;
    CmdBuf* cb = nullptr;
    if (!opws::SafeCopy(&rec, g_eng->recorderSlot, sizeof(rec)) || !rec ||
        !opws::SafeCopy(&cb, static_cast<const uint8_t*>(rec) + layout::kRecorderCmdBuf, sizeof(cb)) || !cb)
        return;
    const int pos = g_cur->count;
    if (pos == 0 && id != kSceneStart) return;  // the first marker must begin the disjoint query
    if (NodeHeader* h = AppendNode(cb, sizeof(MarkNode), g_eng->grow, &RunMark)) {
        auto* n = reinterpret_cast<MarkNode*>(h);
        n->slot = g_cur;
        n->pos = pos;
        g_cur->id[pos] = static_cast<uint16_t>(id);
        g_cur->count = pos + 1;
    }
    if (id == kCompositeEnd) g_closed = true;
}

int FindLabel(const char* name) {
    for (int i = 0; i < g_labelCount; ++i)
        if (std::strcmp(g_labels[i].name, name) == 0) return i;
    return -1;
}

int MarkLabelOf(const void* node) {
    const auto* n = static_cast<const MarkNode*>(node);
    if (n->header.fn != &RunMark) return -1;
    const Slot* s = n->slot;
    const int p = n->pos;
    if (s < g_slots || s >= g_slots + kSlotCount || p < 0 || p >= kMaxSeq) return -1;
    return s->id[p];
}

void MarkRepeat(int first, int repeats) {
    if (first < 0 || repeats < 1 || first + repeats > kMaxLabels) return;
    if (GetCurrentThreadId() != g_recTid.load(std::memory_order_relaxed)) return;  // g_occ is the recording thread's
    const int n = g_occ[first];
    if (n < 255) g_occ[first] = static_cast<uint8_t>(n + 1);
    Mark(first + (std::min)(n, repeats - 1));
}

void OnListEnd() {
    Slot* s = g_rhiSlot.exchange(nullptr, std::memory_order_acq_rel);
    if (!s) return;
    ID3D11DeviceContext* ctx = *g_eng->context;
    if (!ctx) return;
    if (s->statsOn && s->lastStats >= 0) ctx->End(s->stats[s->lastStats]);
    ctx->End(s->tsEnd);
    ctx->End(s->disjoint);
    s->cpuEnd = Qpc();
    s->cycEnd = g_cycles ? cpuprof::ThreadCycles() : 0;
    s->state.store(2, std::memory_order_release);
}

void OnPrePresent() {
    if (!g_enabled) return;
    ++g_frame;
    g_cur = nullptr;  // this frame's markers are recorded; its list runs after Present
    g_closed = false;
    if (!g_created) {
        if (!*g_eng->device || !*g_eng->context) return;
        g_created = CreateQueries();
        if (!g_created) g_enabled = false;
        return;
    }
    if (g_statsWanted.load(std::memory_order_relaxed) && !g_statsReady && !g_statsFailed) {
        g_statsReady = CreateStatsQueries();
        g_statsFailed = !g_statsReady;
    }
    for (Slot& s : g_slots) {
        const int st = s.state.load(std::memory_order_acquire);
        if (st == 2)
            Read(s);
        else if (st == 1 && g_frame - s.takenFrame > kStaleFrames)
            Release(s);
    }
}

bool Enabled() { return g_enabled; }

bool TakeTailMs(int mark, double* ms) {
    if (mark < 0 || mark >= kListEnd || !g_tailNew[mark]) return false;
    g_tailNew[mark] = false;
    *ms = g_tailMs[mark];
    return true;
}

void SetCpuCycles(bool on) { g_cycles = on; }

void SetPipelineStats(bool on) { g_statsWanted.store(on, std::memory_order_relaxed); }

void SetTag(int tag) { g_tag = tag >= 0 && tag < kMaxTags ? tag : -1; }

void ResetTags() {
    AcquireSRWLockExclusive(&g_lock);
    for (TagSum& t : g_tags) t = TagSum{};
    ReleaseSRWLockExclusive(&g_lock);
}

std::vector<ExpWindowGpu> TakeTags(int windows) {
    std::vector<ExpWindowGpu> r;
    if (windows <= 0) return r;
    AcquireSRWLockExclusive(&g_lock);
    for (int w = 0; w < windows; ++w) {
        ExpWindowGpu g;
        if (w < kMaxTags && g_tags[w].frames) {
            const double n = static_cast<double>(g_tags[w].frames);
            g.frames = g_tags[w].frames;
            g.totalMs = g_tags[w].total / n;
            g.labelMs.resize(g_labelCount);
            for (int i = 0; i < g_labelCount; ++i) g.labelMs[i] = g_tags[w].ms[i] / n;
        }
        r.push_back(std::move(g));
    }
    for (TagSum& t : g_tags) t = TagSum{};
    ReleaseSRWLockExclusive(&g_lock);
    return r;
}

std::vector<std::string> LabelNames() {
    std::vector<std::string> r;
    for (int i = 0; i < g_labelCount; ++i) r.push_back(g_labels[i].name);
    return r;
}

Report TakeReport() {
    Report r;
    AcquireSRWLockExclusive(&g_lock);
    r.frames = g_frames;
    const double n = g_frames ? static_cast<double>(g_frames) : 1.0;
    std::vector<int> order;
    for (int i = 0; i < g_labelCount; ++i) {
        const Sum& s = g_sum[i];
        const int pass = g_labels[i].pass;
        if (!s.ran || pass <= 0) continue;
        r.passMs[pass] += s.ms / n;
        r.cpuMs[pass] += s.cpu / n;
        r.rhiCpuMs[pass] += s.cyc / n;
        order.push_back(i);
    }
    std::sort(order.begin(), order.end(), [](int a, int b) {
        const Label &x = g_labels[a], &y = g_labels[b];
        return std::tie(x.pass, x.block, x.iteration, x.member, a) < std::tie(y.pass, y.block, y.iteration, y.member, b);
    });
    for (const int i : order) {
        const Sum& s = g_sum[i];
        Detail d;
        d.name = g_labels[i].name;
        d.pass = g_labels[i].pass;
        d.ms = s.ms / n;
        d.cpuMs = s.cpu / n;
        d.ranPct = 100.0 * static_cast<double>(s.ran) / n;
        if (s.statFrames && g_statFrames) {
            const double m = static_cast<double>(g_statFrames);  // per frame, like ms (0 where it did not run)
            d.stats = r.stats = true;
            d.iaPrims = s.ia / m;
            d.cPrims = s.cp / m;
            d.psInv = s.ps / m;
            d.csInv = s.cs / m;
        }
        r.detail.push_back(std::move(d));
    }
    r.totalMs = g_frames ? g_total / n : 0.0;
    g_frames = 0;
    g_statFrames = 0;
    g_total = 0;
    for (Sum& s : g_sum) s = Sum{};
    ReleaseSRWLockExclusive(&g_lock);
    return r;
}

}  // namespace opwsu::passtimers
