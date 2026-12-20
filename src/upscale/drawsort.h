#pragma once
// 0.11.0: the pure logic of the environment-pass experiments and geometry statistics (unit-tested). envpass.cpp and
// experiments.cpp only read and write engine memory as these functions decide.
//   - StateSort: the flat bucket-5 node array (one pointer per item, technique runs contiguous) is reordered inside
//     each technique run by a deterministic state key. Node pointers are moved, never changed.
//   - Census: counts over the items as the item recorder sees them (FUN_1401CDC20).
//   - Node kinds: the engine's command-node functions (the D3D11 call each one makes).
//   - The two write windows: DirectDraw's per-call byte and FullPrepass's per-scene vendor id.
#include <cstdint>
#include <string>
#include <vector>

#include "config.h"

namespace opwsu::drawsort {

constexpr float kAmdPrepassDistance = 30.f;   // the AMD prepass cut: the float at 0x683A74 (loaded at 0x1C971F)
constexpr uint32_t kEnvMultiThreadMin = 100;  // the pass records on several threads only above this many items

enum Flag : uint8_t {
    kInstanced = 1,     // item+0x78 != 0 && item+0x70 > 0: an instance draw (never uses the occlusion-cull args)
    kGpuInstanced = 2,  // ... with entry+0xC != 0: indirect on the entry's own args; else CPU-instanced
    kSkinned = 4,       // geometry +4 bit 9 && item+0x60 != 0 (another shader set)
    kFade = 8,          // the engine's fade rule for the item's branch (EngineFade)
    kStencil = 16,      // object CB +0x110 bit 1 (the stencil reference bit that varies inside a technique)
    kType1 = 32,        // technique type 1 (the EQUAL depth pair)
};

struct DrawItem {
    const void* node = nullptr;  // the array element (moved as a whole)
    const void* tech = nullptr;
    const void* mat = nullptr;
    const void* geom = nullptr;
    float distance = 0.f;  // entry+8 (camera distance)
    uint32_t order = 0;    // position before SortWithinRuns
    uint8_t flags = 0;
    bool altIb = false;   // node+0x18 != 0
    bool noArgs = false;  // node+8 == 0xFFFFFFFF
};

// The item draws with the EQUAL depth test (no depth write): instanced, fade or type 1. The AMD prepass draws every
// such item (its 30 m cut applies to the other, "ordinary" items only).
bool EqualDepth(const DrawItem& d);
// The fade rule outside the GPU-instanced case (0x1CE0FC / 0x1CDDCB): 1.0 > [[item+0x98]+0x28] or
// [[item+0x58]+0xC4] != 1.0 (NaN: no for the first, yes for the second, as comiss/ucomiss).
bool EngineFade(float fade28, float alphaC4);
// The ordering inside a technique run: (EqualDepth, skinned|instanced, stencil, material, geometry, order).
bool KeyLess(const DrawItem& a, const DrawItem& b);
// Sorts each run of consecutive items with the same technique by KeyLess (the original position breaks ties, so it
// is stable and deterministic, without a temporary buffer). Items never cross a technique boundary. Returns true
// when the order changed.
bool SortWithinRuns(std::vector<DrawItem>& items);
uint32_t Moved(const std::vector<DrawItem>& items);  // items not at their original position

// Why a scene's array cannot be sorted (FUN_1401B06B0 records the array only on its multi-thread path, and the
// array recorder FUN_1401CDC20 only with the GPU-cull path on).
enum class SortSkip : uint8_t { None, SingleThread, NoGpuCull, NoArray };
SortSkip SortableScene(bool mt, uint32_t count, bool gpuCull, bool arrayOk);

struct Census {
    uint64_t items = 0, runs = 0, subRuns = 0;  // runs: technique changes; subRuns: technique or depth-test class
    uint64_t distinctTech = 0, distinctMat = 0, distinctGeom = 0;
    uint64_t adjSameMat = 0, adjSameGeom = 0, adjSameBoth = 0;  // pairs (i-1, i) of the array
    uint64_t gpuInstanced = 0, cpuInstanced = 0, plain = 0;     // the three draw types
    uint64_t skinned = 0, fade = 0, type1 = 0, stencil = 0;
    uint64_t ordinary = 0;      // not EqualDepth (what the AMD prepass may skip)
    uint64_t nearAll = 0;       // distance <= 30 (the prepass draws an ordinary item when dist > 30 is false)
    uint64_t nearOrdinary = 0;  // ... among the ordinary items
    uint64_t altIb = 0, noArgs = 0;
    Census& operator+=(const Census& o);
};
// `scratch` is reused between calls (no allocation once it has grown).
Census TakeCensus(const std::vector<DrawItem>& items, std::vector<const void*>& scratch);

// Command-node functions (RVA in OPWS.exe, block [0x44F940, 0x44FE5A)).
enum class NodeKind : uint8_t {
    DrawDirect,      // 0x44F940 DrawIndexed
    DrawInstanced,   // 0x44F960 DrawIndexedInstanced
    DrawIndirect,    // 0x44F9A0 DrawIndexedInstancedIndirect (buffer at node+0x10)
    SubList,         // 0x44F9E0 a spliced sub-list (its CmdBuf at node+0x10)
    Query,           // End
    Flush,
    Shader,          // VS/PS
    ConstantBuffer,  // VS/PS
    ShaderResource,  // VS/PS
    Sampler,         // VS/PS
    InputAssembly,   // IB, IL, VB, topology
    DepthStencil,
    Raster,          // RS state
    Blend,
    Targets,         // OMSetRenderTargets, viewports, scissors
    Upload,          // Map/memcpy/Unmap, UpdateSubresource
    Compute,         // CS bindings
    Other,
    Count
};
NodeKind KindOfFn(uint32_t rva);

struct NodeHist {
    uint64_t kind[static_cast<int>(NodeKind::Count)] = {};
    uint64_t indirectCull = 0;  // DrawIndirect nodes on the occlusion cull's args buffer (the rest: instance args)
    uint64_t Draws() const;
    uint64_t Commands() const;  // every counted node (sub-list containers excluded)
    NodeHist& operator+=(const NodeHist& o);
};

// Formatting of the perf-block lines (text after "  ").
std::string FormatCensus(const Census& before, const Census& after, uint64_t censusScenes, uint64_t sortedScenes,
                         uint64_t envScenes, double costMs);
// marked: counted between the "G-buffer environment"/"G-buffer characters"/"G-buffer end" marks (b5, b7); else
// `b5` holds both buckets (no marks found). The characters mark sits at the call 0x1B0C4F, after FUN_1401B06B0 has
// recorded b7's targets/viewport/scissor setup (0x1B0BCE..0x1B0C40) into the main list, so those few nodes count in b5.
std::string FormatHist(const NodeHist& b5, const NodeHist& b7, uint64_t scenes, bool marked, bool truncated);
std::string FormatPrepass(uint64_t draws, uint64_t commands, uint64_t counted, uint64_t scenes);

struct SwitchStats {
    uint64_t ddScenes = 0, ddApplied = 0, ddIdle = 0;  // DirectDraw on / byte written / nothing to do
    uint64_t sortScenes = 0, sortRan = 0, sortItems = 0, sortMoved = 0;
    double sortMs = 0;
    uint64_t skipSingle = 0, skipNoGpuCull = 0, skipFault = 0;
    SwitchStats& operator+=(const SwitchStats& o);
};
std::string FormatSwitches(const SwitchStats& s);  // "" when neither switch was on

// DirectDraw's byte, around one call: written to 0 only when wanted, the GPU-cull recorders are in use and the byte
// is 1 (an occlusion cull ran); given back (1) only while it still holds the mod's 0.
class ByteWindow {
public:
    bool Enter(uint8_t cur, bool want, bool gpuCull);  // true: write 0 now
    bool Leave(uint8_t cur);                           // true: write 1 now
    void Cancel() { entered_ = false; }                // the write failed
    bool entered() const { return entered_; }

private:
    bool entered_ = false;
};

// FullPrepass's vendor id (per scene: Restore at the scene start, Apply before the prepass). The mod's 0 is written
// only over the AMD id; the engine's value goes back only while the 0 is still there (a device re-init's value is
// never overwritten).
struct Write32 {
    bool write = false;
    uint32_t value = 0;
};
class VendorSwitch {
public:
    static constexpr uint32_t kAmd = 0x1002, kHidden = 0;
    Write32 Apply(uint32_t cur, bool want);
    Write32 Restore(uint32_t cur);
    void WriteFailed() { written_ = false; }
    bool written() const { return written_; }
    bool notAmd() const { return notAmd_; }  // the last wanted Apply saw a known non-AMD id (no effect)
    uint32_t GameValue(uint32_t cur) const { return written_ && cur == kHidden ? engine_ : cur; }

private:
    uint32_t engine_ = 0;
    bool written_ = false;
    bool notAmd_ = false;
};

// What the experiment A/B variant list may use (experiments::DropUnavailable).
struct GeometryAvailability {
    bool directDraw = false, stateSort = false, fullPrepass = false;  // checks passed, hooks installed
    bool mt = true, gpuCull = true;  // the engine's multi-thread recording / GPU-cull path flags right now
    uint32_t vendor = 0;             // the device's vendor id (0 = no device yet)
};
// Turns off the switches that would change nothing in this session.
void DropUnavailableGeometry(LiveSettings& l, const GeometryAvailability& a);

}  // namespace opwsu::drawsort
