# ONNX add-on qualification on HomePC

This record covers the Contextual Stress FP32 resolver and the Dynamic Emotions INT8 paragraph profile. Both are opt-in. Model files are operator-provisioned. Keep the graphs, tokenizer files, private ingress configuration, and bearer token outside the repository and CI artifacts.

## Contextual Stress FP32

The [classifier card at d2795e0](https://huggingface.co/aloudreader/uk-stress-token-classifier/blob/d2795e0c32154ba284248729f35362de135b0d72/README.md) identifies the Ukrainian XLM-RoBERTa base, the `model.safetensors` encoder, and the `head.pt` vowel-ordinal head. The base [card snapshot at e68ebff](https://huggingface.co/ukr-models/xlm-roberta-base-uk/blob/e68ebff4c43f1a9db1027f728508a984b34dd224/README.md) describes its reduced XLM-RoBERTa vocabulary. It labels the base checkpoint MIT and does not identify the precise base revision used during fine-tuning. Both snapshots publish the same SentencePiece asset with SHA-256 `e60d59d103a3650d675c36c75b3a9c4b47e2c494eeea699f21ccd6e055f78feb`. The classifier snapshot supplies the mounted `tokenizer.json`, whose SHA-256 matches the downloaded upstream file.

The [Reader export tool](https://github.com/smyhlin/HolosReader/blob/18ca0e0fa36f3c93e96747f053c6ee368b1e1312/tools/export_stress_onnx.py) describes an FP32 export that wraps the encoder and vowel head, pools the target word, and emits ONNX opset 17. It fetches from a repository name without an immutable revision and does not establish byte-for-byte reproduction of the mounted graph. The mounted graph reports PyTorch 2.8.0 and ONNX opset 17, with inputs `input_ids`, `attention_mask` and `word_mask`, and output `logits`. It carries no model provenance metadata. The exact graph is identified by the runtime pin below.

| Mounted artifact | Bytes | SHA-256 |
| --- | ---: | --- |
| `stress-fp32.onnx` | 440,469,851 | `d7a803503e7db3964872f1b3acf9297318a149e05c708ce7f248ab62b077b80c` |
| `tokenizer.json` | 2,367,360 | `f0613bf3cc01f740ef6d0da6c4dea3ab3fd5a1fd64a202c1b4d79c21e5333332` |

The classifier card declares [Apache License 2.0](https://www.apache.org/licenses/LICENSE-2.0). The pinned file tree has no standalone LICENSE or NOTICE and does not assign separate terms to the tokenizer. The pinned base card declares MIT and has no standalone copyright/license notice in its file tree. The existing local terms file records these declarations and includes the canonical Apache text. An authoritative notice or publisher confirmation covering the classifier tokenizer and the checkpoint-specific MIT notice remains to be obtained. See the [operator manifest](contextual-stress-profile.md) for runtime configuration.

## Dynamic Emotions INT8

The [pinned SpeedBrain export](https://huggingface.co/speed-brain-ai/speedbrain-emotion-uk-onnx/blob/697874900d7bab7b17904a9b75250c8a23b400c1/README.md) documents a dynamically quantized ONNX conversion of the [pinned EmoBench classifier](https://huggingface.co/ukr-detect/ukr-emotions-classifier/blob/8cf6200a552858dddfd7867762a16614cb9b6749/README.md). The latter documents fine-tuning from [multilingual-e5-large](https://huggingface.co/intfloat/multilingual-e5-large), whose card declares MIT. The INT8 tokenizer JSON differs from the source classifier's tokenizer JSON. Its exact hash is checked separately. Both publishers' SentencePiece assets share SHA-256 `cfc8146abe2a0488e9e2a0c56de7952f7c11ab059eca145a0a727afce0db2865`.

| Mounted artifact | Bytes | SHA-256 |
| --- | ---: | --- |
| `model_quantized.onnx` | 563,120,366 | `d20b9fa79c597e092f79b6e42d44330975e03b8ef70270b987f146868dfcf86b` |
| `tokenizer.json` | 17,082,900 | `8bf8afbfd11306bd872018c53bfdf2e160a56f8edbcf49933324404791c148d3` |

The upstream LFS metadata, native runtime pins, and mounted bytes agree. Both pinned cards declare OpenRAIL++. [The EmoBench-UA paper](https://aclanthology.org/2025.findings-emnlp.107/) also lists OpenRAIL++ for the classifier in Table 3. Its linked project repository has no operative terms or Attachment A. The export card says the original terms and Attachment A apply unchanged and points readers to a LICENSE. The [export tree](https://huggingface.co/speed-brain-ai/speedbrain-emotion-uk-onnx/tree/697874900d7bab7b17904a9b75250c8a23b400c1) and the [source tree](https://huggingface.co/ukr-detect/ukr-emotions-classifier/tree/8cf6200a552858dddfd7867762a16614cb9b6749) contain no LICENSE, LICENSE.md, NOTICE, or Attachment A. Obtain the operative OpenRAIL++ LICENSE and Attachment A identifying the source release and covering the downstream quantized graph and tokenizer.

The legacy [operator-local F16 profile](emotion-operator-local-profile.md) has different graph and tokenizer pins, a terms attestation, and runtime constraints. Its earlier [laboratory HTTPS result](https://github.com/smyhlin/HolosReaderServer/issues/6#issuecomment-7256706907) is tracked separately from the INT8 deployment. The F16 operator rollout remains unqualified.

## Deployment and existing HTTPS acceptance

The running image ID was `sha256:182ff95788630425daa1d85abb92550e97aafe15dbab932e3e56df502f673bc0`. It matches the retained mixed-emotion build log. The image lacks an OCI revision label. [Server PR #11](https://github.com/smyhlin/HolosReaderServer/pull/11) identifies the deployed feature change. Its feature commit `c22de62` and merge commit `b32046c` have the same Git tree. The gateway is authenticated and loopback-bound. Its root filesystem and model mounts are read-only. It runs as UID/GID 1000 with capabilities dropped and no-new-privileges enabled.

Authenticated private HTTPS capabilities returned the FP32 stress profile and INT8 emotion profile. Both operations offered 27 Holos and 10 Supertonic presets. Standard prepared PCM uses 24 kHz Holos and 44.1 kHz Supertonic. The mixed catalogs offer 48 kHz with or without Holos FlashSR. The [prior server qualification](https://github.com/smyhlin/HolosReaderServer/issues/6#issuecomment-7258599789) reports live PCM, indexed WAV and exact Retry. The [prior OnePlus qualification](https://github.com/smyhlin/HolosReader/issues/142#issuecomment-7258611630) reports mixed Play and Save with FlashSR and Dynamic Emotions and local cache reopen. The [Contextual Stress qualification](https://github.com/smyhlin/HolosReaderServer/issues/6#issuecomment-7257364832) reports prepared stress with 48 kHz Play and Save. These runs establish the combinations described in their receipts.

## Failure and recovery

The isolated qualification used candidate image `sha256:c4c3d361f3648c2c99499aa1ad7f0c5a966abda51e6735bb2a257802d6917a2c` with the same Docker base, add-on build flags, read-only production model files, loopback binding, and synthetic text. Each test container had its own disposable bearer token and no network attachment. Requests entered over that container's loopback interface. The live gateway and private HTTPS route were left running.

| Isolated failure | Authenticated capabilities and ordinary PCM | Explicit request |
| --- | --- | --- |
| Missing Contextual Stress manifest | Only the stress profile disappeared. Default 24 kHz PCM worked and a real INT8 paragraph request returned 200. | Stress resolution returned `422 contextual_stress_unavailable`. |
| Missing Dynamic Emotions asset directory | Only the emotion profile disappeared. Default 24 kHz PCM worked and a real stress resolution returned 200 with the expected projection receipt. | Paragraph pacing and Save both returned `422 emotion_unavailable`. |

After restoring each configuration individually, both capability descriptors returned with their original recipes. Both real model requests returned 200 in each recovery run. The server keeps an unavailable profile out of capabilities and returns stable errors for direct requests after authentication.
