# NVIDIA CUDA qualification

## Hardware and model

- Linux host with NVIDIA GeForce RTX 5090 (32 GB), driver `620.73.04`, and AMD Ryzen 7 5800X3D.
- NVIDIA Triton `26.08-py3`, image `nvcr.io/nvidia/tritonserver@sha256:9185ba5b33d2c85c9204b208957b4bbfc6b2b89066efc9192e0f60c2ab58cec0`, with one visible GPU. Native gateway built in Release mode.
- HolosTTS streaming FP32 ONNX at `5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f`. The provisioning script verified the SHA-256 of all four original graphs. The batch graph was derived with ONNX `1.22.0`.
- NVIDIA ModelConfig parsed both repositories and real Triton served the versioned GPU instances. `nvidia-smi` reported the isolated workers as CUDA compute processes, with 1,832 MiB for singleton and 2,324 MiB for batch 4 in the sampled run.

## Numerical equivalence and Reader API

Four distinct synthetic decoder inputs were sent through both the original CUDA decoder and the vectorized CUDA decoder at 16, 40 and 80 frames per row. Output shape and row ordering were preserved. Maximum absolute sample deltas were respectively `3.76e-5`, `1.76e-4` and `1.98e-4` on the original floating-point PCM scale. RMS delta stayed below `3.4e-6`.

The [real HTTPS fixture](../native/tests/triton_cuda_http.py) used an isolated token and trusted IP SAN on loopback. Prepared Play produced 123,240 frames of non-silent mono PCM16 at 24 kHz in all modes. Keyed Save published 258,960 frames across the original two blocks, including the 260 ms pause after each block. WAV/index/ready content SHA-256s, original IDs, offsets and retries were verified. Identical request bytes returned the same receipt and modified bytes with the same key returned 409.

## Matched warm measurements

Medians of five runs per mode on one synthetic Ukrainian sentence for Play and two blocks with that sentence for Save. First PCM and completion are measured by the HTTPS client. Save includes gateway admission, synthesis, publication and the fixture’s 10 ms polling interval. CPU uses four live threads and one offline thread, as in the normal gateway configuration.

| Mode | Play first PCM | Play completion | Save ready | Save decoder executions across five jobs |
| --- | ---: | ---: | ---: | --- |
| Direct CPU | 217.48 ms | 1,012.21 ms | 5,857.14 ms | In-process |
| CUDA singleton | 14.46 ms | 39.87 ms | 91.48 ms | 60 × 1 |
| CUDA batch 2 | 14.95 ms | 46.19 ms | 67.92 ms | 30 × 2 |
| CUDA batch 4 | 14.97 ms | 45.50 ms | 177.04 ms | 10 × 2 and 10 × 4 |

Batch 2 halved decoder executions and reduced Save time by about 26% relative to the CUDA singleton worker in this fixture. Batch 4 took longer despite fewer executions. Keep the singleton default and choose a batch size using target-hardware measurements. These timings are for a warm, isolated host and short passages. They do not establish cold or concurrent throughput on other hardware.

## Additional profiles

- The NVIDIA worker accepted the largest supported decoder input (8 rows × 80 frames), producing 8 × 48,000 finite samples. Startup failed with the expected configuration error when the requested batch limit differed from the configured limit.
- With the optional native add-on build, authenticated HTTPS verified the 37-preset mixed catalog, synthetic WAV enrollment and removal, Play and keyed Save with a private CUDA Holos voice, a CPU Supertonic role and the 48 kHz FlashSR profile. The fixture also verified stale recipe rejection, Dynamic Emotions analysis and the exact pacing recipe on Save. Contextual Stress loaded its existing operator-provisioned profile.
