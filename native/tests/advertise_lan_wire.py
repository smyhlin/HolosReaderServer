"""Optional isolated Linux mDNS integration test (requires zeroconf and a test veth pair)."""
import contextlib
import http.server
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import sys
import tempfile
import threading

from zeroconf import IPVersion, Zeroconf

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
from advertise_lan import MODE, SERVICE_TYPE

# Never use real network interfaces. See docs/ip-and-lan.md for namespace setup.
if not {"lo", "holosmdns0", "holosmdns1"} == {name for _, name in socket.if_nameindex()}:
    sys.exit("Requires an isolated namespace containing only the disposable Holos veth pair")
address, receiver, interface = "192.168.229.2", "192.168.229.3", "holosmdns0"
token = secrets.token_hex(32)


class SyntheticCapabilities(http.server.BaseHTTPRequestHandler):
    def log_message(self, *_):
        pass

    def do_GET(self):
        if self.path != "/v1/capabilities":
            self.send_error(404)
        elif self.headers.get("Authorization") != "Bearer " + token:
            self.send_error(401)
        else:
            modes = {"textModes": [MODE]}
            payload = json.dumps({"apiVersion": 1, "live": modes, "offline": modes}).encode()
            self.send_response(200)
            self.send_header("Content-Length", str(len(payload)))
            self.end_headers()
            self.wfile.write(payload)


with tempfile.TemporaryDirectory(prefix="holos-lan-wire-") as root:
    path = Path(root) / "token"
    path.write_text(token)
    path.chmod(0o600)
    with http.server.ThreadingHTTPServer((address, 0), SyntheticCapabilities) as gateway:
        server = threading.Thread(target=gateway.serve_forever, daemon=True)
        server.start()
        command = [sys.executable, "-B", str(Path(__file__).resolve().with_name("advertise_lan_fixture.py")),
                   "--advertise", "--scheme", "http", "--allow-private-lan-http",
                   "--interface", interface, "--address", address, "--port", str(gateway.server_port),
                   "--token-file", str(path), "--instance", "Holos Isolated Wire"]
        with subprocess.Popen(command, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) as publisher:
            try:
                name = "Holos Isolated Wire." + SERVICE_TYPE
                with Zeroconf(interfaces=[receiver], ip_version=IPVersion.V4Only) as listener:
                    record = listener.get_service_info(SERVICE_TYPE, name, timeout=8000)
                if record is None:
                    status = publisher.poll()
                    if status is not None:
                        raise RuntimeError("advertiser stopped: " + publisher.stderr.read().strip())
                    raise RuntimeError("no advertisement received on the disposable veth peer")
                assert record.parsed_addresses() == [address]
                assert record.port == gateway.server_port
                assert record.properties == {b"scheme": b"http", b"api": b"1", b"textMode": MODE.encode()}
                print("Isolated mDNS wire passed: exact IP, port, HTTP scheme, prepared mode; no credentials")
            finally:
                with contextlib.suppress(ProcessLookupError):
                    publisher.terminate()
                try:
                    publisher.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    publisher.kill()
                    publisher.wait(timeout=5)
                gateway.shutdown()
                server.join()
