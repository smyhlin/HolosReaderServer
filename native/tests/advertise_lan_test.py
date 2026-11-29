"""Validate opt-in, scope, and wire metadata without sending multicast packets."""
from argparse import Namespace
import ipaddress
import json
import unittest
from unittest.mock import patch

import advertise_lan_fixture as lan


def options(**updates):
    return Namespace(**({"address": "192.168.44.20", "port": 8443, "interface": "eth0",
                         "instance": "Holos Test", "advertise": True, "scheme": "https",
                         "ca_file": None, "host": None, "allow_private_lan_http": False} | updates))


def descriptors(offline=True):
    track = {"textModes": [lan.MODE]}
    return {"apiVersion": 1, "live": track, "offline": track if offline else None}


class AdvertisementPolicy(unittest.TestCase):
    def test_default_off_before_any_interface_checks(self):
        with patch.object(lan, "verify_interface") as check:
            with self.assertRaisesRegex(ValueError, "publication is off"):
                lan.advertise(options(advertise=False))
            check.assert_not_called()

    def test_address_must_be_specific_canonical_private_ipv4(self):
        for address in ("0.0.0.0", "127.0.0.1", "8.8.8.8", "100.64.0.1", "169.254.1.2",
                        "192.0.2.10", "224.0.0.251", "::1", "192.168.004.2", "localhost"):
            with self.subTest(address=address), self.assertRaises(ValueError):
                lan.selection(options(address=address))
        for address in ("10.1.2.3", "172.16.42.1", "192.168.0.42"):
            ip, identity = lan.selection(options(address=address))
            self.assertEqual(str(ip), identity)

    def test_plaintext_requires_explicit_flag_and_never_names_a_host(self):
        with self.assertRaisesRegex(ValueError, "explicit private-LAN consent"):
            lan.selection(options(scheme="http"))
        args = options(scheme="http", allow_private_lan_http=True)
        address, identity = lan.selection(args)
        self.assertEqual(identity, str(address))
        self.assertEqual(lan.metadata(args, identity, descriptors()),
                         {"scheme": "http", "api": "1", "textMode": lan.MODE})
        for other in (options(scheme="https", allow_private_lan_http=True),
                      options(scheme="http", allow_private_lan_http=True, host="bad.lan"),
                      options(scheme="http", allow_private_lan_http=True, ca_file="ca.pem")):
            with self.assertRaises(ValueError):
                lan.selection(other)

    def test_https_advertises_the_explicit_certificate_identity(self):
        args = options(host="Office.Example")
        _, identity = lan.selection(args)
        self.assertEqual(lan.metadata(args, identity, descriptors()),
                         {"scheme": "https", "api": "1", "textMode": lan.MODE, "host": "office.example"})
        args = options()
        _, identity = lan.selection(args)
        self.assertEqual(lan.metadata(args, identity, descriptors(False))["host"], "192.168.44.20")
        for value in ("192.168.44.21", "user@home.lan", "https://home.lan", "home.lan:8443", "home.lan\n"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                lan.selection(options(host=value))

    def test_capability_claims_come_from_successful_preflight(self):
        for cap in ({}, {"apiVersion": True, "live": {"textModes": [lan.MODE]}, "offline": None},
                    {"apiVersion": 1, "live": {"textModes": None}, "offline": None},
                    {"apiVersion": 1, "live": {"textModes": [lan.MODE]}, "offline": {"textModes": []}}):
            with self.subTest(cap=cap), self.assertRaisesRegex(ValueError, "does not support"):
                lan.metadata(options(), "192.168.44.20", cap)
        self.assertEqual(lan.SERVICE_TYPE, "_holosreader._tcp.local.")

    def test_only_the_assigned_active_interface_and_exact_listener(self):
        ip = ipaddress.IPv4Address("192.168.44.20")
        interface = [{
            "ifname": "eth0",
            "flags": ["UP", "MULTICAST"],
            "addr_info": [{"local": str(ip), "scope": "global"}],
        }]
        exact = f"LISTEN 0 128 {ip}:8443 0.0.0.0:*\n"
        with patch.object(lan.subprocess, "check_output", side_effect=[json.dumps(interface), exact]):
            lan.verify_interface("eth0", ip, 8443)
        duplicate = interface + [{**interface[0], "ifname": "eth1"}]
        with patch.object(lan.subprocess, "check_output", return_value=json.dumps(duplicate)):
            with self.assertRaisesRegex(ValueError, "only the selected LAN interface"):
                lan.verify_interface("eth0", ip, 8443)
        for wildcard in ("0.0.0.0", "[::]", "*"):
            with self.subTest(wildcard=wildcard), patch.object(lan.subprocess, "check_output",
                     side_effect=[json.dumps(interface), exact + f"LISTEN 0 128 {wildcard}:8443 *:*\n"]):
                with self.assertRaisesRegex(ValueError, "not a wildcard"):
                    lan.verify_interface("eth0", ip, 8443)
        interface[0]["flags"].append("POINTOPOINT")
        with patch.object(lan.subprocess, "check_output", return_value=json.dumps(interface)):
            with self.assertRaisesRegex(ValueError, "support multicast"):
                lan.verify_interface("eth0", ip, 8443)


if __name__ == "__main__":
    unittest.main()
