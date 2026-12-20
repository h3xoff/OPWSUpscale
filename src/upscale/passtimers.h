#pragma once
// Phase 5/6a: GPU time of the engine's passes. Marker nodes appended to the main command list at hooked record points
// end a D3D11 timestamp query when the RHI Thread executes them; the list's last node (SetEvent) ends the final one.
// Each frame takes one slot of a ring (queries + disjoint), read back before Present without flushing.
//
// Every marker starts a segment that runs until the next marker that ran, so a marker that did not run (a conditional
// pass) merges its time into the previous segment, nothing more. Segments carry a label (what starts there) and a
// coarse bucket: the 10 passes of the Phase 5 report (prepass .. UI), which keep their meaning whatever detail
// markers exist inside them.
//
// The RHI Thread's CPU clock is read at the same markers: how long it took to hand each segment to the driver. A
// segment whose GPU time is close to that CPU time is limited by command submission, not by the GPU. With pipeline
// statistics on (live setting), each segment also counts primitives and shader invocations.
#include <cstdint>
#include <string>
#include <vector>

#include "engine.h"
#include "expab.h"

namespace opwsu::passtimers {

// The Phase 5 marks: label ids 0..kListEnd. The segment that starts at mark k belongs to pass k+1.
enum Mark : int {
    kSceneStart,      // after the dynamic-resolution controller (scene recorder start)
    kPrepassEnd,      // after the last compute prepass
    kShadowEnd,       // before the G-buffer setup (shadow maps done)
    kGbufferEnd,      // after the G-buffer geometry
    kTaaStart,        // lighting, screen-space passes, CellLine outlines done
    kTaaEnd,          // the game's TAA pass
    kUpscalerEnd,     // the upscaler node (nothing when the upscaler is off)
    kPostEnd,         // exposure, bloom, tonemap
    kCompositeStart,  // screen filter and the rest of the scene
    kCompositeEnd,    // LDR -> main colour target
    kListEnd,         // 2D layers, UI, end of the list
    kMarkCount
};

constexpr int kMaxLabels = 96;

// Name of the coarse pass k (1..kMarkCount-1): prepass, shadows, gbuffer, lighting, TAA, upscaler, post, filter,
// composite, UI.
const char* PassName(int pass);

// Install time. Also used without the per-pass report: the GPU queue's early release needs TakeTailMs.
void Init(const EngineRefs& eng, bool enabled);
// Init ran with the engine data it needs (false again if the queries cannot be created).
bool Enabled();
// Detail label for the segment that starts at a probe, inside coarse pass `pass` (1..kMarkCount-1). `repeats` > 1
// registers that many consecutive labels "<name> 1".."<name> N" for a probe that runs in a loop (MarkRepeat).
// Returns the first id, or -1 (table full). Install time only.
int AddLabel(const char* name, int pass, int repeats = 1);

// Recording thread. Mark(kSceneStart) takes this frame's slot and fixes the recording thread; any other mark from
// another thread, before the scene start or after the scene closed, is ignored.
void Mark(int id);
// A probe in a loop: its n-th run in this scene marks first + min(n, repeats - 1).
void MarkRepeat(int first, int repeats);
// RHI Thread, in the list's last node.
void OnListEnd();
// Render thread before Present (RHI Thread idle): creates the queries once, reads finished slots.
void OnPrePresent();
// Render thread: the GPU ms from coarse mark `mark` (< kListEnd) to the list end in the newest frame read back where
// that mark ran (the GPU queue's runway after its release marker). False when no such frame was read since the
// previous call for the mark.
bool TakeTailMs(int mark, double* ms);
// Live: count primitives / invocations per segment from the next scene on (queries created on first use).
void SetPipelineStats(bool on);
// The RHI Thread's own CPU time per pass (QueryThreadCycleTime at each mark). Call before the first frame.
void SetCpuCycles(bool on);

// Experiment A/B (render thread): scenes started from now on are also summed per window `tag` (-1 = none).
void SetTag(int tag);
void ResetTags();
// Log thread: per-window GPU ms per frame of every label (index = label id), then the windows are cleared.
std::vector<ExpWindowGpu> TakeTags(int windows);
std::vector<std::string> LabelNames();  // index = label id (install time on, constant)
// 0.11.0 geometry statistics: the id of the label registered as `name` (-1 = none), and the label of a command-list
// node when it is one of this module's mark nodes (-1 = another node). Reads only the node's fn and the mod's own
// slot data; the caller guards the read of the node itself.
int FindLabel(const char* name);
int MarkLabelOf(const void* node);

struct Detail {
    std::string name;
    int pass = 0;            // coarse pass
    double ms = 0;           // GPU ms per frame (0 in frames where it did not run)
    double cpuMs = 0;        // RHI Thread wall ms per frame
    double ranPct = 0;       // % of the measured frames in which it ran
    bool stats = false;      // pipeline statistics below are valid
    double iaPrims = 0;      // primitives submitted, per frame
    double cPrims = 0;       // primitives out of the clipper (in the view), per frame
    double psInv = 0;        // pixel shader invocations, per frame
    double csInv = 0;        // compute shader invocations, per frame
};

struct Report {
    uint64_t frames = 0;                 // frames with a complete scene-start..list-end range
    double passMs[kMarkCount] = {};      // per coarse pass, ms per frame
    double cpuMs[kMarkCount] = {};       // RHI Thread wall time spent submitting the same pass
    double rhiCpuMs[kMarkCount] = {};    // ... of which the thread was running (CPU time)
    double totalMs = 0;                  // scene start -> list end
    std::vector<Detail> detail;          // every label that ran, in pipeline order
    bool stats = false;                  // the detail carries pipeline statistics
};
Report TakeReport();

}  // namespace opwsu::passtimers
