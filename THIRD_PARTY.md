# Third-party components

The server source is MIT licensed. Upstream models and voices are never committed or embedded in the image.

- [HolosTTS](https://huggingface.co/patriotyk/HolosTTS), pinned official ONNX streaming bundle, and the ported model orchestration, MIT. See `native/LICENSE-HolosTTS.txt`; model provisioning preserves the upstream notice.
- [Supertonic 3](https://huggingface.co/Supertone/supertonic-3/tree/3cadd1ee6394adea1bd021217a0e650ede09a323), pinned official ONNX and style assets under BigScience Open RAIL-M. Stage and retain the upstream `LICENSE` with the bundle.
- [ipa-uk](https://github.com/patriotyk/ipa-uk), the source of the pinned Ukrainian phonemization port; MIT and attributable to lang-uk. See `native/LICENSE-ipa-uk.txt`.
- [Ukrainian Word Stress](https://github.com/patriotyk/ukrainian-word-stress), optional pinned dictionary asset; MIT. Preserve the original dictionary license when staging or transferring the derived table.
- [ONNX Runtime](https://onnxruntime.ai/), its C/C++ SDK and native library. The build extracts the binary and notices from the hash-pinned official CPU package.
- [picohttpparser](https://github.com/h2o/picohttpparser) and [nlohmann/json](https://github.com/nlohmann/json), pinned vendor dependencies. See `native/vendor/SOURCES.md` and SHA-256 receipts.
- ICU4C, OpenSSL, and libcurl are native dependencies installed separately and retain their upstream notices.
- Optional NVIDIA Triton and CUDA libraries run according to the selected NVIDIA distribution's license and redistribution terms; no NVIDIA binary is included here.

Review the license and voice provenance independently before distributing any new model or voice.
