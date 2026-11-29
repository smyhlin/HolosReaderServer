"""Private, offline evaluation of one digest-pinned Tabularis snapshot."""
import argparse
import collections
import csv
import hashlib
import json
from pathlib import Path

import numpy as np
import onnxruntime as ort
from tokenizers import Tokenizer
import torch
from transformers import AutoModelForSequenceClassification, AutoTokenizer

MODEL_SHA = "300fd92943ec7541749bd56fcb3f4c037d2ba3313bf54c0c4046913156fdd3c3"
TOKENIZER_SHA = "acbd420e2269cdc1ef45332d3d5c418be4aef6b8cb5a0b7ccae0893485307153"
FIXTURE_SHA = "573ff91b3a24eb5d25729797bd948eadaa46a01cb93798c715f12b8e8068253a"
SUPPORTED = {"joy", "anger", "fear", "disgust", "surprise", "sadness"}
MINIMUM = dict(neutral=3, anger=2, disgust=2, surprise=2, joy=1, sadness=1, fear=1)


def digest(path):
    with path.open("rb") as file:
        return hashlib.file_digest(file, "sha256").hexdigest()


def select(scores, labels):
    ranking = sorted(zip(scores, labels), reverse=True)
    score, selected = ranking[0]
    if selected not in SUPPORTED or score < .5 or score == ranking[1][0]:
        return "neutral"
    return selected


def heuristic(text):
    suffix = text.rstrip('»”"')
    if suffix.endswith("!"):
        return "faster"
    if suffix.endswith(("…", "...")):
        return "slower"
    return "ordinary"


class Export(torch.nn.Module):
    def __init__(self, model):
        super().__init__()
        self.model = model

    def forward(self, input_ids, attention_mask):
        return self.model(input_ids=input_ids, attention_mask=attention_mask,
                          return_dict=False)[0]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("snapshot", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--reference-only", action="store_true", help="skip ONNX export")
    args = parser.parse_args()
    fixture = Path(__file__).parent / "fixtures/tabularis/narration.tsv"
    assert digest(fixture) == FIXTURE_SHA
    assert digest(args.snapshot / "model.safetensors") == MODEL_SHA
    assert digest(args.snapshot / "tokenizer.json") == TOKENIZER_SHA
    assert digest(args.snapshot / "config.json") == "c75c915807418ced3f20bb91e9309f4b64d5ed0cd57607366952c666d6065af1"
    assert digest(args.snapshot / "tokenizer_config.json") == "c019e3e4f7f901adf680dde303c7d964de86675a13e089bcc0f614d3fce75333"
    with fixture.open() as file:
        rows = list(csv.DictReader(file, delimiter="\t"))
    torch.set_num_threads(2)
    raw = Tokenizer.from_file(str(args.snapshot / "tokenizer.json"))
    raw.no_padding()
    raw.enable_truncation(max_length=192)
    tokenizer = AutoTokenizer.from_pretrained(args.snapshot, local_files_only=True,
                                               trust_remote_code=False, use_fast=True)
    model = AutoModelForSequenceClassification.from_pretrained(
        args.snapshot, local_files_only=True, trust_remote_code=False,
        use_safetensors=True, attn_implementation="eager", torch_dtype=torch.float32).eval()
    labels = [model.config.id2label[i].lower() for i in range(model.config.num_labels)]
    assert set(labels) == SUPPORTED | {"contempt", "frustration", "gratitude", "love", "neutral"}
    inputs = []
    for row in rows:
        text = row["prepared"]
        tokenized = tokenizer(text, truncation=True, max_length=192, return_tensors="pt")
        official = raw.encode(text, add_special_tokens=True)
        assert tokenized["input_ids"][0].tolist() == official.ids
        assert tokenized["attention_mask"][0].tolist() == official.attention_mask
        inputs.append((tokenized["input_ids"], tokenized["attention_mask"]))

    wrap = Export(model).eval()
    with torch.inference_mode():
        reference = [wrap(*example).detach().cpu().numpy()[0] for example in inputs]
    counts = collections.Counter()
    results = []
    for index, (row, values) in enumerate(zip(rows, reference, strict=True)):
        assert np.isfinite(values).all()
        scores = 1 / (1 + np.exp(-values))
        selected = select(scores, labels)
        if selected == row["label"]:
            counts[selected] += 1
        results.append(dict(index=index, intended=row["label"], selected=selected,
                            heuristic=heuristic(row["prepared"]),
                            scores={key: float(score) for key, score in zip(labels,scores)}))
    gate = all(counts[k] >= n for k, n in MINIMUM.items()) and results[2]["selected"] == "neutral"
    args.output.mkdir(mode=0o700, parents=True, exist_ok=True)
    receipt = dict(tokenizer_exact_cases=len(rows), semantic_gate=gate,
                   matching_by_label=dict(counts), rows=results)
    receipt_path = args.output / "receipt.json"
    receipt_path.write_text(json.dumps(receipt, indent=2) + "\n")
    print(json.dumps({k:v for k,v in receipt.items() if k!="rows"}),flush=True)
    if args.reference_only:
        return

    graph = args.output / "model.onnx"
    with torch.no_grad():
        torch.onnx.export(wrap, inputs[0], str(graph), opset_version=17, dynamo=False,
                          input_names=["input_ids","attention_mask"], output_names=["logits"],
                          dynamic_axes={k:{0:"batch",1:"sequence"} for k in ("input_ids","attention_mask")})
    opts = ort.SessionOptions()
    opts.intra_op_num_threads = 2
    opts.inter_op_num_threads = 1
    session = ort.InferenceSession(str(graph), sess_options=opts, providers=["CPUExecutionProvider"])
    worst = 0.
    for expected, example in zip(reference, inputs, strict=True):
        actual = session.run(["logits"], dict(zip(("input_ids","attention_mask"),(x.numpy() for x in example))))[0][0]
        assert np.isfinite(actual).all()
        worst = max(worst,float(np.max(np.abs(actual-expected))))
        np.testing.assert_allclose(actual,expected,rtol=0,atol=2e-4)
        assert select(1/(1+np.exp(-actual)),labels) == select(1/(1+np.exp(-expected)),labels)
    receipt.update(onnx_max_abs_error=worst, onnx_sha256=digest(graph))
    receipt_path.write_text(json.dumps(receipt, indent=2) + "\n")
    print(json.dumps({k:v for k,v in receipt.items() if k!="rows"}),flush=True)


if __name__ == "__main__":
    main()
