#include "enginestats.h"

#include <windows.h>

#include <cstdio>
#include <cstring>

#include "memory.h"
#include "pinned.h"

namespace opwsu::enginestats {

namespace {

constexpr size_t kCsmBucketStride = 0x50, kCsmItemsStride = 0x10;

struct Counter {
    const char* label;
    const char* data;
    const uint8_t* p = nullptr;
    bool u64 = false;
};
// averaged per log window
Counter g_counters[] = {
    {"prepass items", "cnt.prepass"},   {"environment (b5)", "cnt.b5"}, {"b6", "cnt.b6"},
    {"characters (b7)", "cnt.b7"},      {"b8", "cnt.b8"},                {"b9", "cnt.b9"},
    {"decals", "cnt.decals"},           {"local lights", "cnt.local_lights"},
    {"opaque tris pre-cull", "cnt.opaque_indices", nullptr, true},
};
constexpr int kCounters = static_cast<int>(std::size(g_counters));
const uint8_t* g_csm = nullptr;       // cascade caster counts
const uint8_t* g_csmItems = nullptr;  // cascade flattened item counts
const int32_t* g_cascades = nullptr;

struct State {
    const uint8_t* shadowQuality = nullptr;
    const uint8_t* shadowWidth = nullptr;
    const uint8_t* distance = nullptr;
    const uint8_t* ssrLevel = nullptr;
    const uint8_t* ssrEnv = nullptr;
    const uint8_t* ssrOn = nullptr;
    const uint8_t* fogLevel = nullptr;
    const uint8_t* fogOn = nullptr;
    const uint8_t* aoLevel = nullptr;
    const uint8_t* aoOn = nullptr;
    const uint8_t* dofOn = nullptr;
    const uint8_t* clouds = nullptr;
    const uint8_t* mask = nullptr;
    const uint8_t* ocean = nullptr;
    const uint8_t* sun = nullptr;
    const uint8_t* special = nullptr;
    const uint8_t* lighting = nullptr;
} g_st;

template <typename T>
T Read(const uint8_t* p) {
    T v{};
    if (p) opws::SafeCopy(&v, p, sizeof(T));
    return v;
}

SRWLOCK g_lock = SRWLOCK_INIT;
unsigned long long g_frames = 0;
double g_sum[kCounters] = {};
double g_csmSum[4] = {}, g_csmItemsSum[4] = {};
std::string g_state;
bool g_any = false;

std::string FormatState(float shadowOverride) {
    char b[400], distance[64];
    const int q = Read<int32_t>(g_st.shadowQuality), cascades = g_cascades ? *g_cascades : 0;
    const float sun = Read<float>(g_st.sun);
    if (shadowOverride > 0.f)
        std::snprintf(distance, sizeof(distance), "%.0f m (ShadowDistance; game %.0f m)", shadowOverride,
                      Read<float>(g_st.distance));
    else
        std::snprintf(distance, sizeof(distance), "%.0f m", Read<float>(g_st.distance));
    std::snprintf(b, sizeof(b),
                  "shadows q%d %dx%u %s sun %s | SSR level %d %s | fog level %d %s | AO level %d %s | DoF %s | "
                  "clouds %d | mask pass %d | ocean %d | special %d | lighting block %d",
                  q, cascades, Read<uint32_t>(g_st.shadowWidth), distance, sun > 0.f ? "on" : "OFF",
                  Read<int32_t>(g_st.ssrLevel),
                  Read<uint8_t>(g_st.ssrOn) && Read<uint8_t>(g_st.ssrEnv) ? "on" : "off (stage or switch)",
                  Read<int32_t>(g_st.fogLevel), Read<uint8_t>(g_st.fogOn) ? "on" : "off (stage)",
                  Read<int32_t>(g_st.aoLevel), Read<uint8_t>(g_st.aoOn) ? "on" : "off (stage or switch)",
                  Read<uint8_t>(g_st.dofOn) ? "on" : "off", Read<uint8_t>(g_st.clouds), Read<uint8_t>(g_st.mask),
                  Read<uint8_t>(g_st.ocean), Read<uint8_t>(g_st.special), Read<uint8_t>(g_st.lighting));
    return b;
}

}  // namespace

void Init(const opws::ImageInfo& img) {
    using pinned::Address;
    for (Counter& c : g_counters) {
        c.p = Address(img, c.data);
        g_any = g_any || c.p;
    }
    g_csm = Address(img, "cnt.csm0");
    g_csmItems = Address(img, "cnt.csm_items0");
    g_cascades = reinterpret_cast<const int32_t*>(Address(img, "shadow.cascades"));
    g_st.shadowQuality = Address(img, "st.shadow_quality");
    g_st.shadowWidth = Address(img, "st.shadow_width");
    g_st.distance = Address(img, "shadow.distance");
    g_st.ssrLevel = Address(img, "st.ssr_level");
    g_st.ssrEnv = Address(img, "st.ssr_env");
    g_st.ssrOn = Address(img, "ssr.enabled");
    g_st.fogLevel = Address(img, "st.fog_level");
    g_st.fogOn = Address(img, "st.fog_enabled");
    g_st.aoLevel = Address(img, "st.ao_level");
    g_st.aoOn = Address(img, "ao.enabled");
    g_st.dofOn = Address(img, "dof.enabled");
    g_st.clouds = Address(img, "st.clouds");
    g_st.mask = Address(img, "st.mask");
    g_st.ocean = Address(img, "st.ocean");
    g_st.sun = Address(img, "st.sun");
    g_st.special = Address(img, "st.special");
    g_st.lighting = Address(img, "st.lighting_block");
}

void OnScene(float shadowOverride) {
    if (!g_any) return;
    double v[kCounters];
    for (int i = 0; i < kCounters; ++i) {
        const Counter& c = g_counters[i];
        v[i] = c.u64 ? static_cast<double>(Read<uint64_t>(c.p)) / 3.0 : Read<uint32_t>(c.p);
    }
    const int cascades = g_cascades ? (*g_cascades > 4 ? 4 : *g_cascades) : 0;
    double csm[4] = {}, items[4] = {};
    for (int i = 0; i < cascades; ++i) {
        if (g_csm) csm[i] = Read<uint32_t>(g_csm + i * kCsmBucketStride);
        if (g_csmItems) items[i] = Read<uint32_t>(g_csmItems + i * kCsmItemsStride);
    }
    AcquireSRWLockExclusive(&g_lock);
    for (int i = 0; i < kCounters; ++i) g_sum[i] += v[i];
    for (int i = 0; i < 4; ++i) g_csmSum[i] += csm[i], g_csmItemsSum[i] += items[i];
    ++g_frames;
    if (g_frames == 1) g_state = FormatState(shadowOverride);  // once per window, from the render thread
    ReleaseSRWLockExclusive(&g_lock);
}

Report Take() {
    Report r;
    AcquireSRWLockExclusive(&g_lock);
    r.frames = g_frames;
    if (g_frames) {
        const double n = static_cast<double>(g_frames);
        char b[96];
        for (int i = 0; i < kCounters; ++i) {
            if (!g_counters[i].p) continue;
            std::snprintf(b, sizeof(b), "%s%s %.0f", r.counters.empty() ? "" : " | ", g_counters[i].label,
                          g_sum[i] / n);
            r.counters += b;
        }
        std::string csm;
        for (int i = 0; i < 4; ++i) {
            if (g_csmSum[i] == 0 && g_csmItemsSum[i] == 0) continue;
            std::snprintf(b, sizeof(b), "%s%d: %.0f/%.0f", csm.empty() ? "" : ", ", i + 1, g_csmSum[i] / n,
                          g_csmItemsSum[i] / n);
            csm += b;
        }
        if (!csm.empty()) r.counters += " | shadow casters per cascade (objects/items) " + csm;
        r.state = g_state;
    }
    g_frames = 0;
    for (double& s : g_sum) s = 0;
    for (int i = 0; i < 4; ++i) g_csmSum[i] = g_csmItemsSum[i] = 0;
    g_state.clear();
    ReleaseSRWLockExclusive(&g_lock);
    return r;
}

}  // namespace opwsu::enginestats
