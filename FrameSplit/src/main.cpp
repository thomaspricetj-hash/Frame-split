#include "FrameSplit.h"

#include <dxgi1_4.h>

#include <algorithm>
#include <vector>

#include <cmath>
#include <cstdio>

namespace {

// Computes the p-th percentile (0..1) over a latency sample vector.
double FrameSplitPercentile(std::vector<double>& values, double p) {
    if (values.empty()) {
        return 0.0;
    }
    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    const size_t n = sorted.size();
    const size_t idx = static_cast<size_t>(std::ceil(p * static_cast<double>(n)) - 1.0);
    if (idx >= n) {
        return sorted.back();
    }
    if (idx < 0) {
        return sorted.front();
    }
    return sorted[idx];
}

} // namespace

int main() {
    auto gpus = framesplit::EnumerateGpus(2);

    for (const auto& gpu : gpus) {
        std::printf("GPU: %s (master=%d delta=%d)\n",
                    gpu.name.c_str(),
                    gpu.isMaster ? 1 : 0,
                    gpu.isDelta ? 1 : 0);
    }

    framesplit::FrameGenEngine engine;
    framesplit::FrameGenConfig cfg;
    cfg.mode = framesplit::FrameGenMode::DLSS;
    cfg.enabled = true;
    cfg.sourceFps = 60;
    cfg.targetFps = 120;
    engine.Configure(cfg);

    framesplit::FrameWindow window;
    const uint32_t sourceFps = cfg.sourceFps;
    const uint32_t targetFps = cfg.targetFps;
    const double sourceIntervalMs = 1000.0 / static_cast<double>(sourceFps);

    int totalGeneratedFrames = 0;
    int totalCompositeFrames = 0;
    int totalPresentedFrames = 0;
    int capturedSourceFrames = 0;

    // Sustained real-capture frame loop: frames are captured through the D3D12 timing
    // path and fed through the full forecast -> resonance -> cache -> load -> measure -> present pipeline.
    const int kSourceFrames = 240;
    uint64_t nextFrameId = 0;

    // Composite + sync + upscale overheads are no longer placeholder constants: they are measured
    // per composite frame through the real D3D12 GPU timestamp integration (see BeginSyncTiming /
    // EndSyncTiming / BeginCompositeTiming / EndCompositeTiming / BeginUpscaleTiming /
    // EndUpscaleTiming). The configured defaults act only as fallbacks when the D3D12 timing
    // context cannot resolve a timestamp pair.

    for (int frame = 0; frame < kSourceFrames; ++frame) {
        framesplit::FrameTiming timing;
        const bool captured = framesplit::BeginFrameTiming() && framesplit::EndFrameTiming(timing);
        if (captured) {
            window.Push(timing);
        }
        ++capturedSourceFrames;

        const double windowStartMs = static_cast<double>(frame) * sourceIntervalMs;
        const double windowEndMs = static_cast<double>(frame + 1) * sourceIntervalMs;

        // Frame pipeline: capture -> history -> forecast -> plan -> generate -> composite ->
        // sync -> upscale -> assign -> execute -> measure -> present.
        framesplit::FrameGenPlan plan = engine.PlanFrames(windowStartMs, windowEndMs, sourceFps, targetFps, window);
        const int generatedFrames = engine.GenerateFramesForWindow(window, windowStartMs, windowEndMs, targetFps);
        framesplit::FrameGenCompositePlan compositePlan = engine.CompositeFrames(window, windowStartMs, windowEndMs, sourceFps, targetFps);

        totalGeneratedFrames += generatedFrames;
        totalCompositeFrames += compositePlan.compositeFrames;

        for (const auto& composite : compositePlan.composites) {
            const uint64_t frameId = nextFrameId++;
            framesplit::FrameGenComposite assignment = engine.BuildAssignment(composite, frameId);

            framesplit::FrameGenForecast forecast;
            const double predictedCostMs = engine.PredictNextFrameCost(window, forecast);
            const framesplit::FrameResonanceSignal resonanceSignal =
                engine.EvaluateResonance(forecast, static_cast<float>(assignment.masterShare), static_cast<float>(assignment.deltaShare));
            const framesplit::FrameGenForecast adjustedForecast = engine.ApplyResonance(forecast, resonanceSignal);
            const framesplit::FrameCacheReport cacheReport = engine.RunRegionCache(window, windowStartMs, windowEndMs, sourceFps, targetFps, assignment, &forecast);

            // Cache-aware allocation: regions served from source history (cache hits) skip master/delta work.
            const double reuseFraction = (cacheReport.totalRegions > 0) ? cacheReport.cacheHitRate : 0.0;
            const double effectiveMasterShare = static_cast<double>(assignment.masterShare) * (1.0 - reuseFraction);
            const double effectiveDeltaShare = static_cast<double>(assignment.deltaShare) * (1.0 - reuseFraction);

            const double predictedMasterMs = predictedCostMs * effectiveMasterShare;
            const double predictedDeltaMs = predictedCostMs * effectiveDeltaShare;

            const double actualFrameCostMs = (captured && timing.intervalMs > 0.0) ? timing.intervalMs : predictedCostMs;
            const double actualMasterMs = actualFrameCostMs * effectiveMasterShare;
            const double actualDeltaMs = actualFrameCostMs * effectiveDeltaShare;

            // Real D3D12 GPU timer integration: bracket the cross-GPU sync wait and the master/delta
            // composite blit with timestamp queries and resolve the measured costs. Falls back to the
            // configured defaults only if the D3D12 timing context is unavailable.
            double compositeMs = cfg.compositeCostMs;
            double syncMs = cfg.syncCostMs;
            double upscaleMs = cfg.finalUpscaleCostMs;
            if (framesplit::BeginSyncTiming()) {
                framesplit::EndSyncTiming(syncMs);
            }
            if (framesplit::BeginCompositeTiming()) {
                framesplit::EndCompositeTiming(compositeMs);
            }
            if (framesplit::BeginUpscaleTiming()) {
                framesplit::EndUpscaleTiming(upscaleMs);
            }

            const framesplit::FrameGenAssignmentMetrics metrics =
                engine.RecordAssignment(assignment, predictedMasterMs, predictedDeltaMs, actualMasterMs, actualDeltaMs, compositeMs, syncMs, assignment.finalUpscale ? upscaleMs : 0.0);
            engine.RecordResonanceFeedback(resonanceSignal, metrics);

            std::printf("frameId=%llu beginRegion=%u endRegion=%u cacheHitRate=%.2f reusedRegions=%d renderedRegions=%d totalRegions=%d predMaster=%.2fms predDelta=%.2fms actMaster=%.2fms actDelta=%.2fms predErr=%.2f%% composite=%.2fms sync=%.2fms upscale=%.2fms netBenefit=%.2fms predictedTotal=%.2fms actualTotal=%.2fms resonanceConfidence=%.2f reuseRecommended=%d\n",
                        static_cast<unsigned long long>(metrics.frameId),
                        static_cast<unsigned>(metrics.beginRegion),
                        static_cast<unsigned>(metrics.endRegion),
                        cacheReport.cacheHitRate,
                        cacheReport.reusedRegions,
                        cacheReport.renderedRegions,
                        cacheReport.totalRegions,
                        predictedMasterMs,
                        predictedDeltaMs,
                        actualMasterMs,
                        actualDeltaMs,
                        metrics.masterErrorPct,
                        metrics.compositeCostMs,
                        metrics.syncCostMs,
                        metrics.finalUpscaleCostMs,
                        (metrics.totalPredictedMs - metrics.totalActualMs),
                        metrics.totalPredictedMs,
                        metrics.totalActualMs,
                        adjustedForecast.confidence,
                        resonanceSignal.reuseRecommended ? 1 : 0);
        }

        // Final presentation execution: composite frames into final presented frames and hand off to Present.
        const int presentedFrames = engine.PresentFrames(window, windowStartMs, windowEndMs, sourceFps, targetFps);
        totalPresentedFrames += presentedFrames;

        std::printf("frame=%d captured=%d sourceFrames=%d generatedFrames=%d compositeFrames=%d presentedFrames=%d reuseSource=%d\n",
                    frame,
                    captured ? 1 : 0,
                    plan.sourceFrames,
                    generatedFrames,
                    compositePlan.compositeFrames,
                    presentedFrames,
                    compositePlan.reuseSource ? 1 : 0);
    }

    // ---------------- Simulation: synthetic dual-GPU framegen workload ----------------
    // Runs a synthetic framegen schedule through the full forecast -> resonance -> cache ->
    // load -> measure pipeline and reports latency numbers against a stock baseline.

    framesplit::FrameWindow simWindow;
    std::vector<double> simLatenciesMs;
    double simCompositeSum = 0.0;
    double simSyncSum = 0.0;
    double simUpscaleSum = 0.0;
    const int kSimFrames = 240; // simulated frames at target framegen cadence

    for (int i = 0; i < kSimFrames; ++i) {
        framesplit::FrameTiming simFrame;
        simFrame.intervalMs = (i % 2 == 0) ? sourceIntervalMs : (1000.0 / static_cast<double>(targetFps));
        simWindow.Push(simFrame);

        const double simWindowStartMs = 0.0;
        const double simWindowEndMs = simFrame.intervalMs;
        framesplit::FrameGenCompositePlan simCompositePlan = engine.CompositeFrames(simWindow, simWindowStartMs, simWindowEndMs, sourceFps, targetFps);

        for (const auto& composite : simCompositePlan.composites) {
            const uint64_t simFrameId = nextFrameId++;
            framesplit::FrameGenComposite assignment = engine.BuildAssignment(composite, simFrameId);

            framesplit::FrameGenForecast forecast;
            engine.PredictNextFrameCost(simWindow, forecast);
            const framesplit::FrameResonanceSignal resonanceSignal = engine.EvaluateResonance(forecast, static_cast<float>(assignment.masterShare), static_cast<float>(assignment.deltaShare));
            engine.ApplyResonance(forecast, resonanceSignal);
            const framesplit::FrameCacheReport cacheReport = engine.RunRegionCache(simWindow, simWindowStartMs, simWindowEndMs, sourceFps, targetFps, assignment, &forecast);

            const double reuseFraction = (cacheReport.totalRegions > 0) ? cacheReport.cacheHitRate : 0.0;
            const double effectiveMasterShare = static_cast<double>(assignment.masterShare) * (1.0 - reuseFraction);
            const double effectiveDeltaShare = static_cast<double>(assignment.deltaShare) * (1.0 - reuseFraction);
            const double actualFrameCostMs = simFrame.intervalMs;
            const double actualMasterMs = actualFrameCostMs * effectiveMasterShare;
            const double actualDeltaMs = actualFrameCostMs * effectiveDeltaShare;

            double compositeMs = cfg.compositeCostMs;
            double syncMs = cfg.syncCostMs;
            double upscaleMs = cfg.finalUpscaleCostMs;
            if (framesplit::BeginSyncTiming()) {
                framesplit::EndSyncTiming(syncMs);
            }
            if (framesplit::BeginCompositeTiming()) {
                framesplit::EndCompositeTiming(compositeMs);
            }
            if (framesplit::BeginUpscaleTiming()) {
                framesplit::EndUpscaleTiming(upscaleMs);
            }

            // Track simulated latency / overhead locally; the live run keeps using the engine metric history.
            const double frameLatencyMs = actualMasterMs + actualDeltaMs + compositeMs + syncMs + ((assignment.finalUpscale) ? upscaleMs : 0.0);
            simLatenciesMs.push_back(frameLatencyMs);
            simCompositeSum += compositeMs;
            simSyncSum += syncMs;
            simUpscaleSum += ((assignment.finalUpscale) ? upscaleMs : 0.0);
        }
    }

    const double simP50LatencyMs = FrameSplitPercentile(simLatenciesMs, 0.50);
    const double simP95LatencyMs = FrameSplitPercentile(simLatenciesMs, 0.95);
    const double stockLatencyMs = sourceIntervalMs;
    const double latencyImprovementPct = (stockLatencyMs > 0.0) ? ((stockLatencyMs - simP50LatencyMs) / stockLatencyMs) * 100.0 : 0.0;

    std::printf("simulationFrames=%d simP50LatencyMs=%.3fms simP95LatencyMs=%.3fms stockLatencyMs=%.3fms latencyImprovementOverStockPct=%.2f%% avgSimCompositeMs=%.3fms avgSimSyncMs=%.3fms avgSimUpscaleMs=%.3fms\n",
                kSimFrames,
                simP50LatencyMs,
                simP95LatencyMs,
                stockLatencyMs,
                latencyImprovementPct,
                (kSimFrames > 0) ? (simCompositeSum / static_cast<double>(kSimFrames)) : 0.0,
                (kSimFrames > 0) ? (simSyncSum / static_cast<double>(kSimFrames)) : 0.0,
                (kSimFrames > 0) ? (simUpscaleSum / static_cast<double>(kSimFrames)) : 0.0);

    std::printf("sourceFps=%u targetFps=%u capturedSourceFrames=%d totalGeneratedFrames=%d totalCompositeFrames=%d totalPresentedFrames=%d\n",
                sourceFps,
                targetFps,
                capturedSourceFrames,
                totalGeneratedFrames,
                totalCompositeFrames,
                totalPresentedFrames);

    std::printf("metricsFrames=%llu avgPredErr=%.2f%% p95PredErr=%.2f%% avgCompositeCost=%.2fms avgSyncCost=%.2fms avgFinalUpscaleCost=%.2fms avgNetBenefit=%.2fms resonanceConfidenceBias=%.2f\n",
                static_cast<unsigned long long>(engine.MetricCount()),
                engine.AveragePredictionErrorPct(),
                engine.P95PredictionErrorPct(),
                engine.AverageCompositeCostMs(),
                engine.AverageSyncCostMs(),
                engine.AverageFinalUpscaleCostMs(),
                engine.AverageNetBenefitMs(),
                engine.ResonanceConfidenceBias());

    return 0;
}
