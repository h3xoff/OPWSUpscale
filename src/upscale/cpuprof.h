#pragma once
// Phase 7a: where the CPU time of a frame goes. Each thread of interest has a timeline of stamps taken at hooks or
// call probes; the time between two consecutive stamps belongs to the segment that starts at the first one, and is
// measured twice: wall time (QPC) and the thread's own CPU time (QueryThreadCycleTime). A segment whose CPU time is
// close to its wall time is running (work, or spinning); wall minus CPU is time the thread was not running (asleep
// on a wait, or preempted).
//
// Also: how often the game's SwitchToThread loops yield, and which thread does it.
#include <cstdint>
#include <string>
#include <vector>

namespace opwsu::cpuprof {

enum Line : int { kMain, kRender, kLineCount };

// Stamps, in the order a frame of each line passes them. The segment that starts at a stamp is named after it.
enum Stamp : int {
    // render thread: scene task (queued at the main frame start), then the Present task (queued after the game update)
    kRSceneStart,     // at the dynamic-resolution controller (included) -> recording the 3D scene and the 2D layers
    kRSceneEnd,       // scene task returned -> asleep until the main thread queues the Present task
    kRPresentTask,    // Present task start (0x51D75B) -> its head, up to the wait
    kRWaitStart,      // waiting for the RHI Thread (previous frame's command list)
    kRWaitEnd,        // -> engine pre-Present (swap chain prep)
    kRPrePresentEnd,  // -> the mod's per-frame work (OnFrame)
    kROnFrameEnd,     // -> IDXGISwapChain::Present (through OptiScaler and the driver)
    kRReadbackStart,  // -> the engine's GPU-timer readback (GetData; SwitchToThread while the ring is full)
    kRReadbackEnd,    // -> end of the Present task head (events, frame counters)
    kRQueueWait,      // -> the GPU queue's pacing wait before the submit (0.10.0; ~0 when it does not wait)
    kRSubmitStart,    // -> handing the command list to the RHI Thread
    kRSubmitEnd,      // -> between frames (Present task tail, task wait; frame boundary of the render line)
    // main thread (game loop)
    kMFrameStart,     // frame start -> views / scene preparation (frame boundary of the main line)
    kMUpdateStart,    // -> game update (FUN_14051F230: gameplay, animation, physics, camera)
    kMUpdateEnd,      // -> post-update (queues the Present task)
    kMWaitStart,      // -> waiting for the render thread's scene task
    kMLimiterStart,   // -> frame limiter (OPWSFix) and the rest of the loop
    kStampCount
};

enum Yield : int { kYieldReadback, kYieldAsset, kYieldAddon, kYieldCount };
const char* YieldName(int y);

// Calibrates the cycle clock against QPC (spins ~60 ms: call from the log thread, once).
void Calibrate();
bool Calibrated();
uint64_t ThreadCycles();        // QueryThreadCycleTime of the calling thread
double CyclesToMs(uint64_t c);  // 0 until calibrated

Line LineOf(Stamp s);
// A stamp on its line from the calling thread. The first thread that stamps a line at the line's frame boundary owns
// it; stamps from other threads are ignored.
void At(Stamp s);
unsigned long LineOwner(Line line);  // thread id (0 = none yet)
void CountYield(Yield y);
unsigned long YieldThread(Yield y);  // the last thread that yielded there (0 = none)

struct Segment {
    std::string name;
    double wallMs = 0, cpuMs = 0;  // per frame of its line
};
struct Report {
    double seconds = 0;  // span since the previous Take
    uint64_t frames[kLineCount] = {};
    double frameWallMs[kLineCount] = {}, frameCpuMs[kLineCount] = {};
    std::vector<Segment> render, main;
    double yieldsPerSec[kYieldCount] = {};
};
// The window since the previous call (the first call only starts the window).
Report Take();

}  // namespace opwsu::cpuprof
