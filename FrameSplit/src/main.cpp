#include "FrameSplit.h"

#include <dxgi1_4.h>

#include <cstdio>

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

    // Two source anchors are planned so the schedule can be observed end-to-end.
    const int kSourceAnchors = 2;
    uint64_t nextFrameId = 0;

    // Measured / estimated execution overheads (cross-GPU sync + master/delta composite blit).
    // TODO: wire these to real GPU timers once the D3D12 execution path lands.
    const double kCompositeCostMs = 0.4;
    const double kSyncCostMs = 0.3;

    for (int anchor = 0; anchor < kSourceAnchors; ++anchor) {
        framesplit::FrameTiming timing;
        const bool captured = framesplit::BeginFrameTiming() && framesplit::EndFrameTiming(timing);
        if (captured) {
            window.Push(timing);
        }
        ++capturedSourceFrames;

        const double windowStartMs = static_cast<double>(anchor) * sourceIntervalMs;
        const double windowEndMs = static_cast<double>(anchor + 1) * sourceIntervalMs;

        // Frame pipeline: capture -> history -> forecast -> plan -> generate -> composite ->
        // assign -> execute -> measure -> present.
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

            const framesplit::FrameGenAssignmentMetrics metrics =
                engine.RecordAssignment(assignment, predictedMasterMs, predictedDeltaMs, actualMasterMs, actualDeltaMs, kCompositeCostMs, kSyncCostMs);
            engine.RecordResonanceFeedback(resonanceSignal, metrics);

            std::printf("frameId=%llu beginRegion=%u endRegion=%u cacheHitRate=%.2f reusedRegions=%d renderedRegions=%d totalRegions=%d predMaster=%.2fms predDelta=%.2fms actMaster=%.2fms actDelta=%.2fms predErr=%.2f%% composite=%.2fms sync=%.2fms netBenefit=%.2fms predictedTotal=%.2fms actualTotal=%.2fms resonanceConfidence=%.2f reuseRecommended=%d\n",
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
                        (metrics.totalPredictedMs - metrics.totalActualMs),
                        metrics.totalPredictedMs,
                        metrics.totalActualMs,
                        adjustedForecast.confidence,
                        resonanceSignal.reuseRecommended ? 1 : 0);
        }

        // Final presentation execution: composite frames into final presented frames and hand off to Present.
        const int presentedFrames = engine.PresentFrames(window, windowStartMs, windowEndMs, sourceFps, targetFps);
        totalPresentedFrames += presentedFrames;

        std::printf("anchor=%d captured=%d sourceFrames=%d generatedFrames=%d compositeFrames=%d presentedFrames=%d reuseSource=%d\n",
                    anchor,
                    captured ? 1 : 0,
                    plan.sourceFrames,
                    generatedFrames,
                    compositePlan.compositeFrames,
                    presentedFrames,
                    compositePlan.reuseSource ? 1 : 0);
    }

    std::printf("sourceFps=%u targetFps=%u capturedSourceFrames=%d totalGeneratedFrames=%d totalCompositeFrames=%d totalPresentedFrames=%d\n",
                sourceFps,
                targetFps,
                capturedSourceFrames,
                totalGeneratedFrames,
                totalCompositeFrames,
                totalPresentedFrames);

    std::printf("metricsFrames=%llu avgPredErr=%.2f%% p95PredErr=%.2f%% avgCompositeCost=%.2fms avgSyncCost=%.2fms avgNetBenefit=%.2fms resonanceConfidenceBias=%.2f\n",
                static_cast<unsigned long long>(engine.MetricCount()),
                engine.AveragePredictionErrorPct(),
                engine.P95PredictionErrorPct(),
                engine.AverageCompositeCostMs(),
                engine.AverageSyncCostMs(),
                engine.AverageNetBenefitMs(),
                engine.ResonanceConfidenceBias());

    return 0;
}
