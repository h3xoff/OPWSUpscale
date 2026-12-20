#include "mipbias.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <vector>

#include "log.h"

namespace opwsu::mipbias {

namespace {

constexpr int kSlots = layout::kBankSlotCount;
constexpr uint64_t kReleaseDelay = 3;  // frames: the list recorded this frame has run by then

const EngineRefs* g_eng = nullptr;
SRWLOCK g_lock = SRWLOCK_INIT;  // guards everything below (the rebuild may run on another thread)
std::atomic<uint64_t> g_frame{0};

ID3D11SamplerState* g_src[kSlots] = {};    // engine samplers the current copies were made from
ID3D11SamplerState* g_clone[kSlots] = {};  // the mod's copies (one reference each)
float g_setBias = 0.f;
bool g_setValid = false;
ID3D11SamplerState* g_saved[kSlots] = {};  // engine pointers while the copies are installed
bool g_open = false;
float g_loggedBias = 0.f;

struct Retired {
    ID3D11SamplerState* sampler;
    uint64_t releaseAt;
};
std::vector<Retired> g_retired;

ID3D11SamplerState** Slot(int i) {
    return reinterpret_cast<ID3D11SamplerState**>(g_eng->samplerBank + layout::kBankSlots +
                                                  static_cast<size_t>(i) * layout::kBankSlotStride);
}

void Retire(ID3D11SamplerState*& s) {
    if (s) g_retired.push_back({s, g_frame.load(std::memory_order_relaxed) + kReleaseDelay});
    s = nullptr;
}

void RestoreLocked() {
    if (!g_open) return;
    for (int i = 0; i < kSlots; ++i) *Slot(i) = g_saved[i];
    g_open = false;
}

// New copies for `bias` from the engine's current samplers `cur`; the previous copies are retired.
void BuildLocked(ID3D11SamplerState* const* cur, float bias) {
    ID3D11Device* dev = *g_eng->device;
    int made = 0;
    for (int i = 0; i < kSlots; ++i) {
        Retire(g_clone[i]);
        g_src[i] = cur[i];
        if (!cur[i] || !dev) continue;
        D3D11_SAMPLER_DESC d;
        cur[i]->GetDesc(&d);
        d.MipLODBias = std::clamp(d.MipLODBias + bias, -16.f, 15.99f);
        if (SUCCEEDED(dev->CreateSamplerState(&d, &g_clone[i])))
            ++made;
        else
            g_clone[i] = nullptr;  // that slot keeps the engine's sampler
    }
    g_setBias = bias;
    g_setValid = true;
    if (bias != g_loggedBias) {
        OPWS_LOG("mip bias: scene textures at LOD bias %+.2f (%d samplers)", bias, made);
        g_loggedBias = bias;
    }
}

}  // namespace

void Init(const EngineRefs& eng) { g_eng = &eng; }

bool Available() { return g_eng && g_eng->samplerBank && g_eng->device; }

void Open(float bias) {
    if (!Available() || std::fabs(bias) < 0.01f) return;
    AcquireSRWLockExclusive(&g_lock);
    if (!g_open) {
        ID3D11SamplerState* cur[kSlots];
        bool changed = !g_setValid || bias != g_setBias;
        for (int i = 0; i < kSlots; ++i) {
            cur[i] = *Slot(i);
            changed = changed || cur[i] != g_src[i];
        }
        if (changed) BuildLocked(cur, bias);
        for (int i = 0; i < kSlots; ++i) {
            g_saved[i] = cur[i];
            if (g_clone[i]) *Slot(i) = g_clone[i];
        }
        g_open = true;
    }
    ReleaseSRWLockExclusive(&g_lock);
}

void Close() {
    if (!Available()) return;
    AcquireSRWLockExclusive(&g_lock);
    RestoreLocked();
    ReleaseSRWLockExclusive(&g_lock);
}

void BeforeRebuild() {
    AcquireSRWLockExclusive(&g_lock);  // held until AfterRebuild (same thread)
    if (!Available()) return;
    RestoreLocked();
    for (int i = 0; i < kSlots; ++i) {
        ID3D11SamplerState* s = *Slot(i);
        if (!s) continue;
        s->AddRef();  // the engine Releases it right away; lists already recorded may still bind it
        Retire(s);
    }
    OPWS_LOG("mip bias: the game (re)built its samplers (at start or after an options change); the old ones are "
             "released %llu frames later",
             static_cast<unsigned long long>(kReleaseDelay));
}

void AfterRebuild() {
    g_setValid = false;  // copies of samplers that no longer exist: rebuilt at the next scene
    ReleaseSRWLockExclusive(&g_lock);
}

void OnPrePresent() {
    if (!Available()) return;
    const uint64_t now = g_frame.fetch_add(1, std::memory_order_relaxed) + 1;
    if (!TryAcquireSRWLockExclusive(&g_lock)) return;  // a rebuild is running elsewhere: next frame
    auto keep = std::remove_if(g_retired.begin(), g_retired.end(), [&](const Retired& r) {
        if (r.releaseAt > now) return false;
        r.sampler->Release();
        return true;
    });
    g_retired.erase(keep, g_retired.end());
    ReleaseSRWLockExclusive(&g_lock);
}

}  // namespace opwsu::mipbias
