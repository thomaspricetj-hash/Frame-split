#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace framesplit {

// Describes a physical GPU detected on the system.
struct GpuInfo {
    std::string name;
    std::string driverModel;   // e.g. "DX12", "DX11", "Vulkan"
    uint32_t  busLocation = 0;
    bool      isMaster = false; // renders base / static scene
    bool      isDelta = false; // renders dynamic changes
};

// Timing info for a single rendered frame.
struct FrameTiming {
    double   intervalMs = 0.0; // end - start
    uint64_t startTimestamp = 0;
    uint64_t endTimestamp = 0;
};

// Sliding window over captured frames (master + delta pipeline).
class FrameWindow {
public:
    static constexpr uint32_t kMaxFrames = 4;

    void Push(const FrameTiming& frame);
    const FrameTiming& Latest() const;
    bool HasFrames() const;
    uint32_t Depth() const;
    std::vector<FrameTiming> Frames() const;

private:
    FrameTiming frames_[static_cast<size_t>(kMaxFrames)];
    uint32_t count_ = 0;
    uint32_t head_ = 0; // ring buffer insertion position
};

// Frame generation modes.
enum class FrameGenMode : int {
    Off = 0,
    DLSS = 1,  // NVIDIA DLSS Frame Generation
    FSR = 2,   // AMD / FSR + NVIDIA frame generation
    Custom = 3 // custom interpolation
};

struct FrameGenConfig {
    FrameGenMode mode = FrameGenMode::Off;
    bool         enabled = false;
    uint32_t     sourceFps = 60;
    uint32_t     targetFps = 120;
    double       compositeCostMs = 0.4;
    double       syncCostMs = 0.3;
    double       internalResolutionScale = 1.0; // fraction of final resolution at which frame work executes (<1 = low-internal-scale rendering)
    bool         enableUpscale = true;           // upscale composed frames from internal to final resolution before Present
    double       finalUpscaleCostMs = 0.0;      // fallback measured cost of the internal composite -> final resolution upscale
};

// One synthesized frame in the framegen schedule.
struct FrameGenSlot {
    double   startMs = 0.0;       // absolute start time of the synthesized frame, ms
    double   endMs = 0.0;         // absolute end time of the synthesized frame, ms
    float    masterShare = 0.5f; // fraction of frame work routed to master GPU
    float    deltaShare = 0.5f;  // fraction routed to delta GPU
    bool     reuseSource = false; // true -> reuse latest source anchor instead of synthesizing
    float    interpolationProgress = 0.0f; // 0..1 position within the source anchor interval
};

// Framegen plan for a source anchor window.
struct FrameGenPlan {
    int      generatedFrames = 0; // number of frames to synthesize in the window
    int      sourceFrames = 0;    // number of source anchors covered by the window
    bool     reuseSource = false; // whether source frames are being reused
    float    masterShare = 0.5f; // default master share for synthesized frames
    float    deltaShare = 0.5f;  // default delta share for synthesized frames
    std::vector<FrameGenSlot> slots; // per-synthesized-frame schedule
};

// A composite frame: master anchor blended with delta frame(s) into a final presented frame.
struct FrameGenComposite {
    double   startMs = 0.0;
    double   endMs = 0.0;
    float    masterShare = 0.5f; // fraction of frame work routed to master GPU
    float    deltaShare = 0.5f;  // fraction routed to delta GPU
    bool     reuseSource = false; // true -> reuse latest source anchor instead of synthesizing
    float    interpolationProgress = 0.0f; // 0..1 position within the source anchor interval
    uint32_t beginRegion = 0; // first source frame index in the master/delta assignment
    uint32_t endRegion = 0;   // last source frame index in the master/delta assignment
    uint64_t frameId = 0;      // frame identifier this composite belongs to
    bool     finalUpscale = false; // true -> upscale the internal composite to final resolution before Present
};

// Region-level cache report for one composed frame: how much of the frame was reused from
// source history (cache hit) vs rendered (master/delta) vs interpolated.
struct FrameCacheReport {
    int    totalRegions = 0;    // number of regions considered for this frame
    int    reusedRegions = 0;   // regions served from source history (cache hit)
    int    renderedRegions = 0; // regions that had to be rendered (master/delta)
    double cacheHitRate = 0.0;  // reused / total
    double cacheMissRate = 0.0; // rendered / total
};

// Temporal forecasting diagnostics over a sliding window of frame timings:
// predicted cost, variance and trend feed confidence-aware scheduling decisions.
struct FrameGenForecast {
    double forecastAverageMs = 0.0; // mean frame cost over the window
    double forecastVarianceMs2 = 0.0; // variance of frame costs over the window
    double forecastTrendMs = 0.0; // per-frame cost trend (slope), positive = rising
    double confidence = 0.0; // 0..1 confidence in the forecast
};

// Resonance / historical reinforcement signal for a frame pattern.
struct FrameResonancePattern {
    double costMs = 0.0; // mean frame cost for the learned pattern
    double trendMs = 0.0; // temporal trend for the learned pattern
    float masterShare = 0.5f; // master share for the learned pattern
    float deltaShare = 0.5f;  // delta share for the learned pattern
    double confidenceBias = 0.0; // learned confidence adjustment for this pattern
};

struct FrameResonanceSignal {
    double patternCostMs = 0.0; // mean observed / predicted frame cost associated with the pattern
    double patternTrendMs = 0.0; // temporal trend associated with the pattern
    float masterShare = 0.5f; // master share associated with the pattern
    float deltaShare = 0.5f;  // delta share associated with the pattern
    double confidenceBefore = 0.0; // forecast confidence before resonance adjustment
    double confidenceAfter = 0.0; // forecast confidence after resonance adjustment
    double patternBias = 0.0; // bias learned for the matching pattern
    bool reuseRecommended = false; // whether the adjusted confidence crossed the reuse threshold
};

// Historical resonance state learned from prior frame outcomes.
struct FrameResonanceState {
    std::vector<FrameResonancePattern> patterns;
    double confidenceBias = 0.0; // fallback learned confidence adjustment
    double lastConfidenceBefore = 0.0;
    double lastConfidenceAfter = 0.0;
    double lastPatternCostMs = 0.0;
    double lastPatternTrendMs = 0.0;
    float lastMasterShare = 0.5f;
    float lastDeltaShare = 0.5f;
    bool hasLearnedPattern = false;
};

// Assignment metrics: predicted vs actual master/delta cost for a single frame.
struct FrameGenAssignmentMetrics {
    uint64_t frameId = 0;
    uint32_t beginRegion = 0;
    uint32_t endRegion = 0;
    double masterShare = 0.5;
    double deltaShare = 0.5;
    double predictedMasterMs = 0.0;
    double actualMasterMs = 0.0;
    double predictedDeltaMs = 0.0;
    double actualDeltaMs = 0.0;
    double masterErrorPct = 0.0;
    double deltaErrorPct = 0.0;
    double compositeCostMs = 0.0;
    double syncCostMs = 0.0;
    double finalUpscaleCostMs = 0.0; // measured cost of upscaling the internal composite to final resolution
    double totalPredictedMs = 0.0;
    double totalActualMs = 0.0;
    double utilizationMaster = 0.0;
    double utilizationDelta = 0.0;
};

// Result of one framegen cycle over a source anchor window: generation + compositing.
struct FrameGenCycle {
    int      generatedFrames = 0; // synthesized frames produced by the generation step
    int      compositeFrames = 0; // composite frames produced by the compositing step
    int      presentedFrames = 0; // frames handed to Present
    int      sourceFrames = 0;    // number of source anchors covered by the window
    bool     reuseSource = false; // whether source frames are being reused
    float    masterShare = 0.5f; // master share for composed frames
    float    deltaShare = 0.5f;  // delta share for composed frames
};

// Composite framegen plan: frames ready for presentation (master + delta composite).
struct FrameGenCompositePlan {
    int      compositeFrames = 0; // number of composite frames produced
    int      sourceFrames = 0;    // number of source anchors covered by the window
    bool     reuseSource = false; // whether source frames are being reused
    float    masterShare = 0.5f; // default master share for composed frames
    float    deltaShare = 0.5f;  // default delta share for composed frames
    std::vector<FrameGenComposite> composites; // per-composite-frame schedule
};

// Framegen engine: synthesizes frames between master anchors using a sliding window.
class FrameGenEngine {
public:
    FrameGenEngine();

    void Configure(const FrameGenConfig& cfg);
    bool Enabled() const;
    uint32_t SourceFps() const;
    uint32_t TargetFps() const;

    // Temporal cost forecaster: predict the next frame cost from the sliding window history.
    double PredictNextFrameCost(const FrameWindow& window) const;

    // Temporal cost forecaster: predict the next frame cost and emit forecasting diagnostics
    // (average / variance / trend / confidence) for the sliding window.
    double PredictNextFrameCost(const FrameWindow& window, FrameGenForecast& outForecast) const;

    // Temporal forecasting diagnostics over a sliding window of frame timings.
    FrameGenForecast DiagnoseWindow(const FrameWindow& window) const;

    // Evaluate the temporal forecast through the historical resonance layer.
    FrameResonanceSignal EvaluateResonance(const FrameGenForecast& forecast, float masterShare, float deltaShare) const;

    // Apply a resonance signal to a forecast confidence value.
    FrameGenForecast ApplyResonance(const FrameGenForecast& forecast, const FrameResonanceSignal& signal) const;

    // Build a framegen plan for the source anchor window [windowStartMs, windowEndMs).
    FrameGenPlan PlanFrames(double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps, const FrameWindow& window) const;

    // Number of frames that must be synthesized for the source anchor window.
    int GenerateFrames(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t targetFps) const;

    // Frame generation execution: synthesizes frames for the source anchor window using
    // the active framegen strategy (DLSS / FSR / Custom). Returns the number synthesized.
    int GenerateFramesForWindow(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t targetFps) const;

    // Composite synthesized frames into final presented frames (master + delta blend).
    FrameGenCompositePlan CompositeFrames(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps) const;

    // Run one framegen cycle over a source anchor window: plan -> generate -> composite.
    FrameGenCycle RunFrameGenCycle(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps) const;

    // Final presentation execution: composite frames into final presented frames and
    // hand them to Present. Returns the number of frames presented.
    int PresentFrames(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps) const;

    // Build an explicit master/delta work assignment from a composite frame.
    FrameGenComposite BuildAssignment(const FrameGenComposite& composite, uint64_t frameId) const;

    // Cache-aware region scheduling: decide, per region, whether the composed frame reuses
    // source history or must be rendered. Returns the cache report (hit / miss rates).
    FrameCacheReport RunRegionCache(const FrameWindow& window, double windowStartMs, double windowEndMs, uint32_t sourceFps, uint32_t targetFps, const FrameGenComposite& composite, const FrameGenForecast* forecastOverride = nullptr) const;

    // Historical reinforcement: fold one assignment outcome into the resonance state.
    void RecordResonanceFeedback(const FrameResonanceSignal& signal, const FrameGenAssignmentMetrics& metrics);

    // Measurement: record predicted vs actual execution metrics for one frame (master/delta,
    // composite + sync cost) and store the result in the rolling metrics history.
    FrameGenAssignmentMetrics RecordAssignment(const FrameGenComposite& composite, double predictedMasterMs, double predictedDeltaMs, double actualMasterMs, double actualDeltaMs, double compositeCostMs, double syncCostMs, double finalUpscaleCostMs) const;

    // Rolling history of recorded assignment metrics (oldest first).
    const std::deque<FrameGenAssignmentMetrics>& MetricsHistory() const;
    size_t MetricCount() const;
    void ClearMetricsHistory();
    const FrameGenAssignmentMetrics* LatestRecordedAssignment() const;

    // Measurement statistics over the recorded assignment metrics.
    double AveragePredictionErrorPct() const;
    double P95PredictionErrorPct() const;
    double AverageCompositeCostMs() const;
    double AverageSyncCostMs() const;
    double AverageFinalUpscaleCostMs() const;
    double AverageNetBenefitMs() const;

    // Current internal resolution scale used for frame work (<1 = low-internal-scale rendering).
    double InternalResolutionScale() const;

    // Whether composed frames are upscaled from internal to final resolution before Present.
    bool EnableUpscale() const;

    // Fallback measured cost of the internal composite -> final resolution upscale.
    double FinalUpscaleCostMs() const;

    // Current learned resonance confidence bias.
    double ResonanceConfidenceBias() const;

    // Find the closest learned resonance pattern for a frame signature.
    int FindClosestPattern(double costMs, double trendMs, float masterShare, float deltaShare) const;

private:
    FrameGenMode mode_;
    bool enabled_;
    uint32_t sourceFps_;
    uint32_t targetFps_;
    mutable std::deque<FrameGenAssignmentMetrics> metricsHistory_;
    mutable FrameResonanceState resonance_;

    double compositeCostMs_ = 0.4;
    double syncCostMs_ = 0.3;
    double internalResolutionScale_ = 1.0;
    bool   enableUpscale_ = true;
    double finalUpscaleCostMs_ = 0.0;
};

// Predicted per-frame workload split between master and delta GPU.
struct LoadPrediction {
    float masterShare = 0.5f; // fraction of frame work routed to master GPU (base/static)
    float deltaShare = 0.5f;  // fraction of frame work routed to delta GPU (dynamic delta)
};

// Predict frame load and balance between master/delta GPUs.
void PredictFrameLoad(const FrameTiming& frame, LoadPrediction& out);

// Enumerate up to `maxGpus` adapters. Assigns master/delta roles.
std::vector<GpuInfo> EnumerateGpus(uint32_t maxGpus = 2);

// Frame timing API (populated by the frame loop / D3D12 timestamp queries).
bool BeginFrameTiming();
bool EndFrameTiming(FrameTiming& out);

// Real D3D12 GPU timestamp integration: bracket the cross-GPU sync wait between the delta
// GPU signal and the master composite execution, then resolve the GPU timestamp pair to ms.
bool BeginSyncTiming();
bool EndSyncTiming(double& outSyncMs);

// Real D3D12 GPU timestamp integration: bracket the master/delta composite blit execution,
// then resolve the GPU timestamp pair to ms.
bool BeginCompositeTiming();
bool EndCompositeTiming(double& outCompositeMs);

// Real D3D12 GPU timestamp integration: bracket the upscale execution (internal composite -> final resolution).
bool BeginUpscaleTiming();
bool EndUpscaleTiming(double& outUpscaleMs);

// Framegen configuration.
void ConfigureFrameGen(const FrameGenConfig& config);

} // namespace framesplit
