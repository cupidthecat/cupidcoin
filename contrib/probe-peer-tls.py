#!/usr/bin/env python3
"""Probe TLS 1.3 negotiation with disposable keys over IPv4 loopback."""

import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time


HOSTNAME = "cupidcoin-probe.invalid"
PROTOCOL = "cupidcoin-probe/1"
GROUP = "X25519MLKEM768"


def certificate(openssl, directory, config, name, algorithm):
    key = directory / f"{name}.key"
    cert = directory / f"{name}.pem"
    subprocess.run([openssl, "req", "-config", config, "-new", "-x509", "-newkey", algorithm,
                    "-noenc", "-days", "1", "-subj", f"/CN={HOSTNAME}",
                    "-addext", f"subjectAltName=DNS:{HOSTNAME}",
                    "-keyout", key, "-out", cert],
                   stdout=subprocess.DEVNULL, check=True, timeout=10)
    encoded = subprocess.check_output([openssl, "x509", "-in", cert, "-outform", "DER"], timeout=10)
    print(f"{name} certificate: {len(encoded)} DER bytes")
    return cert, key


def negotiate(openssl, label, identity, signature, trust,
              client_group=GROUP, client_signature=None, client_protocol=PROTOCOL):
    cert, key = identity
    with tempfile.TemporaryFile() as server_log:
        with subprocess.Popen([openssl, "s_server", "-accept", "127.0.0.1:0", "-naccept", "1",
                               "-tls1_3", "-groups", GROUP, "-sigalgs", signature,
                               "-alpn", PROTOCOL, "-num_tickets", "0", "-www",
                               "-cert", cert, "-key", key], stdin=subprocess.DEVNULL,
                              stdout=server_log, stderr=subprocess.STDOUT) as server:
            try:
                ready_by = time.monotonic() + 5
                while True:
                    output = os.pread(server_log.fileno(), 32768, 0).decode()
                    listener = re.search(r"^ACCEPT (127\.0\.0\.1:[1-9][0-9]*)$", output, re.MULTILINE)
                    if listener:
                        break
                    if server.poll() is not None or time.monotonic() >= ready_by:
                        raise RuntimeError(f"{label}: server failed to listen: {output}")
                    time.sleep(0.01)
                return subprocess.run([openssl, "s_client", "-connect", listener[1], "-brief",
                                       "-tls1_3", "-groups", client_group,
                                       "-sigalgs", client_signature or signature,
                                       "-alpn", client_protocol, "-verify_return_error",
                                       "-verify_hostname", HOSTNAME, "-CAfile", trust,
                                       "-no-CApath", "-no-CAstore", "-ign_eof"],
                                      input="GET / HTTP/1.0\r\n\r\n", text=True,
                                      capture_output=True, timeout=10)
            finally:
                if server.poll() is None:
                    server.kill()


def accepted(label, result, signature):
    fields = dict(line.casefold().split(": ", 1) for line in result.stderr.splitlines() if ": " in line)
    if (result.returncode or fields.get("protocol version") != "tlsv1.3"
            or fields.get("negotiated tls1.3 group") != GROUP.casefold()
            or fields.get("signature type") != signature.casefold() or fields.get("verification") != "ok"
            or not result.stdout.startswith("HTTP/1.0 200 ")):
        raise RuntimeError(f"{label}: expected TLS and an application response: {result.stderr}")
    print(f"{label}: TLS 1.3, {GROUP}, {signature}, verified certificate and application response")


def refused(label, result, expected):
    if not result.returncode or expected not in result.stderr.casefold() or "HTTP/1.0 200" in result.stdout:
        raise RuntimeError(f"{label}: expected a handshake failure containing {expected!r}: {result.stderr}")
    print(f"{label}: rejected ({expected})")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("openssl", type=Path, help="OpenSSL executable, such as .deps/openssl/bin/openssl")
    openssl = parser.parse_args().openssl.resolve(strict=True)
    print(subprocess.check_output([openssl, "version"], text=True, timeout=10).strip())
    with tempfile.TemporaryDirectory(prefix="cupid-tls-", dir="/tmp") as temporary:
        directory = Path(temporary)
        config = directory / "req.cnf"
        config.write_text("[req]\ndistinguished_name = subject\n[subject]\n", encoding="ascii")
        classic = certificate(openssl, directory, config, "ed25519", "ED25519")
        quantum = certificate(openssl, directory, config, "mldsa65", "ML-DSA-65")
        accepted("hybrid-exchange-classical-identity",
                 negotiate(openssl, "classic", classic, "ed25519", classic[0]), "ed25519")
        accepted("hybrid-exchange-ml-dsa-identity",
                 negotiate(openssl, "quantum", quantum, "mldsa65", quantum[0]), "mldsa65")
        refused("classical-only-group",
                negotiate(openssl, "group", classic, "ed25519", classic[0], client_group="X25519"),
                "handshake failure")
        refused("classical-only-signature",
                negotiate(openssl, "signature", quantum, "mldsa65", quantum[0], client_signature="ed25519"),
                "handshake failure")
        refused("unknown-certificate",
                negotiate(openssl, "trust", quantum, "mldsa65", classic[0]), "certificate verify failed")
        refused("wrong-application-protocol",
                negotiate(openssl, "protocol", quantum, "mldsa65", quantum[0], client_protocol="other/1"),
                "no application protocol")


if __name__ == "__main__":
    main()
