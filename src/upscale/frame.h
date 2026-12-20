#pragma once
// Engine frame hooks, all rel32 redirections (or call probes) applied once at load, before the game's threads run.
// The three frame hooks:
//   frame.present_call : runs OnFrame() on the render thread right before IDXGISwapChain::Present. The engine has
//                        just waited for the RHI Thread to finish the frame's command list, so the D3D11 immediate
//                        context is idle here: hotkeys, frame statistics, upscaler feature creation, the GPU queue.
//   dynres.call        : after the game's dynamic-resolution controller: the scene start (upscaler mode or A/B scale).
//   frame.end_node_lea : wraps the command list's last node (SetEvent): the list end for the GPU timers.
// Install() adds the rest, each optional and checked before use: the RHI wait/submit timers, the TAA call (the
// upscaler, the validation and the GPU queue's release marker), the composite, CellLine and sampler-rebuild hooks
// (upscaling modes), the post-chain call (upscaler in-place output), the GPU pass points, the [Experiments] probes, the
// CPU savings, the GPU queue's readback gate and the CPU timeline probes.
#include <windows.h>

#include <optional>
#include <string>

#include "config.h"
#include "expab.h"
#include "pe_image.h"
#include "perfstats.h"

namespace opwsu::frame {

bool Install(const opws::ImageInfo& img, const Config& cfg, HMODULE self, const std::wstring& dataDir);

struct WindowReport {
    PerfWindow perf;
    int targetFps = 0;
    bool dynresOn = false;
    bool abActive = false;
    uint32_t fullW = 0, fullH = 0, renderW = 0, renderH = 0;
    bool timersOn = false;  // wait/Present measured (perf.avgWaitMs/avgPresentMs valid)
};
// Statistics since the previous call (called by the log thread).
WindowReport TakeWindow();
std::optional<AbResult> TakeAbResult();
// Experiment A/B (ExperimentABKey): the finished run, once (its GPU timings: passtimers::TakeTags).
std::optional<ExperimentAB::Finished> TakeExpAbResult();
// ExperimentToggleKey: the [Experiments] switches are off (the game's values) whatever the ini says.
bool ExperimentsBypassed();
bool CpuSavingsBypassed();  // [CPU] ToggleKey pressed: the game's own waits

// Settings re-read from the ini (log thread); the render thread picks them up at the next frame.
void SetLive(const LiveSettings& live);

DWORD RenderThreadId();
DWORD RhiThreadId();

}  // namespace opwsu::frame
