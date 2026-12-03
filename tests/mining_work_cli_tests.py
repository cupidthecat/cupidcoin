"""Exercise portable mining work with independent hashes and live test nodes."""
from contextlib import contextmanager
import hashlib
import json
import os
from pathlib import Path
import select
import socket
import struct
import subprocess
import sys
import tempfile

binary = str(Path(sys.argv[1]).resolve(strict=True))
checks = 0
tag = b"CupidCoin/block/v1"
prefix = struct.pack("<I", len(tag)) + tag


def check(condition, message):
    global checks
    if not condition:
        raise AssertionError(message)
    checks += 1


def command(profile, directory, *args):
    return [binary, "--network", profile, "--datadir", str(directory), *map(str, args)]


def invoke(profile, directory, *args, success=True):
    result = subprocess.run(command(profile, directory, *args), capture_output=True,
                            text=True, timeout=35)
    check((result.returncode == 0) == success,
          f"{args}: {result.returncode}: {result.stderr}")
    return result.stdout.strip() if success else result.stderr


def data(profile, directory, *args):
    return json.loads(invoke(profile, directory, *args))


@contextmanager
def service(profile, directory, reward):
    process = subprocess.Popen(command(profile, directory, "run", "--mine-to", reward),
                               stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 10)
        check(ready and process.stdout.readline().startswith(f"Running {profile} peer service"),
              "mining service failed to start")
        yield
    finally:
        process.terminate()
        try:
            _, error = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)
            raise AssertionError("mining node did not stop")
        check(process.returncode == 0, error)


def digest(header):
    return hashlib.sha3_384(prefix + header).digest()


def solved_hash(header, nonce):
    return digest(header[:-8] + struct.pack("<Q", nonce))


def target(header):
    bits = struct.unpack_from("<I", header, 112)[0]
    return (bits & 0x7fffff) << (8 * ((bits >> 24) - 3))


def valid(header, nonce):
    return int.from_bytes(solved_hash(header, nonce), "big") <= target(header)


def proof_bytes(work, nonce):
    return b"CUPPRF01" + work[8:56] + digest(work[56:]) + struct.pack("<Q", nonce)


def forged_reply(profile, directory, work, proof, job, parent, reply):
    """An authenticated local peer lies or disconnects after receiving the proof."""
    directory.mkdir(mode=0o700)
    path = directory / "local-rpc.sock"
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(str(path))
        os.chmod(path, 0o600)
        listener.listen(2)
        listener.settimeout(5)
        process = subprocess.Popen(command(profile, directory, "mining-work", "submit",
                                           work, proof, job, parent),
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            with listener.accept()[0] as peer:
                peer.settimeout(5)
                request = b""
                while chunk := peer.recv(4096):
                    request += chunk
                check(len(request) == 114 and request[4:6] == b"\x01\x0c",
                      "unexpected proof submission frame")
                if reply is not None:
                    peer.sendall(struct.pack("<I", len(reply)) + reply)
            out, error = process.communicate(timeout=8)
            check(process.returncode != 0 and not out and "not acknowledged" in error,
                  f"unverified proof acknowledgement accepted: {out} {error}")
            listener.setblocking(False)
            try:
                other, _ = listener.accept()
            except BlockingIOError:
                pass
            else:
                other.close()
                raise AssertionError("submission retried automatically")
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=5)


with tempfile.TemporaryDirectory(prefix="cupid-work-") as temporary:
    root = Path(temporary)
    offline = root / "never-created"
    for profile in ("regtest", "private-test", "testnet-v1"):
        directory = root / profile
        directory.mkdir(mode=0o700)
        work = root / f"{profile}.work"
        proof = root / f"{profile}.proof"
        miss = root / f"{profile}.miss"
        external = root / f"{profile}.external"
        corrupt = root / f"{profile}.corrupt"
        genesis = data(profile, directory, "info")["tip"]
        reward = invoke(profile, directory, "owner-address", "ad" * 48)
        with service(profile, directory, reward):
            report = data(profile, directory, "mining-work", "fetch", work)
            raw = work.read_bytes()
            header = raw[56:]
            job, parent = report["job"], report["parent"]
            check(raw[:8] == b"CUPWRK01" and len(raw) == 188 and
                  raw[8:56].hex() == genesis and header[8:56].hex() == parent and
                  header[-8:] == bytes(8) and report["header"] == header.hex() and
                  job == digest(header).hex() and report["target"] == f"{target(header):096x}",
                  "work file disagrees with independent parser")
            check(report["height"] == 1 and parent == genesis, "unexpected parent")
            check(data(profile, offline, "mining-work", "inspect", work) == report,
                  "offline inspection disagrees")
            wrong_profile = "private-test" if profile == "regtest" else "regtest"
            invoke(wrong_profile, offline, "mining-work", "inspect", work, success=False)
            invoke(profile, directory, "mining-work", "fetch", work, success=False)
            check(work.read_bytes() == raw, "fetch replaced existing work")

            # Independently find both one-hit and one-miss ranges. The CLI must
            # hash exactly the requested nonces and use no node or wallet.
            hit = next((n for n in range(5_000_000) if valid(header, n)), None)
            check(hit is not None, "independent proof search exceeded test budget")
            bad = next(n for n in range(100) if not valid(header, n))
            missed = data(profile, offline, "mining-work", "search", work,
                          job, parent, bad, 1, miss)
            check(missed["found"] is False and missed["attempts"] == 1 and not miss.exists(),
                  "single-nonce miss created a proof")
            result = data(profile, offline, "mining-work", "search", work,
                          job, parent, hit, 1, proof)
            check(result["found"] and result["attempts"] == 1 and
                  result["nonce"] == str(hit) and result["block"] == solved_hash(header, hit).hex() and
                  proof.read_bytes() == proof_bytes(raw, hit), "incorrect portable proof")
            multi = root / f"{profile}.multi"
            first_hit = data(profile, offline, "mining-work", "search", work,
                             job, parent, 0, hit + 1, multi)
            check(first_hit["found"] and first_hit["attempts"] == hit + 1 and
                  multi.read_bytes() == proof.read_bytes(), "incorrect multi-nonce range")
            invoke(profile, offline, "mining-work", "search", work, job, parent,
                   hit, 1, proof, success=False)
            for first, count in ((0, 0), (0, 10000001), (2**64 - 1, 2), ("-1", 1), (2**64, 1)):
                invoke(profile, offline, "mining-work", "search", work, job, parent,
                       first, count, miss, success=False)
            invoke(profile, offline, "mining-work", "search", work, "00" * 48, parent,
                   0, 1, miss, success=False)
            invoke(profile, offline, "mining-work", "search", work, job, "00" * 48,
                   0, 1, miss, success=False)

            # Include the last representable nonce without advancing past it.
            final = root / f"{profile}.last"
            last = data(profile, offline, "mining-work", "search", work, job, parent,
                        2**64 - 1, 1, final)
            check(last["attempts"] == 1 and last["found"] == valid(header, 2**64 - 1)
                  and final.exists() == last["found"], "last nonce mishandled")

            for malformed in (raw[:-1], raw + b"x", b"BADWRK01" + raw[8:],
                              raw[:8] + bytes(48) + raw[56:], raw[:-8] + struct.pack("<Q", 1)):
                corrupt.write_bytes(malformed)
                invoke(profile, offline, "mining-work", "inspect", corrupt, success=False)
            for bits in (0, 0x3180ffff, 0x307fffff):
                corrupt.write_bytes(raw[:168] + struct.pack("<I", bits) + raw[172:])
                invoke(profile, offline, "mining-work", "inspect", corrupt, success=False)
            # A valid-looking, changed Merkle root must fail the independent job review.
            changed = bytearray(raw)
            changed[112] ^= 1
            corrupt.write_bytes(changed)
            invoke(profile, offline, "mining-work", "search", corrupt, job, parent,
                   0, 1, miss, success=False)
            for malformed in (proof_bytes(raw, bad), proof.read_bytes()[:-1],
                              proof.read_bytes() + b"x",
                              proof.read_bytes()[:56] + bytes(48) + proof.read_bytes()[-8:]):
                corrupt.write_bytes(malformed)
                invoke(profile, directory, "mining-work", "submit", work, corrupt,
                       job, parent, success=False)
            # Submit a file made by the independent Python implementation.
            external.write_bytes(proof_bytes(raw, hit))
            accepted = data(profile, directory, "mining-work", "submit", work, external, job, parent)
            check(accepted["status"] == "accepted" and accepted["block"] == result["block"],
                  "valid external proof was not acknowledged")
            stale = data(profile, directory, "mining-work", "submit", work, proof, job, parent)
            check(stale["status"] == "stale", "old proof accepted twice")
        selected = data(profile, directory, "info")
        check(selected["tip"] == result["block"] and selected["height"] == 1,
              "proof did not persist exact selected block")
        invoke(profile, directory, "verify")

        if profile == "regtest":
            forged_reply(profile, root / "false-ack", work, proof, job, parent,
                         b"\x01\x0c\x00\x01" + bytes(48))
            forged_reply(profile, root / "lost-ack", work, proof, job, parent, None)
    check(not offline.exists(), "offline commands opened a node directory")
print(f"{checks} mining work CLI checks passed")
