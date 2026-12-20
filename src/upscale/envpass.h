#pragma once
// 0.11.0: the G-buffer environment pass (call 0x1AEF2C -> FUN_1401B06B0, buckets 5 and 7) and the depth prepass
// (call 0x1AEEE0 -> FUN_1401B0150), wrapped on the render thread for two live experiments and a live diagnostic:
//   [Experiments] DirectDraw: around the call, the "an occlusion cull ran" byte (0x140A665E1) reads 0, so the item
//                 recorders take the engine's own no-cull branch (DrawIndexed); it is 1 again right after the call.
//   [Experiments] StateSort: before the call (array final, no job running), the flat b5 array is sorted inside each
//                 technique run (drawsort::SortWithinRuns). The engine rebuilds the array every scene.
//   [Diagnostics] GeometryStats: on 1 scene in 8, a census of the b5 items, a histogram of the commands recorded
//                 between the pass marks, and the prepass draws issued; once per session, the engine flags involved.
// Every engine read is guarded (__try / SafeCopy); nothing here runs on another thread than the scene recorder's.
#include <string>
#include <vector>

#include "cmdbuf.h"
#include "config.h"
#include "pe_image.h"

namespace opwsu::envpass {

// Install time, after the wrappers were (or were not) installed: resolves the engine data and the checks.
void Init(const opws::ImageInfo& img, bool envHooked, bool prepassHooked);
bool DirectDrawAvailable();
bool StateSortAvailable();
// Render thread (experiment A/B): the engine's multi-thread recording / GPU-cull path flags right now (true when unknown).
bool MultiThreadRecording();
bool GpuCullPath();

// Render thread, every scene start. `stats`: GeometryStats is on (and the perf log runs).
void SceneStart(bool stats);
// This scene is sampled and the prepass walk is possible.
bool PrepassSampled();
// After the prepass call: walks the nodes recorded from *link0 on (sampled scenes).
void AfterPrepass(void** link0);

// Around the environment pass call (render thread). The destructor gives DirectDraw's byte back.
class EnvScope {
public:
    EnvScope(CmdBuf* cb, const LiveSettings& live);
    ~EnvScope();
    EnvScope(const EnvScope&) = delete;
    EnvScope& operator=(const EnvScope&) = delete;
    // Right after the call, with the recorder's command list then (the walk needs the same list).
    void Done(CmdBuf* cbAfter);

private:
    CmdBuf* cb_ = nullptr;
    void** link0_ = nullptr;
    const void* argsBuffer_ = nullptr;
    long long costTicks_ = 0;
    bool walk_ = false;
};

struct Report {
    std::vector<std::string> lines;  // the "geometry, ..." lines (without the leading "  ")
};
// Log thread: the window's statistics, then cleared.
Report Take();

}  // namespace opwsu::envpass
