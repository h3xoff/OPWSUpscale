#pragma once
// Phase 2: in-game validation of the engine's motion-vector, jitter and depth conventions (the inputs the upscaler
// needs). Read-only: the image is not changed. On the validation key, for N pairs of consecutive frames:
//  * recording thread, right after the engine records its TAA pass: snapshot the camera state (view matrices,
//    jitter, sizes, flags) and append our own node to the command list that copies the depth target (whole) and a
//    centered crop of the velocity buffer and of the TAA's color input into staging textures. The node only copies:
//    it changes no bound state, so the recorder's state cache stays valid.
//  * render thread before Present (RHI Thread idle): map the copies (without stalling), extract the crop, queue it.
//  * analysis thread: reproject every 4th pixel with the snapshot and score the velocity encodings (reproject.h); on
//    static-camera pairs, measure the sub-pixel image shift between the two frames and compare it with the jitter
//    change. A summary states which conventions held and the resulting upscaler inputs.
#include <cstdint>

#include "engine.h"

namespace opwsu::validate {

// `eng` must outlive the process (static). The analysis thread starts with the first run.
void Init(const EngineRefs& eng, int pairsPerRun);
// Whether the Phase 2 globals resolved.
bool Available(const EngineRefs& eng);

// Recording thread, after the original TAA pass was recorded. recorderSlot = the call's RDX (pointer to the
// recorder pointer); color / velocity = the engine texture objects passed to the TAA (R8, current velocity).
void OnTaa(void* recorderSlot, void* colorTex, void* velocityTex, uint16_t resetsBefore);

// Render thread before Present (RHI Thread idle). frame = Present count; keyPressed = validation key edge.
void OnPrePresent(uint64_t frame, int64_t nowUs, bool keyPressed);
// A run is in progress (the HUD; reads only).
bool Running();

}  // namespace opwsu::validate
