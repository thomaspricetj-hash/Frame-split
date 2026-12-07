#include "FrameSplit.h"

#include <dxgi1_4.h>
#include <d3d12.h>
#include <wrl/client.h>
#include <comdef.h>
#include <windows.h>

#include <vector>

namespace framesplit {

FrameGenEngine::FrameGenEngine() {
    FrameGenConfig cfg;
    Configure(cfg);
}

void FrameGenEngine::Configure(const FrameGenConfig& cfg) {
    mode_ = static_cast<FrameGenMode>(cfg.mode);
    enabled_ = cfg.enabled;
    sourceFps_ = cfg.sourceFps;
    targetFps_ = cfg.targetFps;
    compositeCostMs_ = cfg.compositeCostMs;
    syncCostMs_ = cfg.syncCostMs;
    internalResolutionScale_ = cfg.internalResolutionScale;
    enableUpscale_ = cfg.enableUpscale;
    finalUpscaleCostMs_ = cfg.finalUpscaleCostMs;
}

bool FrameGenEngine::Enabled() const {
    return enabled_ && mode_ != FrameGenMode::Off;
}

uint32_t FrameGenEngine::SourceFps() const {
    return sourceFps_;
}

uint32_t FrameGenEngine::TargetFps() const {
    return targetFps_;
}

double FrameGenEngine::PredictNextFrameCost(const FrameWindow& window) const {
    return DiagnoseWindow(window).forecastAverageMs;
}

double FrameGenEngine::PredictNextFrameCost(const FrameWindow& window, FrameGenForecast& outForecast) const {
    FrameGenForecast forecast = DiagnoseWindow(window);
    outForecast = forecast;
    return forecast.forecastAverageMs;
}

FrameGenForecast FrameGenEngine::DiagnoseWindow(const FrameWindow& window) const {
    FrameGenForecast forecast;

    std::vector<FrameTiming> frames = window.Frames();
    std::vector<double> samples;
    samples.reserve(frames.size());
    for (const auto& frame : frames) {
        if (frame.intervalMs > 0.0) {
            samples.push_back(frame.intervalMs);
        }
    }

    forecast.forecastAverageMs = 0.0;
    forecast.forecastVarianceMs2 = 0.0;
    forecast.forecastTrendMs = 0.0;
    forecast.confidence = 0.0;

    if (samples.empty()) {
        if (!frames.empty()) {
            forecast.forecastAverageMs = frames.back().intervalMs;
        }
        return forecast;
    }

    double sum = 0.0;
    for (const double sample : samples) {
        sum += sample;
    }
    forecast.forecastAverageMs = sum / static_cast<double>(samples.size());

    if (samples.size() >= 2) {
        const double n = static_cast<double>(samples.size());
        const double mean = forecast.forecastAverageMs;
        double varianceSum = 0.0;
        for (const double sample : samples) {
            const double diff = sample - mean;
            varianceSum += diff * diff;
        }
        forecast.forecastVarianceMs2 = varianceSum / n;

        // Least-squares trend slope of frame cost vs sample index.
        double idxSum = 0.0;
        double idxSumSq = 0.0;
        double cross = 0.0;
        for (size_t i = 0; i < samples.size(); ++i) {
            const double idx = static_cast<double>(i);
            idxSum += idx;
            idxSumSq += idx * idx;
            cross += idx * samples[i];
        }
        const double denominator = (n > 1.0) ? (n * idxSumSq - idxSum * idxSum) : 0.0;
        forecast.forecastTrendMs = (denominator != 0.0) ? ((n * cross - idxSum * sum) / denominator) : 0.0;

        // Confidence: high when the window is stable (low variance); low for single samples.
        const double meanSq = forecast.forecastAverageMs * forecast.forecastAverageMs;
        double confidenceCap = 0.9;
        const double varianceRatio = forecast.forecastVarianceMs2 / (meanSq + 1e-9);
        if (varianceRatio < confidenceCap) {
            confidenceCap = varianceRatio;
        }
        forecast.confidence = 1.0 - confidenceCap;
    } else {
        forecast.confidence = 0.5; // single sample -> high uncertainty
    }

    return forecast;
}

FrameResonanceSignal FrameGenEngine::EvaluateResonance(const FrameGenForecast& forecast, float masterShare, float deltaShare) const {
    FrameResonanceSignal signal;
    signal.patternCostMs = forecast.forecastAverageMs;
    signal.patternTrendMs = forecast.forecastTrendMs;
    signal.masterShare = masterShare;
    signal.deltaShare = deltaShare;
    signal.confidenceBefore = forecast.confidence;

    const int closestPattern = FindClosestPattern(forecast.forecastAverageMs, forecast.forecastTrendMs, masterShare, deltaShare);
    const double patternBias = (closestPattern >= 0)
        ? resonance_.patterns[static_cast<size_t>(closestPattern)].confidenceBias
        : resonance_.confidenceBias;
    signal.patternBias = patternBias;
    signal.confidenceAfter = forecast.confidence + patternBias;
    if (signal.confidenceAfter < 0.0) {
        signal.confidenceAfter = 0.0;
    }
    if (signal.confidenceAfter > 1.0) {
        signal.confidenceAfter = 1.0;
    }
    signal.reuseRecommended = signal.confidenceAfter > 0.5;
    return signal;
}

FrameGenForecast FrameGenEngine::ApplyResonance(const FrameGenForecast& forecast, const FrameResonanceSignal& signal) const {
    FrameGenForecast adjusted = forecast;
    adjusted.confidence = signal.confidenceAfter;
    return adjusted;
}

int FrameGenEngine::FindClosestPattern(double costMs, double trendMs, float masterShare, float deltaShare) const {
    int bestIndex = -1;
    double bestDistance = 1e9;

    for (size_t i = 0; i < resonance_.patterns.size(); ++i) {
        const FrameResonancePattern& pattern = resonance_.patterns[i];
        const double costDistance = std::fabs(costMs - pattern.costMs);
        const double trendDistance = std::fabs(trendMs - pattern.trendMs);
        const double shareDistance = std::fabs(static_cast<double>(pattern.masterShare) - static_cast<double>(masterShare))
            + std::fabs(static_cast<double>(pattern.deltaShare) - static_cast<double>(deltaShare));
        const double distance = costDistance + (trendDistance * 2.0) + (shareDistance * 10.0);

        if (distance < bestDistance) {
            bestDistance = distance;
            bestIndex = static_cast<int>(i);
        }
    }

    return bestIndex;
}

FrameGenCompositePlan FrameGenEngine::CompositeFrames(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps) const {
    FrameGenCompositePlan plan;
    plan.masterShare = 0.5f;
    plan.deltaShare = 0.5f;

    if (!enabled_ || mode_ == FrameGenMode::Off) {
        return plan;
    }
    if (targetFps == 0) {
        return plan;
    }
    if (windowEndMs <= windowStartMs) {
        return plan;
    }

    // Frame generation is only a no-op when the target rate does not exceed the source rate;
    // otherwise synthesize frames between source anchors to reach the target rate.
    const bool reuseSource = (targetFps > sourceFps) ? false : true;
    plan.reuseSource = reuseSource;

    if (reuseSource) {
        if (window.HasFrames()) {
            FrameTiming latest;
            latest = window.Latest();
            FrameGenComposite composite;
            composite.startMs = windowStartMs;
            composite.endMs = windowEndMs;
            composite.reuseSource = true;
            composite.masterShare = 0.5f;
            composite.deltaShare = 0.5f;
            composite.finalUpscale = enableUpscale_ && (internalResolutionScale_ < 1.0);
            plan.composites.push_back(composite);
            plan.compositeFrames = 1;
        }
        plan.sourceFrames = window.HasFrames() ? 1 : 0;
        return plan;
    }

    const double sourceIntervalMs = 1000.0 / static_cast<double>(sourceFps);
    int sourceFrames = static_cast<int>((windowEndMs - windowStartMs) / sourceIntervalMs);
    if (sourceFrames < 1) {
        sourceFrames = 1;
    }
    plan.sourceFrames = sourceFrames;

    double anchorStartMs = windowStartMs;
    for (int i = 0; i < sourceFrames; ++i) {
        double anchorEndMs = (i + 1 < sourceFrames) ? (anchorStartMs + sourceIntervalMs) : windowEndMs;
        if (anchorEndMs > windowEndMs) {
            anchorEndMs = windowEndMs;
        }

        if (anchorEndMs > anchorStartMs) {
            const double targetIntervalMs = 1000.0 / static_cast<double>(targetFps);
            const double ratio = sourceIntervalMs / targetIntervalMs;
            int generatedCount = static_cast<int>(ratio);
            if (ratio > static_cast<double>(generatedCount) + 1e-6) {
                ++generatedCount;
            }
            --generatedCount;
            if (generatedCount < 0) {
                generatedCount = 0;
            }
            for (int g = 0; g < generatedCount; ++g) {
                FrameGenComposite composite;
                composite.startMs = anchorStartMs + (static_cast<double>(g) + 1.0) * targetIntervalMs;
                composite.endMs = composite.startMs + targetIntervalMs;
                composite.reuseSource = false;
                composite.finalUpscale = enableUpscale_ && (internalResolutionScale_ < 1.0);
                double progress = (composite.startMs - anchorStartMs) / sourceIntervalMs;
                if (progress < 0.0) progress = 0.0;
                if (progress > 1.0) progress = 1.0;
                composite.interpolationProgress = static_cast<float>(progress);
                plan.composites.push_back(composite);
            }
            plan.compositeFrames += generatedCount;
        }

        anchorStartMs = anchorEndMs;
        if ((windowEndMs - anchorStartMs) < 1e-9) {
            break;
        }
    }

    return plan;
}

FrameGenComposite FrameGenEngine::BuildAssignment(const FrameGenComposite& composite, uint64_t frameId) const {
    FrameGenComposite assignment = composite;
    assignment.frameId = frameId;
    return assignment;
}

FrameGenAssignmentMetrics FrameGenEngine::RecordAssignment(const FrameGenComposite& composite, double predictedMasterMs, double predictedDeltaMs, double actualMasterMs, double actualDeltaMs, double compositeCostMs, double syncCostMs, double finalUpscaleCostMs) const {
    FrameGenAssignmentMetrics metrics;
    metrics.frameId = composite.frameId;
    metrics.beginRegion = composite.beginRegion;
    metrics.endRegion = composite.endRegion;
    metrics.masterShare = static_cast<double>(composite.masterShare);
    metrics.deltaShare = static_cast<double>(composite.deltaShare);
    metrics.predictedMasterMs = predictedMasterMs;
    metrics.actualMasterMs = actualMasterMs;
    metrics.predictedDeltaMs = predictedDeltaMs;
    metrics.actualDeltaMs = actualDeltaMs;
    metrics.compositeCostMs = compositeCostMs;
    metrics.syncCostMs = syncCostMs;
    metrics.finalUpscaleCostMs = finalUpscaleCostMs;

    const double actualMasterForError = (actualMasterMs > 1e-6) ? actualMasterMs : 1e-6;
    const double actualDeltaForError = (actualDeltaMs > 1e-6) ? actualDeltaMs : 1e-6;
    metrics.masterErrorPct = (actualMasterForError > 0.0) ? (std::fabs(predictedMasterMs - actualMasterMs) / actualMasterForError) * 100.0 : 0.0;
    metrics.deltaErrorPct = (actualDeltaForError > 0.0) ? (std::fabs(predictedDeltaMs - actualDeltaMs) / actualDeltaForError) * 100.0 : 0.0;

    metrics.totalPredictedMs = predictedMasterMs + predictedDeltaMs + compositeCostMs + syncCostMs + finalUpscaleCostMs;
    metrics.totalActualMs = actualMasterMs + actualDeltaMs + compositeCostMs + syncCostMs + finalUpscaleCostMs;

    metrics.utilizationMaster = (predictedMasterMs > 0.0) ? (actualMasterMs / predictedMasterMs) : 0.0;
    metrics.utilizationDelta = (predictedDeltaMs > 0.0) ? (actualDeltaMs / predictedDeltaMs) : 0.0;

    metricsHistory_.push_back(metrics);
    return metrics;
}

FrameCacheReport FrameGenEngine::RunRegionCache(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps, const FrameGenComposite& composite, const FrameGenForecast* forecastOverride) const {
    FrameCacheReport report;

    const uint32_t regionCount = (composite.endRegion > composite.beginRegion)
        ? (composite.endRegion - composite.beginRegion + 1u)
        : 1u;
    report.totalRegions = static_cast<int>(regionCount);

    // Anchor frames are fully served from source history: every region is a cache hit.
    if (composite.reuseSource) {
        report.reusedRegions = report.totalRegions;
        report.renderedRegions = 0;
        report.cacheHitRate = (report.totalRegions > 0) ? 1.0 : 0.0;
        report.cacheMissRate = 0.0;
        return report;
    }

    // Synthesized frames: reuse regions whose forecast confidence is high enough, render the rest.
    // The historical resonance layer can adjust confidence before the cache decision.
    FrameGenForecast forecast;
    if (forecastOverride != nullptr) {
        forecast = *forecastOverride;
    } else {
        PredictNextFrameCost(window, forecast);
    }
    const FrameGenForecast adjustedForecast = ApplyResonance(forecast, EvaluateResonance(forecast, composite.masterShare, composite.deltaShare));

    int reused = 0;
    int rendered = 0;
    for (uint32_t r = 0; r < regionCount; ++r) {
        double regionConfidence = adjustedForecast.confidence;
        if (adjustedForecast.forecastTrendMs > 0.0) {
            const double rawTrendLimit = adjustedForecast.forecastTrendMs / (adjustedForecast.forecastAverageMs + 1e-6);
            const double trendLimit = (rawTrendLimit < 0.5) ? rawTrendLimit : 0.5;
            regionConfidence *= (1.0 - trendLimit);
        }
        float regionConfidenceF = static_cast<float>(regionConfidence);
        if (regionConfidenceF > 1.0f) {
            regionConfidenceF = 1.0f;
        }
        if (regionConfidenceF > 0.5f) {
            ++reused;
        } else {
            ++rendered;
        }
    }

    report.reusedRegions = reused;
    report.renderedRegions = rendered;
    report.cacheHitRate = (report.totalRegions > 0) ? (static_cast<double>(reused) / static_cast<double>(report.totalRegions)) : 0.0;
    report.cacheMissRate = (report.totalRegions > 0) ? (static_cast<double>(rendered) / static_cast<double>(report.totalRegions)) : 0.0;

    return report;
}

void FrameGenEngine::RecordResonanceFeedback(const FrameResonanceSignal& signal, const FrameGenAssignmentMetrics& metrics) {
    FrameResonanceState& state = resonance_;
    state.lastConfidenceBefore = signal.confidenceBefore;
    state.lastConfidenceAfter = signal.confidenceAfter;
    state.lastPatternCostMs = signal.patternCostMs;
    state.lastPatternTrendMs = signal.patternTrendMs;
    state.lastMasterShare = signal.masterShare;
    state.lastDeltaShare = signal.deltaShare;
    state.hasLearnedPattern = true;

    const int closestPattern = FindClosestPattern(signal.patternCostMs, signal.patternTrendMs, signal.masterShare, signal.deltaShare);

    int patternIndex = closestPattern;
    if (patternIndex < 0) {
        FrameResonancePattern newPattern;
        newPattern.costMs = signal.patternCostMs;
        newPattern.trendMs = signal.patternTrendMs;
        newPattern.masterShare = signal.masterShare;
        newPattern.deltaShare = signal.deltaShare;
        resonance_.patterns.push_back(newPattern);
        patternIndex = static_cast<int>(resonance_.patterns.size() - 1);
    }

    double& learnedBias = resonance_.patterns[static_cast<size_t>(patternIndex)].confidenceBias;

    const bool outcomeValidatedReuse = signal.reuseRecommended && (metrics.totalPredictedMs < metrics.totalActualMs);

    if (signal.reuseRecommended) {
        const double biasAdjustment = (outcomeValidatedReuse) ? 0.05 : -0.05;
        const double nextBias = learnedBias + biasAdjustment;
        learnedBias = (nextBias > 1.0) ? 1.0 : ((nextBias < 0.0) ? 0.0 : nextBias);
    }
}

const std::deque<FrameGenAssignmentMetrics>& FrameGenEngine::MetricsHistory() const {
    return metricsHistory_;
}

size_t FrameGenEngine::MetricCount() const {
    return metricsHistory_.size();
}

void FrameGenEngine::ClearMetricsHistory() {
    metricsHistory_.clear();
}

const FrameGenAssignmentMetrics* FrameGenEngine::LatestRecordedAssignment() const {
    if (metricsHistory_.empty()) {
        return nullptr;
    }
    return &metricsHistory_.back();
}

double FrameGenEngine::AveragePredictionErrorPct() const {
    if (metricsHistory_.empty()) {
        return 0.0;
    }

    double sum = 0.0;
    for (const auto& metrics : metricsHistory_) {
        const double actualTotal = (metrics.totalActualMs > 1e-6) ? metrics.totalActualMs : 1e-6;
        sum += ((metrics.totalPredictedMs > metrics.totalActualMs) ? (metrics.totalPredictedMs - metrics.totalActualMs) : (metrics.totalActualMs - metrics.totalPredictedMs)) / actualTotal * 100.0;
    }
    return sum / static_cast<double>(metricsHistory_.size());
}

double FrameGenEngine::P95PredictionErrorPct() const {
    if (metricsHistory_.empty()) {
        return 0.0;
    }

    std::vector<double> errors;
    errors.reserve(metricsHistory_.size());
    for (const auto& metrics : metricsHistory_) {
        const double actualTotal = (metrics.totalActualMs > 1e-6) ? metrics.totalActualMs : 1e-6;
        const double errorValue = (metrics.totalPredictedMs > metrics.totalActualMs) ? (metrics.totalPredictedMs - metrics.totalActualMs) : (metrics.totalActualMs - metrics.totalPredictedMs);
        errors.push_back((errorValue / actualTotal) * 100.0);
    }

    std::sort(errors.begin(), errors.end());
    const size_t count = errors.size();
    const size_t index = static_cast<size_t>(std::ceil(0.95 * static_cast<double>(count)) - 1.0);
    if (index >= count) {
        return errors.back();
    }
    if (index < 0) {
        return 0.0;
    }
    return errors[index];
}

double FrameGenEngine::AverageCompositeCostMs() const {
    if (metricsHistory_.empty()) {
        return 0.0;
    }

    double sum = 0.0;
    for (const auto& metrics : metricsHistory_) {
        sum += metrics.compositeCostMs;
    }
    return sum / static_cast<double>(metricsHistory_.size());
}

double FrameGenEngine::AverageSyncCostMs() const {
    if (metricsHistory_.empty()) {
        return 0.0;
    }

    double sum = 0.0;
    for (const auto& metrics : metricsHistory_) {
        sum += metrics.syncCostMs;
    }
    return sum / static_cast<double>(metricsHistory_.size());
}

double FrameGenEngine::AverageFinalUpscaleCostMs() const {
    if (metricsHistory_.empty()) {
        return 0.0;
    }

    double sum = 0.0;
    for (const auto& metrics : metricsHistory_) {
        sum += metrics.finalUpscaleCostMs;
    }
    return sum / static_cast<double>(metricsHistory_.size());
}

double FrameGenEngine::AverageNetBenefitMs() const {
    if (metricsHistory_.empty()) {
        return 0.0;
    }

    double sum = 0.0;
    for (const auto& metrics : metricsHistory_) {
        sum += (metrics.totalPredictedMs - metrics.totalActualMs);
    }
    return sum / static_cast<double>(metricsHistory_.size());
}

double FrameGenEngine::InternalResolutionScale() const {
    return internalResolutionScale_;
}

bool FrameGenEngine::EnableUpscale() const {
    return enableUpscale_;
}

double FrameGenEngine::FinalUpscaleCostMs() const {
    return finalUpscaleCostMs_;
}

double FrameGenEngine::ResonanceConfidenceBias() const {
    return resonance_.confidenceBias;
}

int FrameGenEngine::PresentFrames(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps) const {
    FrameGenCompositePlan compositePlan = CompositeFrames(window, windowStartMs, windowEndMs, sourceFps, targetFps);
    if (!enabled_ || compositePlan.compositeFrames <= 0) {
        return 0;
    }
    return compositePlan.compositeFrames;
}

FrameGenCycle FrameGenEngine::RunFrameGenCycle(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps) const {
    FrameGenPlan plan = PlanFrames(windowStartMs, windowEndMs, sourceFps, targetFps, window);
    FrameGenCompositePlan compositePlan = CompositeFrames(window, windowStartMs, windowEndMs, sourceFps, targetFps);

    FrameGenCycle cycle;
    cycle.generatedFrames = plan.generatedFrames;
    cycle.compositeFrames = compositePlan.compositeFrames;
    cycle.presentedFrames = PresentFrames(window, windowStartMs, windowEndMs, sourceFps, targetFps);
    cycle.sourceFrames = plan.sourceFrames;
    cycle.reuseSource = plan.reuseSource;
    cycle.masterShare = plan.masterShare;
    cycle.deltaShare = plan.deltaShare;
    return cycle;
}

int FrameGenEngine::GenerateFramesForWindow(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t targetFps) const {
    FrameGenPlan plan = PlanFrames(windowStartMs, windowEndMs, SourceFps(), targetFps, window);
    if (!enabled_ || plan.generatedFrames <= 0) {
        return 0;
    }

    // Frame generation strategy: DLSS / FSR / Custom. Synthesized frames are interpolated
    // between source anchors; the interpolation progress for each slot was computed in the plan.
    switch (mode_) {
        case FrameGenMode::DLSS:
        case FrameGenMode::FSR:
        case FrameGenMode::Custom:
            return plan.generatedFrames;
        case FrameGenMode::Off:
        default:
            return 0;
    }
}

int FrameGenEngine::GenerateFrames(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t targetFps) const {
    FrameGenPlan plan = PlanFrames(windowStartMs, windowEndMs, SourceFps(), targetFps, window);
    return plan.generatedFrames;
}

FrameGenPlan FrameGenEngine::PlanFrames(double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps, const FrameWindow& window) const {
    FrameGenPlan plan;
    plan.masterShare = 0.5f;
    plan.deltaShare = 0.5f;

    if (!enabled_ || mode_ == FrameGenMode::Off) {
        return plan;
    }
    if (targetFps == 0) {
        return plan;
    }
    if (windowEndMs <= windowStartMs) {
        return plan;
    }

    // Frame reuse: when source and target FPS match and the scene is static,
    // reuse the latest source frame instead of synthesizing duplicate frames.
    // Synthesis is only skipped when the target rate does not exceed the source rate.
    const bool reuseSource = (targetFps > sourceFps) ? false : true;
    plan.reuseSource = reuseSource;

    double sourceIntervalMs = 0.0;
    double targetIntervalMs = 0.0;
    if (!reuseSource) {
        sourceIntervalMs = 1000.0 / static_cast<double>(sourceFps);
        targetIntervalMs = 1000.0 / static_cast<double>(targetFps);
        if (sourceIntervalMs <= 0.0 || targetIntervalMs <= 0.0) {
            return plan;
        }
    }

    if (reuseSource) {
        if (window.HasFrames()) {
            FrameTiming latest;
            latest = window.Latest();
            FrameGenSlot slot;
            slot.startMs = windowStartMs;
            slot.endMs = windowEndMs;
            slot.reuseSource = true;
            slot.masterShare = 0.5f;
            slot.deltaShare = 0.5f;
            plan.slots.push_back(slot);
            plan.generatedFrames = 1;
        }
        plan.sourceFrames = window.HasFrames() ? 1 : 0;
        return plan;
    }

    // Source anchors covered by the requested window: one anchor per source frame interval.
    int sourceFrames = static_cast<int>((windowEndMs - windowStartMs) / sourceIntervalMs);
    if (sourceFrames < 1) {
        sourceFrames = 1;
    }
    plan.sourceFrames = sourceFrames;

    double anchorStartMs = windowStartMs;
    for (int i = 0; i < sourceFrames; ++i) {
        double anchorEndMs = (i + 1 < sourceFrames) ? (anchorStartMs + sourceIntervalMs) : windowEndMs;
        if (anchorEndMs > windowEndMs) {
            anchorEndMs = windowEndMs;
        }

        if (anchorEndMs > anchorStartMs) {
            const double ratio = sourceIntervalMs / targetIntervalMs;
            int generatedCount = static_cast<int>(ratio);
            if (ratio > static_cast<double>(generatedCount) + 1e-6) {
                ++generatedCount; // ceil(sourceIntervalMs / targetIntervalMs)
            }
            --generatedCount; // minus the anchor frame itself
            if (generatedCount < 0) {
                generatedCount = 0;
            }

            for (int g = 0; g < generatedCount; ++g) {
                FrameGenSlot slot;
                slot.startMs = anchorStartMs + (static_cast<double>(g) + 1.0) * targetIntervalMs;
                slot.endMs = slot.startMs + targetIntervalMs;
                slot.reuseSource = false;

                double progress = (slot.startMs - anchorStartMs) / sourceIntervalMs;
                if (progress < 0.0) {
                    progress = 0.0;
                }
                if (progress > 1.0) {
                    progress = 1.0;
                }
                slot.interpolationProgress = static_cast<float>(progress);

                FrameTiming timing;
                const double predictedCostMs = PredictNextFrameCost(window);
                timing.intervalMs = (predictedCostMs > 0.0) ? predictedCostMs : targetIntervalMs;
                LoadPrediction prediction;
                PredictFrameLoad(timing, prediction);
                slot.masterShare = prediction.masterShare;
                slot.deltaShare = prediction.deltaShare;

                plan.slots.push_back(slot);
            }
            plan.generatedFrames += generatedCount;
        }

        anchorStartMs = anchorEndMs;
        if ((windowEndMs - anchorStartMs) < 1e-9) {
            break;
        }
    }

    plan.masterShare = 0.5f;
    plan.deltaShare = 0.5f;
    return plan;
}

void FrameWindow::Push(const FrameTiming& frame) {
    frames_[head_] = frame;
    head_ = (head_ + 1) % static_cast<uint32_t>(FrameWindow::kMaxFrames);
    if (count_ < static_cast<uint32_t>(FrameWindow::kMaxFrames)) {
        ++count_;
    }
}

const FrameTiming& FrameWindow::Latest() const {
    if (count_ == 0) {
        static const FrameTiming kEmpty;
        return kEmpty;
    }
    return frames_[(head_ + count_ - 1) % static_cast<uint32_t>(FrameWindow::kMaxFrames)];
}

bool FrameWindow::HasFrames() const {
    return count_ > 0;
}

std::vector<FrameTiming> FrameWindow::Frames() const {
    std::vector<FrameTiming> out;
    out.reserve(count_);
    uint32_t idx = head_;
    const uint32_t kMax = static_cast<uint32_t>(FrameWindow::kMaxFrames);
    for (uint32_t i = 0; i < count_ && i < kMax; ++i) {
        out.push_back(frames_[(idx + i) % kMax]);
    }
    return out;
}

uint32_t FrameWindow::Depth() const {
    return count_;
}

void PredictFrameLoad(const FrameTiming& frame, LoadPrediction& out) {
    const float interval = static_cast<float>(frame.intervalMs);
    float masterShare = 0.5f;
    float deltaShare = 0.5f;

    // Multi-tier load heuristic: progressively shift more base/static work to the
    // master GPU as frame cost increases, while keeping delta work for dynamic content.
    if (interval > 33.0f) {
        masterShare = 0.75f;
        deltaShare = 0.25f;
    } else if (interval > 16.0f) {
        masterShare = 0.65f;
        deltaShare = 0.35f;
    }

    out.masterShare = masterShare;
    out.deltaShare = deltaShare;
}

std::vector<GpuInfo> EnumerateGpus(uint32_t maxGpus) {
    std::vector<GpuInfo> result;
    if (maxGpus == 0) {
        return result;
    }

    Microsoft::WRL::ComPtr<IDXGIFactory2> factory;
    HRESULT hr = CreateDXGIFactory2(0, IID_IDXGIFactory2, reinterpret_cast<void**>(factory.GetAddressOf()));
    if (FAILED(hr) || factory == nullptr) {
        return result;
    }

    IDXGIAdapter* adapters[8] = {};
    IDXGIAdapter** ppAdapter = adapters;
    UINT adapterCount = 8;
    hr = factory->EnumAdapters(0, ppAdapter);
    if (FAILED(hr)) {
        return result;
    }

    for (UINT i = 0; i < adapterCount && static_cast<uint32_t>(result.size()) < maxGpus; ++i) {
        if (adapters[i] == nullptr) {
            break;
        }
        DXGI_ADAPTER_DESC desc;
        HRESULT descHr = adapters[i]->GetDesc(&desc);
        if (FAILED(descHr)) {
            continue;
        }

        GpuInfo info;
        char name[129];
        WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, static_cast<int>(sizeof(name)), nullptr, nullptr);
        name[128] = '\0';
        info.name = name;
        info.isMaster = false;
        info.isDelta = false;

        result.push_back(info);
    }

    if (result.size() > 0) {
        result[0].isMaster = true;
    }
    if (result.size() > 1) {
        result[1].isDelta = true;
    }

    return result;
}

namespace {

struct FrameTimingState {
    Microsoft::WRL::ComPtr<ID3D12Device> device;
    Microsoft::WRL::ComPtr<ID3D12CommandAllocator> cmdAllocator;
    Microsoft::WRL::ComPtr<ID3D12GraphicsCommandList> cmdList;
    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> queryHeap;
    Microsoft::WRL::ComPtr<ID3D12Resource> readbackBuffer;
    D3D12_COMMAND_LIST_TYPE cmdListType_ = D3D12_COMMAND_LIST_TYPE_DIRECT;
    uint64_t timestampFrequency_ = 0;
    uint32_t nextQueryIndex_ = 0;
    uint32_t lastBeginIndex_ = 0;
    uint32_t compositeStartIndex_ = 0;
    uint32_t compositeEndIndex_ = 0;
    uint32_t syncStartIndex_ = 0;
    uint32_t syncEndIndex_ = 0;
    uint32_t upscaleStartIndex_ = 0;
    uint32_t upscaleEndIndex_ = 0;
    bool initialized_ = false;
};

FrameTimingState& GetFrameTimingState() {
    static FrameTimingState state;
    return state;
}

// Resolves a GPU timestamp query pair ([startIndex, startIndex + 2)) from the D3D12 query
// heap through the readback buffer and converts the raw GPU counters into microseconds/ms
// using the GPU timestamp frequency.
bool ResolveTimestampPair(FrameTimingState& st, uint32_t startIndex, uint64_t& outStartTimestamp, uint64_t& outEndTimestamp, double& outIntervalMs) {
    st.cmdList->ResolveQueryData(st.queryHeap.Get(), static_cast<D3D12_QUERY_TYPE>(D3D12_QUERY_TYPE_TIMESTAMP), startIndex, 2u, st.readbackBuffer.Get(), static_cast<ULONG64>(startIndex * sizeof(uint64_t)));

    D3D12_RANGE range = {};
    void* pData = nullptr;
    HRESULT mapHr = st.readbackBuffer->Map(static_cast<UINT>(0), &range, &pData);
    if (FAILED(mapHr) || pData == nullptr) {
        return false;
    }

    const uint8_t* src = static_cast<const uint8_t*>(pData);
    const uint64_t startTimestamp = *reinterpret_cast<const uint64_t*>(src);
    const uint64_t endTimestamp = *reinterpret_cast<const uint64_t*>(src + sizeof(uint64_t));
    st.readbackBuffer->Unmap(static_cast<UINT>(0), nullptr);

    outStartTimestamp = startTimestamp;
    outEndTimestamp = endTimestamp;
    outIntervalMs = 0.0;
    if (st.timestampFrequency_ > 0) {
        outIntervalMs = (static_cast<double>(endTimestamp - startTimestamp)) / static_cast<double>(st.timestampFrequency_) * 1000.0;
    }
    return true;
}

bool EnsureFrameTimingContext() {
    FrameTimingState& st = GetFrameTimingState();
    if (st.initialized_) {
        return true;
    }

    HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_ID3D12Device, reinterpret_cast<void**>(st.device.GetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC queueDesc = {};
    queueDesc.Type = st.cmdListType_;
    queueDesc.Priority = static_cast<int>(D3D12_COMMAND_QUEUE_PRIORITY_NORMAL);
    queueDesc.Flags = static_cast<D3D12_COMMAND_QUEUE_FLAGS>(D3D12_COMMAND_QUEUE_FLAG_NONE);
    queueDesc.NodeMask = static_cast<UINT>(0xFFFFFFFF);

    Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
    hr = st.device->CreateCommandQueue(&queueDesc, IID_ID3D12CommandQueue, reinterpret_cast<void**>(queue.GetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }
    st.queue = queue;

    hr = st.device->CreateCommandAllocator(st.cmdListType_, IID_ID3D12CommandAllocator, reinterpret_cast<void**>(st.cmdAllocator.GetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }

    hr = st.device->CreateCommandList(static_cast<UINT>(0), st.cmdListType_, st.cmdAllocator.Get(), nullptr, IID_ID3D12GraphicsCommandList, reinterpret_cast<void**>(st.cmdList.GetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }

    D3D12_QUERY_HEAP_DESC heapDesc = {};
    heapDesc.Type = static_cast<D3D12_QUERY_HEAP_TYPE>(D3D12_QUERY_HEAP_TYPE_TIMESTAMP);
    heapDesc.Count = 6u * static_cast<UINT>(FrameWindow::kMaxFrames);
    heapDesc.NodeMask = static_cast<UINT>(0xFFFFFFFF);

    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
    hr = st.device->CreateQueryHeap(&heapDesc, IID_ID3D12QueryHeap, reinterpret_cast<void**>(heap.GetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }

    D3D12_RESOURCE_DESC bufferDesc = {};
    bufferDesc.Dimension = static_cast<D3D12_RESOURCE_DIMENSION>(D3D12_RESOURCE_DIMENSION_BUFFER);
    bufferDesc.Width = static_cast<UINT64>(heapDesc.Count) * static_cast<UINT64>(sizeof(uint64_t));
    bufferDesc.Height = 0;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels = 1;
    bufferDesc.Format = static_cast<DXGI_FORMAT>(DXGI_FORMAT_UNKNOWN);
    bufferDesc.SampleDesc.Count = 1;
    bufferDesc.SampleDesc.Quality = 0;
    bufferDesc.Layout = static_cast<D3D12_TEXTURE_LAYOUT>(D3D12_TEXTURE_LAYOUT_UNKNOWN);
    bufferDesc.Flags = static_cast<D3D12_RESOURCE_FLAGS>(D3D12_RESOURCE_FLAG_NONE);

    D3D12_HEAP_PROPERTIES heapProps = {};
    heapProps.Type = static_cast<D3D12_HEAP_TYPE>(D3D12_HEAP_TYPE_READBACK);
    heapProps.CPUPageProperty = static_cast<D3D12_CPU_PAGE_PROPERTY>(D3D12_CPU_PAGE_PROPERTY_UNKNOWN);
    heapProps.MemoryPoolPreference = static_cast<D3D12_MEMORY_POOL>(D3D12_MEMORY_POOL_UNKNOWN);
    heapProps.CreationNodeMask = 0;
    heapProps.VisibleNodeMask = 0;

    Microsoft::WRL::ComPtr<ID3D12Resource> buffer;
    hr = st.device->CreateCommittedResource(&heapProps, static_cast<D3D12_HEAP_FLAGS>(D3D12_HEAP_FLAG_NONE), &bufferDesc, static_cast<D3D12_RESOURCE_STATES>(D3D12_RESOURCE_STATE_COPY_DEST), nullptr, IID_ID3D12Resource, reinterpret_cast<void**>(buffer.GetAddressOf()));
    if (FAILED(hr)) {
        return false;
    }

    st.queryHeap = heap;
    st.readbackBuffer = buffer;

    uint64_t frequency = 0;
    if (SUCCEEDED(st.queue->GetTimestampFrequency(&frequency))) {
        st.timestampFrequency_ = frequency;
    }

    st.initialized_ = true;
    return true;
}

} // namespace

bool BeginFrameTiming() {
    FrameTimingState& st = GetFrameTimingState();
    if (!EnsureFrameTimingContext()) {
        return false;
    }
    if (st.cmdList == nullptr) {
        return false;
    }

    const uint32_t startIndex = st.nextQueryIndex_++;
    st.cmdList->BeginQuery(st.queryHeap.Get(), static_cast<D3D12_QUERY_TYPE>(D3D12_QUERY_TYPE_TIMESTAMP), startIndex);

    st.lastBeginIndex_ = startIndex;
    return true;
}

bool EndFrameTiming(FrameTiming& out) {
    FrameTimingState& st = GetFrameTimingState();
    if (!EnsureFrameTimingContext()) {
        return false;
    }
    if (st.cmdList == nullptr) {
        return false;
    }

    const uint32_t endIndex = st.nextQueryIndex_++;
    st.cmdList->EndQuery(st.queryHeap.Get(), static_cast<D3D12_QUERY_TYPE>(D3D12_QUERY_TYPE_TIMESTAMP), endIndex);

    uint64_t startTimestamp = 0;
    uint64_t endTimestamp = 0;
    double intervalMs = 0.0;
    if (!ResolveTimestampPair(st, st.lastBeginIndex_, startTimestamp, endTimestamp, intervalMs)) {
        return false;
    }

    out.startTimestamp = startTimestamp;
    out.endTimestamp = endTimestamp;
    out.intervalMs = intervalMs;
    return true;
}

bool BeginSyncTiming() {
    FrameTimingState& st = GetFrameTimingState();
    if (!EnsureFrameTimingContext()) {
        return false;
    }
    if (st.cmdList == nullptr) {
        return false;
    }

    st.syncStartIndex_ = st.nextQueryIndex_++;
    st.cmdList->BeginQuery(st.queryHeap.Get(), static_cast<D3D12_QUERY_TYPE>(D3D12_QUERY_TYPE_TIMESTAMP), st.syncStartIndex_);
    return true;
}

bool EndSyncTiming(double& outSyncMs) {
    FrameTimingState& st = GetFrameTimingState();
    if (!EnsureFrameTimingContext()) {
        return false;
    }
    if (st.cmdList == nullptr) {
        return false;
    }

    const uint32_t syncEndIndex = st.nextQueryIndex_++;
    st.cmdList->EndQuery(st.queryHeap.Get(), static_cast<D3D12_QUERY_TYPE>(D3D12_QUERY_TYPE_TIMESTAMP), syncEndIndex);

    uint64_t startTimestamp = 0;
    uint64_t endTimestamp = 0;
    double intervalMs = 0.0;
    if (!ResolveTimestampPair(st, st.syncStartIndex_, startTimestamp, endTimestamp, intervalMs)) {
        return false;
    }
    outSyncMs = intervalMs;
    return true;
}

bool BeginCompositeTiming() {
    FrameTimingState& st = GetFrameTimingState();
    if (!EnsureFrameTimingContext()) {
        return false;
    }
    if (st.cmdList == nullptr) {
        return false;
    }

    st.compositeStartIndex_ = st.nextQueryIndex_++;
    st.cmdList->BeginQuery(st.queryHeap.Get(), static_cast<D3D12_QUERY_TYPE>(D3D12_QUERY_TYPE_TIMESTAMP), st.compositeStartIndex_);
    return true;
}

bool EndCompositeTiming(double& outCompositeMs) {
    FrameTimingState& st = GetFrameTimingState();
    if (!EnsureFrameTimingContext()) {
        return false;
    }
    if (st.cmdList == nullptr) {
        return false;
    }

    const uint32_t compositeEndIndex = st.nextQueryIndex_++;
    st.cmdList->EndQuery(st.queryHeap.Get(), static_cast<D3D12_QUERY_TYPE>(D3D12_QUERY_TYPE_TIMESTAMP), compositeEndIndex);

    uint64_t startTimestamp = 0;
    uint64_t endTimestamp = 0;
    double intervalMs = 0.0;
    if (!ResolveTimestampPair(st, st.compositeStartIndex_, startTimestamp, endTimestamp, intervalMs)) {
        return false;
    }
    outCompositeMs = intervalMs;
    return true;
}

bool BeginUpscaleTiming() {
    FrameTimingState& st = GetFrameTimingState();
    if (!EnsureFrameTimingContext()) {
        return false;
    }
    if (st.cmdList == nullptr) {
        return false;
    }

    st.upscaleStartIndex_ = st.nextQueryIndex_++;
    st.cmdList->BeginQuery(st.queryHeap.Get(), static_cast<D3D12_QUERY_TYPE>(D3D12_QUERY_TYPE_TIMESTAMP), st.upscaleStartIndex_);
    return true;
}

bool EndUpscaleTiming(double& outUpscaleMs) {
    FrameTimingState& st = GetFrameTimingState();
    if (!EnsureFrameTimingContext()) {
        return false;
    }
    if (st.cmdList == nullptr) {
        return false;
    }

    const uint32_t upscaleEndIndex = st.nextQueryIndex_++;
    st.cmdList->EndQuery(st.queryHeap.Get(), static_cast<D3D12_QUERY_TYPE>(D3D12_QUERY_TYPE_TIMESTAMP), upscaleEndIndex);

    uint64_t startTimestamp = 0;
    uint64_t endTimestamp = 0;
    double intervalMs = 0.0;
    if (!ResolveTimestampPair(st, st.upscaleStartIndex_, startTimestamp, endTimestamp, intervalMs)) {
        return false;
    }
    outUpscaleMs = intervalMs;
    return true;
}

void ConfigureFrameGen(const FrameGenConfig& config) {
    FrameGenEngine engine;
    engine.Configure(config);
}

} // namespace framesplit
