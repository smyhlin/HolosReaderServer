#!/usr/bin/env python3
"""Validate generated model metadata against NVIDIA's protobuf schema.

Optional validation dependency: tritonclient[grpc] (not used in production).
"""
import argparse
import importlib.util
from pathlib import Path

from google.protobuf import text_format
from tritonclient.grpc.model_config_pb2 import DataType, ModelConfig, ModelInstanceGroup, ModelQueuePolicy

generator = Path(__file__).resolve().parent.parent / "tools" / "provision_triton.py"
spec = importlib.util.spec_from_file_location("provision_triton", generator)
provision = importlib.util.module_from_spec(spec)
spec.loader.exec_module(provision)

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("repository", type=Path)
parser.add_argument("--device", required=True, choices=("gpu", "cpu"))
parser.add_argument("--gpu-id", type=int, default=0)
parser.add_argument("--decoder-batch-size", type=int, choices=range(2, 9))
args = parser.parse_args()
if args.decoder_batch_size is not None and args.device != "gpu":
    parser.error("--decoder-batch-size requires --device gpu")
kinds = {"gpu": ModelInstanceGroup.KIND_GPU, "cpu": ModelInstanceGroup.KIND_CPU}

for name, _, _, ins, outs in provision.MODELS:
    batch = args.decoder_batch_size if name == "holos_decoder_window" else None
    if batch:
        name, ins, outs = provision.BATCH_DECODER, provision.BATCH_INPUTS, provision.BATCH_OUTPUTS
    path = args.repository / name / "config.pbtxt"
    model = text_format.Parse(path.read_text(), ModelConfig())
    assert (model.name, model.backend, model.max_batch_size, model.default_model_filename) == (
        name, "onnxruntime", batch or 0, "model.onnx"
    )
    assert list(model.version_policy.specific.versions) == [provision.VERSION]
    assert all(not model.HasField(field) for field in (
        "sequence_batching", "ensemble_scheduling",
        "model_transaction_policy", "optimization"
    ))
    assert model.HasField("dynamic_batching") == bool(batch)
    if batch:
        scheduler = model.dynamic_batching
        assert scheduler.max_queue_delay_microseconds == 1000
        assert scheduler.default_queue_policy.max_queue_size == 8
        assert scheduler.default_queue_policy.default_timeout_microseconds == 2000000
        assert scheduler.default_queue_policy.timeout_action == ModelQueuePolicy.REJECT
    assert len(model.instance_group) == 1 and model.instance_group[0].count == 1
    assert model.instance_group[0].kind == kinds[args.device]
    assert list(model.instance_group[0].gpus) == ([args.gpu_id] if args.device == "gpu" else [])
    for actual, expected in ((model.input, ins), (model.output, outs)):
        assert [(t.name, DataType.Name(t.data_type), tuple(t.dims)) for t in actual] == [
            (name, "TYPE_" + datatype, shape) for name, datatype, shape in expected
        ]
print(f"NVIDIA ModelConfig accepted all four {args.device.upper()} configurations.")
