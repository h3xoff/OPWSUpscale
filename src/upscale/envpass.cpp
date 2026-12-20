#include "envpass.h"

#include <windows.h>

#include <cstring>

#include "drawsort.h"
#include "experiments.h"
#include "log.h"
#include "memory.h"
#include "passtimers.h"
#include "pinned.h"

namespace opwsu::envpass {

namespace {

using namespace drawsort;

constexpr uint32_t kMaxItems = 1u << 20;   // sanity bound of the b5 array (about 3500 items in a heavy scene)
constexpr uint64_t kSampleEvery = 8;       // GeometryStats: 1 scene in 8
constexpr int kMaxDepth = 4;               // sub-list nesting followed by the walk
constexpr uint32_t kMaxNodes = 400000;     // walk cap per call
constexpr uint64_t kQuietScenes = 120;     // an on period without effect for this long is logged once
constexpr uint32_t kMaxArgsIndex = 256;

// Engine data (install time).
uint8_t* g_cullEnabled = nullptr;  // "an occlusion cull ran this scene" (set by both culls, cleared every scene)
const uint8_t* g_cullArgs = nullptr;
const uint32_t* g_cullArgsIdx = nullptr;
void** g_flat = nullptr;  // the flat b5 node array pointer
const uint32_t* g_flatCount = nullptr;
const uint8_t* g_gpuCull = nullptr;
const uint8_t* g_mt = nullptr;
const uint8_t* g_altIb = nullptr;
const uint8_t* g_mask = nullptr;
const uint32_t* g_cntB5 = nullptr;
const uint32_t* g_cntPrepass = nullptr;
uintptr_t g_base = 0, g_codeLo = 0, g_codeHi = 0;
bool g_ddOk = false, g_sortOk = false, g_walkOk = false, g_prepassWalkOk = false;
int g_labelChars = -1, g_labelEnd = -1;
double g_ticksToMs = 0;

// Render thread.
uint64_t g_scene = 0;
bool g_sampled = false;
ByteWindow g_dd;
std::vector<DrawItem> g_items, g_sortedCopy;
std::vector<const void*> g_scratch, g_ptrs;
bool g_flagsLogged = false;
struct Period {
    bool on = false, announced = false, quiet = false;
    uint64_t scenes = 0, hits = 0;
    uint64_t skips[3] = {};  // StateSort: single-thread path, no GPU-cull path, unreadable array
};
Period g_ddPeriod, g_sortPeriod;

// What one scene adds (render thread), published under g_lock when the scope ends.
struct Acc {
    uint64_t envScenes = 0;
    uint64_t censusScenes = 0, sortedScenes = 0;
    Census before, after;
    double costMs = 0;
    uint64_t costScenes = 0;
    NodeHist marked[2], unmarked;
    uint64_t markedScenes = 0, unmarkedScenes = 0;
    bool truncated = false;
    uint64_t preDraws = 0, preCommands = 0, preCounted = 0, preScenes = 0;
    SwitchStats sw;

    void Add(const Acc& o) {
        envScenes += o.envScenes;
        censusScenes += o.censusScenes, sortedScenes += o.sortedScenes;
        before += o.before, after += o.after;
        costMs += o.costMs, costScenes += o.costScenes;
        marked[0] += o.marked[0], marked[1] += o.marked[1], unmarked += o.unmarked;
        markedScenes += o.markedScenes, unmarkedScenes += o.unmarkedScenes;
        truncated = truncated || o.truncated;
        preDraws += o.preDraws, preCommands += o.preCommands, preCounted += o.preCounted, preScenes += o.preScenes;
        sw += o.sw;
    }
};
Acc g_rec;  // render thread: the current scene's part
SRWLOCK g_lock = SRWLOCK_INIT;
Acc g_acc;  // log window

long long Qpc() {
    LARGE_INTEGER c;
    QueryPerformanceCounter(&c);
    return c.QuadPart;
}

template <typename T>
bool Read(const void* p, T* out) {
    return p && opws::SafeCopy(out, p, sizeof(T));
}

int ByteOr(const uint8_t* p) {
    uint8_t v = 0;
    return Read(p, &v) ? v : -1;
}

void Publish(const Acc& a) {
    AcquireSRWLockExclusive(&g_lock);
    g_acc.Add(a);
    ReleaseSRWLockExclusive(&g_lock);
}

// The items of the b5 array, as FUN_1401CDC20 dereferences them. Plain data walk: an access violation returns false
// (the array is then left alone).
bool ReadItems(void* const* arr, uint32_t n, DrawItem* out) {
    __try {
        for (uint32_t i = 0; i < n; ++i) {
            const auto* node = static_cast<const uint8_t*>(arr[i]);
            const auto* entry = *reinterpret_cast<const uint8_t* const*>(node);
            const auto* item = *reinterpret_cast<const uint8_t* const*>(entry);
            const auto* mat = *reinterpret_cast<const uint8_t* const*>(item + 0x68);
            const auto* tech = *reinterpret_cast<const uint8_t* const*>(mat + 8);
            const auto* geom = *reinterpret_cast<const uint8_t* const*>(item + 0x48);
            const auto* objcb = *reinterpret_cast<const uint8_t* const*>(item + 0x58);
            const bool inst = *reinterpret_cast<const uint64_t*>(item + 0x78) != 0 &&
                              *reinterpret_cast<const uint32_t*>(item + 0x70) != 0;
            const bool gpuInst = inst && entry[0xC] != 0;
            const bool skinned = ((*reinterpret_cast<const uint32_t*>(geom + 4) >> 9) & 1) != 0 &&
                                 *reinterpret_cast<const uint64_t*>(item + 0x60) != 0;
            bool fade;
            if (gpuInst) {
                fade = entry[0xD] != 0;  // 0x1CDDBD: the entry's own fade byte
            } else {
                const auto* f = *reinterpret_cast<const uint8_t* const*>(item + 0x98);
                fade = EngineFade(*reinterpret_cast<const float*>(f + 0x28),
                                  *reinterpret_cast<const float*>(objcb + 0xC4));
            }
            DrawItem& d = out[i];
            d.node = node;
            d.tech = tech;
            d.mat = mat;
            d.geom = geom;
            d.distance = *reinterpret_cast<const float*>(entry + 8);
            d.order = i;
            d.flags = static_cast<uint8_t>((inst ? kInstanced : 0) | (gpuInst ? kGpuInstanced : 0) |
                                           (skinned ? kSkinned : 0) | (fade ? kFade : 0) |
                                           ((objcb[0x110] & 2) ? kStencil : 0) |
                                           (*reinterpret_cast<const uint32_t*>(tech + 8) == 1 ? kType1 : 0));
            d.altIb = *reinterpret_cast<const uint64_t*>(node + 0x18) != 0;
            d.noArgs = *reinterpret_cast<const uint32_t*>(node + 8) == 0xFFFFFFFFu;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

struct WalkOut {
    NodeHist seg[2];  // before / after the "G-buffer characters" mark
    uint32_t nodes = 0;
    bool truncated = false, sawChars = false, sawEnd = false;
};

// Counts the nodes from `first` to the list's end (or the "G-buffer end" mark), descending into spliced sub-lists.
// Read only; a node whose fn is neither in the game's code nor a pass-timer mark is counted as "other" and its next
// is still followed (every node starts with {fn, next}).
bool WalkList(const void* first, const void* argsBuffer, WalkOut* out) {
    __try {
        const void* stack[kMaxDepth];
        int depth = 0, seg = 0;
        const void* n = first;
        for (;;) {
            if (!n) {
                if (!depth) break;
                n = stack[--depth];
                continue;
            }
            if (++out->nodes > kMaxNodes) {
                out->truncated = true;
                break;
            }
            const auto* h = static_cast<const NodeHeader*>(n);
            const uintptr_t fn = reinterpret_cast<uintptr_t>(h->fn);
            const void* next = h->next;
            if (fn >= g_codeLo && fn < g_codeHi) {
                NodeKind k = KindOfFn(static_cast<uint32_t>(fn - g_base));
                if (k == NodeKind::SubList) {
                    if (depth < kMaxDepth) {
                        // 0x44F9E0: node+0x10 = the sub-recorder's CmdBuf (taken over by the splice), head first
                        const auto* sub =
                            *reinterpret_cast<const CmdBuf* const*>(static_cast<const uint8_t*>(n) + 0x10);
                        stack[depth++] = next;
                        n = sub ? sub->head : nullptr;
                        continue;
                    }
                    k = NodeKind::Other;
                }
                if (k == NodeKind::DrawIndirect && argsBuffer &&
                    *reinterpret_cast<const void* const*>(static_cast<const uint8_t*>(n) + 0x10) == argsBuffer)
                    ++out->seg[seg].indirectCull;
                ++out->seg[seg].kind[static_cast<int>(k)];
            } else {
                const int label = passtimers::MarkLabelOf(n);
                if (label < 0) {
                    ++out->seg[seg].kind[static_cast<int>(NodeKind::Other)];
                } else if (depth == 0 && label == g_labelChars) {
                    seg = 1;
                    out->sawChars = true;
                } else if (depth == 0 && label == g_labelEnd) {
                    out->sawEnd = true;
                    break;
                }
            }
            n = next;
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const void* ArgsBuffer() {
    uint32_t idx = 0;
    const void* buf = nullptr;
    if (!g_cullArgs || !Read(g_cullArgsIdx, &idx) || idx >= kMaxArgsIndex) return nullptr;
    Read(g_cullArgs + static_cast<size_t>(idx) * pinned::kCullArgsStride + pinned::kCullArgsBuffer, &buf);
    return buf;
}

void LogFlagsOnce(int cull, int gpuCull, int mt) {
    g_flagsLogged = true;
    const uint32_t vendor = experiments::GameVendorId();
    const char* kind = vendor == pinned::kAmdVendorId ? " (AMD: the depth prepass skips ordinary items beyond 30 m)"
                       : vendor                       ? " (not AMD)"
                                                      : " (no device yet)";
    OPWS_LOG("geometry stats: engine flags at the environment pass (once; -1 = n/a): GPU-cull path [0x140A653EC]=%d, "
             "an occlusion cull ran [0x140A665E1]=%d, prepass alternate IB [0x140A665E3]=%d, quarter-res mask "
             "[0x140A68942]=%d, multi-thread recording [0x140A653C5]=%d, GPU vendor [0x14077D098]=0x%04X%s",
             gpuCull, cull, ByteOr(g_altIb), ByteOr(g_mask), mt, vendor, kind);
}

// A switch's on period (for the once-per-period log lines).
void Track(Period& p, bool want) {
    if (want && !p.on) {
        p = Period{};
        p.on = true;
    } else if (!want) {
        p.on = false;
    }
}

uint64_t Runs(const std::vector<DrawItem>& v) {
    uint64_t r = 0;
    for (size_t i = 0; i < v.size(); ++i) r += i == 0 || v[i].tech != v[i - 1].tech;
    return r;
}

// Census, StateSort (before the call): reads the array once for both.
void ArrayWork(bool sortWant, bool census, int mt, int gpuCull, long long* sortTicks) {
    void* arr = nullptr;
    uint32_t n = 0, cnt = 0;
    Read(g_flat, &arr);
    Read(g_flatCount, &n);
    Read(g_cntB5, &cnt);
    const bool arrayOk = arr && n && n <= kMaxItems && n == cnt;  // the flatten copies cnt.b5: else a stale array
    const SortSkip skip = SortableScene(mt != 0, n, gpuCull != 0, arrayOk);
    const bool doSort = sortWant && skip == SortSkip::None;
    SwitchStats& sw = g_rec.sw;
    if (sortWant) {
        ++sw.sortScenes;
        ++g_sortPeriod.scenes;
        if (skip == SortSkip::SingleThread) ++sw.skipSingle, ++g_sortPeriod.skips[0];
        if (skip == SortSkip::NoGpuCull) ++sw.skipNoGpuCull, ++g_sortPeriod.skips[1];
        if (skip == SortSkip::NoArray) ++sw.skipFault, ++g_sortPeriod.skips[2];
    }
    bool readOk = false;
    if ((doSort || census) && arrayOk) {
        g_items.resize(n);
        readOk = ReadItems(static_cast<void* const*>(arr), n, g_items.data());
    }
    if (doSort && !readOk) ++sw.skipFault, ++g_sortPeriod.skips[2];
    Census before;
    if (census && readOk) before = TakeCensus(g_items, g_scratch);
    bool sorted = false;
    if (doSort && readOk) {
        const long long t0 = Qpc();
        uint32_t moved = 0;
        bool ok = true;
        if (SortWithinRuns(g_items)) {
            moved = Moved(g_items);
            // the whole new order first, then one guarded copy over the array just read (same pointers, permuted)
            g_ptrs.resize(n);
            for (uint32_t i = 0; i < n; ++i) g_ptrs[i] = g_items[i].node;
            void* again = nullptr;
            uint32_t n2 = 0;
            ok = Read(g_flat, &again) && Read(g_flatCount, &n2) && again == arr && n2 == n &&
                 opws::SafeCopy(arr, g_ptrs.data(), static_cast<size_t>(n) * sizeof(void*));
        }
        *sortTicks = Qpc() - t0;
        if (ok) {
            sorted = true;
            ++sw.sortRan;
            sw.sortItems += n;
            sw.sortMoved += moved;
            sw.sortMs += static_cast<double>(*sortTicks) * g_ticksToMs;
            ++g_sortPeriod.hits;
            if (!g_sortPeriod.announced) {
                g_sortPeriod.announced = true;
                OPWS_LOG("experiments: StateSort on - environment items sorted by state inside each technique run "
                         "(%u items, %llu runs, %u moved)",
                         n, static_cast<unsigned long long>(Runs(g_items)), moved);
            }
        } else {
            ++sw.skipFault, ++g_sortPeriod.skips[2];
        }
    }
    if (sortWant && !g_sortPeriod.hits && !g_sortPeriod.quiet && g_sortPeriod.scenes >= kQuietScenes) {
        g_sortPeriod.quiet = true;
        const uint64_t* k = g_sortPeriod.skips;
        const char* why = k[0] >= k[1] && k[0] >= k[2] ? "the single-thread path (100 items or fewer, or multi-thread "
                                                         "recording off)"
                          : k[1] >= k[2]               ? "the GPU-cull path is off"
                                                       : "the array could not be read";
        OPWS_LOG("experiments: StateSort - not sorted in %llu scenes: %s", static_cast<unsigned long long>(k[0] + k[1] + k[2]),
                 why);
    }
    if (census && readOk) {
        Census after;
        if (sorted) {
            after = TakeCensus(g_items, g_scratch);
        } else {
            g_sortedCopy = g_items;
            SortWithinRuns(g_sortedCopy);
            after = TakeCensus(g_sortedCopy, g_scratch);
        }
        ++g_rec.censusScenes;
        g_rec.sortedScenes += sorted;
        g_rec.before += before;
        g_rec.after += after;
    }
}

}  // namespace

void Init(const opws::ImageInfo& img, bool envHooked, bool prepassHooked) {
    using pinned::Address;
    g_base = reinterpret_cast<uintptr_t>(img.base);
    g_codeLo = reinterpret_cast<uintptr_t>(img.code.begin);
    g_codeHi = g_codeLo + img.code.size;
    g_cullEnabled = Address(img, "cull.enabled");
    g_cullArgs = Address(img, "cull.args");
    g_cullArgsIdx = reinterpret_cast<const uint32_t*>(Address(img, "cull.args_idx"));
    g_flat = reinterpret_cast<void**>(Address(img, "env.flat"));
    g_flatCount = reinterpret_cast<const uint32_t*>(Address(img, "env.flat_count"));
    g_gpuCull = Address(img, "st.gpu_cull");
    g_mt = Address(img, "st.mt");
    g_altIb = Address(img, "st.alt_ib");
    g_mask = Address(img, "st.mask");
    g_cntB5 = reinterpret_cast<const uint32_t*>(Address(img, "cnt.b5"));
    g_cntPrepass = reinterpret_cast<const uint32_t*>(Address(img, "cnt.prepass"));
    const bool nodes = pinned::GeometryStatsBytesOk(img);
    g_ddOk = envHooked && pinned::DirectDrawBytesOk(img) && g_cullEnabled && g_gpuCull;
    g_sortOk = envHooked && pinned::StateSortBytesOk(img) && g_flat && g_flatCount && g_cntB5;
    g_walkOk = envHooked && nodes;
    g_prepassWalkOk = prepassHooked && nodes && g_cntPrepass;
    g_labelChars = passtimers::FindLabel("G-buffer characters");
    g_labelEnd = passtimers::FindLabel("G-buffer end");
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    g_ticksToMs = 1000.0 / static_cast<double>(f.QuadPart);
    for (auto* v : {&g_items, &g_sortedCopy}) v->reserve(4096);
    for (auto* v : {&g_scratch, &g_ptrs}) v->reserve(4096);
    OPWS_LOG("geometry stats ([Diagnostics] GeometryStats, with PerfLog=1): b5 census %s, command histogram %s%s, "
             "prepass draw count %s",
             g_sortOk ? "ok" : "n/a", g_walkOk ? "ok" : "n/a",
             g_walkOk && (g_labelChars < 0 || g_labelEnd < 0) ? " (no detail marks: b5+b7 together)" : "",
             g_prepassWalkOk ? "ok" : "n/a");
}

bool DirectDrawAvailable() { return g_ddOk; }
bool StateSortAvailable() { return g_sortOk; }

bool MultiThreadRecording() {
    uint8_t v = 1;
    Read(g_mt, &v);
    return v != 0;
}

bool GpuCullPath() {
    uint8_t v = 1;
    Read(g_gpuCull, &v);
    return v != 0;
}

void SceneStart(bool stats) {
    ++g_scene;
    g_sampled = stats && g_scene % kSampleEvery == 0 && (g_sortOk || g_walkOk || g_prepassWalkOk);
}

bool PrepassSampled() { return g_sampled && g_prepassWalkOk; }

void AfterPrepass(void** link0) {
    if (!PrepassSampled() || !link0) return;
    const void* first = nullptr;
    if (!Read(link0, &first)) return;
    WalkOut out;
    if (!WalkList(first, nullptr, &out)) return;
    uint32_t counted = 0;
    Read(g_cntPrepass, &counted);
    Acc a;
    a.preDraws = out.seg[0].Draws() + out.seg[1].Draws();
    a.preCommands = out.seg[0].Commands() + out.seg[1].Commands();
    a.preCounted = counted;
    a.preScenes = 1;
    Publish(a);
}

EnvScope::EnvScope(CmdBuf* cb, const LiveSettings& live) : cb_(cb) {
    const long long t0 = Qpc();
    g_rec = Acc{};
    g_rec.envScenes = 1;
    const int cull = ByteOr(g_cullEnabled), gpuCull = ByteOr(g_gpuCull), mt = ByteOr(g_mt);
    // (iv) the engine's flags, before any switch writes
    if (live.geometryStats && !g_flagsLogged) LogFlagsOnce(cull, gpuCull, mt);

    const bool sortWant = live.stateSort && g_sortOk;
    const bool census = g_sampled && g_sortOk;
    Track(g_sortPeriod, sortWant);
    long long sortTicks = 0;
    if (sortWant || census) ArrayWork(sortWant, census, mt, gpuCull, &sortTicks);

    // DirectDraw: only over the engine's 1, and only with the GPU-cull recorders (the ones checked)
    const bool ddWant = live.directDraw && g_ddOk;
    Track(g_ddPeriod, ddWant);
    if (ddWant) {
        ++g_rec.sw.ddScenes;
        ++g_ddPeriod.scenes;
        if (g_dd.Enter(static_cast<uint8_t>(cull), true, gpuCull > 0)) {
            if (opws::SafeWrite(g_cullEnabled, uint8_t{0})) {
                ++g_rec.sw.ddApplied;
                ++g_ddPeriod.hits;
                if (!g_ddPeriod.announced) {
                    g_ddPeriod.announced = true;
                    OPWS_LOG("experiments: DirectDraw on - the environment and character passes use direct draws (the "
                             "occlusion culls still run for the other passes)");
                }
            } else {
                g_dd.Cancel();
            }
        } else {
            ++g_rec.sw.ddIdle;
        }
        if (!g_ddPeriod.hits && !g_ddPeriod.quiet && g_ddPeriod.scenes >= kQuietScenes) {
            g_ddPeriod.quiet = true;
            OPWS_LOG("experiments: DirectDraw - no occlusion cull ran (or the GPU-cull path is off) in %llu scenes: no "
                     "effect",
                     static_cast<unsigned long long>(g_ddPeriod.scenes));
        }
    }

    // the walk starts at the list's tail now (before the "G-buffer environment" mark the probe appends)
    if (g_sampled && g_walkOk && cb) {
        void** link = nullptr;
        if (Read(&cb->tailLink, &link) && link) {
            link0_ = link;
            argsBuffer_ = cull == 1 ? ArgsBuffer() : nullptr;
            walk_ = true;
        }
    }
    if (g_sampled) costTicks_ = Qpc() - t0 - sortTicks;
}

void EnvScope::Done(CmdBuf* cbAfter) {
    if (!walk_) return;
    walk_ = false;
    if (cbAfter != cb_) return;  // another list now: *link0 is not ours to follow
    const long long t0 = Qpc();
    const void* first = nullptr;
    WalkOut out;
    if (Read(link0_, &first) && WalkList(first, argsBuffer_, &out)) {
        const bool marked = out.sawChars || out.sawEnd;
        if (marked) {
            g_rec.marked[0] += out.seg[0];
            g_rec.marked[1] += out.seg[1];
            ++g_rec.markedScenes;
        } else {
            g_rec.unmarked += out.seg[0];
            ++g_rec.unmarkedScenes;
        }
        g_rec.truncated = out.truncated;
    }
    costTicks_ += Qpc() - t0;
}

EnvScope::~EnvScope() {
    if (g_dd.entered()) {
        uint8_t cur = 1;
        if (Read(g_cullEnabled, &cur) && g_dd.Leave(cur))
            opws::SafeWrite(g_cullEnabled, uint8_t{1});
        else
            g_dd.Cancel();
    }
    if (g_sampled) {
        g_rec.costMs = static_cast<double>(costTicks_) * g_ticksToMs;
        g_rec.costScenes = 1;
    }
    Publish(g_rec);
}

Report Take() {
    AcquireSRWLockExclusive(&g_lock);
    const Acc a = g_acc;
    g_acc = Acc{};
    ReleaseSRWLockExclusive(&g_lock);
    Report r;
    const double cost = a.costScenes ? a.costMs / static_cast<double>(a.costScenes) : 0.0;
    for (std::string s : {FormatCensus(a.before, a.after, a.censusScenes, a.sortedScenes, a.envScenes, cost),
                          FormatHist(a.marked[0], a.marked[1], a.markedScenes, true, a.truncated),
                          FormatHist(a.unmarked, NodeHist{}, a.unmarkedScenes, false, a.truncated),
                          FormatPrepass(a.preDraws, a.preCommands, a.preCounted, a.preScenes), FormatSwitches(a.sw)})
        if (!s.empty()) r.lines.push_back(std::move(s));
    return r;
}

}  // namespace opwsu::envpass
