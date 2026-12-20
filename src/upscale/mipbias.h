#pragma once
// Phase 5: negative texture LOD bias for the 3D scene in upscaling modes. Materials bind their samplers through
// the engine's 27-slot sampler bank, reading the raw pointer at record time. While the scene is recorded (dynamic-
// resolution controller -> TAA call), the bank holds biased copies the mod created (GetDesc + MipLODBias); the
// engine's own pointers are written back before the TAA, so post-processing, the UI and the 2D/3D layers recorded
// after the scene keep bias 0. Replaced objects (an older bias, or the options menu rebuilding the bank) are released
// a few frames later, after every command list that may reference them has run.
#include <cstdint>

#include "engine.h"

namespace opwsu::mipbias {

void Init(const EngineRefs& eng);
bool Available();

// Recording thread at the scene start: installs the biased copies (bias in LOD levels; 0 = nothing).
void Open(float bias);
// Recording thread: the engine's samplers back (idempotent).
void Close();
// Around the engine's bank rebuild (options menu; any thread): the engine's pointers are restored first, the old
// samplers stay alive until the lists that may use them have executed.
void BeforeRebuild();
void AfterRebuild();
// Render thread before Present: releases what was retired 3 frames ago.
void OnPrePresent();

}  // namespace opwsu::mipbias
