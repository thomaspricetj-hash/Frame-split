# FrameSplit

Dual-GPU frame splitting + frame-generation latency smoothing.

## Concept

Two-GPU gaming rig:

- **GPU A (master)** renders the *master frame*: base + static geometry + camera. This is the anchor frame.
- **GPU B (delta)** renders the *dynamic elements*: movables, particles, RT effects, everything that changes frame-to-frame.

Final frame = composite of master + delta.

Frame generation then smooths the pipeline:

```
t=0  GPU A renders master frame (base + static)  -> anchor
t=1  GPU B renders dynamic delta                -> changes
t=2  Framegen generates / interpolates frames between anchors / deltas
t=3  Composite -> present
```

## Predictive load balancing

- The system predicts per-frame workload split between master and delta GPUs
  (`PredictFrameLoad`) based on captured frame timings.
- Heavy frames bias more work toward the master GPU (base/static pass); the delta GPU
  handles the dynamic delta.

## Goals

1. Split scene rendering between two GPUs (master / delta).
2. Use frame generation to smooth delays between the two GPUs.
3. Predictively balance load between master and delta GPUs.
4. Work with any GPU combination (config-driven master/delta assignment).

## Status

- v0.1: architecture + core scaffolding (GPU enumeration, frame timing, framegen config, load prediction).
- Framegen planning is now implemented: `FrameGenEngine::PlanFrames` builds a real schedule of generated frames (anchor + interpolated frames with per-frame master/delta load shares) and `GenerateFrames` reports the real synthesized frame count instead of a predicted value.
- Measurement subsystem: `FrameGenAssignmentMetrics` records predicted vs actual master/delta cost per frame, computes per-GPU prediction error, composite + sync cost, and keeps a rolling history. Wired through `FrameGenEngine::RecordAssignment` / `MetricsHistory` and surfaced via `AveragePredictionErrorPct`, `P95PredictionErrorPct`, `AverageCompositeCostMs`, `AverageSyncCostMs`, `AverageNetBenefitMs`.
- Forecasting diagnostics: `FrameGenEngine::DiagnoseWindow` / `PredictNextFrameCost(window, forecast)` expose mean frame cost, variance and trend (least-squares slope) plus a confidence value from the sliding window.
- Frame loop pipeline: capture -> history -> forecast -> plan -> generate -> composite -> assign -> execute -> measure -> present. `PresentFrames` is the authoritative final step that hands composed frames to Present; the frame loop consumes the presented-frame count.
- Region-reuse cache: `FrameGenEngine::RunRegionCache` decides, per frame/region, whether content is reused from source history (cache hit) or must be rendered (master/delta); cache hit/miss rates feed the effective master/delta allocation. Anchor frames are fully cache hits; synthesized frames reuse regions above forecast confidence.
- Historical resonance layer: `FrameGenEngine::EvaluateResonance` / `ApplyResonance` adjust forecast confidence through the learned `FrameResonanceState` confidence bias before cache decisions. `FrameGenEngine::RecordResonanceFeedback` folds assignment outcomes back into the bias. Frame logs now include adjusted `resonanceConfidence` and `reuseRecommended`; final summary reports `resonanceConfidenceBias`.
- Real D3D12 GPU timer integration: frame intervals, composite blit cost, cross-GPU sync cost and final upscale cost are measured through `D3D12_QUERY_TYPE_TIMESTAMP` query pairs resolved via the D3D12 readback buffer (`BeginFrameTiming`/`EndFrameTiming`, `BeginSyncTiming`/`EndSyncTiming`, `BeginCompositeTiming`/`EndCompositeTiming`, `BeginUpscaleTiming`/`EndUpscaleTiming`). The previous placeholder composite/sync constants are fallback-only.
- Low-internal-scale rendering + framegen + upscale: frame work may run at `FrameGenConfig::internalResolutionScale` (< 1.0) and composed frames may be upscaled to final resolution via `FrameGenComposite::finalUpscale` before Present; upscale cost is measured and recorded (`AverageFinalUpscaleCostMs`).
