# Operator-provisioned Contextual Stress

This optional native profile runs the real FP32 Ukrainian homograph model using the pinned tokenizer and protected prepared-text positions. It is off by default. The upstream model can choose the wrong meaning for «за́мок / замо́к». Reader keeps author and user accents outside the eligible positions and verifies the complete returned batch before applying any changes.

Build with `-DHOLOS_ENABLE_CONTEXTUAL_STRESS=ON`. Start the Holos server with the CPU or `triton-cuda` backend on loopback with prepared Play and offline rendering enabled, a bearer token file, and `--contextual-stress-manifest /absolute/path/contextual.json`. Use a separately configured trusted HTTPS ingress for Reader. The optional profile is omitted if configuration or model initialization fails, allowing ordinary narration to continue. It is separate from the legacy static stress dictionary.

The Docker build also supports this feature with `docker build --build-arg HOLOS_BUILD_ONNX_ADDONS=ON -t holos-reader-server:addons .`. Bind-mount the operator-reviewed manifest, graph, tokenizer and terms read-only. Use their paths inside the container in the manifest.

For Docker deployments that keep HTTPS termination outside the gateway container, terminate HTTPS in a private upstream proxy. A TCP relay can share the gateway container's network namespace and forward its private bridge address to the gateway's loopback listener. Bind the relay only to that bridge address and keep the bridge internal. Point the HTTPS proxy to the relay. Keep gateway authentication enabled, publish only the HTTPS ingress, and leave the gateway itself bound to loopback.

For example, after creating the gateway container with its read-only model and token mounts and `HOLOS_BIND=127.0.0.1`, use a relay image with a verified `socat` binary as its entry point.

```sh
docker run -d --name reader-contextual-relay \
  --network container:reader-gateway --user 10001:10001 \
  --cap-drop ALL --security-opt no-new-privileges --read-only \
  reader-relay \
  "TCP4-LISTEN:8787,bind=$READER_INTERNAL_BRIDGE_IP,reuseaddr,fork" \
  TCP4:127.0.0.1:8787
```

Start the relay after the gateway container exists. Verify authenticated capabilities through the trusted HTTPS origin before enabling Contextual Stress in Reader. A HomePC private test deployment verified the pinned FP32 model and tokenizer, a digest-bound prepared analysis, both adaptive FlashSR voices, a 48 kHz WAV, and byte-identical keyed Retry through this layout.

The manifest uses these fields. Every path must be an absolute canonical local file. Review the authoritative terms for the model and tokenizer before setting the attestation to true.

```json
{
  "graph": "/absolute/path/stress-fp32.onnx",
  "tokenizer": "/absolute/path/tokenizer.json",
  "terms": "/absolute/path/authoritative-terms.txt",
  "operatorReviewedExactTermsForLocalUse": false
}
```

The known FP32 export is 440,469,851 bytes, SHA-256 `d7a803503e7db3964872f1b3acf9297318a149e05c708ce7f248ab62b077b80c`. The tokenizer is 2,367,360 bytes, SHA-256 `f0613bf3cc01f740ef6d0da6c4dea3ab3fd5a1fd64a202c1b4d79c21e5333332`. The source checkpoint is [aloudreader/uk-stress-token-classifier at d2795e0](https://huggingface.co/aloudreader/uk-stress-token-classifier/tree/d2795e0c32154ba284248729f35362de135b0d72). The snapshot lists an Apache-2.0 tag, but its exact LICENSE/NOTICE and the base checkpoint terms still require operator review. The server does not acquire or distribute weights.

A provisioned server offers `contextualStressPrepared` on authenticated capabilities. Its `POST /v1/contextual-stress-prepared` takes a bounded set of already prepared segments and eligible word spans, resolves only listed vowel positions, and returns a digest-bound response. A failed or cancelled analysis returns no partial decisions. The normal synthesis endpoints still receive Reader-final text.

Authenticated requests to the prepared resolver return `422 contextual_stress_unavailable` when the profile could not start. This includes clients holding capabilities from before the failure.
