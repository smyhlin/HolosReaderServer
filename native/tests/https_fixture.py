"""One-origin, certificate-validated TLS fixture for production gateway tests."""
import http.server
import ipaddress
from pathlib import Path
import secrets
import shutil
import socket
import ssl
import subprocess
import tempfile
import threading


class TrustedEndpoint:
    def __init__(self, gateway_port, *, identity="localhost", gateway_host="127.0.0.1",
                 authority=None):
        self.directory = tempfile.TemporaryDirectory(prefix="holos-https-")
        base = Path(self.directory.name)
        openssl = shutil.which("openssl")
        if openssl is None:
            raise RuntimeError("openssl is required for HTTPS compatibility testing")
        ca, cert, key = (base / name for name in ("ca.pem", "server.pem", "server.key"))
        def run(*args):
            subprocess.run([openssl, *args], check=True, capture_output=True)
        if authority is None:
            ca_key = base / "ca.key"
            run("req", "-new", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
                "-addext", "basicConstraints=critical,CA:TRUE,pathlen:0",
                "-addext", "keyUsage=critical,keyCertSign,cRLSign",
                "-addext", "subjectKeyIdentifier=hash",
                "-subj", "/CN=Holos test CA", "-keyout", ca_key, "-out", ca)
        else:
            ca, ca_key = authority
        self.authority = ca, ca_key
        self.ca_cert = ca
        self.leaf_cert = cert
        try:
            san = "IP:" + str(ipaddress.ip_address(identity))
        except ValueError:
            # The only DNS fixture remains localhost. No arbitrary config values.
            if identity != "localhost":
                raise ValueError("Expected localhost or an IP literal") from None
            san = "DNS:localhost"
        run("req", "-new", "-newkey", "rsa:2048", "-nodes", "-subj", "/CN=Holos test leaf",
            "-keyout", key, "-out", base / "server.csr")
        (base / "extensions").write_text(
            f"subjectAltName={san}\nextendedKeyUsage=serverAuth\n"
            "basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\n"
            "subjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid:always\n")
        run("x509", "-req", "-days", "1", "-in", base / "server.csr", "-CA", ca,
            "-CAkey", ca_key, "-set_serial", "0x" + secrets.token_hex(16),
            "-extfile", base / "extensions",
            "-out", cert)
        self.client_context = ssl.create_default_context(cafile=str(ca))

        class Proxy(http.server.BaseHTTPRequestHandler):
            def log_message(self, *_):
                pass

            def forward(self):
                # The only upstream is the test's isolated native gateway.
                with socket.create_connection((gateway_host, gateway_port), timeout=90) as upstream:
                    body = self.rfile.read(int(self.headers.get("Content-Length", "0")))
                    headers = [(k, v) for k, v in self.headers.items() if k.lower() != "connection"]
                    upstream.sendall(
                        (f"{self.command} {self.path} HTTP/1.1\r\n" +
                         "".join(f"{k}: {v}\r\n" for k, v in headers) +
                         "Connection: close\r\n\r\n").encode("ascii") + body)
                    while chunk := upstream.recv(32768):
                        try:
                            self.connection.sendall(chunk)
                        except (BrokenPipeError, ConnectionResetError, ssl.SSLEOFError):
                            # Tests intentionally close the client mid-stream.
                            # Exiting the context also closes the native stream.
                            return
            do_GET = do_POST = do_PUT = do_DELETE = forward

        self.server = http.server.ThreadingHTTPServer(("127.0.0.1", 0), Proxy)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)
        self.server.socket = context.wrap_socket(self.server.socket, server_side=True)
        self.port = self.server.server_port
        self.thread = threading.Thread(target=self.server.serve_forever, daemon=True)
        self.thread.start()

    def close(self):
        self.server.shutdown()
        self.server.server_close()
        self.thread.join()
        self.directory.cleanup()
