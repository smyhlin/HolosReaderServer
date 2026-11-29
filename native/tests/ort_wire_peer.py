#!/usr/bin/env python3
"""Optional test fixture: Triton-compatible wire, actual ONNX CPU graphs.

This is NOT NVIDIA Triton. Never ship/deploy as the server runtime.
"""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re

import numpy as np
import onnxruntime as ort

STAGES = {"holos_encoder", "holos_prosody", "holos_source", "holos_decoder_window"}
STAGE_PATH = re.compile(r"/v2/models/(holos_\w+)/versions/1/(ready|infer)")
TYPES = {"INT64": "<i8", "FP32": "<f4"}
LIMIT = 8 * 1024 * 1024


class Peer(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"

    def log_message(self, *_):
        pass

    def write(self, code, content=b"", header_len=None):
        self.send_response(code)
        self.send_header("Content-Length", str(len(content)))
        if header_len is not None:
            self.send_header("Content-Type", "application/octet-stream")
            self.send_header("Inference-Header-Content-Length", str(header_len))
        self.end_headers()
        self.wfile.write(content)

    def do_GET(self):
        match = STAGE_PATH.fullmatch(self.path)
        if self.path in ("/v2/health/live", "/v2/health/ready"):
            self.write(200)
        elif match and match.group(1) in self.server.models and match.group(2) == "ready":
            self.write(200)
        else:
            self.write(404)

    def do_POST(self):
        match = STAGE_PATH.fullmatch(self.path)
        if not match or match.group(1) not in self.server.models or match.group(2) != "infer":
            return self.write(404)
        try:
            size = int(self.headers["Content-Length"])
            prefix = int(self.headers["Inference-Header-Content-Length"])
            if not 0 < prefix < size <= LIMIT:
                raise ValueError()
            raw = self.rfile.read(size)
            request = json.loads(raw[:prefix])
            rest = memoryview(raw)[prefix:]
            feeds = {}
            for item in request["inputs"]:
                s = item["parameters"]["binary_data_size"]
                feeds[item["name"]] = np.frombuffer(rest[:s], dtype=TYPES[item["datatype"]]).reshape(item["shape"])
                rest = rest[s:]
            if rest:
                raise ValueError()
            names = [out["name"] for out in request["outputs"]]
            data = self.server.models[match.group(1)].run(names, feeds)
            types = {"float32": "FP32", "int64": "INT64"}
            chunks = [np.asarray(x, dtype=TYPES[types[x.dtype.name]]).tobytes() for x in data]
            out = [{"name": name, "datatype": types[res.dtype.name], "shape": list(res.shape),
                   "parameters": {"binary_data_size": len(chunk)}}
                   for name, res, chunk in zip(names, data, chunks)]
            header = json.dumps({"model_name": match.group(1), "model_version": "1",
                                 "outputs": out}).encode()
        except Exception:
            return self.write(500)
        self.write(200, b"".join([header, *chunks]), len(header))


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("repository", type=Path)
    cli.add_argument("--port", type=int, default=0)
    args = cli.parse_args()
    ort.disable_telemetry_events()
    opts = ort.SessionOptions()
    opts.intra_op_num_threads = 2
    opts.add_session_config_entry("session.intra_op.allow_spinning", "0")
    models = {name: ort.InferenceSession(str(args.repository / name / "1/model.onnx"),
              sess_options=opts, providers=["CPUExecutionProvider"]) for name in STAGES}
    with ThreadingHTTPServer(("127.0.0.1", args.port), Peer) as server:
        server.models = models
        print(server.server_port, flush=True)
        server.serve_forever()
