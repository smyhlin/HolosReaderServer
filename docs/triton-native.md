# NVIDIA Triton with the ONNX Runtime backend

The C++ gateway serves the mobile PCM contract and owns text preparation, tensor
orchestration, cancellation between inference calls, and windowed audio streaming.
Triton is only an internal numerical worker. It receives prepared token and
floating-point tensors, not the book as a plain-text request. Still restrict access
to the internal inference and metrics ports; models, tensors and operational
metrics are not public endpoints.

## Prepare an immutable repository

Provision the official HolosTTS **streaming ONNX bundle** at revision
`5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f` first. The C++ gateway uses the
manifest and preset voice artifacts separately; the generated Triton repository
contains only the four validated graphs and their configurations.

```sh
python3 native/tools/provision_triton.py ./models/onnx ./triton-models --device gpu
# Optional: use an alternate ordinal as seen inside the container.
# python3 native/tools/provision_triton.py ./models/onnx ./triton-models --device gpu --gpu-id 1
```

This offline command copies and hashes each pinned graph before placing all four
into the new repository. It will not overwrite an existing deployment. The
layout is `holos_encoder/1/model.onnx`, `holos_prosody/1/model.onnx`,
`holos_source/1/model.onnx`, and `holos_decoder_window/1/model.onnx`, each with
`config.pbtxt` in its own model root. The checked configuration specifies actual
tensor shapes and dtypes, version 1 only, one instance per stage on one NVIDIA
GPU, `max_batch_size: 0`, and no TensorRT execution provider override. Upstream
symbols such as token and frame length become Triton's `-1`; the graph's leading
dimension of 1 is not Triton's batching dimension. For CPU-only protocol testing
on a Triton host, generate a separate repository with `--device cpu`. Do not
label that test a CUDA run.

See NVIDIA's [model repository](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/user_guide/model_repository.html)
and [ONNX Runtime backend](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/onnxruntime_backend/README.html).

## Start an isolated worker

The following is a target deployment command, not a container tested by this
change. Choose an NGC tag supported by the target NVIDIA driver and device.
Review the [Triton release notes](https://docs.nvidia.com/deeplearning/triton-inference-server/release-notes/index.html) for ONNX Runtime, CUDA and driver compatibility. A suitably configured Linux host needs
[NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/latest/).
Check host compatibility before choosing a version; do not assume an older GPU
or native Windows setup meets CUDA requirements.

```sh
# Set TRITON_IMAGE to a driver-compatible, tested nvcr.io image and digest.
: "${TRITON_IMAGE:?set the pinned nvcr.io Triton image}"
docker network create --internal holos-inference
docker run --rm --name holos-triton --network holos-inference --gpus all \
  --mount "type=bind,src=$(pwd)/triton-models,dst=/models,readonly" \
  "$TRITON_IMAGE" \
  tritonserver --model-repository=/models --model-control-mode=none \
    --disable-auto-complete-config --strict-readiness=true \
    --allow-grpc=false --allow-metrics=true --log-verbose=0
```

Place the native gateway on the same private network and set its internal
Triton endpoint to `http://holos-triton:8000`. Publish only the gateway's
authorized HTTP port. Do not publish Triton's 8000/8002 ports, enable model
control APIs or request traces, or connect untrusted containers to the internal
network. Check `nvcr.io` image digest and retain upstream licenses before
deploying or redistributing an image. The NVIDIA image may include Python
components but no Python serving process or Triton Python backend is used here.

The gateway uses a pinned `POST /v2/models/<name>/versions/1/infer` with
[NVIDIA's binary tensor extension](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/protocol/extension_binary_data.html).
There are no decoupled responses and no required ensemble. Stream requests stay
bounded in the gateway. A client disconnect stops later window RPCs; an ordinary
ONNX backend HTTP call already in flight may finish before its resources are
released. No device-side mid-kernel cancellation is promised.

## Verify before calling it accelerated

1. Inside the private network, require `GET /v2/health/live`,
   `GET /v2/health/ready` and `GET /v2/models/<name>/versions/1/ready` for all
   four stages. The C++ client performs the version-specific readiness checks.
   Readiness verifies that the configured models loaded, not that each operator
   executes on a GPU.
2. Run the same synthetic Ukrainian audio sample locally and through Triton.
   Check PCM format, sample counts, no invalid/silent audio, voice/source
   quality, edge windows, and long/short phrases. If model source excitation is
   stochastic, compare suitable tolerances and perceptual output rather than
   requiring raw PCM hashes.
3. Observe internal `http://holos-triton:8002/metrics` and model statistics
   before and after. Correlate decoder requests with actual GPU activity on
   the host (or a provider profiler when available). Distinguish CPU-assigned
   operators from CUDA work; do not infer CUDA acceleration from readiness alone.
   Do not expose these metrics to reader clients.
4. Record cold and warm time to first PCM, total time, P95 under load, real-time
   factor and memory/VRAM on the deployed hardware. Keep batching disabled until
   exact shape compatibility and beneficial first-audio latency have been
   measured. Enable TensorRT EP only in a separately vetted model config after
   dynamic shape ranges, quality and throughput/latency have been tested.

The development runner had neither a Triton runtime/container engine nor a GPU.
The generated repository and stage metadata can be validated statically and the
HTTP client can be tested against a local simulated Triton endpoint. Those tests
do not verify the GPU deployment or provider performance.
