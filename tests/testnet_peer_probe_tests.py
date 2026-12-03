"""Exercise the operator probe against real, separately served regtest chains."""
from contextlib import contextmanager
import json
from pathlib import Path
import select
import socket
import subprocess
import sys
import tempfile


NODE = str(Path(sys.argv[1]).resolve(strict=True))
PROBE = Path(__file__).resolve().parents[1] / "contrib/check-testnet-peers.py"


def node(directory, *args):
    return subprocess.check_output([NODE, "--network", "regtest", "--datadir", str(directory),
                                    "--plaintext-regtest", *args], text=True, timeout=30)


@contextmanager
def serving(directory, ipv6=False):
    with socket.socket(socket.AF_INET6 if ipv6 else socket.AF_INET) as reservation:
        reservation.bind(("::1" if ipv6 else "127.0.0.1", 0))
        endpoint = ("[::1]:" if ipv6 else "127.0.0.1:") + str(reservation.getsockname()[1])
    process = subprocess.Popen([NODE, "--network", "regtest", "--datadir", str(directory),
                                "run", "--listen", endpoint], stdout=subprocess.PIPE,
                               stderr=subprocess.PIPE, text=True)
    try:
        ready, _, _ = select.select([process.stdout], [], [], 10)
        assert ready and process.stdout.readline().startswith("Running regtest peer service"), endpoint
        yield endpoint
    finally:
        process.terminate()
        try:
            _, errors = process.communicate(timeout=10)
        except subprocess.TimeoutExpired:
            process.kill()
            process.communicate(timeout=5)
            raise
        assert process.returncode == 0, errors


def probe(*args, network="regtest", expected=0):
    result = subprocess.run([sys.executable, str(PROBE), NODE, "--network", network, *args],
                            capture_output=True, text=True, timeout=60)
    assert result.returncode == expected, (result.returncode, result.stdout, result.stderr)
    return json.loads(result.stdout)


with tempfile.TemporaryDirectory(prefix="cupid-probe-test-") as scratch:
    root = Path(scratch)
    first, second, different = root / "first", root / "second", root / "different"
    node(first, "init")
    first_info = json.loads(node(first, "mine", "3"))
    node(different, "init")
    different_info = json.loads(node(different, "mine", "2"))
    with serving(first) as a, serving(different) as c:
        node(second, "sync", a)
        with serving(second, ipv6=True) as b:
            report = probe(a, b, "--max-blocks", "1", "--max-passes", "5")
            assert report["status"] == "agreement" and report["distinct_verified_tips"] == 1
            for peer in report["peers"]:
                assert peer["status"] == "complete" and len(peer["passes"]) >= 3
                assert peer["verified"]["tip"] == first_info["tip"]
                assert peer["verified"]["height"] == 3
                assert peer["verified"]["chainwork"] == first_info["chainwork"]
            single = probe(a)
            assert single["status"] == "single_peer" and single["distinct_verified_tips"] == 1
            report = probe(a, c, expected=3)
            assert report["status"] == "divergent" and report["distinct_verified_tips"] == 2
            assert report["peers"][1]["verified"]["tip"] == different_info["tip"]
            incomplete = probe(a, b, "--max-blocks", "1", "--max-passes", "1", expected=2)
            assert incomplete["status"] == "incomplete" and incomplete["distinct_verified_tips"] == 0
            assert all(p["status"] == "incomplete" and p["verified"] is None for p in incomplete["peers"])
            stalled = probe(a, "--max-bytes", "1", expected=2)
            assert stalled["peers"][0]["passes"][0]["stop"] == "byte_limit"
            assert len(stalled["peers"][0]["passes"]) == 1
            wrong = probe(a, network="private-test", expected=2)
            assert wrong["peers"][0]["status"] == "error" and wrong["peers"][0]["verified"] is None
            # One responsive peer does not mask another unreachable endpoint.
            with socket.socket() as closed:
                closed.bind(("127.0.0.1", 0))
                unavailable = f"127.0.0.1:{closed.getsockname()[1]}"
                mixed = probe(a, unavailable, expected=2)
                assert mixed["status"] == "incomplete" and mixed["distinct_verified_tips"] == 1
                assert mixed["peers"][1]["status"] == "error"
            mapped = "[::ffff:127.0.0.1]:" + a.rsplit(":", 1)[1]
            for args in ((a, mapped), ("localhost:1234",), ("0.0.0.0:1234",), ("[fe80::1]:1234",)):
                bad = subprocess.run([sys.executable, str(PROBE), NODE, *args], capture_output=True, text=True,
                                     timeout=5)
                assert bad.returncode == 2 and not bad.stdout, bad

print("Testnet peer probe: agreement, divergence, bounded progress and network rejection passed")
