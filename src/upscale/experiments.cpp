#include "experiments.h"

#include <windows.h>

#include <cmath>
#include <cstdio>
#include <cstring>

#include "drawsort.h"
#include "envpass.h"
#include "log.h"
#include "memory.h"
#include "pinned.h"

namespace opwsu::experiments {

namespace {

constexpr float kEngineLastSplit = 0.65f;  // last entry of every split row (0x3F266666)
constexpr float kEngineCullPixels = 10.f;  // scene-graph +0xA4 (constructor constant)
constexpr size_t kGraphCullOffset = 0xA4;
constexpr size_t kSplitRowStride = 0x14;   // 5 floats per row, row N at table + N * 0x14

// One engine value the mod overrides while a switch is on. Two-phase, as the engine's environment apply between the
// two points reads the old value of some of them (SSR, AO): Restore() at the scene start gives the engine its own
// value back, Override() after the environment apply takes the (possibly new) engine value and writes the mod's.
template <typename T>
struct Override {
    T* p = nullptr;
    T engine{};
    bool applied = false;  // written this scene (Restore pending)
    bool active = false;   // on during the previous scene too

    void Restore() {
        if (!applied) return;
        opws::SafeWrite(p, engine);
        applied = false;
    }
    // Returns true when the switch was just released (the caller sets the engine's companion flags).
    bool Apply(bool on, T value) {
        if (!p) return false;
        if (!on) {
            const bool released = active;
            active = false;
            return released;
        }
        T cur{};
        if (!opws::SafeCopy(&cur, p, sizeof(T))) return false;
        engine = cur;
        if (cur != value) opws::SafeWrite(p, value);
        applied = active = true;
        return false;
    }
};

Override<float> g_distance;
float g_distanceValue = 0.f;  // the value g_distance wrote this scene
Override<uint8_t> g_ssr, g_ao, g_dof;
uint8_t* g_ssrReset = nullptr;
uint8_t* g_aoHistoryValid = nullptr;
uint8_t* g_dofRebuild = nullptr;

// Scene-graph culling threshold: the graph object can be replaced (stage load), so its address is re-read each scene.
void* const* g_graph = nullptr;
Override<float> g_cull;
void* g_cullGraph = nullptr;

// Last cascade split: .rdata, one row per cascade count (3 or 4 at runtime).
uint8_t* g_splitTable = nullptr;
const int32_t* g_cascades = nullptr;
bool g_splitWritten[5] = {};
float g_splitNow[5] = {};

// Shadow distance copy (the CB fill and the fog read it); restored after the lighting constants (Phase 6b).
float* g_distanceCopy = nullptr;
bool g_shadowRestore = false;

// LOD distance scale (Phase 6b, measurement): CPU nodes through the cave, GPU instances through the element buffer.
alignas(16) float g_lodK4[4] = {1.f, 1.f, 1.f, 1.f};
bool g_lodCpu = false, g_lodGpu = false;
uint8_t* g_instBuffer = nullptr;
const uint32_t* g_instCapacity = nullptr;
uint8_t* g_instMapped = nullptr;
uint32_t g_instCount = 0;
uint8_t* const* g_instNodes = nullptr;

// Ocean level count: never written by the engine (0 = automatic).
uint32_t* g_ocean = nullptr;
uint32_t g_oceanWritten = 0;

bool g_logged = false;

// FullPrepass (0.11.0): the GPU vendor id the depth prepass tests (FUN_140456550, its only reader; written at device
// creation, 0x455EA6). Hidden (0) per scene between Apply and the next Restore.
uint32_t* g_vendorP = nullptr;
drawsort::VendorSwitch g_vendor;
bool g_vendorLogged = false;
bool g_fullPrepassOn = false;  // as last logged

void WriteVendor(const drawsort::Write32& w) {
    if (w.write && !opws::SafeWrite(g_vendorP, w.value)) g_vendor.WriteFailed();
}

void ApplyVendor(bool want) {
    uint32_t cur = 0;
    if (!g_vendorP || !opws::SafeCopy(&cur, g_vendorP, sizeof(cur))) return;
    WriteVendor(g_vendor.Apply(cur, want));
    if (want && cur && !g_vendorLogged) {
        g_vendorLogged = true;
        const uint32_t id = g_vendor.GameValue(cur);
        OPWS_LOG("experiments: FullPrepass - GPU vendor 0x%04X (%s)", id,
                 id == drawsort::VendorSwitch::kAmd ? "AMD" : "not AMD: no effect");
    }
    if (g_vendor.written() && !g_fullPrepassOn) {
        g_fullPrepassOn = true;
        OPWS_LOG("experiments: FullPrepass on - the depth prepass draws far items too (AMD vendor id 0x1002 hidden "
                 "from FUN_140456550)");
    } else if (!want && g_fullPrepassOn) {
        g_fullPrepassOn = false;
        OPWS_LOG("experiments: FullPrepass off");
    }
}

float* SplitLast(int count) { return reinterpret_cast<float*>(g_splitTable + count * kSplitRowStride + count * 4); }

void WriteSplit(int count, float v) {
    float* const p = SplitLast(count);
    if (*p == v) return;
    std::vector<uint8_t> bytes(4);
    std::memcpy(bytes.data(), &v, 4);
    opws::PatchBytes(reinterpret_cast<uint8_t*>(p), bytes);
}

void ApplySplit(float want) {
    const int count = g_cascades ? *g_cascades : 0;
    for (int c = 2; c <= 4; ++c) {
        const bool use = want > 0.f && c == count;
        if (use) {
            // must stay above the previous split of the row
            const float prev = SplitLast(c)[-1];
            const float v = want > prev + 0.01f ? want : prev + 0.01f;
            if (!g_splitWritten[c] || g_splitNow[c] != v) WriteSplit(c, v);
            g_splitWritten[c] = true;
            g_splitNow[c] = v;
        } else if (g_splitWritten[c]) {
            WriteSplit(c, kEngineLastSplit);
            g_splitWritten[c] = false;
        }
    }
}

}  // namespace

void Init(const opws::ImageInfo& img) {
    using pinned::Address;
    g_distance.p = reinterpret_cast<float*>(Address(img, "shadow.distance"));
    g_cascades = reinterpret_cast<const int32_t*>(Address(img, "shadow.cascades"));
    g_splitTable = Address(img, "shadow.split_table");
    g_graph = reinterpret_cast<void* const*>(Address(img, "scene.graph"));
    g_ssr.p = Address(img, "ssr.enabled");
    g_ssrReset = Address(img, "ssr.reset");
    g_ao.p = Address(img, "ao.enabled");
    g_aoHistoryValid = Address(img, "ao.history_valid");
    g_dof.p = Address(img, "dof.enabled");
    g_dofRebuild = Address(img, "dof.rebuild");
    g_ocean = reinterpret_cast<uint32_t*>(Address(img, "ocean.levels"));
    g_distanceCopy = reinterpret_cast<float*>(Address(img, "shadow.distance_copy"));
    g_instBuffer = Address(img, "lod.instance_buffer");
    g_instCapacity = reinterpret_cast<const uint32_t*>(Address(img, "lod.instance_capacity"));
    // the split rows must hold the engine's values (the last entry of rows 3 and 4 is 0.65)
    if (g_splitTable && (*SplitLast(3) != kEngineLastSplit || *SplitLast(4) != kEngineLastSplit)) g_splitTable = nullptr;
    if (!g_splitTable) g_cascades = nullptr;
    if (!g_ssrReset) g_ssr.p = nullptr;
    if (!g_aoHistoryValid) g_ao.p = nullptr;
    g_vendorP = pinned::VendorCheckOk(img) ? reinterpret_cast<uint32_t*>(Address(img, "gpu.vendor")) : nullptr;
}

void EnableShadowRestore() { g_shadowRestore = g_distance.p && g_distanceCopy; }

void EnableLod(bool cpu, bool gpu) {
    g_lodCpu = cpu;
    g_lodGpu = gpu && g_instBuffer && g_instCapacity && g_graph;
}

const float* LodScaleConstant() { return g_lodK4; }

void LogAvailability() {
    OPWS_LOG("experiments: ShadowDistance %s, ShadowLastSplit %s, SmallObjectCull %s, SSR %s, AO %s, DoF %s, "
             "OceanLevels %s, LodScale %s, DirectDraw %s, FullPrepass %s, StateSort %s (all off unless set in "
             "[Experiments])",
             g_shadowRestore ? "ok (fog keeps its range)" : "n/a", g_splitTable ? "ok" : "n/a", g_graph ? "ok" : "n/a",
             g_ssr.p ? "ok" : "n/a", g_ao.p ? "ok" : "n/a", g_dof.p ? "ok" : "n/a", g_ocean ? "ok" : "n/a",
             g_lodCpu && g_lodGpu ? "ok" : g_lodCpu ? "ok (scene nodes; instances n/a)" : "n/a",
             envpass::DirectDrawAvailable() ? "ok" : "n/a", g_vendorP ? "ok (effect on AMD only)" : "n/a",
             envpass::StateSortAvailable() ? "ok (multi-thread path only)" : "n/a");
}

uint32_t GameVendorId() {
    uint32_t cur = 0;
    if (!g_vendorP || !opws::SafeCopy(&cur, g_vendorP, sizeof(cur))) return 0;
    return g_vendor.GameValue(cur);
}

void DropUnavailable(LiveSettings& l) {
    if (!g_shadowRestore) l.shadowDistance = 0.f;
    if (!g_splitTable) l.shadowLastSplit = 0.f;
    if (!g_graph) l.smallObjectCull = 0.f;
    if (!g_ssr.p) l.ssr = true;
    if (!g_ao.p) l.ao = true;
    if (!g_dof.p) l.dof = true;
    if (!g_ocean) l.oceanLevels = 0;
    if (!g_lodCpu) l.lodScale = 0.f;
    drawsort::GeometryAvailability a;
    a.directDraw = envpass::DirectDrawAvailable();
    a.stateSort = envpass::StateSortAvailable();
    a.fullPrepass = g_vendorP != nullptr;
    a.mt = envpass::MultiThreadRecording();
    a.gpuCull = envpass::GpuCullPath();
    a.vendor = GameVendorId();
    drawsort::DropUnavailableGeometry(l, a);
}

float ShadowDistanceInUse() { return g_distance.applied ? g_distanceValue : 0.f; }

void AfterLightingConstants() {
    if (!g_distance.applied) return;
    // the lighting CB has the lowered distance (cascades + cutoff); everything after it, i.e. the fog, gets the game's
    opws::SafeWrite(g_distance.p, g_distance.engine);
    if (g_distanceCopy) opws::SafeWrite(g_distanceCopy, g_distance.engine);
}

namespace {
// Divides the LOD thresholds of every element the engine filled by k (the same as the CPU path's distance x k).
// Mirrors the fill loop's skips (FUN_1401C0D40). Plain data walk guarded against a bad pointer.
int ScaleInstanceThresholds(uint8_t* mapped, uint8_t* const* nodes, uint32_t n, float k) {
    __try {
        for (uint32_t i = 0; i < n; ++i) {
            const uint8_t* node = nodes[i];
            uint8_t* e = mapped + static_cast<size_t>(i) * 0xAC;
            if (!node) continue;
            const uint8_t m = node[0x48], c = node[0x49];
            if (m == 0xFF || c == 0 || c > 8) continue;
            bool skip = false;
            for (int l = 0; l <= m && l < 8; ++l) {
                const int8_t v = static_cast<int8_t>(node[0x60 + l]);
                if (v != 1) {
                    skip = v == -1;
                    break;
                }
            }
            uint32_t em, ec;
            std::memcpy(&em, e + 0x40, 4);
            std::memcpy(&ec, e + 0x44, 4);
            if (skip || em != m || ec != c || std::memcmp(e + 0x54, node + 0x68, 4) != 0) continue;
            float thr[9];
            std::memcpy(thr, e + 0x54, sizeof(thr));
            for (float& t : thr) t /= k;
            std::memcpy(e + 0x54, thr, sizeof(thr));
        }
        return 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
}  // namespace

void InstanceLodMapped(void* buffer, void* data) {
    g_instMapped = nullptr;
    if (!g_lodGpu || buffer != g_instBuffer || !data || g_lodK4[0] == 1.f) return;
    const uint8_t* graph = static_cast<const uint8_t*>(*g_graph);
    if (!graph) return;
    uint32_t n = 0;
    uint8_t* const* nodes = nullptr;
    if (!opws::SafeCopy(&n, graph + 0xB0, 4) || !opws::SafeCopy(&nodes, graph + 0xB8, 8) || !nodes) return;
    if (static_cast<uint64_t>(n) * 0xAC > *g_instCapacity) return;
    g_instMapped = static_cast<uint8_t*>(data);
    g_instCount = n;
    g_instNodes = nodes;
}

void InstanceLodUnmapping(void* buffer) {
    uint8_t* const mapped = g_instMapped;
    g_instMapped = nullptr;
    if (!mapped || buffer != g_instBuffer) return;
    const uint8_t* graph = static_cast<const uint8_t*>(*g_graph);
    uint32_t n = 0;
    if (!graph || !opws::SafeCopy(&n, graph + 0xB0, 4) || n != g_instCount) return;
    if (!ScaleInstanceThresholds(mapped, g_instNodes, n, g_lodK4[0])) {
        g_lodGpu = false;
        OPWS_LOG("experiments: LodScale - unexpected instance data, instances left at the game's LODs");
    }
}

void Restore() {
    g_distance.Restore();
    g_ssr.Restore();
    g_ao.Restore();
    g_dof.Restore();
    if (g_vendorP) {  // FullPrepass: the engine's vendor id back (only over the mod's 0)
        uint32_t cur = 0;
        if (opws::SafeCopy(&cur, g_vendorP, sizeof(cur))) WriteVendor(g_vendor.Restore(cur));
    }
    if (g_graph && *g_graph == g_cullGraph)
        g_cull.Restore();
    else
        g_cull.applied = false;  // that graph is gone (stage change): nothing to give back
}

void Apply(const LiveSettings& l) {
    // only over a sane engine distance (a scene before the renderer's init would read 0)
    const bool distanceOk = g_shadowRestore && *g_distance.p > 0.f && *g_distance.p < 10000.f;
    g_distance.Apply(distanceOk && l.shadowDistance > 0.f, l.shadowDistance);
    g_distanceValue = l.shadowDistance;
    const float k = g_lodCpu && l.lodScale > 0.f ? l.lodScale : 1.f;
    if (g_lodK4[0] != k)
        for (float& v : g_lodK4) v = k;  // the LOD batch runs later in this scene (0x1ADAEB), on the job workers
    // switched back on by the mod: the engine's history of that effect is stale
    if (g_ssr.Apply(!l.ssr, uint8_t{0}) && g_ssrReset) *g_ssrReset = 1;
    if (g_ao.Apply(!l.ao, uint8_t{0}) && g_aoHistoryValid) *g_aoHistoryValid = 0;
    if (g_dof.Apply(!l.dof, uint8_t{0}) && g_dofRebuild) *g_dofRebuild = 1;

    if (g_graph) {
        void* graph = *g_graph;
        if (graph != g_cullGraph) {  // another scene graph: nothing of ours is in it
            g_cull = Override<float>{};
            g_cullGraph = graph;
        }
        g_cull.p = graph ? reinterpret_cast<float*>(static_cast<uint8_t*>(graph) + kGraphCullOffset) : nullptr;
        g_cull.Apply(l.smallObjectCull > 0.f, l.smallObjectCull);
    }
    if (g_splitTable) ApplySplit(l.shadowLastSplit);
    ApplyVendor(l.fullPrepass);  // before the depth prepass (0x1AEEE0) of this scene
    if (g_ocean) {
        const uint32_t want = static_cast<uint32_t>(l.oceanLevels);
        if (want != g_oceanWritten) {
            *g_ocean = want;  // the ocean rebuilds its buffers once on a change
            g_oceanWritten = want;
        }
    }
    if (!g_logged) {
        g_logged = true;
        if (g_cull.p && *g_cull.p != kEngineCullPixels && !g_cull.applied)
            OPWS_LOG("experiments: the scene's small-object threshold is %.2f (expected %.0f)", *g_cull.p,
                     kEngineCullPixels);
    }
}

}  // namespace opwsu::experiments
