# Self-host with an IP address or opt in to LAN discovery

These are separate options. **An IP-only HTTPS origin needs no DNS or mDNS**. LAN
discovery only fills an origin; it does not grant access, establish trust, or
permit any request until the reader explicitly selects the server.

## Preferred: IP-only HTTPS

1. Reserve a stable private server IP in your LAN or VPN. For the examples below,
   replace `192.168.1.20` with the address actually assigned and reachable from
   the phone. For IPv6, use the bracketed URL form, e.g. `https://[fd00::20]:8443`;
   the certificate contains the unbracketed IP. Use an address without a zone ID.
2. Obtain a server certificate with that **exact IP** in the `iPAddress` SAN, not
   as a DNS name, Common Name, network prefix, or host-port pair. Issue it from
   a CA trusted by your Android client. A private IP generally requires an
   operator/private CA. A DNS certificate supplied by a VPN's HTTPS proxy does
   not cover the VPN IP unless the certificate separately lists that IP.
3. Run the authenticated gateway on loopback and terminate TLS in your
   [HTTPS proxy](reader-api-v1.md#self-hosted-https). Bind the TLS listener only to
   the intended address/port; preserve the HTTP/1.1 upstream and token settings
   from that guide. For NGINX, use `listen 192.168.1.20:8443 ssl;` and
   `server_name 192.168.1.20;` in a **dedicated** virtual server, not a wildcard
   listener. For IPv6 the corresponding syntax is
   `listen [fd00::20]:8443 ssl;` with the exact assigned address. Numeric
   clients may omit SNI; choose the IP certificate as the
   default for that dedicated IP/port. Keep firewalls/ACLs private and do not
   publish a router port or a public reverse proxy.
4. Enter `https://192.168.1.20:8443` and the bearer token separately in Reader.
   Test discovery first. If trust fails, fix the chain or certificate; retry
   never downgrades to HTTP. If the address changes, reissue the certificate,
   update the origin, and explicitly reapprove the destination.

For a lab or unmanaged LAN, the following example issues a dedicated short-lived
leaf; it does not install trust or enable any service. Run in a private
directory on a controlled host. Keep the CA signing key offline when not issuing,
and never give either private key to the phone. The phone needs only `ca.pem`,
distributed separately over an authenticated channel. Production operators can
substitute their private-PKI workflow.

```sh
umask 077
ip=192.168.1.20 # replace with the client-facing address
openssl req -new -x509 -newkey rsa:3072 -days 365 \
  -subj '/CN=Holos private LAN CA' -keyout ca.key -out ca.pem \
  -addext 'basicConstraints=critical,CA:TRUE,pathlen:0' \
  -addext 'keyUsage=critical,keyCertSign,cRLSign' \
  -addext 'subjectKeyIdentifier=hash'
openssl req -new -newkey rsa:2048 -noenc -subj '/CN=Holos HTTPS' \
  -keyout server.key -out server.csr
printf 'basicConstraints=critical,CA:FALSE\nkeyUsage=critical,digitalSignature,keyEncipherment\nextendedKeyUsage=serverAuth\nsubjectKeyIdentifier=hash\nauthorityKeyIdentifier=keyid:always\nsubjectAltName=IP:%s\n' "$ip" > leaf.ext
openssl x509 -req -days 30 -in server.csr -CA ca.pem -CAkey ca.key \
  -CAcreateserial -extfile leaf.ext -out server.pem
openssl verify -CAfile ca.pem -verify_ip "$ip" server.pem
```

Configure the proxy with the leaf and any issuing intermediate certificates
(leaf first), not the private CA key. Restrict permission to the server key.
Check the CA fingerprint out of band before installing trust. Android apps
targeting API 24 or newer do not trust user-added roots by default. The Reader
build must explicitly support private roots for this origin, or be deployed with
an Android system/managed trust configuration that the exact build actually
uses. A browser working by itself isn't evidence that Reader trusts the CA.
Never install a global trust-all mode, skip identity checks, or use
`curl -k` as a verification step. Test with
`curl --cacert ca.pem https://192.168.1.20:8443/healthz`; an unknown root or a
different IP must fail TLS before credentials or content can be sent.

See [RFC 9525 IP identity matching](https://www.rfc-editor.org/rfc/rfc9525.html#section-6.4),
[Android network security configuration](https://developer.android.com/privacy-and-security/security-config)
and [OpenSSL SAN syntax](https://docs.openssl.org/4.0/man5/x509v3_config/).

## Optional: advertise one IPv4 LAN listener with Avahi (no Python)

The C++ server never advertises itself. Use the system Avahi daemon and
`avahi-publish-address` / `avahi-publish-service` on a dedicated host or
network namespace that owns the reachable listener. Advertise only a selected
RFC1918 IPv4 address. The same endpoint must be reachable from the phone;
an unpublished Docker bridge or a socket bound to all addresses is not a
candidate. Manual entry, including IPv6 ULA, remains available without Avahi.

1. Verify that the selected IPv4 is assigned to exactly one intended, up LAN
   interface with multicast, not a point-to-point/VPN interface. Check
   `ip -4 -o addr show`, `ip -o link show`, and
   `ss -H -ltn 'sport = :8443'`: the socket must be bound to the exact selected
   IP/port, with no wildcard for that port. Limit ingress to trusted LAN
   clients. Do not change an existing shared Avahi daemon; when it cannot
   be safely scoped, use manual entry or deploy on a separate host/namespace.
2. Scope that dedicated Avahi daemon explicitly. Do not enable a reflector or
   publish unrelated host metadata. These are settings to place under the
   existing sections of the **dedicated** daemon's config, not changes to a
   shared host:

   ```ini
   [server]
   allow-interfaces=eth0
   use-ipv4=yes
   use-ipv6=no
   allow-point-to-point=no

   [wide-area]
   enable-wide-area=no

   [publish]
   publish-addresses=no
   publish-hinfo=no
   publish-domain=no
   publish-workstation=no
   publish-resolv-conf-dns-servers=no

   [reflector]
   enable-reflector=no
   ```

3. Before publishing, confirm authentication and prepared API negotiation over
   the advertised transport. The example uses the private IP itself as the TLS
   certificate identity. Use the actual endpoint and CA and a protected token
   file. The checked input is the token only; do not use shell tracing, curl
   verbose mode, or paste a token into a command or into DNS-SD.

   ```bash
   set -euo pipefail
   export LC_ALL=C
   ip=192.168.1.20
   port=8443
   endpoint="https://${ip}:${port}/v1/capabilities"
   request=(curl --disable --noproxy '*' --proto '=https' --silent --show-error
            --max-time 5 --max-filesize 32768 --cacert /path/to/ca.pem)
   [[ "$("${request[@]}" -o /dev/null -w '%{http_code}' "$endpoint")" == 401 ]]
   token=$(< /etc/holos/server-token)
   [[ "$token" =~ ^[[:graph:]]{32,256}$ ]]
   printf 'Authorization: Bearer %s\n' "$token" |
     "${request[@]}" --fail --header @- "$endpoint" |
     jq -e '.apiVersion == 1 and has("offline")
            and (.live.textModes | index("reader-prepared-v1") != null)
            and (.offline == null or
                (.offline.textModes | index("reader-prepared-v1") != null))' >/dev/null
   unset token
   ```

   For a DNS-based TLS identity, use it in both the HTTPS URL and `host`
   TXT below. Ensure the name only resolves to the selected IPv4 for all
   intended clients; add `--resolve "${identity}:${port}:${ip}"` to verify that
   exact private listener with standard TLS identity checks. Do not use
   `--insecure`. For explicitly consented LAN HTTP (below), use the actual
   `http://` origin and `--proto '=http'`, omit `--cacert` / `--resolve`, and
   do not send credentials unless these private conditions were checked.
4. Run both publishers in supervised foreground processes. Give the exact IP
   a unique `.local` address record so callers get only that reachable listener,
   not every address the host owns. Wait for the address publisher to report
   `Established` before starting the service registration (stop both if either
   process fails). For IPv4 IP-cert HTTPS:

   ```bash
   ip=192.168.1.20
   port=8443
   alias=holos-reader-192-168-1-20.local
   avahi-publish-address --no-reverse "$alias" "$ip" &
   publisher=$!
   trap 'kill "$publisher" 2>/dev/null || true; wait "$publisher" || true' EXIT
   avahi-publish-service --host="$alias" 'Holos Reader Server' _holosreader._tcp "$port" \
     scheme=https api=1 textMode=reader-prepared-v1 "host=$ip"
   ```

   For HTTP, change TXT to `scheme=http`, use the authorized HTTP port and
   omit `host`. Stop both publishers if the listener, scope, credentials or
   capabilities change, and recheck before republishing. Use
   `avahi-browse --resolve --terminate _holosreader._tcp` from a second trusted LAN
   device to verify the exact IP, SRV port and TXT. If multicast is unavailable
   or filtered, use the manual origin instead.

Wire contract and trust: `_holosreader._tcp.local.` (Android type
`_holosreader._tcp.`), exact SRV port, A record for the selected IPv4, TXT
`scheme=https|http`, `api=1`, and `textMode=reader-prepared-v1`. HTTPS
includes TXT `host` with the certificate identity (IP or DNS); HTTP has no
`host` and Reader uses the resolved private IP. TXT never carries tokens or
content. Advertised fields are only hints: users approve the destination,
Reader validates HTTPS, and authenticated capabilities determine feature
support. See the [upstream Avahi daemon settings](https://github.com/avahi/avahi/blob/master/man/avahi-daemon.conf.5.xml.in)
and [publisher options](https://github.com/avahi/avahi/blob/master/man/avahi-publish.1.xml.in).

## Exceptional: no-certificate HTTP on a directly connected private LAN

Do not use this on public/shared Wi-Fi, across a router or VPN, or for material
that should be private. **Anyone able to observe the LAN can read or alter the
token, text and audio**, and bearer authentication does not give you server
identity. Only use a dedicated test token, restrict sources to the intended
trusted same-LAN clients, and deactivate it when finished. HTTPS remains the
default and there is no automatic downgrade. Reader must independently confirm
the directly connected LAN and require explicit user consent to plaintext.

Launch a distinct native listener with an exact RFC1918 IPv4 or locally
assigned [IPv6 ULA](https://www.rfc-editor.org/rfc/rfc4193.html#section-3.1)
(`fd00::/8`) address, an explicit nonzero port and a
protected token file. The address must belong to exactly one active
multicast-capable interface that is not loopback or point-to-point. This
opt-in rejects wildcard, public, link-local, zone-qualified, IPv4-mapped IPv6
and unassigned addresses. Keep access restricted with your firewall to the
selected LAN interface/subnet. A private address alone does not prevent routed
access. Use an unbracketed address for `--bind` and brackets in the IPv6 URL.

```sh
HOLOS_OFFLINE=1 holos-reader-server --allow-private-lan-http \
  --bind 192.168.1.20 --port 8788 --token-file /etc/holos/lan-test-token \
  --assets /path/to/holos-onnx
```

Use `http://192.168.1.20:8788` or, for a server started with
`--bind fd32:1122:7::20`, `http://[fd32:1122:7::20]:8788` only in the explicit
Reader LAN HTTP flow. For optional IPv4 publication, use the Avahi HTTP
instructions above. Do not change an existing HTTPS proxy, relay or VPN.

## Isolated verification

- `HOLOS_TEST_HTTPS=ip` runs the [gateway regression](reader-api-v1.md#acceptance-handoff)
  using a numeric loopback endpoint and a disposable CA. It covers authenticated
  prepared Play, Save Audio, exact Retry and bad certificates before any book
  request. The default DNS TLS fixture remains supported.
- The CTest LAN policy checks need no optional Python package or multicast.
  For a wire check using a synthetic capability endpoint and no real interface,
  install the pinned test dependency (`zeroconf==0.154.0`, not needed for
  production) and run the following in a fresh Linux user
  network namespace. If your environment disallows that setup, skip the wire
  check rather than using an actively connected interface.

```sh
# Use the interpreter with zeroconf installed.
py="$(pwd)/.local/lan-discovery/bin/python"
unshare -Urn sh -euc '
  ip link set lo up
  ip link add holosmdns0 type veth peer name holosmdns1
  ip address add 192.168.229.2/24 dev holosmdns0
  ip address add 192.168.229.3/24 dev holosmdns1
  ip link set holosmdns0 up
  ip link set holosmdns1 up
  "$1" -B native/tests/advertise_lan_wire.py
' _ "$py"
```

- To exercise manual IPv6 ULA HTTP with the real prepared ONNX model, use a
  disposable namespace with no uplink and pass the binary, assets, ORT library
  and output directory as four absolute paths:

```bash
unshare -Urn sh -euc '
  ip link set lo up
  ip link add holoslan0 type veth peer name holoslan1
  ip link set holoslan0 up
  ip link set holoslan1 up
  ip -6 address add fd32:1122:7::10/64 dev holoslan0 nodad
  ip -6 address add fd32:1122:7::11/64 dev holoslan1 nodad
  HOLOS_TEST_PRIVATE_LAN_IP=fd32:1122:7::10 python3 -B native/tests/offline_http.py "$@"
' _ /path/to/binary /path/to/assets /path/to/libonnxruntime.so /path/to/output
```
