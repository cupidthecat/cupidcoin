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
range_size = 1 << 20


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


def tagged(tag, body):
    tag = tag.encode("ascii")
    return hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + body).digest()


def solved_hash(header, nonce):
    return digest(header[:-8] + struct.pack("<Q", nonce))


def target(header):
    bits = struct.unpack_from("<I", header, 112)[0]
    return (bits & 0x7fffff) << (8 * ((bits >> 24) - 3))


def valid(header, nonce):
    return int.from_bytes(solved_hash(header, nonce), "big") <= target(header)


def proof_bytes(work, nonce):
    return b"CUPPRF01" + work[8:56] + digest(work[56:]) + struct.pack("<Q", nonce)


def rpc_request(directory, operation, body):
    """Independent implementation of the one-frame Unix RPC protocol."""
    with socket.socket(socket.AF_UNIX) as peer:
        peer.settimeout(5)
        peer.connect(str(directory / "local-rpc.sock"))
        payload = bytes((1, operation)) + body
        peer.sendall(struct.pack("<I", len(payload)) + payload)
        peer.shutdown(socket.SHUT_WR)
        response = bytearray()
        while chunk := peer.recv(4096):
            response.extend(chunk)
    check(len(response) >= 7 and struct.unpack_from("<I", response)[0] == len(response) - 4 and
          response[4:6] == bytes((1, operation)), "malformed local RPC response")
    return bytes(response[6:])


def range_body(scope, report, nonce, first=None, epoch=None):
    return (scope + bytes.fromhex(report["job"]) + bytes.fromhex(epoch or report["epoch"]) +
            struct.pack("<QQ", int(report["first"] if first is None else first), nonce))


def forged_reply(profile, directory, work, proof, job, parent, reply, epoch=None, first=None):
    """An authenticated local peer lies or disconnects after receiving the proof."""
    directory.mkdir(mode=0o700)
    path = directory / "local-rpc.sock"
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(str(path))
        os.chmod(path, 0o600)
        listener.listen(2)
        listener.settimeout(5)
        operation = "submit" if epoch is None else "submit-range"
        args = [work, proof, job, parent] if epoch is None else [work, proof, job, parent, epoch, first]
        process = subprocess.Popen(command(profile, directory, "mining-work", operation, *args),
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            with listener.accept()[0] as peer:
                peer.settimeout(5)
                request = b""
                while chunk := peer.recv(4096):
                    request += chunk
                if epoch is None:
                    check(len(request) == 114 and request[4:6] == b"\x01\x0c",
                          "unexpected proof submission frame")
                else:
                    expected = (work.read_bytes()[60:64] + work.read_bytes()[8:56] + bytes.fromhex(job) +
                                bytes.fromhex(epoch) + struct.pack("<Q", int(first)) + proof.read_bytes()[-8:])
                    check(len(request) == 170 and request[4:6] == b"\x01\x16" and request[6:] == expected,
                          "unexpected allocated proof submission frame")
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


def forged_template_reply(profile, directory, destination, genesis, reply, operation=16):
    directory.mkdir(mode=0o700)
    path = directory / "local-rpc.sock"
    with socket.socket(socket.AF_UNIX) as listener:
        listener.bind(str(path))
        os.chmod(path, 0o600)
        listener.listen(1)
        listener.settimeout(5)
        name = "fetch-template" if operation == 16 else "allocate"
        process = subprocess.Popen(command(profile, directory, "mining-work", name, destination),
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            with listener.accept()[0] as peer:
                peer.settimeout(5)
                request = bytearray()
                while chunk := peer.recv(4096):
                    request.extend(chunk)
                check(len(request) == 58 and request[4:6] == bytes((1, operation)) and
                      request[10:] == bytes.fromhex(genesis), "unexpected template request")
                peer.sendall(reply)
            out, error = process.communicate(timeout=8)
            check(process.returncode != 0 and not out and not destination.exists(),
                  f"unverified template was published: {out} {error}")
        finally:
            if process.poll() is None:
                process.kill()
                process.communicate(timeout=5)


def coordinated_work(root, offline):
    profile = "regtest"
    directory = root / "coordinated"
    directory.mkdir(mode=0o700)
    genesis = data(profile, directory, "info")["tip"]
    reward = invoke(profile, directory, "owner-address", "ad" * 48)
    paths = [root / f"allocated-{i}.work" for i in range(4)]
    proof = root / "allocated.proof"
    fresh_path, next_path = root / "fresh.work", root / "next.work"
    with service(profile, directory, reward):
        # Independent CLI processes contend for the same service and retained job.
        processes = [subprocess.Popen(command(profile, directory, "mining-work", "allocate", path),
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True) for path in paths]
        reports = []
        try:
            for process in processes:
                out, error = process.communicate(timeout=15)
                check(process.returncode == 0, f"concurrent allocation failed: {error}")
                reports.append(json.loads(out))
        finally:
            for process in processes:
                if process.poll() is None:
                    process.kill()
                    process.communicate(timeout=5)
        report = reports[0]
        raw = paths[0].read_bytes()
        header = raw[56:]
        scope = header[4:8] + bytes.fromhex(genesis)
        check(sorted(int(r["first"]) for r in reports) == [i * range_size for i in range(4)] and
              all(r["count"] == range_size and r["job"] == digest(header).hex() and
                  r["epoch"] == report["epoch"] and r["epoch"] != "00" * 48 and
                  p.read_bytes() == raw for r, p in zip(reports, paths)),
              "concurrent workers received overlapping ranges or different retained jobs")
        check(rpc_request(directory, 21, scope + b"x") == b"\x01" and
              rpc_request(directory, 21, scope[:-1] + bytes((scope[-1] ^ 1,))) == b"\x01" and
              rpc_request(directory, 21, bytes(4) + scope[4:]) == b"\x01" and
              rpc_request(directory, 1, b"") == b"\x01", "invalid scope or wallet operation accepted")
        # A failed local file publication may consume a range, but cannot reuse or overwrite it.
        invoke(profile, directory, "mining-work", "allocate", paths[0], success=False)
        check(paths[0].read_bytes() == raw, "allocation overwrote work")
        direct = rpc_request(directory, 21, scope)
        check(len(direct) == 1 + 52 + 48 + 16 + 132 and direct[:53] == b"\x00" + scope and
              direct[53:101].hex() == report["epoch"] and direct[117:] == header and
              struct.unpack_from("<QQ", direct, 101) == (5 * range_size, range_size),
              "abandoned allocation was reused or malformed request consumed a range")
        first = int(report["first"])
        nonce = next(n for n in range(first, first + 1000) if valid(header, n))
        invalid = next(n for n in range(first, first + 1000) if not valid(header, n))
        other_start = 6 * range_size
        outside = next(n for n in range(other_start, other_start + 1000) if valid(header, n))
        body = range_body(scope, report, nonce)
        for bad in (range_body(scope, report, invalid), range_body(scope, report, outside),
                    range_body(scope, report, outside, first=other_start),
                    range_body(scope, report, nonce, first=first + 1), body[:-1],
                    bytes(4) + body[4:]):
            check(rpc_request(directory, 22, bad) == b"\x01", "invalid allocated proof was accepted")
        check(rpc_request(directory, 22, range_body(scope, report, nonce, epoch="ff" * 48)) ==
              b"\x00" + scope + b"\x00", "wrong allocation epoch was not stale")
        created = data(profile, offline, "mining-work", "prove", paths[0], report["job"], report["parent"],
                       nonce, proof)
        check(proof.read_bytes() == proof_bytes(raw, nonce), "external range proof differs")
        args = [paths[0], proof, report["job"], report["parent"], report["epoch"], report["first"]]
        accepted = data(profile, directory, "mining-work", "submit-range", *args)
        check(accepted["status"] == "accepted" and accepted["block"] == created["block"] ==
              solved_hash(header, nonce).hex(), "allocated proof did not advance the node")
        check(data(profile, directory, "mining-work", "submit-range", *args)["status"] == "stale",
              "accepted allocation was replayed")
        next_report = data(profile, directory, "mining-work", "allocate", next_path)
        next_header = next_path.read_bytes()[56:]
        old_nonce = next(n for n in range(first, first + 1000) if valid(next_header, n))
        check(next_report["epoch"] != report["epoch"] and next_report["parent"] == accepted["block"] and
              int(next_report["first"]) == 6 * range_size and
              rpc_request(directory, 22, range_body(scope, next_report, old_nonce, first=first)) == b"\x01",
              "new job reissued or accepted an old range")
    with service(profile, directory, reward):
        fresh = data(profile, directory, "mining-work", "allocate", fresh_path)
        fresh_header = fresh_path.read_bytes()[56:]
        fresh_nonce = next(n for n in range(1000) if valid(fresh_header, n))
        check(fresh["epoch"] != next_report["epoch"] and fresh["parent"] == accepted["block"] and
              fresh["first"] == "0" and
              rpc_request(directory, 22, range_body(scope, fresh, fresh_nonce, epoch=next_report["epoch"])) ==
              b"\x00" + scope + b"\x00", "restart accepted the previous allocation epoch")
        fresh_id = solved_hash(fresh_header, fresh_nonce)
        check(rpc_request(directory, 22, range_body(scope, fresh, fresh_nonce)) ==
              b"\x00" + scope + b"\x01" + fresh_id, "independent protocol submission failed")
    check(data(profile, directory, "verify")["tip"] == fresh_id.hex(), "allocated blocks failed restart verification")
    # Same-UID fake replies must not publish invalid work or claim a false ACK.
    frame = b"\x01\x15\x00" + scope + bytes.fromhex(report["epoch"])
    for i, malformed in enumerate((frame[:3] + bytes(52) + frame[55:] + struct.pack("<QQ", 0, range_size) + header,
                                   frame[:55] + bytes(48) + struct.pack("<QQ", 0, range_size) + header,
                                   frame + struct.pack("<QQ", 1, range_size) + header,
                                   frame + struct.pack("<QQ", 0, range_size - 1) + header,
                                   frame + struct.pack("<QQ", 0, range_size) + header[:-1])):
        forged_template_reply(profile, root / f"bad-allocation-{i}", root / f"bad-work-{i}", genesis,
                              struct.pack("<I", len(malformed)) + malformed, operation=21)
    for i, response in enumerate((b"\x01\x16\x00" + scope + b"\x01" + bytes(48),
                                  b"\x01\x16\x00" + bytes(52) + b"\x00", None)):
        forged_reply(profile, root / f"bad-range-ack-{i}", paths[0], proof, report["job"],
                     report["parent"], response, report["epoch"], report["first"])


with tempfile.TemporaryDirectory(prefix="cupid-work-") as temporary:
    root = Path(temporary)
    offline = root / "never-created"
    for profile in ("regtest", "private-test", "testnet-v1"):
        directory = root / profile
        directory.mkdir(mode=0o700)
        work = root / f"{profile}.work"
        template = root / f"{profile}.template"
        reviewed = root / f"{profile}.reviewed"
        proof = root / f"{profile}.proof"
        miss = root / f"{profile}.miss"
        external = root / f"{profile}.external"
        sealed = root / f"{profile}.block"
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
            allocated = root / f"{profile}.allocated"
            assignment = data(profile, directory, "mining-work", "allocate", allocated)
            check(assignment["job"] == job and assignment["parent"] == parent and
                  assignment["count"] == range_size and assignment["first"] == "0" and
                  assignment["epoch"] != "00" * 48 and allocated.read_bytes() == raw,
                  "allocated work did not retain the exact portable job for this profile")
            disclosed = data(profile, directory, "mining-work", "fetch-template", template)
            template_bytes = template.read_bytes()
            check(template_bytes[:8] == b"CUPTPL01" and template_bytes[8:56].hex() == genesis and
                  template_bytes[56:188] == header and disclosed["job"] == job,
                  "full disclosure did not return the retained job")
            count, tx_size = struct.unpack_from("<II", template_bytes, 188)
            tx = template_bytes[196:]
            witness = tagged("CupidCoin/wtxid/v1", tx)
            leaf = tagged("CupidCoin/merkle-leaf/v1", witness)
            root_hash = tagged("CupidCoin/merkle-root/v1", struct.pack("<I", 1) + leaf)
            check(count == 1 and len(tx) == tx_size == 99 and tx[8] == 1 and
                  struct.unpack_from("<Q", tx, 17)[0] == 1 and
                  struct.unpack_from("<II", tx, 33) == (0, 1) and
                  struct.unpack_from("<QH", tx, 41) == (5_000_000_000, 1) and tx[51:] == b"\xad" * 48 and
                  header[56:104] == root_hash and
                  disclosed["reward_address"] == reward and disclosed["reward_atoms"] == 5_000_000_000 and
                  disclosed["transactions"] == [{"txid": tagged("CupidCoin/txid/v1", tx).hex(),
                                                  "wtxid": witness.hex()}],
                  "template commitment or disclosed payout disagrees with independent parser")
            check(data(profile, offline, "mining-work", "inspect-template", template) == disclosed,
                  "offline template inspection disagrees")
            wrong_reward = invoke(profile, directory, "owner-address", "ae" * 48)
            for bad_job, bad_parent, bad_reward, bad_amount in (
                    ("00" * 48, parent, reward, 5_000_000_000),
                    (job, "00" * 48, reward, 5_000_000_000),
                    (job, parent, wrong_reward, 5_000_000_000),
                    (job, parent, reward, 4_999_999_999)):
                invoke(profile, offline, "mining-work", "review-template", template,
                       bad_job, bad_parent, bad_reward, bad_amount, reviewed, success=False)
                check(not reviewed.exists(), "failed review wrote mining work")
            check(data(profile, offline, "mining-work", "review-template", template,
                       job, parent, reward, 5_000_000_000, reviewed) == report and
                  reviewed.read_bytes() == raw, "reviewed template did not produce exact legacy work")
            invoke(profile, offline, "mining-work", "review-template", template, job, parent,
                   reward, 5_000_000_000, reviewed, success=False)
            invoke(profile, directory, "mining-work", "fetch-template", template, success=False)
            check(template.read_bytes() == template_bytes and reviewed.read_bytes() == raw,
                  "template or review overwrote an existing file")
            # Tampering with the body must fail even when the reviewed header remains unchanged.
            for malformed in (template_bytes[:-1], template_bytes + b"x", b"BADTPL01" + template_bytes[8:],
                              template_bytes[:8] + bytes(48) + template_bytes[56:],
                              template_bytes[:-1] + bytes([template_bytes[-1] ^ 1])):
                corrupt.write_bytes(malformed)
                invoke(profile, offline, "mining-work", "inspect-template", corrupt, success=False)
            check(data(profile, offline, "mining-work", "inspect", work) == report,
                  "offline inspection disagrees")
            wrong_profile = "private-test" if profile == "regtest" else "regtest"
            invoke(wrong_profile, offline, "mining-work", "inspect", work, success=False)
            invoke(wrong_profile, offline, "mining-work", "inspect-template", template, success=False)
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
            result = data(profile, offline, "mining-work", "search", reviewed,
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
            # An independent hashing program needs only return the decimal nonce;
            # Core verifies it and writes the same canonical portable proof.
            for candidate, expected_job, expected_parent in (
                    (bad, job, parent), (hit, "00" * 48, parent),
                    (hit, job, "00" * 48), ("-1", job, parent),
                    (2**64, job, parent)):
                invoke(profile, offline, "mining-work", "prove", work, expected_job,
                       expected_parent, candidate, external, success=False)
                check(not external.exists(), "invalid external nonce published a proof")
            imported = data(profile, offline, "mining-work", "prove", work, job, parent, hit, external)
            check(imported["nonce"] == str(hit) and imported["block"] == result["block"] and
                  external.read_bytes() == proof_bytes(raw, hit), "external nonce proof differs")
            invoke(profile, offline, "mining-work", "prove", work, job, parent, hit, external, success=False)
            check(external.read_bytes() == proof_bytes(raw, hit), "external nonce overwrote proof")
            if last["found"]:
                final_external = root / f"{profile}.last-external"
                data(profile, offline, "mining-work", "prove", work, job, parent, 2**64 - 1, final_external)
                check(final_external.read_bytes() == final.read_bytes(), "maximum external nonce mishandled")
            else:
                invoke(profile, offline, "mining-work", "prove", work, job, parent,
                       2**64 - 1, miss, success=False)
                check(not miss.exists(), "invalid maximum nonce wrote proof")
            # Keep the independently encoded submission path as a separate check.
            external_python = root / f"{profile}.python-proof"
            external_python.write_bytes(proof_bytes(raw, hit))
            accepted = data(profile, directory, "mining-work", "submit", work, external_python, job, parent)
            check(accepted["status"] == "accepted" and accepted["block"] == result["block"],
                  "valid external proof was not acknowledged")
            stale = data(profile, directory, "mining-work", "submit", work, proof, job, parent)
            check(stale["status"] == "stale", "old proof accepted twice")
            scope = header[4:8] + bytes.fromhex(genesis)
            check(rpc_request(directory, 22, range_body(scope, assignment, hit)) ==
                  b"\x00" + scope + b"\x00", "legacy acceptance did not retire allocated work")
            if profile == "regtest":
                # Retain the next job, but never submit its proof to this service.
                next_template = root / "unsubmitted.template"
                next_work = root / "unsubmitted.work"
                next_proof = root / "unsubmitted.proof"
                next_block = root / "unsubmitted.block"
                next_report = data(profile, directory, "mining-work", "fetch-template", next_template)
                check(next_report["parent"] == result["block"] and next_report["height"] == 2,
                      "provider did not refresh the job after mining")
                data(profile, offline, "mining-work", "review-template", next_template,
                     next_report["job"], next_report["parent"], reward, 5_000_000_000, next_work)
        selected = data(profile, directory, "info")
        check(selected["tip"] == result["block"] and selected["height"] == 1,
              "proof did not persist exact selected block")
        invoke(profile, directory, "verify")

        # The original service is stopped. A worker can recover the complete
        # block from the reviewed template and proof, then independently import
        # it into another node without consulting the original provider.
        for bad_job, bad_parent in (("00" * 48, parent), (job, "00" * 48)):
            invoke(profile, offline, "mining-work", "seal-template", template, external,
                   bad_job, bad_parent, sealed, success=False)
            check(not sealed.exists(), "unreviewed template produced a block")
        for malformed in (proof_bytes(raw, bad), external.read_bytes()[:-1],
                          external.read_bytes() + b"x", external.read_bytes()[:56] + bytes(48) +
                          external.read_bytes()[-8:]):
            corrupt.write_bytes(malformed)
            invoke(profile, offline, "mining-work", "seal-template", template, corrupt,
                   job, parent, sealed, success=False)
            check(not sealed.exists(), "bad proof produced a block")
        corrupt.write_bytes(template_bytes[:-1] + bytes([template_bytes[-1] ^ 1]))
        invoke(profile, offline, "mining-work", "seal-template", corrupt, external,
               job, parent, sealed, success=False)
        invoke(wrong_profile, offline, "mining-work", "seal-template", template, external,
               job, parent, sealed, success=False)
        check(not sealed.exists(), "uncommitted body or wrong profile produced a block")
        exported = data(profile, offline, "mining-work", "seal-template", template, external,
                        job, parent, sealed)
        expected_block = header[:-8] + struct.pack("<Q", hit) + template_bytes[188:]
        check(exported["block"] == result["block"] and exported["nonce"] == str(hit) and
              sealed.read_bytes() == expected_block, "solved block differs from independent encoding")
        invoke(profile, offline, "mining-work", "seal-template", template, external,
               job, parent, sealed, success=False)
        check(sealed.read_bytes() == expected_block, "seal-template overwrote a block")
        independent = root / f"{profile}.independent"
        independent.mkdir(mode=0o700)
        check(data(profile, independent, "import-block", sealed)["tip"] == result["block"],
              "independent node did not accept solved block")
        invoke(profile, independent, "verify")
        copied = root / f"{profile}.exported"
        invoke(profile, independent, "export-block", result["block"], copied)
        check(copied.read_bytes() == expected_block, "independent block export differs")

        if profile == "regtest":
            # Solve the second job entirely after the provider has shut down.
            next_header = next_work.read_bytes()[56:]
            next_hit = next(n for n in range(1000) if valid(next_header, n))
            next_solution = data(profile, offline, "mining-work", "prove", next_work,
                                 next_report["job"], next_report["parent"], next_hit, next_proof)
            data(profile, offline, "mining-work", "seal-template", next_template, next_proof,
                 next_report["job"], next_report["parent"], next_block)
            missing_parent = root / "missing-parent"
            missing_parent.mkdir(mode=0o700)
            invoke(profile, missing_parent, "import-block", next_block, success=False)
            check(data(profile, missing_parent, "info")["tip"] == genesis,
                  "missing-parent import mutated the selected chain")
            invoke(profile, missing_parent, "verify")
            check(data(profile, independent, "import-block", next_block)["tip"] == next_solution["block"] ==
                  solved_hash(next_header, next_hit).hex(), "independent miner could not extend the ledger")
            invoke(profile, independent, "verify")
            check(data(profile, directory, "info")["tip"] == result["block"],
                  "offline proof creation changed the provider's ledger")
            changed_body = template_bytes[56:-1] + bytes([template_bytes[-1] ^ 1])
            changed_reply = b"\x01\x10\x00" + changed_body
            forged_template_reply(profile, root / "false-template", root / "forged.template", genesis,
                                  struct.pack("<I", len(changed_reply)) + changed_reply)
            forged_template_reply(profile, root / "huge-template", root / "oversize.template", genesis,
                                  struct.pack("<I", 4_194_308))
            forged_reply(profile, root / "false-ack", work, proof, job, parent,
                         b"\x01\x0c\x00\x01" + bytes(48))
            forged_reply(profile, root / "lost-ack", work, proof, job, parent, None)
    coordinated_work(root, offline)
    check(not offline.exists(), "offline commands opened a node directory")
print(f"{checks} mining work CLI checks passed")
