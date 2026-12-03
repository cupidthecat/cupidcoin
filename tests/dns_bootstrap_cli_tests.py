"""Check the explicit DNS bootstrap command and numeric-only peer CLI."""
from pathlib import Path
import subprocess
import sys
import tempfile


def main():
    binary = str(Path(sys.argv[1]).resolve(strict=True))
    with tempfile.TemporaryDirectory(prefix="cupid-dns-cli-") as root:
        directory = Path(root) / "absent"

        def rejects(network, arguments, message):
            result = subprocess.run([binary, "--network", network, "--datadir",
                                     str(directory), *arguments],
                                    capture_output=True, text=True, timeout=10)
            if result.returncode == 0 or message not in result.stderr or result.stdout:
                raise AssertionError(f"unexpected {network} {arguments}: {result}")
            if directory.exists():
                raise AssertionError("rejected command created a node directory")

        for network in ("regtest", "private-test"):
            rejects(network, ["resolve-seed", "seed.example:12345"], "only on testnet-v1")
        rejects("testnet-v1", ["resolve-seed", "seed.example:1023"], "DNS seed port")
        rejects("testnet-v1", ["resolve-seed", "127.0.0.1:12345"], "must be a hostname")
        rejects("testnet-v1", ["resolve-seed"], "wrong argument count")
        rejects("testnet-v1", ["run", "--connect", "seed.example:12345"], "four decimal octets")
        rejects("testnet-v1", ["sync", "seed.example:12345"], "four decimal octets")
    print("DNS bootstrap CLI rejection checks passed")


if __name__ == "__main__":
    main()
