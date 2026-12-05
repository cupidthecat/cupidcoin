"""Exercise both non-loopback families in one disposable runtime namespace."""
import os
from pathlib import Path
import shutil
import subprocess
import sys


def unavailable(reason):
    print(f"RUNTIME_NAMESPACE_UNAVAILABLE: {reason}", flush=True)
    return 77


def configure(parent_namespace):
    if os.readlink("/proc/self/ns/net") == parent_namespace:
        raise RuntimeError("refusing runtime fixture setup in the parent namespace")
    commands = [["ip", "link", "set", "lo", "up"],
                ["ip", "link", "add", "cupidruntime0", "type", "dummy"],
                ["ip", "link", "set", "cupidruntime0", "up"],
                ["ip", "address", "add", "192.0.2.1/32", "dev", "cupidruntime0"],
                ["ip", "-6", "address", "add", "2001:db8::1/128", "dev", "cupidruntime0", "nodad"]]
    for address in ("192.0.2.2", "192.0.2.3", "192.0.2.4", "192.0.2.5", "198.51.100.2"):
        commands.append(["ip", "address", "add", f"{address}/32", "dev", "cupidruntime0"])
    for address in ("2001:db8:1:1::2", "2001:db8:1:2::3", "2001:db8:1:3::4", "2001:db8:1:4::5", "2001:db8:2::2"):
        commands.append(["ip", "-6", "address", "add", f"{address}/128", "dev", "cupidruntime0", "nodad"])
    # Public-shaped addresses exercise the production dial filter. This namespace has no uplink.
    for address in ("11.0.17.2", "11.0.17.3", "11.0.18.2"):
        commands.append(["ip", "address", "add", f"{address}/32", "dev", "cupidruntime0"])
    for address in ("2600:1234:5678::2", "2600:1234:5678::3", "2600:1234:9abc::2"):
        commands.append(["ip", "-6", "address", "add", f"{address}/128", "dev", "cupidruntime0", "nodad"])
    for command in commands:
        result = subprocess.run(command, text=True, capture_output=True, timeout=10)
        if result.returncode:
            return unavailable(f"isolated setup {' '.join(command)}: {result.stderr.strip()}")
    print("RUNTIME_NAMESPACE_READY: isolated IPv4/IPv6 fixture addresses", flush=True)
    return 0


def inside(binary, parent_namespace):
    status = configure(parent_namespace)
    if status:
        return status
    result = subprocess.run([binary, "--nonloopback"], timeout=120)
    if result.returncode == 0:
        print("RUNTIME_NAMESPACE_PASSED: one owner served both real native families", flush=True)
    return result.returncode


def main():
    if len(sys.argv) == 3 and sys.argv[1] == "--configure":
        return configure(sys.argv[2])
    if len(sys.argv) == 4 and sys.argv[1] == "--inside":
        return inside(sys.argv[2], sys.argv[3])
    if len(sys.argv) not in (2, 3) or (len(sys.argv) == 3 and sys.argv[2] != "--require"):
        raise RuntimeError("usage: runtime_namespace_tests.py NETWORK_RUNTIME_TESTS [--require]")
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
            result = subprocess.run(["unshare", "--user", "--map-root-user", "--net", "--", sys.executable,
                                     str(Path(__file__).resolve()), "--inside", binary, parent], timeout=145)
            if os.readlink("/proc/self/ns/net") != parent:
                raise RuntimeError("parent namespace changed")
            status = result.returncode
    if status == 77 and required:
        print("RUNTIME_NAMESPACE_REQUIRED: unavailable coverage fails this gate", file=sys.stderr)
        return 1
    return status


if __name__ == "__main__":
    try:
        sys.exit(main())
    except (OSError, RuntimeError, subprocess.TimeoutExpired) as error:
        print(f"runtime namespace fixture: {error}", file=sys.stderr)
        sys.exit(1)
