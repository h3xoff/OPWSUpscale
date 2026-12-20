#pragma once
// Phase 6a: live A/B switches for measuring what each engine feature costs ([Experiments] in the ini, re-read every
// 2 s). Each one writes an engine value on the render thread at a fixed point of every scene (after the environment
// apply, before the value's first reader) and gives the engine's own value back when switched off. Default: all off.
#include <cstdint>
#include <string>

#include "config.h"
#include "pe_image.h"

namespace opwsu::experiments {

// Resolves the pinned globals; logs which switches are available.
void Init(const opws::ImageInfo& img);
// Render thread, at the scene start (before the engine's environment apply): the engine's own values back.
void Restore();
// Render thread, every scene, at pinned::kExperimentsSite: the switches that are on are written.
void Apply(const LiveSettings& live);

// Phase 6b, install time (before the game's threads render).
// The probe at pinned::kShadowRestoreSite is in place: ShadowDistance becomes available (it needs it, so that the
// fog keeps its range).
void EnableShadowRestore();
// Render thread, at pinned::kShadowRestoreSite: the engine's distance back (after the lighting constants took the
// lowered one, before the fog reads it).
void AfterLightingConstants();
// Render thread: the ShadowDistance this scene's shadows used (0 = the game's own; the engine's variable holds the
// game's again after AfterLightingConstants).
float ShadowDistanceInUse();
// The 4 floats the LOD cave multiplies distances by (16-byte aligned; 1.0 = the game's LODs).
const float* LodScaleConstant();
void EnableLod(bool cpu, bool gpu);
// After the Enable* calls: which switches work.
void LogAvailability();
// Turns off, in `l`, the switches that cannot apply in this session (for the experiment A/B's variant list).
// Render thread (it reads the engine's current recording flags and GPU vendor).
void DropUnavailable(LiveSettings& l);
// 0.11.0 FullPrepass: the device's DXGI vendor id as the engine wrote it (the engine's value while the mod hides it;
// 0 = no device yet or n/a).
uint32_t GameVendorId();
// Render thread: the instance LOD buffer was mapped at `data` / is about to be unmapped.
void InstanceLodMapped(void* buffer, void* data);
void InstanceLodUnmapping(void* buffer);

}  // namespace opwsu::experiments
