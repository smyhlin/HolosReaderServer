# Tabularis private qualification

The fixture in native/tests/fixtures/tabularis/narration.tsv is authored synthetic prepared Ukrainian text. Labels are intended affect, not human annotation. Freeze before inference. Use publisher multilabel sigmoid threshold 0.5. For pacing eligibility require the strongest affect at or above 0.5 to exceed Neutral and exceed any unsupported affect. The six eligible outputs are Joy, Anger, Fear, Disgust, Surprise and Sadness. Otherwise use neutral. Never infer affect from punctuation alone. No tuning on this fixture.

The functional gate is at least two of three intended results for each of Anger, Disgust and Surprise, three of four Neutral including the exclamation counterexample, plus one of two in each remaining supported class. A tie or unsupported winning category abstains. Compare neutral punctuation and emotionally explicit sentences without emphatic punctuation against the existing heuristic. If quality fails, do not integrate the model. Exact tokenizer and numerical parity must pass independently even when semantic quality fails.

## Source and terms

The [publisher commit](https://huggingface.co/tabularisai/multilingual-emotion-classification/commit/b70346f3d6015955e4ae7fdd345358f0811190a7) explicitly changes the repository-level grant from CC BY-NC 4.0 to MIT. The pinned card and tree cover the exact model and tokenizer objects, with no narrower file exception in the pinned card. Before any download, checked this revision and both publisher LFS identifiers. Preserve the publisher attribution, pinned card, and [MIT license text](https://opensource.org/license/mit) with any later authorized packaging. The publisher provides no standalone LICENSE or named copyright notice in this snapshot. The private working copy preserves the pinned README. This evaluation performs no redistribution.

Downloaded and locally verified:
- FP32 weights SHA-256 `300fd92943ec7541749bd56fcb3f4c037d2ba3313bf54c0c4046913156fdd3c3`, 201 F32 records.
- Tokenizer SHA-256 `acbd420e2269cdc1ef45332d3d5c418be4aef6b8cb5a0b7ccae0893485307153`.
- Model config SHA-256 `c75c915807418ced3f20bb91e9309f4b64d5ed0cd57607366952c666d6065af1`; tokenizer config SHA-256 `c019e3e4f7f901adf680dde303c7d964de86675a13e089bcc0f614d3fce75333`.
- Pinned README SHA-256 `46e90bcece2ae7306b99cb0b709c0d7838adc3ec703482264ae554eff26c790c`.

## Evidence and disposition

Frozen corpus commit `daeef2e`, fixture SHA-256 `573ff91b3a24eb5d25729797bd948eadaa46a01cb93798c715f12b8e8068253a`. The no-egress CPU reference used PyTorch 2.7.1, Transformers 4.53.3, tokenizers 0.21.4 and ORT 1.22.0. The exact fast tokenizer JSON and the configured tokenizer agreed on IDs and masks for 19/19. ONNX opset 17 agreed on selected pacing classes for 19/19, with maximum absolute logit error `1.0728836059570312e-05`. Private export SHA-256 `a69d086cafb9edf85016a8ea56bbf8be3738dd47617b3f4f1af565d8f910fd8f`. This is numerical parity, independent of semantic correctness.

The original native C++ tokenizer had 18/19 exact ID sequences. The differing quoted ellipsis is expanded to three periods by the publisher normalizer. A research-only ICU NFKC control achieved 19/19 on this fixture. It does not establish equivalence with the publisher's precompiled normalizer on other inputs and is not in a serving path.

The predeclared gate failed. Intended labels matched 16/19 overall, with Anger 3/3, Disgust 3/3, Surprise 2/3, Neutral 3/4, Joy 2/2, Sadness 2/2 and Fear 1/2. The required neutral exclamation was misclassified as Fear at 0.9906. A post-gate diagnostic varied punctuation and acute marks only. Fear remained the winner in all eight variants with scores 0.677–0.993, so removing the exclamation alone would not fix the control. The heuristic independently chose faster for the exclamation and slower for a neutral quoted ellipsis. Dry was the unchanged baseline. No candidate timing rules were tuned, and no subjective listening score is claimed.

Do not advertise or integrate this candidate in native Play or Save Audio. Retry and cache separation remain conditional on a qualified model profile. A concrete next option is a separately licensed checkpoint fine-tuned on project-authored Ukrainian narration, including neutral instructions and announcements as hard negatives. Freeze a new holdout before training or threshold selection and require the same neutral, low-arousal and emotional contrast checks before wiring a default-off profile.
