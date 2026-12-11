# Third-party components

The server is [MIT licensed](LICENSE). Upstream terms still apply to code, libraries and assets used with it.

## Source and runtime

| Component | Use and notice |
| --- | --- |
| [HolosTTS](https://huggingface.co/patriotyk/HolosTTS/tree/5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f) | Ported model orchestration, MIT. See [`native/LICENSE-HolosTTS.txt`](native/LICENSE-HolosTTS.txt). |
| [ipa-uk](https://github.com/patriotyk/ipa-uk) | Ported Ukrainian phonemization, MIT, copyright lang-uk. See [`native/LICENSE-ipa-uk.txt`](native/LICENSE-ipa-uk.txt). |
| [picohttpparser](https://github.com/h2o/picohttpparser) and [nlohmann/json](https://github.com/nlohmann/json) | Vendored source under MIT or Perl License (picohttpparser) and MIT (nlohmann/json). See the [source pins and notices](native/vendor/SOURCES.md). |
| [ONNX Runtime](https://github.com/microsoft/onnxruntime/tree/v1.32.0) | MIT SDK and CPU runtime. The [locked wheel](native/tools/ort-cpu.lock) supplies the shared library, `LICENSE` and `ThirdPartyNotices.txt`. |
| ICU, libcurl, OpenSSL, zlib, libstdc++, libopus and libogg | Shared system dependencies: use the Debian package notices under `/usr/share/doc/<package>/copyright`. The native archive uses host libraries; the container installs its own system packages. |

Find the archive notices under `licenses/` and the server/runtime notices in the container under `/usr/share/doc/holos-reader/`.

## Provisioned separately

- **HolosTTS:** The [pinned MIT ONNX bundle](https://huggingface.co/patriotyk/HolosTTS/tree/5d40fbaa99e55ebd3359a161bc86728ffdbd5c5f) and its voice presets are staged by the operator. Provisioning preserves `HolosTTS-LICENSE`.
- **Supertonic 3:** The pinned [model and styles](https://huggingface.co/Supertone/supertonic-3/tree/3cadd1ee6394adea1bd021217a0e650ede09a323) are under the **BigScience Open RAIL-M License**. Review its use restrictions and retain the upstream `LICENSE` with the model.
- **Static stress dictionary:** [Ukrainian Word Stress](https://github.com/patriotyk/ukrainian-word-stress) is MIT; retain its notice with the derived [stress table](docs/frontend-native.md).
- **Optional model assets:** See [FlashSR](docs/flashsr-profile.md), [Voice Encoder provenance](docs/private-voice-enrollment.md#model-and-audio-contract) and [Contextual Stress and Emotion pins and terms](docs/onnx-addon-qualification.md). The `onnx` archive and image include code, not the add-on models or tokenizers. Verify any unresolved upstream terms before staging or redistributing an asset.
- **NVIDIA Triton and CUDA:** Follow the selected NVIDIA distribution's license and redistribution terms. These are not shipped in the native archive or CPU image.

Model weights, voice data, and operator dictionary packs are neither committed nor embedded in the release binaries or images. Review asset and voice provenance before distribution.
