#include "drawsort.h"

#include <algorithm>
#include <cstdio>

namespace opwsu::drawsort {

namespace {

uintptr_t U(const void* p) { return reinterpret_cast<uintptr_t>(p); }

double Pct(double a, double b) { return b > 0 ? 100.0 * a / b : 0.0; }
double Pct(uint64_t a, double b) { return Pct(static_cast<double>(a), b); }
double Per(uint64_t a, double n) { return static_cast<double>(a) / n; }

uint64_t Distinct(const std::vector<DrawItem>& items, const void* DrawItem::*field, std::vector<const void*>& s) {
    s.clear();
    for (const auto& d : items) s.push_back(d.*field);
    std::sort(s.begin(), s.end(), [](const void* a, const void* b) { return U(a) < U(b); });
    return static_cast<uint64_t>(std::unique(s.begin(), s.end()) - s.begin());
}

std::string Segment(const char* name, const NodeHist& h, double n) {
    const auto k = [&](NodeKind kind) { return static_cast<double>(h.kind[static_cast<int>(kind)]) / n; };
    const double indirect = k(NodeKind::DrawIndirect), cull = static_cast<double>(h.indirectCull) / n;
    const double other = k(NodeKind::Query) + k(NodeKind::Flush) + k(NodeKind::Compute) + k(NodeKind::Other) +
                         k(NodeKind::SubList);
    char b[512];
    std::snprintf(b, sizeof(b),
                  "%s %.0f = draws %.0f (direct %.0f, instanced %.0f, indirect cull %.0f, indirect instance %.0f) + "
                  "shaders %.0f + CBs %.0f + SRVs %.0f + samplers %.0f + IA %.0f + depth/stencil %.0f + raster %.0f + "
                  "blend %.0f + targets %.0f + uploads %.0f + other %.0f",
                  name, static_cast<double>(h.Commands()) / n, static_cast<double>(h.Draws()) / n,
                  k(NodeKind::DrawDirect), k(NodeKind::DrawInstanced), cull, indirect - cull, k(NodeKind::Shader),
                  k(NodeKind::ConstantBuffer), k(NodeKind::ShaderResource), k(NodeKind::Sampler),
                  k(NodeKind::InputAssembly), k(NodeKind::DepthStencil), k(NodeKind::Raster), k(NodeKind::Blend),
                  k(NodeKind::Targets), k(NodeKind::Upload), other);
    return b;
}

}  // namespace

bool EqualDepth(const DrawItem& d) { return (d.flags & (kInstanced | kFade | kType1)) != 0; }

bool EngineFade(float fade28, float alphaC4) { return 1.0f > fade28 || alphaC4 != 1.0f; }

bool KeyLess(const DrawItem& a, const DrawItem& b) {
    const bool ea = EqualDepth(a), eb = EqualDepth(b);
    if (ea != eb) return eb;
    const int va = a.flags & (kSkinned | kInstanced), vb = b.flags & (kSkinned | kInstanced);
    if (va != vb) return va < vb;
    const int sa = a.flags & kStencil, sb = b.flags & kStencil;
    if (sa != sb) return sa < sb;
    if (a.mat != b.mat) return U(a.mat) < U(b.mat);
    if (a.geom != b.geom) return U(a.geom) < U(b.geom);
    return a.order < b.order;
}

bool SortWithinRuns(std::vector<DrawItem>& items) {
    const size_t n = items.size();
    for (size_t i = 0; i < n; ++i) items[i].order = static_cast<uint32_t>(i);
    for (size_t b = 0; b < n;) {
        size_t e = b + 1;
        while (e < n && items[e].tech == items[b].tech) ++e;
        if (e - b > 1) std::sort(items.begin() + b, items.begin() + e, KeyLess);
        b = e;
    }
    return Moved(items) != 0;
}

uint32_t Moved(const std::vector<DrawItem>& items) {
    uint32_t m = 0;
    for (size_t i = 0; i < items.size(); ++i) m += items[i].order != i;
    return m;
}

SortSkip SortableScene(bool mt, uint32_t count, bool gpuCull, bool arrayOk) {
    // jbe at 0x1B0729: the tree walk records it
    if (!mt || count <= kEnvMultiThreadMin) return SortSkip::SingleThread;
    if (!gpuCull) return SortSkip::NoGpuCull;
    return arrayOk ? SortSkip::None : SortSkip::NoArray;
}

Census& Census::operator+=(const Census& o) {
    items += o.items, runs += o.runs, subRuns += o.subRuns;
    distinctTech += o.distinctTech, distinctMat += o.distinctMat, distinctGeom += o.distinctGeom;
    adjSameMat += o.adjSameMat, adjSameGeom += o.adjSameGeom, adjSameBoth += o.adjSameBoth;
    gpuInstanced += o.gpuInstanced, cpuInstanced += o.cpuInstanced, plain += o.plain;
    skinned += o.skinned, fade += o.fade, type1 += o.type1, stencil += o.stencil;
    ordinary += o.ordinary, nearAll += o.nearAll, nearOrdinary += o.nearOrdinary;
    altIb += o.altIb, noArgs += o.noArgs;
    return *this;
}

Census TakeCensus(const std::vector<DrawItem>& items, std::vector<const void*>& scratch) {
    Census c;
    c.items = items.size();
    if (items.empty()) return c;
    for (size_t i = 0; i < items.size(); ++i) {
        const DrawItem& d = items[i];
        const bool eq = EqualDepth(d);
        if (i == 0 || d.tech != items[i - 1].tech) ++c.runs;
        if (i == 0 || d.tech != items[i - 1].tech || eq != EqualDepth(items[i - 1])) ++c.subRuns;
        if (i > 0) {
            const bool m = d.mat == items[i - 1].mat, g = d.geom == items[i - 1].geom;
            c.adjSameMat += m;
            c.adjSameGeom += g;
            c.adjSameBoth += m && g;
        }
        if (d.flags & kGpuInstanced)
            ++c.gpuInstanced;
        else if (d.flags & kInstanced)
            ++c.cpuInstanced;
        else
            ++c.plain;
        c.skinned += (d.flags & kSkinned) != 0;
        c.fade += (d.flags & kFade) != 0;
        c.type1 += (d.flags & kType1) != 0;
        c.stencil += (d.flags & kStencil) != 0;
        // the prepass skips on dist > 30 (ja), so NaN counts as near
        const bool nearby = !(d.distance > kAmdPrepassDistance);
        c.nearAll += nearby;
        if (!eq) {
            ++c.ordinary;
            c.nearOrdinary += nearby;
        }
        c.altIb += d.altIb;
        c.noArgs += d.noArgs;
    }
    c.distinctTech = Distinct(items, &DrawItem::tech, scratch);
    c.distinctMat = Distinct(items, &DrawItem::mat, scratch);
    c.distinctGeom = Distinct(items, &DrawItem::geom, scratch);
    return c;
}

NodeKind KindOfFn(uint32_t rva) {
    using K = NodeKind;
    static constexpr struct {
        uint32_t rva;
        K kind;
    } kTable[] = {
        {0x44F940, K::DrawDirect},     {0x44F960, K::DrawInstanced},  {0x44F9A0, K::DrawIndirect},
        {0x44F9C0, K::Query},          {0x44F9E0, K::SubList},        {0x44FA10, K::Flush},
        {0x44FA30, K::Blend},          {0x44FA50, K::Compute},        {0x44FA80, K::Compute},
        {0x44FAB0, K::Compute},        {0x44FAE0, K::Compute},        {0x44FB20, K::Compute},
        {0x44FB40, K::DepthStencil},   {0x44FB60, K::InputAssembly},  {0x44FB80, K::InputAssembly},
        {0x44FBA0, K::ConstantBuffer}, {0x44FBD0, K::ShaderResource}, {0x44FBF0, K::Sampler},
        {0x44FC10, K::Shader},         {0x44FC30, K::InputAssembly},  {0x44FC50, K::Raster},
        {0x44FC70, K::Targets},        {0x44FC90, K::Targets},        {0x44FCB0, K::ConstantBuffer},
        {0x44FCD0, K::ShaderResource}, {0x44FD00, K::Sampler},        {0x44FD30, K::InputAssembly},
        {0x44FD70, K::Shader},         {0x44FD90, K::Targets},        {0x44FDB0, K::Upload},
        {0x44FE20, K::Upload},
    };
    for (const auto& e : kTable)
        if (e.rva == rva) return e.kind;
    return K::Other;
}

uint64_t NodeHist::Draws() const {
    return kind[static_cast<int>(NodeKind::DrawDirect)] + kind[static_cast<int>(NodeKind::DrawInstanced)] +
           kind[static_cast<int>(NodeKind::DrawIndirect)];
}

uint64_t NodeHist::Commands() const {
    uint64_t n = 0;
    for (const uint64_t k : kind) n += k;
    return n;
}

NodeHist& NodeHist::operator+=(const NodeHist& o) {
    for (int i = 0; i < static_cast<int>(NodeKind::Count); ++i) kind[i] += o.kind[i];
    indirectCull += o.indirectCull;
    return *this;
}

std::string FormatCensus(const Census& b, const Census& a, uint64_t censusScenes, uint64_t sortedScenes,
                         uint64_t envScenes, double costMs) {
    if (!censusScenes) return {};
    const double n = static_cast<double>(censusScenes);
    const double items = static_cast<double>(b.items);
    const double pairs = b.items > censusScenes ? static_cast<double>(b.items - censusScenes) : 0.0;
    char label[48];
    if (sortedScenes == censusScenes)
        std::snprintf(label, sizeof(label), "sorted");
    else if (!sortedScenes)
        std::snprintf(label, sizeof(label), "if sorted");
    else
        std::snprintf(label, sizeof(label), "sorted in %llu of %llu", static_cast<unsigned long long>(sortedScenes),
                      static_cast<unsigned long long>(censusScenes));
    char s[1024];
    std::snprintf(
        s, sizeof(s),
        "geometry, environment (b5, %llu of %llu scenes sampled, averages): %.0f items in %.0f technique runs (%.0f "
        "split by depth test) | distinct: %.0f techniques, %.0f materials, %.0f geometries | adjacent same material "
        "%.0f%% -> %.0f%%, same geometry %.0f%% -> %.0f%%, both %.0f%% -> %.0f%% (%s) | GPU-instanced %.0f%%, "
        "CPU-instanced %.0f%%, plain %.0f%% (skinned %.0f%%, fade %.0f%%, type-1 %.0f%%, stencil bit %.0f%%) | within "
        "30 m: %.0f%% of all, %.0f%% of the ordinary items (%.0f%% of all; the AMD prepass skips them beyond 30 m) | "
        "alt IB %.0f, no args index %.0f | cost %.2f ms per sampled scene",
        static_cast<unsigned long long>(censusScenes), static_cast<unsigned long long>(envScenes), items / n,
        Per(b.runs, n), Per(b.subRuns, n), Per(b.distinctTech, n), Per(b.distinctMat, n), Per(b.distinctGeom, n), Pct(b.adjSameMat, pairs),
        Pct(a.adjSameMat, pairs), Pct(b.adjSameGeom, pairs), Pct(a.adjSameGeom, pairs), Pct(b.adjSameBoth, pairs),
        Pct(a.adjSameBoth, pairs), label, Pct(b.gpuInstanced, items), Pct(b.cpuInstanced, items), Pct(b.plain, items),
        Pct(b.skinned, items), Pct(b.fade, items), Pct(b.type1, items), Pct(b.stencil, items), Pct(b.nearAll, items),
        Pct(b.nearOrdinary, static_cast<double>(b.ordinary)), Pct(b.ordinary, items), Per(b.altIb, n), Per(b.noArgs, n),
        costMs);
    return s;
}

std::string FormatHist(const NodeHist& b5, const NodeHist& b7, uint64_t scenes, bool marked, bool truncated) {
    if (!scenes) return {};
    const double n = static_cast<double>(scenes);
    std::string s = "geometry, recorded commands per scene (" + std::to_string(scenes) + " scenes, " +
                    (marked ? "between the pass marks; b7 targets/viewport/scissor setup counts in env b5"
                            : "b5+b7 together: no detail marks found") + "): ";
    s += Segment(marked ? "env b5" : "b5+b7", b5, n);
    if (marked) s += " ; " + Segment("characters b7", b7, n);
    if (truncated) s += " (truncated)";
    return s;
}

std::string FormatPrepass(uint64_t draws, uint64_t commands, uint64_t counted, uint64_t scenes) {
    if (!scenes) return {};
    const double n = static_cast<double>(scenes);
    char s[320];
    std::snprintf(s, sizeof(s),
                  "geometry, depth prepass: %.0f draws issued per scene (%.0f commands) of %.0f b4 items counted "
                  "(cnt.prepass, %.0f%%; the count covers buckets 5-8, so below 100%% is normal)",
                  Per(draws, n), Per(commands, n), Per(counted, n), Pct(draws, static_cast<double>(counted)));
    return s;
}

SwitchStats& SwitchStats::operator+=(const SwitchStats& o) {
    ddScenes += o.ddScenes, ddApplied += o.ddApplied, ddIdle += o.ddIdle;
    sortScenes += o.sortScenes, sortRan += o.sortRan, sortItems += o.sortItems, sortMoved += o.sortMoved;
    sortMs += o.sortMs;
    skipSingle += o.skipSingle, skipNoGpuCull += o.skipNoGpuCull, skipFault += o.skipFault;
    return *this;
}

std::string FormatSwitches(const SwitchStats& s) {
    if (!s.ddScenes && !s.sortScenes) return {};
    std::string out = "geometry, switches:";
    char b[320];
    if (s.ddScenes) {
        std::snprintf(b, sizeof(b), " DirectDraw applied in %llu of %llu scenes (%llu without an occlusion cull or the "
                      "GPU-cull path)",
                      static_cast<unsigned long long>(s.ddApplied), static_cast<unsigned long long>(s.ddScenes),
                      static_cast<unsigned long long>(s.ddIdle));
        out += b;
    }
    if (s.sortScenes) {
        std::snprintf(b, sizeof(b), "%s StateSort ran in %llu of %llu scenes, %.0f%% items moved, %.2f ms CPU per "
                      "sorted scene (not sortable: %llu single-thread path, %llu no GPU-cull path, %llu unreadable array)",
                      s.ddScenes ? " |" : "", static_cast<unsigned long long>(s.sortRan),
                      static_cast<unsigned long long>(s.sortScenes),
                      Pct(s.sortMoved, static_cast<double>(s.sortItems)),
                      s.sortRan ? s.sortMs / static_cast<double>(s.sortRan) : 0.0,
                      static_cast<unsigned long long>(s.skipSingle), static_cast<unsigned long long>(s.skipNoGpuCull),
                      static_cast<unsigned long long>(s.skipFault));
        out += b;
    }
    return out;
}

bool ByteWindow::Enter(uint8_t cur, bool want, bool gpuCull) {
    if (entered_ || !want || !gpuCull || cur != 1) return false;
    entered_ = true;
    return true;
}

bool ByteWindow::Leave(uint8_t cur) {
    if (!entered_) return false;
    entered_ = false;
    return cur == 0;
}

Write32 VendorSwitch::Apply(uint32_t cur, bool want) {
    if (!want) {
        notAmd_ = false;
        return Restore(cur);  // switched off: given back before this scene's prepass
    }
    notAmd_ = cur != kAmd && cur != kHidden;
    if (written_ || cur != kAmd) return {};
    engine_ = cur;
    written_ = true;
    return {true, kHidden};
}

Write32 VendorSwitch::Restore(uint32_t cur) {
    if (!written_) return {};
    written_ = false;
    if (cur != kHidden) return {};  // a device re-init wrote its own value meanwhile
    return {true, engine_};
}

void DropUnavailableGeometry(LiveSettings& l, const GeometryAvailability& a) {
    if (!a.directDraw || !a.gpuCull) l.directDraw = false;
    if (!a.stateSort || !a.mt || !a.gpuCull) l.stateSort = false;
    if (!a.fullPrepass || (a.vendor != 0 && a.vendor != VendorSwitch::kAmd)) l.fullPrepass = false;
}

}  // namespace opwsu::drawsort
