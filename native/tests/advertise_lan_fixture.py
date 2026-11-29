#!/usr/bin/env python3
"""Test fixture for isolated, interface-scoped Holos DNS-SD publication."""
import argparse
import http.client
import ipaddress
import json
from pathlib import Path
import re
import signal
import socket
import ssl
import subprocess
import threading

SERVICE_TYPE = "_holosreader._tcp.local."
MODE = "reader-prepared-v1"
LAN = tuple(ipaddress.ip_network(x) for x in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"))
LABEL = re.compile(r"[a-z0-9](?:[a-z0-9-]{0,61}[a-z0-9])?", re.ASCII)
INSTANCE = re.compile(r"[A-Za-z0-9][A-Za-z0-9 -]{0,62}", re.ASCII)


def selection(args):
    address = ipaddress.IPv4Address(args.address)
    if address.compressed != args.address or not any(address in block for block in LAN):
        raise ValueError("select an explicit RFC1918 IPv4 address")
    if not re.fullmatch(r"[a-zA-Z0-9_.-]{1,15}", args.interface):
        raise ValueError("select a Linux LAN interface")
    if not 1 <= args.port <= 65535 or not INSTANCE.fullmatch(args.instance):
        raise ValueError("invalid port or service instance")
    if args.scheme == "http":
        if not args.allow_private_lan_http or args.host or args.ca_file:
            raise ValueError("HTTP requires explicit private-LAN consent, with no hostname or CA")
        identity = str(address)
    else:
        if args.allow_private_lan_http:
            raise ValueError("the plaintext opt-in cannot be used with HTTPS")
        identity = (args.host or str(address)).lower()
        try:
            certificate_ip = ipaddress.ip_address(identity)
        except ValueError:
            if (len(identity) > 253 or "." not in identity or
                    not all(LABEL.fullmatch(part) for part in identity.split(".")) or
                    not any(c.isalpha() for c in identity.rsplit(".", 1)[-1])):
                raise ValueError("use a valid certificate DNS identity or the selected IPv4") from None
        else:
            if certificate_ip != address:
                raise ValueError("certificate IP must equal the selected IPv4")
    return address, identity


def verify_interface(interface, address, port):
    query = subprocess.check_output(
        ["ip", "-j", "-4", "address", "show"], text=True, timeout=5)
    selected = [dev for dev in json.loads(query)
                if any(a.get("local") == str(address) and a.get("scope") == "global"
                       for a in dev.get("addr_info", []))]
    if len(selected) != 1 or selected[0].get("ifname") != interface:
        raise ValueError("the selected address must be assigned to only the selected LAN interface")
    flags = selected[0].get("flags", [])
    if not {"UP", "MULTICAST"}.issubset(flags) or "POINTOPOINT" in flags:
        raise ValueError("the selected interface must be up and support multicast")
    sockets = subprocess.check_output(["ss", "-H", "-ltn", f"sport = :{port}"], text=True, timeout=5)
    binds = {line.split()[3] for line in sockets.splitlines() if len(line.split()) >= 4}
    if (f"{address}:{port}" not in binds or
            any(f"{wildcard}:{port}" in binds for wildcard in ("0.0.0.0", "*", "[::]", "::"))):
        raise ValueError("the endpoint must listen on the selected IPv4, not a wildcard")


class AddressHTTPSConnection(http.client.HTTPSConnection):
    """Dial the selected local address while verifying the declared TLS identity."""
    def __init__(self, address, identity, port, context):
        super().__init__(identity, port, timeout=5, context=context)
        self.address = address
        self.context = context

    def connect(self):
        sock = socket.create_connection((self.address, self.port), self.timeout)
        try:
            self.sock = self.context.wrap_socket(sock, server_hostname=self.host)
        except Exception:
            sock.close()
            raise


def capabilities(args, address, identity, token):
    context = ssl.create_default_context(cafile=args.ca_file) if args.scheme == "https" else None

    def request(authenticated):
        conn = (AddressHTTPSConnection(address, identity, args.port, context) if context
                else http.client.HTTPConnection(address, args.port, timeout=5))
        try:
            headers = {"Authorization": "Bearer " + token} if authenticated else {}
            conn.request("GET", "/v1/capabilities", headers=headers)
            response = conn.getresponse()
            return response.status, response.read(32769)
        finally:
            conn.close()

    if request(False)[0] != 401:
        raise ValueError("the endpoint must require authentication")
    status, data = request(True)
    if status != 200 or len(data) > 32768:
        raise ValueError("authenticated capability check failed")
    return json.loads(data)


def metadata(args, identity, cap):
    def prepared(track):
        return (isinstance(track, dict) and isinstance(track.get("textModes"), list) and
                MODE in track["textModes"])

    if not isinstance(cap, dict):
        raise ValueError("invalid capability response")
    live = cap.get("live")
    offline = cap.get("offline")
    if (type(cap.get("apiVersion")) is not int or cap["apiVersion"] != 1 or
            "offline" not in cap or not prepared(live) or (offline is not None and not prepared(offline))):
        raise ValueError("the endpoint does not support negotiated Reader-prepared API v1")
    fields = {"scheme": args.scheme, "api": "1", "textMode": MODE}
    if args.scheme == "https":
        fields["host"] = identity
    return fields


def advertise(args):
    if not args.advertise:
        raise ValueError("publication is off unless --advertise is given")
    address, identity = selection(args)
    verify_interface(args.interface, address, args.port)
    if args.scheme == "https" and identity != str(address):
        resolved = {item[4][0] for item in socket.getaddrinfo(identity, args.port, socket.AF_INET,
                                                             socket.SOCK_STREAM)}
        if resolved != {str(address)}:
            raise ValueError("the declared HTTPS name must resolve to the selected IPv4")
    path = Path(args.token_file)
    with path.open("r", encoding="ascii") as source:
        token = source.read(258).rstrip("\r\n")
    if not re.fullmatch(r"[!-~]{32,256}", token, re.ASCII):
        raise ValueError("a valid operator token file is required")
    cap = capabilities(args, str(address), identity, token)
    fields = metadata(args, identity, cap)
    from zeroconf import IPVersion, ServiceInfo, Zeroconf
    # The target A record receives a private unique instance-independent name.
    # HTTPS readers use the verified origin identity in TXT, not this mDNS alias.
    alias = "holos-reader-" + str(address).replace(".", "-") + ".local."
    info = ServiceInfo(SERVICE_TYPE, f"{args.instance}.{SERVICE_TYPE}", addresses=[address.packed],
                       port=args.port, properties=fields, server=alias)
    stop = threading.Event()
    for sig in (signal.SIGINT, signal.SIGTERM):
        signal.signal(sig, lambda *_: stop.set())
    with Zeroconf(interfaces=[str(address)], ip_version=IPVersion.V4Only) as zeroconf:
        zeroconf.register_service(info)
        try:
            print(f"Advertising {args.scheme} on {args.interface} port {args.port}.", flush=True)
            if args.scheme == "http":
                print("WARNING: private-LAN HTTP does not encrypt credentials or reading content.", flush=True)
            while not stop.wait(15):
                verify_interface(args.interface, address, args.port)
                metadata(args, identity, capabilities(args, str(address), identity, token))
        finally:
            zeroconf.unregister_service(info)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--advertise", action="store_true")
    parser.add_argument("--interface", required=True)
    parser.add_argument("--address", required=True)
    parser.add_argument("--port", required=True, type=int)
    parser.add_argument("--scheme", choices=("https", "http"), default="https")
    parser.add_argument("--host", help="HTTPS certificate identity; defaults to selected IP")
    parser.add_argument("--ca-file", help="PEM root for the HTTPS capability check")
    parser.add_argument("--allow-private-lan-http", action="store_true")
    parser.add_argument("--token-file", required=True)
    parser.add_argument("--instance", default="Holos Reader Server")
    try:
        advertise(parser.parse_args())
    except (ValueError, OSError, http.client.HTTPException, subprocess.SubprocessError) as error:
        # Only print explicitly authored validation messages, never HTTP bodies or token.
        reason = str(error) if type(error) is ValueError else "endpoint or interface unavailable"
        parser.exit(2, f"LAN advertisement refused or withdrawn: {reason}\n")
    except ImportError:
        parser.exit(2, "LAN advertisement requires the optional zeroconf dependency.\n")


if __name__ == "__main__":
    main()
