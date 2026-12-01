#!/usr/bin/env python3
"""Serves the browser build (build-web/site) for testing.

    scripts/serve-web.py                 # http://localhost:8080/
    scripts/serve-web.py --https --lan   # https://<this machine>:8080/, for other devices

Browsers only expose WebGPU on secure pages: https, or http on localhost. A
page reached over the LAN by plain http therefore has no WebGPU at all, which
is what --https is for. It makes a self-signed certificate for localhost and
this machine's addresses (kept in build-web/cert, made again when the
addresses change); each browser asks once to accept it.
"""

import argparse
import functools
import http.server
import ipaddress
import socket
import ssl
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def local_addresses():
    """This machine's IPv4 addresses, the LAN one first when there is one."""
    addresses = []
    try:
        # No packet is sent; connecting a UDP socket only picks the route.
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as probe:
            probe.connect(("192.0.2.1", 9))
            addresses.append(probe.getsockname()[0])
    except OSError:
        pass
    for address in ("127.0.0.1",):
        if address not in addresses:
            addresses.append(address)
    return addresses


def certificate(cert_dir, addresses):
    cert_dir.mkdir(parents=True, exist_ok=True)
    cert, key, names = cert_dir / "cert.pem", cert_dir / "key.pem", cert_dir / "names.txt"
    dns = ["localhost"] + ([socket.gethostname()] if socket.gethostname() else [])
    san = ",".join([f"DNS:{name}" for name in dns]
                   + [f"IP:{ipaddress.ip_address(a)}" for a in addresses])
    if cert.exists() and key.exists() and names.exists() and names.read_text() == san:
        return cert, key
    subprocess.run(
        ["openssl", "req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "825",
         "-keyout", str(key), "-out", str(cert),
         "-subj", "/CN=vulkan-shadow-demo local test", "-addext", f"subjectAltName={san}"],
        check=True, capture_output=True)
    names.write_text(san)
    return cert, key


def main():
    parser = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    parser.add_argument("--port", type=int, default=8080)
    parser.add_argument("--lan", action="store_true",
                        help="listen on every interface, not just localhost")
    parser.add_argument("--https", action="store_true",
                        help="serve over TLS with a self-signed certificate")
    parser.add_argument("--site", type=Path, default=ROOT / "build-web" / "site")
    args = parser.parse_args()

    if not (args.site / "index.html").exists():
        sys.exit(f"{args.site} has no index.html: build it first "
                 "(emcmake cmake -S web -B build-web -G Ninja && cmake --build build-web)")

    class Handler(http.server.SimpleHTTPRequestHandler):
        # Streaming compilation needs the right type; older Pythons lack it.
        extensions_map = {**http.server.SimpleHTTPRequestHandler.extensions_map,
                          ".wasm": "application/wasm"}

    handler = functools.partial(Handler, directory=str(args.site))
    host = "0.0.0.0" if args.lan else "127.0.0.1"
    server = http.server.ThreadingHTTPServer((host, args.port), handler)

    scheme = "http"
    addresses = local_addresses() if args.lan else ["127.0.0.1"]
    if args.https:
        cert, key = certificate(args.site.parent / "cert", addresses)
        context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        context.load_cert_chain(cert, key)
        server.socket = context.wrap_socket(server.socket, server_side=True)
        scheme = "https"

    print(f"serving {args.site}", flush=True)
    for address in addresses:
        name = "localhost" if address == "127.0.0.1" else address
        print(f"  {scheme}://{name}:{args.port}/", flush=True)
    if args.lan and not args.https:
        print("note: other machines get no WebGPU over plain http; add --https", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass


if __name__ == "__main__":
    main()
