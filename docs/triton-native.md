# NVIDIA Triton with the ONNX Runtime backend

The C++ gateway serves the mobile PCM contract and owns text preparation, tensor
orchestration, cancellation between inference calls, and windowed audio streaming.
Triton is only an internal numerical worker. It receives prepared token and
floating-point tensors, not the book as a plain-text request. Still restrict access
to the internal inference and metrics ports; models, tensors and operational
metrics are not public endpoints.

## Select the gateway backend

| Gateway backend | Holos Play | Holos Save Audio |
| --- | --- | --- |
| `cpu` (default) | In-process ONNX Runtime CPU | Separate in-process CPU sessions |
| `triton` (legacy) | Stock Triton worker | In-process CPU |
| `triton-cuda` | NVIDIA worker, one decoder window per request for incremental playback | NVIDIA worker, up to the configured limit of same-width decoder windows per request |

`triton-cuda` validates the versioned model configuration for all four stages:
ONNX Runtime, GPU instances, and the expected batching contract. The gateway
runs a synthetic PCM startup probe and fails closed if the worker is absent or
incompatible. A worker failure during a render follows the existing Play /
Save failure paths. Select `cpu` explicitly to roll back. Existing CPU and
legacy Triton recipes remain stable. CUDA and CUDA-batch use distinct backend
names and recipes, so Reader can use existing capability discovery and saved
audio validation without an API version bump.

GPU mode accelerates the pinned FP32 HolosTTS graph pipeline. Text preparation,
PCM conversion, WAV publication, FlashSR, the private Voice Encoder, the
Contextual Stress and Dynamic Emotions classifiers, and Supertonic 3 remain CPU
operations. Mixed plans can use both CUDA Holos and CPU Supertonic. ONNX Runtime
may place individual graph operators on the CPU.

## Prepare an immutable repository

Provision the official HolosTTS **streaming ONNX bundle** at revision
`5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f` first. The C++ gateway uses the
manifest and preset voice artifacts separately; the generated Triton repository
contains only the four validated graphs and their configurations. Keep both
repositories and the shared operator assets on read-only mounts at runtime.

```sh
python3 native/tools/provision_triton.py ./models/onnx ./triton-models --device gpu
# Optional: install onnx in a provisioning venv (qualification used 1.22.0).
python3 native/tools/provision_triton.py ./models/onnx ./triton-batch-models \
  --device gpu --decoder-batch-size 4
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
label that test a CUDA run. `--gpu-id` selects the ordinal visible to Triton and
defaults to 0.

For batch sizes 2–8, provisioning verifies the upstream decoder digest before
deriving `holos_decoder_batch/1/model.onnx` with the same weights. Only that
decoder gets a leading, dynamic batch dimension. The gateway applies each
window's frame-to-token alignment before packing the tensor, and unpacks PCM
by window in the original order. Encoder, prosody and excitation source remain
single-utterance calls. Batch provisioning requires the Python `onnx` package.
Serving uses native binaries and the ONNX Runtime backend.

Save groups windows within one utterance, so a single Save job is sufficient
to use the batch path. Triton may also combine compatible requests from the
separate live and offline workers when their shapes match. Its decoder batch
queue waits at most 1 ms to form a batch when a model instance is available,
accepts up to eight waiting requests, and rejects requests that exceed its
2 s queue timeout policy. Existing gateway admission limits still apply.
Start with the singleton worker. Enable batching after measuring its latency and
VRAM trade-off on the target hardware and workload.

See NVIDIA's [model repository](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/user_guide/model_repository.html)
and [ONNX Runtime backend](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/onnxruntime_backend/README.html).

## Start an isolated worker

Choose a tested NGC digest compatible with the target NVIDIA driver and device.
Review the [Triton release notes](https://docs.nvidia.com/deeplearning/triton-inference-server/release-notes/index.html) for ONNX Runtime, CUDA and driver compatibility. A suitably configured Linux host needs
[NVIDIA Container Toolkit](https://docs.nvidia.com/datacenter/cloud-native/container-toolkit/latest/).
Check host compatibility before choosing a version; do not assume an older GPU
or native Windows setup meets CUDA requirements.

```sh
# Set TRITON_IMAGE to a driver-compatible, tested nvcr.io image and digest.
: "${TRITON_IMAGE:?set the pinned nvcr.io Triton image}"
docker network create --internal holos-inference
docker run --rm --name holos-triton --network holos-inference --gpus all \
  --mount "type=bind,src=$(pwd)/triton-batch-models,dst=/models,readonly" \
  "$TRITON_IMAGE" \
  tritonserver --model-repository=/models --model-control-mode=none \
    --disable-auto-complete-config --strict-readiness=true \
    --allow-grpc=false --allow-metrics=true --log-verbose=0
```

Place the native gateway on the same private network and set its internal
Triton endpoint to `http://holos-triton:8000`. Set `HOLOS_BACKEND=triton-cuda`,
`HOLOS_TRITON_DECODER_BATCH=4` and `HOLOS_OFFLINE=1` with the usual bearer
token file. The gateway batch limit must match the provisioned model. For
the singleton repository use `HOLOS_TRITON_DECODER_BATCH=1` (the default).
Publish only the gateway's authorized HTTP port behind the existing HTTPS
ingress. Do not publish Triton's 8000/8002 ports, enable model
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

## Validate on the deployment GPU

Use a disposable worker with its HTTP port mapped exclusively to host
loopback for this fixture. Set `BATCH_WORKER` and optionally
`SINGLETON_WORKER` to `http://127.0.0.1:<mapped-port>`.

```sh
python3 -B native/tests/triton_cuda_http.py /path/to/holos-reader-server \
  /path/to/models/onnx /path/to/libonnxruntime.so --compare-cpu \
  --singleton "$SINGLETON_WORKER" --batched "$BATCH_WORKER" --batch-size 4
```

The fixture uses the same synthetic text on each backend and a temporary IP-SAN
HTTPS certificate and token. It checks prepared Play, keyed Save and Retry,
artifact checksums, original IDs and 260 ms pauses. With an idle dedicated
worker it also checks that live sends singleton requests and that Save creates
actual executions of size greater than one in versioned Triton statistics.
Report warm client-side first PCM and completion separately from Save
publication. Use `nvidia-smi pmon` or a provider profiler to confirm GPU work.
Keep those metrics inside the operator network.

The regular native CTests cover wire shapes, alignment, response split order,
and incompatible startup configuration using a controlled peer. See the
[CUDA qualification](triton-cuda-qualification.md) for the hardware run.
