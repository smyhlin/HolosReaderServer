"""Exercise the real C++ HTTP client against a deterministic local v2 peer."""
import argparse
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import struct
import subprocess
import threading
import unittest


class Peer(BaseHTTPRequestHandler):
    protocol_version = "HTTP/1.1"
    def log_message(self, *_):
        pass

    def reply(self, code, payload=b"", tensor_header=None):
        self.send_response(code)
        self.send_header("Content-Length", str(len(payload)))
        if tensor_header is not None:
            self.send_header("Inference-Header-Content-Length", str(tensor_header))
            self.send_header("Content-Type", "application/octet-stream")
        self.end_headers()
        self.wfile.write(payload)

    def do_GET(self):
        self.server.history.append(self.path)
        if self.path.endswith("/config"):
            name = self.path.split("/")[3]
            config = {"name": name, "backend": "onnxruntime",
                      "instance_group": [{"kind": "KIND_CPU" if self.server.mode == "cpu" else "KIND_GPU"}]}
            if name == "holos_decoder_batch":
                config["max_batch_size"] = 2 if self.server.mode == "wrong_batch" else 4
                if self.server.mode != "no_scheduler":
                    config["dynamic_batching"] = {}
            self.reply(200, json.dumps(config).encode())
            return
        self.reply(200, b"test_metric 1\n" if self.path == "/metrics" else b"")

    def do_POST(self):
        self.server.history.append(self.path)
        n_header = int(self.headers["Inference-Header-Content-Length"])
        body = self.rfile.read(int(self.headers["Content-Length"]))
        self.server.wire_message = json.loads(body[:n_header])
        self.server.wire_data = body[n_header:]
        if self.server.mode == "refused":
            self.reply(503, b"Sensitive upstream message not for the gateway")
            return
        if self.path == "/v2/models/holos_decoder_batch/versions/1/infer":
            shape = [2, 1200] if self.server.mode != "bad_batch_shape" else [1, 2400]
            raw = struct.pack("<2400f", *([0.25] * 1200 + [0.5] * 1200))
            hdr = json.dumps({"model_name": "holos_decoder_batch", "model_version": "1",
                              "outputs": [{"name": "audio", "datatype": "FP32", "shape": shape,
                                           "parameters": {"binary_data_size": len(raw)}}]}).encode()
            self.reply(200, hdr + raw, len(hdr))
            return
        outputs = [
            {"name": "durations", "datatype": "INT64", "shape": [1, 1],
             "parameters": {"binary_data_size": 8}},
            {"name": "acoustic_tokens", "datatype": "FP32", "shape": [1, 1],
             "parameters": {"binary_data_size": 4}},
        ]
        hdr = json.dumps({"model_name": "holos_encoder", "model_version": "1",
                          "outputs": outputs}).encode()
        raw = struct.pack("<qf", 5, 0.5)
        if self.server.mode == "truncated":
            raw = raw[:-1]
        self.reply(200, hdr + raw, len(hdr))


class TransportTests(unittest.TestCase):
    def setUp(self):
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), Peer)
        self.server.history = []
        self.server.mode = "valid"
        runner = threading.Thread(target=self.server.serve_forever, kwargs={"poll_interval": 0.05})
        runner.start()
        self.addCleanup(self.server.server_close)
        self.addCleanup(runner.join, 3)
        self.addCleanup(self.server.shutdown)
        self.base = f"http://127.0.0.1:{self.server.server_port}"

    def run_client(self, mode, base=None):
        return subprocess.run([CLIENT, base or self.base, mode], check=False,
                              capture_output=True, text=True, timeout=5)

    def test_reads_binary_outputs_in_requested_order(self):
        result = self.run_client("infer")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.server.history, ["/v2/models/holos_encoder/versions/1/infer"])
        message = self.server.wire_message
        self.assertEqual(message["inputs"][0]["parameters"]["binary_data_size"], 16)
        self.assertEqual(message["inputs"][0]["shape"], [1, 2])
        self.assertEqual(message["inputs"][0]["datatype"], "INT64")
        self.assertEqual(message["inputs"][1]["datatype"], "FP32")
        self.assertTrue(message["outputs"][0]["parameters"]["binary_data"])
        self.assertEqual(self.server.wire_data, struct.pack("<qqf", 3, 4, 1.25))

    def test_sanitizes_upstream_errors_and_rejects_truncation(self):
        for selected, expected in (("refused", "triton_unavailable"),
                                   ("truncated", "triton_invalid_response")):
            self.server.mode = selected
            result = self.run_client("infer")
            self.assertEqual(result.returncode, 1)
            self.assertEqual(result.stderr.strip(), expected)

    def test_checks_all_versioned_readiness_and_metrics_routes(self):
        result = self.run_client("health")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.server.history, ["/v2/health/live", "/v2/health/ready",
            "/v2/models/holos_encoder/versions/1/ready",
            "/v2/models/holos_prosody/versions/1/ready",
            "/v2/models/holos_source/versions/1/ready",
            "/v2/models/holos_decoder_window/versions/1/ready", "/metrics"])

    def test_requires_gpu_instances_and_matching_batch_scheduler(self):
        result = self.run_client("gpu")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.server.history, ["/v2/health/ready"] + [
            f"/v2/models/{name}/versions/1/{op}"
            for name in ("holos_encoder", "holos_prosody", "holos_source", "holos_decoder_batch")
            for op in ("ready", "config")])
        for mode in ("cpu", "wrong_batch", "no_scheduler"):
            self.server.mode = mode
            result = self.run_client("gpu")
            self.assertEqual(result.returncode, 1)
            self.assertEqual(result.stderr.strip(), "triton_incompatible_gpu_config")

    def test_aligns_each_decoder_window_and_unpacks_rows_in_order(self):
        result = self.run_client("batch")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.server.history, ["/v2/models/holos_decoder_batch/versions/1/infer"])
        inputs = self.server.wire_message["inputs"]
        self.assertEqual([(item["name"], item["shape"]) for item in inputs],
                         [("window_tokens", [2, 512, 2]), ("f0", [2, 4]), ("energy", [2, 4]),
                          ("source", [2, 1200]), ("voice", [2, 256])])
        values = [3 * channel + offset for offsets in ((2, 0), (1, 2))
                  for channel in range(512) for offset in offsets]
        values += [1] * 4 + [2] * 4 + [3] * 4 + [4] * 4
        values += [5] * 1200 + [6] * 1200 + [17] * 256 + [18] * 256
        self.assertEqual(self.server.wire_data, struct.pack(f"<{len(values)}f", *values))

    def test_rejects_bad_alignment_and_bad_batch_shape(self):
        result = self.run_client("bad_alignment")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr.strip(), "triton_invalid_tensor")
        self.assertEqual(self.server.history, [])
        self.server.mode = "bad_batch_shape"
        result = self.run_client("batch")
        self.assertEqual(result.returncode, 1)
        self.assertEqual(result.stderr.strip(), "triton_invalid_response")

    def test_disallows_redirect_destinations_and_credentials_in_config(self):
        for base in (self.base + "/path", self.base + "/?query",
                     self.base.replace("http:", "https:"), "http://user@private"):
            result = self.run_client("infer", base)
            self.assertEqual(result.returncode, 1)
            self.assertEqual(result.stderr.strip(), "triton_invalid_endpoint")
        self.assertEqual(self.server.history, [])


if __name__ == "__main__":
    cli = argparse.ArgumentParser()
    cli.add_argument("client_probe")
    ns, remaining = cli.parse_known_args()
    CLIENT = ns.client_probe
    unittest.main(argv=[__file__, *remaining])
