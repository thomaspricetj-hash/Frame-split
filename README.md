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

1. `FrameGenEngine::EvaluateResonance` builds a `FrameResonanceSignal` from the forecast and current master/delta shares.
2. The signal applies the learned confidence bias:
   - `confidenceAfter = clamp(confidence + resonanceConfidenceBias, 0, 1)`,
   - reuse is recommended when `confidenceAfter > 0.5`.
3. `FrameGenEngine::ApplyResonance` returns the adjusted forecast.
4. `FrameGenEngine::RunRegionCache` uses adjusted confidence for synthesized frames.
5. Anchor frames remain unconditional source-history cache hits.
6. `FrameGenEngine::RecordResonanceFeedback` updates the learned bias after assignment metrics are recorded.

The current reinforcement rule is intentionally simple:

- If a cache reuse was recommended and the observed outcome validated it, confidence bias increases by `0.05`.
- If a cache reuse was recommended but the outcome did not validate it, confidence bias decreases by `0.05`.
- Bias is clamped to `[0, 1]`.

### Cache and load behavior

- Region-level cache report tracks reused/rendered regions and hit/miss rates.
- Synthesized frames reuse regions based on adjusted forecast confidence.
- Heavy frames bias load toward master:
  - interval `> 16 ms`: master share `0.65`, delta share `0.35`.
  - otherwise: master share `0.5`, delta share `0.5`.

### Measurement

`FrameGenAssignmentMetrics` records predicted versus actual master/delta cost, errors, composite cost, sync cost, totals, and utilization.

Current reported metrics include:

- average / P95 prediction error,
- average composite cost,
- average sync cost,
- average net benefit.

### Frame loop implementation in `main.cpp`

The current executable demonstration runs two source anchors and uses placeholder composite/sync costs (`0.4 ms` and `0.3 ms`) until real D3D12 timing is wired.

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
- No real D3D12 timestamp/GPU timer integration.
- Placeholder composite and sync costs.
- Resonance behavior has not been validated against collected frame data.

## What Needs To Be Done

1. Collect or create `Validation Dataset v1`.
2. Run attribution analysis to identify whether cache reuse, synchronization, forecasting accuracy, or load balancing dominates.
3. Use validation results to judge whether the resonance layer should increase, decrease, or remain neutral confidence.
4. Wire real D3D12 timing and execution measurements.
5. Refine historical resonance feedback using validated patterns.
6. Expand testing beyond the current two-anchor demo.

In short: the resonance layer is now implemented, but the design still considers it experimental until validation data and measured outcomes exist.
