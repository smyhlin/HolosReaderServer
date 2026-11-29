#!/usr/bin/env python3
"""Validate generated model metadata against NVIDIA's protobuf schema.

Optional validation dependency: tritonclient[grpc] (not used in production).
"""
import argparse
import importlib.util
from pathlib import Path

from google.protobuf import text_format
from tritonclient.grpc.model_config_pb2 import DataType, ModelConfig, ModelInstanceGroup

generator = Path(__file__).resolve().parent.parent / "tools" / "provision_triton.py"
spec = importlib.util.spec_from_file_location("provision_triton", generator)
provision = importlib.util.module_from_spec(spec)
spec.loader.exec_module(provision)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("repository", type=Path)
parser.add_argument("--device", required=True, choices=("gpu", "cpu"))
parser.add_argument("--gpu-id", type=int, default=0)
args = parser.parse_args()
kinds = {"gpu": ModelInstanceGroup.KIND_GPU, "cpu": ModelInstanceGroup.KIND_CPU}

for name, _, _, ins, outs in provision.MODELS:
    path = args.repository / name / "config.pbtxt"
    model = text_format.Parse(path.read_text(), ModelConfig())
    assert (model.name, model.backend, model.max_batch_size, model.default_model_filename) == (
        name, "onnxruntime", 0, "model.onnx"
    )
    assert list(model.version_policy.specific.versions) == [provision.VERSION]
    assert all(not model.HasField(field) for field in (
        "dynamic_batching", "sequence_batching", "ensemble_scheduling",
        "model_transaction_policy", "optimization"
    ))
    assert len(model.instance_group) == 1 and model.instance_group[0].count == 1
    assert model.instance_group[0].kind == kinds[args.device]
    assert list(model.instance_group[0].gpus) == ([args.gpu_id] if args.device == "gpu" else [])
    for actual, expected in ((model.input, ins), (model.output, outs)):
        assert [(t.name, DataType.Name(t.data_type), tuple(t.dims)) for t in actual] == [
            (name, "TYPE_" + datatype, shape) for name, datatype, shape in expected
        ]
print(f"NVIDIA ModelConfig accepted all four {args.device.upper()} configurations.")
