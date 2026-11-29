# Experimental native Triton decoupled route

This is a separate candidate, not the stock Triton ONNX runtime deployment described in [triton-native.md](triton-native.md). `libtriton_tts_cpp.so` shares the native HolosTTS C++ frontend, model execution and streaming sample windows. It is not a Python Triton model, Piper adapter, HTTP endpoint, or additional Android backend. The plugin owns its ORT provider configuration; Triton's stock ONNX `optimization` block does not configure it.

## Build and stage

Choose a verified NVIDIA target container and match the public headers and native toolchain to it. The local compilation used the [Triton r26.08 SDK](https://github.com/triton-inference-server/core/tree/r26.08/include/triton/core) public headers (backend API 1.19). It is not proof of a deployment ABI: rebuild with the target runtime's matching SDK, distro, C++ standard library and compatible native ORT/CUDA libraries. The host symbols are resolved by Triton at load time.

```sh
# TRITON_SDK_INCLUDE points at a directory containing triton/core/tritonbackend.h.
cmake -S native -B build/custom -DCMAKE_BUILD_TYPE=Release \
  -DHOLOS_ORT_INCLUDE="$PWD/.local/ort/include" \
  -DHOLOS_TRITON_SDK_INCLUDE="$TRITON_SDK_INCLUDE"
cmake --build build/custom --target triton_tts_cpp holos_custom_abi
```

Deploy under `<backend-dir>/tts_cpp/libtriton_tts_cpp.so` without replacing other stock backend files. Stage a **separate** repository with `holos_tts_cpp/config.pbtxt` from `native/triton-custom/cpu` or `gpu`, and `holos_tts_cpp/1/` containing the verified native Holos ONNX staging assets. Set `HOLOS_CUSTOM_ORT_LIBRARY` to the absolute native ORT shared library inside the worker, not to the backend plugin. CPU and GPU use separate configurations and the latter needs CUDA EP, matching provider shared libraries, NVIDIA userspace libraries and host driver passthrough. CUDA attempts initialization on the configured Triton GPU ordinal; it does not replace the instance with CPU if the EP cannot initialize. CPU placement of individual nodes is possible. Do not label it accelerated without measuring real decoder kernels.

## Wire and lifecycle

- **Transport:** Triton native bidirectional gRPC streaming, `ModelStreamInfer` for model `holos_tts_cpp`, version 1. Ordinary unary inference and the stock Triton HTTP route do not transport decoupled model responses. Keep this endpoint internal; do not expose the Triton ports directly or send book text to an untrusted worker. The Android-facing gateway remains HTTP PCM and does not bridge to this plugin yet.
- **Input:** required `text` (one UTF-8 TYPE_STRING element); optional `voice` (one TYPE_STRING, only `holos-uk`, default that voice); optional `speed` (one FP32, 0.5–2.5, default 1). Client serializes one BYTES element using the Triton protocol.
- **Output:** at least request `audio`, one non-empty INT16 tensor per emitted PCM chunk; optionally request `sample_rate` (24000, INT32) alongside it. Individual chunks do not imply completion. Enable empty final responses (`triton_enable_empty_final_response`) so the client can verify the final flag. Handle request errors and gRPC cancellation separately; never play a partially successful stream as completed.
- **Work bound:** one synchronous inference per instance, no detached requests or plugin queue; up to 2,000 UTF-8 scalars/8,000 bytes, capped response budget of 120 seconds and a 60-second boundary-checked processing deadline. Cancellation stops after the current native call. No forced GPU kernel cancellation. Triton/gRPC can buffer data for slow peers; these are backend limits, not proof of end-to-end backpressure. Cap ingress concurrency and queueing separately before enabling untrusted users or more instances.
- **Ownership:** retain request during streaming, release once after final response. Exactly one final marker is attempted (normal/cancel: flags-only; error: final error response). No book text, credentials or decoder errors are logged by the adapter.

See NVIDIA's [decoupled models](https://docs.nvidia.com/deeplearning/triton-inference-server/user-guide/docs/user_guide/decoupled_models.html), [backend API](https://github.com/triton-inference-server/backend) and [cancellation guide](https://github.com/triton-inference-server/server/blob/main/docs/user_guide/request_cancellation.md).

## Gate before use

The native plugin compiled locally. The mock ABI harness exercises real CPU ORT, PCM, cancellation, final response and release without an NVIDIA server. Local harness invocation is `build/custom/holos_custom_abi <model-root-with-1-directory> <pinned-cpu-ort-so>`. This does not validate NVIDIA Triton, gRPC scheduling, slow-peer behavior, a container, CUDA, sound quality on device, or production behavior. Add a real CPU Triton baseline and matched NVIDIA profiling before rollout. Treat any TensorRT implementation as a separate experimental gate; do not use the stock ONNX configuration override for this plugin.
