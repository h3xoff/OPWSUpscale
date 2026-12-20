#pragma once
// Phase 6a: the engine's own per-frame counters (objects per render bucket and shadow cascade, draws, local lights)
// and render state (shadow/SSR/fog/AO/DoF levels), read-only, sampled on the render thread right after the scene is
// recorded and averaged per log window.
#include <string>

#include "pe_image.h"

namespace opwsu::enginestats {

void Init(const opws::ImageInfo& img);
// Render thread, after the scene recorder returned (before the composite). shadowOverride: the [Experiments]
// ShadowDistance the scene's shadows used (0 = the game's; the engine variable holds the game's again by now).
void OnScene(float shadowOverride);

struct Report {
    unsigned long long frames = 0;
    std::string counters;  // "objects: env 1234 | chars 12 | ..." (averages)
    std::string state;     // "shadows 4x2048 200 m | SSR 4 | ..." (first sample of the window)
};
Report Take();

}  // namespace opwsu::enginestats
