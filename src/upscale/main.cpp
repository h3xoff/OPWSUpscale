// OPWSUpscale.asi - an upscaler for ONE PIECE WORLD SEEKER through OptiScaler (a separate mod from OPWSFix): the
// upscaler selected in OptiScaler (DLSS, FSR 3.1, FSR 4, XeSS...) as the anti-aliasing or with upscaling modes, the GPU
// queue (no GPU idle time between frames) and CPU savings. Optional developer diagnostics: performance log, GPU pass
// timers, A/B tests and the in-game check of the upscaler inputs.
// Loaded by Ultimate ASI Loader; patches only the running process, never the exe.
#include <windows.h>

#include <string>
#include <vector>

#include "cpuprof.h"
#include "cpusave.h"
#include "config.h"
#include "enginestats.h"
#include "envpass.h"
#include "expab.h"
#include "frame.h"
#include "upscaler.h"
#include "gpuqueue.h"
#include "hudraster.h"
#include "log.h"
#include "passtimers.h"
#include "pe_image.h"
#include "perfstats.h"
#include "pinned.h"
#include "sigcache.h"
#include "threadstats.h"
#include "version.h"
#include "win.h"

namespace {

constexpr const char* kVersion = OPWSU_VERSION_STR;
constexpr double kShowThreadPct = 3.0;
constexpr size_t kMaxThreadsShown = 8;

opwsu::Config g_cfg;
DWORD g_mainTid = 0;
std::wstring g_iniPath;

// Millions, for the pipeline statistics.
std::string Mega(double v) {
    char b[24];
    std::snprintf(b, sizeof(b), v >= 1e5 ? "%.2fM" : "%.0fk", v >= 1e5 ? v / 1e6 : v / 1e3);
    return b;
}

// " (F2 toggles)" after a feature's name in the log block; nothing when its key is none.
std::string KeyNote(uint32_t vk, const char* action) {
    return vk ? " (" + opwsu::KeyName(vk) + " " + action + ")" : std::string();
}
std::string TogglesNote(uint32_t vk) { return KeyNote(vk, "toggles"); }

// Phase 6a: the segments inside each pass (GPU ms per frame; "(N%)" = ran in N% of the frames), then their pipeline
// statistics when on (primitives submitted / in view, pixel and compute shader invocations per frame).
void LogDetail(const opwsu::passtimers::Report& t) {
    if (t.detail.size() <= static_cast<size_t>(opwsu::passtimers::kListEnd)) return;  // no detail markers installed
    for (int pass = 1; pass < opwsu::passtimers::kMarkCount; ++pass) {
        std::string line, stats;
        int items = 0;
        for (const auto& d : t.detail) {
            if (d.pass != pass) continue;
            char item[96];
            if (d.ranPct < 95.0)
                std::snprintf(item, sizeof(item), "%s%s %.2f (%.0f%%)", items ? " | " : "", d.name.c_str(), d.ms,
                              d.ranPct);
            else
                std::snprintf(item, sizeof(item), "%s%s %.2f", items ? " | " : "", d.name.c_str(), d.ms);
            line += item;
            if (d.stats) {
                char st[160];
                std::snprintf(st, sizeof(st), "%s%s: tris %s/%s px %s cs %s", items ? " | " : "", d.name.c_str(),
                              Mega(d.iaPrims).c_str(), Mega(d.cPrims).c_str(), Mega(d.psInv).c_str(),
                              Mega(d.csInv).c_str());
                stats += st;
            }
            ++items;
        }
        if (items < 2) continue;
        OPWS_LOG("    %s %.2f = %s", opwsu::passtimers::PassName(pass), t.passMs[pass], line.c_str());
        if (!stats.empty()) OPWS_LOG("      stats (tris submitted/in view, pixels, compute): %s", stats.c_str());
    }
}

// 0.10.0: the GPU's gap between command lists, then what the GPU queue did.
void LogGpuQueue(const opwsu::gpuqueue::Stats& q, double avgFrameMs) {
    using opwsu::gpuqueue::Mode;
    if (!q.available) return;
    if (q.measure && q.gaps)
        OPWS_LOG("  GPU gap between frames (ms, %llu frames; GPU time from the end of one command list to the start of "
                 "the next, Present included): avg %.2f | p50 %.2f | p95 %.2f | max %.2f | %.1f%% of the frame outside "
                 "the command lists%s",
                 static_cast<unsigned long long>(q.gaps), q.gapAvgMs, q.gapP50Ms, q.gapP95Ms, q.gapMaxMs,
                 avgFrameMs > 0 ? 100.0 * q.gapAvgMs / avgFrameMs : 0.0,
                 q.gapInvalid ? (" | " + std::to_string(q.gapInvalid) + " not measured (GPU clock change)").c_str() : "");
    if (!q.gateOn) return;  // unavailable: logged at startup
    const std::string key = opwsu::KeyName(q.toggleKey);
    char status[96];
    if (q.faulted)
        std::snprintf(status, sizeof(status), "OFF after a failure (the game's own path)");
    else if (!q.active)
        std::snprintf(status, sizeof(status), "waiting for the D3D11 device");
    else if (q.bypass)
        std::snprintf(status, sizeof(status), "OFF with %s (the game's pacing: waits for the frame just presented)",
                      key.c_str());
    else if (q.mode == Mode::Off)
        std::snprintf(status, sizeof(status), "OFF (Mode=0: the game's %s)", q.engaged ? "pacing" : "own path");
    else if (q.mode == Mode::EarlyRelease)
        std::snprintf(status, sizeof(status), "mode 1 early release %s the TAA/upscaler",
                      q.releaseAt ? "before" : "after");
    else
        std::snprintf(status, sizeof(status), "mode 2 no wait, max frame latency %u", q.frameLatency);
    const double n = q.frames ? static_cast<double>(q.frames) : 1.0;
    std::string text = status;
    char b[256];
    if (q.mode == Mode::EarlyRelease) {
        char runway[48] = "unknown";
        if (q.runwayMs >= 0) std::snprintf(runway, sizeof(runway), "%.2f ms", q.runwayMs);
        std::snprintf(b, sizeof(b), " | released at the marker in %.0f%% of frames, at the list end in %.0f%% (GPU "
                      "work after the marker, worst recent: %s; limit MaxRunwayMs %.2f)",
                      100.0 * q.atMarker / n, 100.0 * q.atListEnd / n, runway, q.maxRunwayMs);
        text += b;
    }
    if (q.engaged) {
        std::snprintf(b, sizeof(b), " | pacing %.2f waits/frame, %.2f ms/frame (%.2f asleep), %llu timeouts",
                      q.waits / n, q.waitMs / n, q.sleptMs / n, static_cast<unsigned long long>(q.timeouts));
        text += b;
        const double g = q.gateCalls ? static_cast<double>(q.gateCalls) : 1.0;
        std::snprintf(b, sizeof(b), " | engine GPU timers: lag %.2f (%d-%d), %.2f reads/frame, %.2f skips/frame, %llu "
                      "dropped",
                      q.lagAvg, q.lagMin, q.lagMax, q.reads / g, q.skips / g, static_cast<unsigned long long>(q.dropped));
        text += b;
    }
    if (q.errors || q.unexpected) {
        std::snprintf(b, sizeof(b), " | %llu GetData errors, %llu unexpected readback slots",
                      static_cast<unsigned long long>(q.errors), static_cast<unsigned long long>(q.unexpected));
        text += b;
    }
    OPWS_LOG("  GPU queue%s: %s", TogglesNote(q.toggleKey).c_str(), text.c_str());
}

// Phase 7a: wall vs CPU time per segment of a thread's frame ("CPU/wall" ms per frame).
void LogCpuTimeline(const opwsu::cpuprof::Report& r) {
    const auto line = [](const char* what, const std::vector<opwsu::cpuprof::Segment>& segs, double cpu, double wall,
                         uint64_t frames) {
        if (!frames) return;
        std::string text;
        for (const auto& s : segs) {
            if (s.wallMs < 0.005) continue;
            char item[96];
            std::snprintf(item, sizeof(item), "%s%s %.2f/%.2f", text.empty() ? "" : " | ", s.name.c_str(), s.cpuMs,
                          s.wallMs);
            text += item;
        }
        OPWS_LOG("  %s CPU/wall per frame (ms; CPU close to wall = running, wall minus CPU = not running: asleep or "
                 "preempted): %s | total %.2f/%.2f",
                 what, text.c_str(), cpu, wall);
    };
    line("render thread", r.render, r.frameCpuMs[opwsu::cpuprof::kRender], r.frameWallMs[opwsu::cpuprof::kRender],
         r.frames[opwsu::cpuprof::kRender]);
    line("main thread", r.main, r.frameCpuMs[opwsu::cpuprof::kMain], r.frameWallMs[opwsu::cpuprof::kMain],
         r.frames[opwsu::cpuprof::kMain]);
    std::string y;
    for (int i = 0; i < opwsu::cpuprof::kYieldCount; ++i) {
        char item[64];
        std::snprintf(item, sizeof(item), "%s%s %.0f", i ? " | " : "", opwsu::cpuprof::YieldName(i), r.yieldsPerSec[i]);
        y += item;
    }
    OPWS_LOG("  yield loops (SwitchToThread loop passes per second): %s", y.c_str());
}

void LogWindow(opwsu::ThreadSampler& threads) {
    // the CPU timeline window is taken even when no frame was presented, so it never spans two log windows
    opwsu::cpuprof::Report cpuTimeline;
    if (g_cfg.cpuDetail) cpuTimeline = opwsu::cpuprof::Take();
    const auto cpuSave = opwsu::cpusave::Take();  // same: a window without frames drops its counts
    const auto gpuQueue = opwsu::gpuqueue::Take();
    threads.SetRole(opwsu::cpuprof::YieldThread(opwsu::cpuprof::kYieldAsset), "Asset Manager");
    threads.SetRole(opwsu::cpuprof::YieldThread(opwsu::cpuprof::kYieldAddon), "Addon Manager");
    if (const unsigned long t = opwsu::cpuprof::LineOwner(opwsu::cpuprof::kMain))
        threads.SetRole(t, "main (game loop)");
    else
        threads.SetRole(g_mainTid, "main");
    threads.SetRole(opwsu::frame::RenderThreadId(), "render");
    threads.SetRole(opwsu::frame::RhiThreadId(), "RHI");
    const auto loads = threads.Sample(GetCurrentThreadId());
    const auto w = opwsu::frame::TakeWindow();
    const auto& p = w.perf;
    if (!p.frames()) return;

    char scale[32];
    if (p.maxScale() - p.minScale() < 0.005f)
        std::snprintf(scale, sizeof(scale), "%.2f", p.minScale());
    else
        std::snprintf(scale, sizeof(scale), "%.2f-%.2f", p.minScale(), p.maxScale());
    char timing[96] = "render thread: wait/Present n/a";
    if (w.timersOn)
        std::snprintf(timing, sizeof(timing), "render thread: wait for RHI %.2f ms, Present %.2f ms", p.avgWaitMs(),
                      p.avgPresentMs());
    OPWS_LOG("perf%s: %.1f FPS (avg %.2f ms, worst %.1f ms) | %s | RHI playback %.2f ms | engine GPU %.2f-%.2f ms | "
             "scale %s (now %ux%u of %ux%u) | dynamic resolution %s | engine FPS target %d",
             w.abActive ? " [A/B running]" : "", p.fps(), p.avgFrameMs(), p.worstFrameMs(), timing, p.avgRhiMs(), p.avgGpuMinMs(), p.avgGpuMaxMs(), scale, w.renderW, w.renderH, w.fullW, w.fullH, w.dynresOn ? "ON" : "off",
             w.targetFps);

    std::string text;
    for (size_t i = 0; i < loads.size() && i < kMaxThreadsShown && loads[i].corePct >= kShowThreadPct; ++i) {
        char item[160];
        std::snprintf(item, sizeof(item), "%s%s %.0f%% (%.2f ms/frame)", i ? " | " : "", loads[i].label.c_str(),
                      loads[i].corePct, loads[i].corePct / 100.0 * p.avgFrameMs());
        text += item;
    }
    if (!text.empty())
        OPWS_LOG("  threads (%% of one core; %s %.0f%%): %s",
                 opwsu::cpuprof::Calibrated() ? "whole process" : "sum of threads", threads.TotalPct(), text.c_str());

    if (g_cfg.upscalerEnabled) {
        const auto f = opwsu::upscaler::TakeStats();
        // a seed runs on the first TAA frame after the upscaler goes off: show it in the off lines too
        char seeds[48] = "";
        if (f.inPlaceAvailable && f.seeds)
            std::snprintf(seeds, sizeof(seeds), " (%llu history seeds)", static_cast<unsigned long long>(f.seeds));
        if (!f.available)
            OPWS_LOG("  Upscaler: not available (see the Upscaler lines above)");
        else if (f.halted)
            OPWS_LOG("  Upscaler: halted after an error - the game's TAA%s%s",
                     KeyNote(g_cfg.upscalerToggleKey, "tries again").c_str(), seeds);
        else if (!f.on)
            OPWS_LOG("  Upscaler: off - the game's TAA%s%s", KeyNote(g_cfg.upscalerToggleKey, "turns it on").c_str(),
                     seeds);
        else {
            char gpu[32] = "n/a";
            if (f.gpuSamples) std::snprintf(gpu, sizeof(gpu), "%.2f ms", f.gpuMs);
            char inPlace[96] = "";
            if (f.inPlaceAvailable)
                std::snprintf(inPlace, sizeof(inPlace), " (%llu in place, %llu copied, %llu history seeds)",
                              static_cast<unsigned long long>(f.inPlace), static_cast<unsigned long long>(f.copied),
                              static_cast<unsigned long long>(f.seeds));
            OPWS_LOG("  Upscaler: ON, %s %ux%u -> %ux%u, %llu frames%s, %llu left to the TAA%s%s | "
                     "upscaler pass GPU %s",
                     opwsu::UpscalerModeName(f.mode), f.renderW, f.renderH, f.outW, f.outH,
                     static_cast<unsigned long long>(f.frames), inPlace, static_cast<unsigned long long>(f.skipped),
                     f.skipped ? " - last reason: " : "", f.skipped ? opwsu::UpscalerSkipName(f.lastSkip) : "", gpu);
        }
    }

    if (g_cfg.passTimers) {
        const auto t = opwsu::passtimers::TakeReport();
        if (t.frames) {
            std::string passes, cpu, rhiCpu;
            for (int k = 1; k < opwsu::passtimers::kMarkCount; ++k) {
                char item[48];
                std::snprintf(item, sizeof(item), "%s%s %.2f", k > 1 ? " | " : "", opwsu::passtimers::PassName(k),
                              t.passMs[k]);
                passes += item;
                std::snprintf(item, sizeof(item), "%s%s %.2f", k > 1 ? " | " : "", opwsu::passtimers::PassName(k),
                              t.cpuMs[k]);
                cpu += item;
                std::snprintf(item, sizeof(item), "%s%s %.2f", k > 1 ? " | " : "", opwsu::passtimers::PassName(k),
                              t.rhiCpuMs[k]);
                rhiCpu += item;
            }
            OPWS_LOG("  GPU per pass (ms, %llu frames): %s | scene->list end %.2f",
                     static_cast<unsigned long long>(t.frames), passes.c_str(), t.totalMs);
            OPWS_LOG("  RHI wall per pass (ms, submitting the same passes): %s", cpu.c_str());
            if (g_cfg.cpuDetail && opwsu::cpuprof::Calibrated())
                OPWS_LOG("  RHI CPU per pass (ms the RHI Thread was running; wall minus this = not running: waiting, "
                         "e.g. on the driver thread, or preempted): %s",
                         rhiCpu.c_str());
            LogDetail(t);
        }
    }
    LogGpuQueue(gpuQueue, p.avgFrameMs());

    if (g_cfg.cpuDetail) LogCpuTimeline(cpuTimeline);
    if (const auto& c = cpuSave; c.seconds > 0 && (c.gpuWaitAvailable || c.assetAvailable)) {
        const double frames = static_cast<double>(p.frames());
        std::string gpu = c.gpuWaitAvailable ? "OFF (the game's spin)" : "unavailable";
        if (c.gpuWaitOn) {
            char b[220];
            std::snprintf(b, sizeof(b), "ON: %.2f waits/frame, %.2f ms/frame waiting, %.2f ms of it asleep, "
                          "%llu safety re-flushes (%llu found the result)",
                          c.waits / frames, c.waitMs / frames, c.sleptMs / frames,
                          static_cast<unsigned long long>(c.reflushes), static_cast<unsigned long long>(c.reflushHits));
            gpu = b;
        }
        char asset[96] = "unavailable";
        if (c.assetAvailable)
            std::snprintf(asset, sizeof(asset), "%s: %.0f sleeps/s of %.0f calls/s", c.assetSleepOn ? "ON" : "OFF",
                          c.assetSleeps / c.seconds, c.assetYields / c.seconds);
        if (c.gpuWaitOn && gpuQueue.engaged)
            gpu += " (GPU queue on: the engine reads finished timers only; the frame's wait is in the GPU queue line)";
        OPWS_LOG("  CPU savings%s: GPU-timer wait %s | Asset Manager yield sleep %s",
                 TogglesNote(g_cfg.cpuToggleKey).c_str(), gpu.c_str(), asset);
    }

    if (g_cfg.engineStats) {
        const auto e = opwsu::enginestats::Take();
        if (e.frames) {
            OPWS_LOG("  engine objects per frame: %s", e.counters.c_str());
            OPWS_LOG("  engine state: %s", e.state.c_str());
        }
    }
    for (const auto& line : opwsu::envpass::Take().lines) OPWS_LOG("  %s", line.c_str());  // 0.11.0 GeometryStats

    opwsu::ThreadLoad busiest;
    if (!loads.empty()) busiest = {loads[0].label, loads[0].corePct};
    std::optional<opwsu::FrameTimings> timings;
    if (w.timersOn) timings = opwsu::FrameTimings{p.avgWaitMs(), p.avgPresentMs()};
    const auto b = opwsu::Diagnose(p.fps(), p.avgFrameMs(), timings, w.targetFps,
                                   loads.empty() ? nullptr : &busiest);
    if (b == opwsu::Bound::CpuThread)
        OPWS_LOG("  -> %s ('%s' at %.0f%%)", opwsu::BoundName(b), busiest.label.c_str(), busiest.corePct);
    else if (!w.abActive)
        OPWS_LOG("  -> %s", opwsu::BoundName(b));
}

// The live settings: the ini is read again once a change has settled (ReloadGate), changes logged.
opwsu::ReloadGate g_reload;

void ReloadLive(opwsu::LiveSettings& cur) {
    if (!g_reload.Poll(opwsu::StampOf(g_iniPath))) return;
    std::string text;
    if (!opwsu::ReadIniFile(g_iniPath, &text)) return;  // gone again: keep the settings in use
    std::vector<std::string> warnings;
    const opwsu::LiveSettings n = opwsu::ParseLiveSettings(text, &warnings);
    for (const auto& w : warnings) OPWS_LOG("WARNING %s", w.c_str());
    if (n == cur) return;
    cur = n;
    opwsu::frame::SetLive(n);
    OPWS_LOG("ini reloaded: SkipGameTaa=%d InPlaceOutput=%d OutlineFix=%d OutlineThinning=%.2f MipBias=%d MipBiasOffset=%.2f "
             "PipelineStats=%d GeometryStats=%d QuietGpuWait=%d AssetYieldSleep=%d%s | GpuQueue Mode=%d MaxFrameLatency=%d ReleaseAt=%d "
             "MaxRunwayMs=%.2f | HUD Position=%s Scale=%d Toasts=%d ToastSeconds=%.1f | experiments: %s%s",
             n.skipGameTaa, n.upscalerInPlace, n.outlineFix, n.outlineThinning, n.mipBias, n.mipBiasOffset, n.pipelineStats,
             n.geometryStats,
             n.quietGpuWait, n.assetYieldSleep,
             opwsu::frame::CpuSavingsBypassed() ? (" (ignored: [CPU] off with " + opwsu::KeyName(g_cfg.cpuToggleKey) + ")").c_str() : "",
             n.gqMode, n.gqMaxFrameLatency, n.gqReleaseAt, n.gqMaxRunwayMs,
             opwsu::hud::CornerName(static_cast<opwsu::hud::Corner>(n.hudPosition)), n.hudScale, n.hudToasts,
             n.hudToastSec, opwsu::DescribeExperiments(n).c_str(),
             opwsu::frame::ExperimentsBypassed() ? " (ignored: switched off with the off/on key)" : "");
}

// Phase 6a.1: what each [Experiments] switch saves, against the game's values measured right before and after it.
void LogExperimentAB(const opwsu::ExperimentAB::Finished& f) {
    const auto lines = opwsu::SummarizeExperimentAB(f, opwsu::passtimers::LabelNames());
    uint64_t frames = 0;
    for (const uint64_t n : f.frames) frames += n;
    OPWS_LOG("experiment A/B result (%d cycles, %llu measured frames; each switch vs the game's values next to it):",
             f.cycles, static_cast<unsigned long long>(frames));
    if (lines.empty()) OPWS_LOG("  no complete pair measured (window too short or no frames)");
    if (f.maxScale - f.minScale > 0.005f)
        OPWS_LOG("  note: the render scale moved %.2f-%.2f during the run (the game's dynamic resolution, no upscaler "
                 "mode forcing it): a switch's saving can be spent on a higher scale instead of FPS",
                 f.minScale, f.maxScale);
    for (const auto& l : lines) {
        std::string gpuText = "GPU n/a";
        if (l.gpu) {
            char b[64];
            std::snprintf(b, sizeof(b), "GPU %.2f -> %.2f ms (%+.2f)", l.baseGpuMs, l.baseGpuMs + l.gpuDeltaMs,
                          l.gpuDeltaMs);
            gpuText = b;
            for (size_t i = 0; i < l.changes.size(); ++i) {
                std::snprintf(b, sizeof(b), "%s%s %+.2f", i ? ", " : ": ", l.changes[i].first.c_str(),
                              l.changes[i].second);
                gpuText += b;
            }
        }
        OPWS_LOG("  %-24s %.1f -> %.1f FPS (%+.1f%%) | %s", l.name.c_str(), l.baseFps, l.fps, l.gainPct,
                 gpuText.c_str());
    }
}

DWORD WINAPI LogThread(LPVOID) {
    opwsu::ThreadSampler threads;
    if (g_cfg.perfLog) {
        if (g_cfg.cpuDetail) {
            opwsu::cpuprof::Calibrate();  // thread CPU in cycles (exact), for the thread loads and the timelines
            const double msPerMega = opwsu::cpuprof::CyclesToMs(1000000);
            OPWS_LOG("CPU time clock: %.0f cycles per microsecond", msPerMega > 0 ? 1000.0 / msPerMega : 0.0);
            opwsu::cpuprof::Take();  // start the first window here (drops what was counted during startup)
        }
        threads.Sample(GetCurrentThreadId());  // prime
    }
    opwsu::LiveSettings live = g_cfg.live;
    for (int sec = 1;; ++sec) {
        Sleep(1000);
        ReloadLive(live);  // applied 1-2 s after the file was saved
        if (sec % g_cfg.logIntervalSec) continue;
        if (g_cfg.perfLog) LogWindow(threads);
        if (auto r = opwsu::frame::TakeAbResult())
            OPWS_LOG("scale A/B result (%d cycles): scale 1.00 -> %.1f FPS (%llu frames), scale %.2f -> %.1f FPS "
                     "(%llu frames), %+.0f%% => %s",
                     r->cycles, r->nativeFps, static_cast<unsigned long long>(r->nativeFrames), r->testScale,
                     r->testFps, static_cast<unsigned long long>(r->testFrames), r->gainPct,
                     opwsu::AbVerdictText(r->verdict));
        if (auto e = opwsu::frame::TakeExpAbResult()) LogExperimentAB(*e);
    }
}

void Startup(HMODULE self) {
    g_mainTid = GetCurrentThreadId();
    const std::wstring dir = opws::ModuleDir(self);
    opws::log::Open(dir + L"OPWSUpscale.log");
    g_iniPath = dir + L"OPWSUpscale.ini";
    g_reload.Reset(opwsu::StampOf(g_iniPath));  // before the read: a change made meanwhile is seen at the next poll
    opwsu::IniReport report;
    g_cfg = opwsu::LoadConfig(g_iniPath, &report);
    char perfLog[24] = "off";
    if (g_cfg.perfLog) std::snprintf(perfLog, sizeof(perfLog), "every %d s", g_cfg.logIntervalSec);
    OPWS_LOG("OPWSUpscale %s | upscaler %s (start %s, toggle key %s, mode %s, mode key %s, sharpness %.2f) | "
             "HUD key %s | perf log %s | main thread id %lu",
             kVersion, g_cfg.upscalerEnabled ? "enabled" : "disabled", g_cfg.upscalerStartOn ? "on" : "off",
             opwsu::KeyName(g_cfg.upscalerToggleKey).c_str(),
             opwsu::UpscalerModeName(static_cast<opwsu::UpscalerMode>(g_cfg.upscalerMode)),
             opwsu::KeyName(g_cfg.upscalerModeKey).c_str(), g_cfg.upscalerSharpness,
             opwsu::KeyName(g_cfg.hudShowKey).c_str(), perfLog, g_mainTid);
    if (g_cfg.abKey || g_cfg.validateKey)
        OPWS_LOG("  developer keys: scale A/B %s (scale %.2f, %d x %d s), validation %s (%d pairs)",
                 opwsu::KeyName(g_cfg.abKey).c_str(), g_cfg.abScale, g_cfg.abCycles, g_cfg.abWindowSec,
                 opwsu::KeyName(g_cfg.validateKey).c_str(), g_cfg.validatePairs);
    if (!report.found)
        OPWS_LOG("WARNING OPWSUpscale.ini not found next to OPWSUpscale.asi - every setting is its built-in default "
                 "(run install.cmd again, or copy the OPWSUpscale.ini of the release package next to OPWSUpscale.asi, "
                 "to change them)");
    for (const auto& w : report.warnings) OPWS_LOG("WARNING %s", w.c_str());

    auto img = opws::DescribeImage(reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)));
    if (!img) {
        OPWS_LOG("cannot parse main module headers - nothing applied");
        return;
    }
    if (img->timeDateStamp != opwsu::pinned::kBuildTimestamp)  // OPWS.exe of Steam build 4402468
        OPWS_LOG("PE timestamp %#x is not the supported build (%#x): features apply only if their signatures match",
                 img->timeDateStamp, opwsu::pinned::kBuildTimestamp);
    const auto sigs = opwsu::sigcache::ResolveAll(*img);  // once: the hooks read the results
    OPWS_LOG("signatures: %zu/%zu resolved", sigs.resolved, sigs.total);

    if (!opwsu::frame::Install(*img, g_cfg, self, dir)) return;
    if (HANDLE t = CreateThread(nullptr, 0, LogThread, nullptr, 0, nullptr)) CloseHandle(t);
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        Startup(module);
    }
    return TRUE;
}
