"""The optional direct plaintext bind must refuse unsafe settings before loading assets."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile

exe = Path(sys.argv[1]).resolve()
env = {name: value for name, value in os.environ.items() if not name.startswith("HOLOS_")}
with tempfile.TemporaryDirectory(prefix="holos-private-http-test-") as folder:
    token = Path(folder) / "token"
    token.write_text("test-only-authentication-token-32")
    token.chmod(0o600)
    for address in ("0.0.0.0", "127.0.0.1", "8.8.8.8", "169.254.1.2", "100.64.0.1", "::", "::1", "::ffff:192.168.1.2", "fe80::1", "fd00::1%eth0", "fc00::1", "2001:4860::1", "ff02::1"):
        result = subprocess.run([exe, "--allow-private-lan-http", "--bind", address,
                                 "--port", "8788", "--token-file", token],
                                env=env, capture_output=True, text=True, timeout=2)
        assert result.returncode == 2 and "private_lan_http_requires_rfc1918_or_ula" in result.stderr
    for options in (["--port", "8788"], ["--port", "0", "--token-file", token]):
        result = subprocess.run([exe, "--allow-private-lan-http", "--bind", "192.168.1.20", *options],
                                env=env, capture_output=True, text=True, timeout=2)
        assert result.returncode == 2 and "private_lan_http_requires_token_and_explicit_port" in result.stderr
    for unassigned in ("192.168.253.254", "fd40:1234:5678::1"):
        result = subprocess.run([exe, "--allow-private-lan-http", "--bind", unassigned,
                                 "--port", "8788", "--token-file", token],
                                env=env, capture_output=True, text=True, timeout=2)
        assert result.returncode == 2 and "private_lan_http_requires_assigned_lan_interface" in result.stderr
    for no_opt_in in ("fd32:1122:7::10", "::", "2001:4860::1"):
        result = subprocess.run([exe, "--bind", no_opt_in, "--port", "8788", "--token-file", token],
                                env=env, capture_output=True, text=True, timeout=2)
        assert result.returncode == 2 and "non_loopback_ipv6_requires_private_lan_http_opt_in" in result.stderr
print("Private LAN HTTP denies wildcard, public, mapped, loopback, link-local, zone, CGNAT, unassigned IP, and auth/port omissions")
