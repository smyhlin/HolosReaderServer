# Serving and export roadmap

[Reader API v1](reader-api-v1.md) defines the available behavior. [Offline chapters](offline-chapters.md) records the tested cache layout, both real CPU pipelines and the initial mixed-load measurements.

## Compare inference backends

Measure direct native ONNX Runtime CPU first. Add stock Triton with CPU execution to isolate the transport and process hop, then compare stock Triton/ORT CUDA and the experimental custom backend on the same compatible device. Pin the models, voice, text, stress, speed and resource limits. Capture cold readiness separately from warm time to first PCM. Collect p50/p95 first PCM, chunk gaps, completion, real-time factor, queueing, rejects, CPU use and RAM/VRAM. Verify execution providers and kernels before attributing a result to hardware.

Queue concurrency and model batching are independent. The current native jobs rotate at chapter boundaries and keep live synthesis on a separate engine. Measure concurrency and tail latency before raising limits. Keep Triton dynamic batching off until profiles, masks, offsets and output unpacking are defined for variable-length tensors. Treat TensorRT as a separate experiment with its own shape coverage and regression measurements.

## Extend offline export

The current worker renders mono WAV and Android cache metadata in original block order. Jobs have bounded input, retention and audio size, use a shared operator token, and live for one server process. Completed chapters can be imported progressively while other chapters render.

Future work includes restart recovery, more efficient chapter transfer, a larger bounded ingestion flow for unusually long chapters, and scoped ownership if serving unrelated users. Preserve recipe snapshots, identity, ordering and atomic cache publication when extending the protocol. Any new output format needs its own compatibility and encoder tests. Keep live latency and spool cleanup visible in mixed workloads.

## Optional server-side ONNX add-ons

Backlog for [HolosReader #142](https://github.com/smyhlin/HolosReader/issues/142). Install and execute optional remote processing on the server. The Android remote client negotiates capabilities and consumes audio. It does not download model weights for remote playback or rendering.

Proposed v1-compatible extension for Reader coordination. Add optional fields without changing base requests. Describe supported add-on combinations per effective engine, voice, and operation (live or Save Audio). Use stable IDs such as `contextual-stress`, `emotion-pacing` and `flashsr` after agreeing on semantics. Advertise a combination only after the required assets have been verified, sessions initialize, and the corresponding route can produce valid output. Keep unavailable features absent.

Validate requested IDs, parameters and combinations before admitting synthesis or a job. Keep the existing base recipe as the default for clients that omit options. Return the effective configuration and recipe with the actual output rate. Include output-affecting add-ons, ordering and asset revisions in the recipe/cache identity. Reject stale or unsupported requests explicitly. Coordinate the request and capability schema with Reader before shipping the first add-on.

For each implemented combination verify live cancellation, first PCM, chunk gaps, pacing, buffering, output format and Save Audio cache validation. Compare base and add-on paths with the same synthetic text and record the added latency. The isolated [FlashSR profile](flashsr-profile.md) is the first verified native profile (not deployed). Contextual Stress and Emotion Pacing remain unqualified. See the [asset and compatibility evidence](addon-parity-qualification.md) for verified graph availability, preprocessing ownership, and remaining gates.

## Adaptive remote narration

The [adaptive voice checkpoint](adaptive-voice-parity.md) records the opt-in prepared v1 server contract and two-voice qualification for live playback and Save Audio under #142. Reader integration and physical device acceptance are separate.

## Model precision policy

Use unquantized FP32 weights as the quality-first default and comparison reference for compatible installed models and ONNX add-ons. A lower-precision artifact or execution mode requires explicit operator selection. If the requested combination is unavailable or fails verification, report it and keep the selected identity explicit. Never silently substitute a different precision.

Report three independent properties. Weight precision comes from inspecting the exact digest-pinned ONNX files, including initializers and quantization operators. Runtime arithmetic depends on the active provider, optimized graph and kernel settings. Advertise only verified settings and leave effective arithmetic unknown where it cannot be verified. Audio encoding remains PCM16 for the live protocol and WAV cache, independent of inference precision. Include output-affecting model, add-on and provider configuration in the effective recipe. Preserve existing capability fields for older clients.

The staged HolosTTS and Supertonic 3 CPU graphs were inspected for initializer types. All top-level initializers were FLOAT or INT64. The top-level graphs had no quantization operators, MatMulInteger, or ConvInteger. INT64 entries are graph data and do not imply quantized weights. The CPU fixtures loaded the pinned graphs and produced audio. These observations do not certify every optimized operator, accelerator kernel, or future add-on.
