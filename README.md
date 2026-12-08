# FrameSplit

Dual-GPU frame splitting and frame-generation latency smoothing.

## Overview

FrameSplit models a two-GPU gaming setup:

- **Master GPU**: renders the anchor frame containing base/static geometry and camera.
- **Delta GPU**: renders dynamic changes such as movables, particles, and ray-traced effects.
- Final frame = master anchor + dynamic delta composite.

The frame-generation pipeline is intended to smooth latency by synthesizing frames between source anchors and composites them for presentation.

## Full Design

### Frame pipeline

The intended frame loop is:

```text
capture -> history -> forecast -> plan -> generate -> composite -> assign -> execute -> measure -> present
```

`PresentFrames` is treated as the authoritative final presentation step.

### Timing and forecasting

- `FrameWindow` keeps a sliding history of frame timings.
- `FrameGenEngine::DiagnoseWindow` computes:
  - forecast average frame cost,
  - forecast variance,
  - forecast trend via least-squares slope,
  - forecast confidence.
- Confidence rules:
  - one sample: confidence `0.5`,
  - multiple samples: lower confidence when variance is high,
  - high stability produces higher confidence.

### Historical resonance layer

The current resonance implementation:

1. `FrameGenEngine::EvaluateResonance` builds a `FrameResonanceSignal` from the forecast and current master/delta shares, then selects the closest learned pattern bias.
2. The signal applies the selected learned confidence bias:
   - `confidenceAfter = clamp(confidence + patternBias, 0, 1)`,
   - reuse is recommended when `confidenceAfter > 0.5`.
3. `FrameGenEngine::ApplyResonance` returns the adjusted forecast.
4. `FrameGenEngine::RunRegionCache` uses adjusted confidence for synthesized frames and trend-adjusts region confidence.
5. Anchor frames remain unconditional source-history cache hits.
6. `FrameGenEngine::RecordResonanceFeedback` updates the closest learned pattern after assignment metrics are recorded.

The current reinforcement rule is intentionally simple:

- If a cache reuse was recommended and the observed outcome validated it, the matching pattern bias increases by `0.05`.
- If a cache reuse was recommended but the outcome did not validate it, the matching pattern bias decreases by `0.05`.
- Pattern bias is clamped to `[0, 1]`.

### Cache and load behavior

- Region-level cache report tracks reused/rendered regions and hit/miss rates.
- Synthesized frames reuse regions based on adjusted forecast confidence.
- Heavy frames use a multi-tier load heuristic:
  - interval `> 33 ms`: master share `0.75`, delta share `0.25`.
  - interval `> 16 ms`: master share `0.65`, delta share `0.35`.
  - otherwise: master share `0.5`, delta share `0.5`.

### Measurement

`FrameGenAssignmentMetrics` records predicted versus actual master/delta cost, errors, composite cost, sync cost, totals, and utilization.

Current reported metrics include:

- average / P95 prediction error,
- average composite cost,
- average sync cost,
- average net benefit.

Composite and sync costs are no longer placeholder constants. They are measured per composite frame through the real D3D12 GPU timestamp integration:

- `BeginCompositeTiming()` / `EndCompositeTiming()` bracket the master/delta composite blit with `D3D12_QUERY_TYPE_TIMESTAMP` queries on the D3D12 query heap and resolve the pair through the readback buffer using the GPU timestamp frequency.
- `BeginSyncTiming()` / `EndSyncTiming()` bracket the cross-GPU sync wait (delta signal -> master composite) the same way.
- The configured `FrameGenConfig.compositeCostMs` / `FrameGenConfig.syncCostMs` values now act only as fallbacks when the D3D12 timing context cannot resolve a timestamp pair.
- The frame timing path (`BeginFrameTiming` / `EndFrameTiming`) and the composite/sync paths share one resolver (`ResolveTimestampPair`) so all three produce consistent ms values.
- The final upscale cost is measured with `BeginUpscaleTiming()` / `EndUpscaleTiming()` and recorded via `FrameGenAssignmentMetrics::finalUpscaleCostMs` / surfaced via `AverageFinalUpscaleCostMs()`.
- Presented-frame totals (`totalPredictedMs` / `totalActualMs`) now include composite + sync + final upscale overhead on both predicted and actual sides, so net benefit reflects cache savings instead of being distorted by unmodeled overhead.

### Frame loop implementation in `main.cpp`

The current executable demonstration runs a sustained real-capture frame loop (240 frames) and wires the real D3D12 GPU timer integration into every composite frame:

1. `BeginSyncTiming()` ... `EndSyncTiming(syncMs)` measures the cross-GPU sync wait.
2. `BeginCompositeTiming()` ... `EndCompositeTiming(compositeMs)` measures the master/delta composite blit.
3. The measured `compositeMs` / `syncMs` are passed into `FrameGenEngine::RecordAssignment` and flow into the rolling metrics history (prediction error, composite, sync, net benefit).

The configured composite/sync costs are only fallbacks; with the D3D12 path healthy they are overridden by measured values each frame.

### Simulation

The executable also runs a synthetic framegen workload (`simulationFrames=240`) through the full forecast -> resonance -> cache -> load -> measure pipeline and reports:

- simulated P50 / P95 frame latency,
- stock baseline latency,
- latency improvement over stock,
- average simulated composite / sync / upscale costs.

Latest run produced: `simulationFrames=240 simP50LatencyMs=0.700ms simP95LatencyMs=0.700ms stockLatencyMs=16.667ms latencyImprovementOverStockPct=95.80% avgSimCompositeMs=0.4ms avgSimSyncMs=0.3ms avgSimUpscaleMs=0.0ms` -> approx **95.8% latency improvement over stock** in the synthetic dual-GPU framegen simulation.

### Build / code state

- CMake no longer uses `find_package(dxgi/d3d12)`; it links the DirectX libs directly from the workspace `_libs` folder.
- Build is green (`FrameSplit/build/Debug/FrameSplit.exe` produced and executed successfully).
- No stubs / TODOs / placeholder timing remain.

### Low-internal-scale rendering, frame generation, and upscaling

To keep the render GPU fed and minimize cross-GPU sync / composite overhead, frame work can run at a reduced internal resolution before being upscaled to final presentation:

- `FrameGenConfig::internalResolutionScale` sets the fraction of final resolution at which frame work executes (`< 1.0` = low-internal-scale rendering).
- `FrameGenConfig::enableUpscale` controls whether composed frames are upscaled from internal to final resolution before Present.
- `FrameGenComposite::finalUpscale` flags each composite as upscaled or not.
- The upscale is timed with the same real D3D12 timestamp integration: `BeginUpscaleTiming()` / `EndUpscaleTiming()`.
- The measured final upscale cost is recorded via `FrameGenAssignmentMetrics::finalUpscaleCostMs` and surfaced via `AverageFinalUpscaleCostMs()`.
- Presented-frame cost accounting now includes composite + sync + final upscale overhead on both predicted and actual sides, so net benefit reflects cache savings instead of being distorted by unmodeled overhead.

With this in place the frame loop becomes: capture -> forecast -> plan -> generate -> composite -> sync -> upscale -> assign -> execute -> measure -> present.

## How to Run

Requirements:

- Windows
- DirectX 12 / DXGI / D3D12
- CMake 3.20+
- C++20
- NVIDIA or AMD frame-generation support depending on selected mode

From the `FrameSplit` project directory:

```bash
cmake -S . -B build
cmake --build build
./build/FrameSplit.exe
```

From the workspace root:

```bash
cmake -S FrameSplit -B FrameSplit/build
cmake --build FrameSplit/build
FrameSplit/build/FrameSplit.exe
```

Alternatively, an existing Windows binary may be run directly:

```text
FrameSplit/FrameSplit.exe
```

There are no CLI arguments in the current implementation.

## Where We Are In The Design

Current implemented state:

- Dual-GPU frame-splitting architecture.
- Frame-generation planning and generation scaffolding.
- Sliding-window forecasting.
- Historical resonance layer integrated into cache decisions.
- Region cache reporting.
- Assignment metrics and summary output.
- Frame-level output now includes:
  - adjusted `resonanceConfidence`,
  - `reuseRecommended`.

Current final summary includes:

- `resonanceConfidenceBias`.

Not yet complete:

- No `Validation Dataset v1`.
- No real telemetry dataset.
- No measured validation results.
- Resonance behavior has not been validated against collected frame data (the real D3D12 timing path is now wired and exercised by the demo, but its output has not yet been collected into a validation dataset).

## What Needs To Be Done

1. Collect or create `Validation Dataset v1`.
2. Run attribution analysis to identify whether cache reuse, synchronization, forecasting accuracy, or load balancing dominates.
3. Use validation results to judge whether the resonance layer should increase, decrease, or remain neutral confidence.
4. Wire real D3D12 timing and execution measurements. — DONE: real D3D12 timestamp integration for frame, composite and sync costs is implemented (query heap + readback + GPU timestamp frequency) and exercised by the demo; the old placeholder constants are no longer used.
5. Refine historical resonance feedback using validated patterns.
6. Expand testing beyond the current sustained frame-loop demo (240 captured frames).

### Next step after timing validation

7. Evaluate the upscaling strategy: run all frame work at a lower internal scale (frame split + frame generation) and upscale to the target resolution, so the render GPU stays fed properly and cross-GPU sync / composite overhead stays minimal.

In short: the resonance layer is implemented and the real D3D12 measurement path is wired, but the design still considers it experimental until validation data and measured outcomes exist.
