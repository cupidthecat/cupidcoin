"""Run real node endpoint tests inside one disposable user/network namespace."""
import os
from pathlib import Path
import shutil
import subprocess
import sys


def unavailable(reason):
    print(f"ENDPOINT_NAMESPACE_UNAVAILABLE: {reason}", flush=True)
    return 77


def inside(binary, parent_namespace):
    current = os.readlink("/proc/self/ns/net")
    if current == parent_namespace:
        raise RuntimeError("refusing network setup in the parent namespace")
    commands = [
        ["ip", "link", "set", "lo", "up"],
        ["ip", "link", "add", "cupidtest0", "type", "dummy"],
        ["ip", "link", "set", "cupidtest0", "up"],
        ["ip", "address", "add", "192.0.2.1/32", "dev", "cupidtest0"],
        ["ip", "-6", "address", "add", "2001:db8::1/128", "dev", "cupidtest0", "nodad"],
    ]
    for command in commands:
        result = subprocess.run(command, text=True, capture_output=True, timeout=10)
        if result.returncode:
            return unavailable(f"isolated setup {' '.join(command)}: {result.stderr.strip()}")
    print("ENDPOINT_NAMESPACE_READY: isolated IPv4/IPv6 documentation addresses", flush=True)
    # A test failure after setup is a failure, never a capability skip.
    result = subprocess.run([binary, "--nonloopback"], timeout=90)
    if result.returncode == 0:
        print("ENDPOINT_NAMESPACE_PASSED: real node sessions completed", flush=True)
    return result.returncode


def main():
    if len(sys.argv) == 4 and sys.argv[1] == "--inside":
        return inside(sys.argv[2], sys.argv[3])
    if len(sys.argv) not in (2, 3) or (len(sys.argv) == 3 and sys.argv[2] != "--require"):
        raise RuntimeError("usage: endpoint_namespace_tests.py ENDPOINT_TESTS [--require]")
    binary = str(Path(sys.argv[1]).resolve(strict=True))
    required = len(sys.argv) == 3 or os.environ.get("CUPID_REQUIRE_NETNS") == "1"
    if not sys.platform.startswith("linux") or not all(shutil.which(tool) for tool in ("unshare", "ip")):
        status = unavailable("Linux, unshare and iproute2 are required")
    else:
        probe = subprocess.run(["unshare", "--user", "--map-root-user", "--net", "--", "true"],
                               text=True, capture_output=True, timeout=10)
        if probe.returncode:
            status = unavailable(f"unprivileged namespace creation failed: {probe.stderr.strip()}")
        else:
            parent = os.readlink("/proc/self/ns/net")
            result = subprocess.run(
                ["unshare", "--user", "--map-root-user", "--net", "--", sys.executable,
                 str(Path(__file__).resolve()), "--inside", binary, parent], timeout=110)
            if os.readlink("/proc/self/ns/net") != parent:
                raise RuntimeError("parent namespace changed")
            status = result.returncode
    if status == 77 and required:
        print("ENDPOINT_NAMESPACE_REQUIRED: unavailable coverage fails this gate", file=sys.stderr)
        return 1
    return status


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(f"endpoint namespace fixture: {error}", file=sys.stderr)
        sys.exit(1)
