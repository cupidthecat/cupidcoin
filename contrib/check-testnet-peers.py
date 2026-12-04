#!/usr/bin/env python3
"""Compare independently verified views obtained from explicit test-network peers."""
import argparse
from contextlib import nullcontext
from datetime import datetime, timezone
import ipaddress
from itertools import combinations
import json
from pathlib import Path
import re
import subprocess
import tempfile
import time


def endpoint(value):
    match = re.fullmatch(r"(?:\[([0-9A-Fa-f:.]+)\]|([0-9.]+)):([0-9]{1,5})", value)
    if not match:
        raise argparse.ArgumentTypeError("use a numeric IPv4:PORT or [IPv6]:PORT endpoint")
    ipv6, ipv4, port = match.groups()
    try:
        address = ipaddress.IPv6Address(ipv6) if ipv6 else ipaddress.IPv4Address(ipv4)
        if isinstance(address, ipaddress.IPv6Address) and address.ipv4_mapped:
            address = address.ipv4_mapped
        number = int(port)
        if (not 1 <= number <= 65535 or address.is_unspecified or address.is_multicast or
                address == ipaddress.IPv4Address("255.255.255.255") or
                (address.version == 6 and address.is_link_local)):
            raise ValueError("unsupported peer address or port")
    except ValueError as exc:
        raise argparse.ArgumentTypeError(str(exc)) from exc
    return f"[{address}]:{number}" if address.version == 6 else f"{address}:{number}"


def bounded_int(maximum, *, minimum=1):
    def parse(value):
        try:
            number = int(value)
            if not minimum <= number <= maximum:
                raise ValueError()
        except ValueError as exc:
            raise argparse.ArgumentTypeError(f"expected an integer in {minimum}..{maximum}") from exc
        return number
    return parse


def run_json(command, timeout):
    result = subprocess.run(command, stdin=subprocess.DEVNULL, capture_output=True,
                            text=True, timeout=timeout)
    if result.returncode:
        raise RuntimeError(f"node exited {result.returncode}: {result.stderr.strip()[:500]}")
    value = json.loads(result.stdout)
    if not isinstance(value, dict):
        raise ValueError("node did not return a JSON object")
    return value


def unsigned(value, maximum):
    return type(value) is int and 0 <= value <= maximum


def valid_sync(value, args):
    return (unsigned(value.get("height"), 2**64 - 1) and
            unsigned(value.get("new_blocks"), args.max_blocks) and
            unsigned(value.get("charged_bytes"), args.max_bytes) and
            value.get("stop") in ("complete", "block_limit", "byte_limit", "time_limit"))


def valid_verified(value, network, height):
    return (value.get("network") == network and unsigned(value.get("height"), 2**64 - 1) and
            value["height"] == height and isinstance(value.get("tip"), str) and
            re.fullmatch(r"[0-9a-f]{96}", value["tip"]) and
            isinstance(value.get("chainwork"), str) and re.fullmatch(r"[0-9a-f]{128}", value["chainwork"]))


def check_peer(args, peer, directory=None):
    start = time.monotonic()
    result = {"endpoint": peer, "status": "incomplete", "passes": [], "verified": None,
              "started_at": datetime.now(timezone.utc).isoformat(timespec="seconds")}
    try:
        # A fresh directory per peer prevents a previous peer's selected work from
        # masking a behind or divergent peer. No wallet or existing node is opened.
        context = (tempfile.TemporaryDirectory(prefix="cupid-peer-probe-")
                   if directory is None else nullcontext(str(directory)))
        with context as directory:
            command = [str(args.node), "--network", args.network, "--datadir", directory]
            for _ in range(args.max_passes):
                value = run_json(command + ["sync", peer, "--max-blocks", str(args.max_blocks),
                                            "--max-bytes", str(args.max_bytes), "--max-time-ms",
                                            str(args.max_time_ms)], timeout=60)
                if not valid_sync(value, args):
                    raise ValueError("invalid synchronization report")
                result["passes"].append(value)
                if value["stop"] == "complete":
                    verified = run_json(command + ["verify"], timeout=60)
                    if not valid_verified(verified, args.network, value["height"]):
                        raise ValueError("verified state differs from the synchronization report")
                    result["verified"] = {key: verified[key] for key in ("height", "tip", "chainwork")}
                    if verified["height"] < args.min_height:
                        result["reason"] = "below_minimum_height"
                    else:
                        result["status"] = "complete"
                    break
                if value["new_blocks"] == 0:
                    result["reason"] = "no_progress"
                    break
            if result["status"] == "incomplete" and "reason" not in result:
                result["reason"] = "pass_limit"
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:
        result["status"] = "error"
        result["verified"] = None
        result["reason"] = str(exc)[:600]
    result["elapsed_seconds"] = round(time.monotonic() - start, 3)
    result["finished_at"] = datetime.now(timezone.utc).isoformat(timespec="seconds")
    return result


def compare_ancestry(args, results, directories):
    if any(r["verified"] is None for r in results):
        return {"status": "incomplete", "pairs": [], "reason": "one or more views incomplete"}
    views = [r["verified"] for r in results]
    anchors = []
    try:
        for view, directory in zip(views, directories):
            heights = sorted({v["height"] for v in views if v["height"] < view["height"]})
            known = {view["height"]: view["tip"]}
            if heights:
                command = [str(args.node), "--network", args.network, "--datadir", str(directory),
                           "chain-anchors", view["tip"], *map(str, heights)]
                value = run_json(command, timeout=60)
                if (not valid_verified(value, args.network, view["height"]) or
                        value["tip"] != view["tip"] or value["chainwork"] != view["chainwork"]):
                    raise ValueError("anchor lookup differs from verified view")
                records = value.get("anchors")
                if not isinstance(records, list) or len(records) != len(heights):
                    raise ValueError("invalid anchor count")
                for record, height in zip(records, heights):
                    if (not isinstance(record, dict) or not unsigned(record.get("height"), 2**64 - 1) or
                            record["height"] != height or not isinstance(record.get("hash"), str) or
                            not re.fullmatch(r"[0-9a-f]{96}", record["hash"])):
                        raise ValueError("invalid chain anchor")
                    known[height] = record["hash"]
            anchors.append(known)

        pairs = []
        for i, j in combinations(range(len(views)), 2):
            left, right = views[i], views[j]
            height = min(left["height"], right["height"])
            left_hash, right_hash = anchors[i][height], anchors[j][height]
            pair = {"left": results[i]["endpoint"], "right": results[j]["endpoint"],
                    "comparison_height": height, "left_hash": left_hash, "right_hash": right_hash}
            if left["tip"] == right["tip"] and left != right:
                raise ValueError("matching tips have inconsistent verified metadata")
            if left_hash != right_hash:
                pair["relation"] = "fork"
            elif left["height"] == right["height"]:
                pair["relation"] = "identical"
            else:
                shorter, taller = (i, j) if left["height"] < right["height"] else (j, i)
                if views[shorter]["chainwork"] >= views[taller]["chainwork"]:
                    raise ValueError("matching ancestry has inconsistent accumulated work")
                pair["relation"] = "prefix"
                pair["shorter"] = results[shorter]["endpoint"]
            pairs.append(pair)
    except (OSError, ValueError, RuntimeError, subprocess.TimeoutExpired) as exc:
        return {"status": "incomplete", "pairs": [], "reason": str(exc)[:600]}
    relations = {pair["relation"] for pair in pairs}
    status = ("single_peer" if not pairs else "conflicting_forks" if "fork" in relations else
              "compatible_prefixes" if "prefix" in relations else "agreement")
    return {"status": status, "pairs": pairs}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("node", type=Path, help="path to a trusted cupidcoin executable")
    parser.add_argument("peers", type=endpoint, nargs="+", help="one to eight numeric endpoints")
    parser.add_argument("--network", choices=("regtest", "private-test", "testnet-v1"), default="testnet-v1")
    parser.add_argument("--max-passes", type=bounded_int(32), default=8)
    parser.add_argument("--max-blocks", type=bounded_int(256), default=64)
    parser.add_argument("--max-bytes", type=bounded_int(32 * 1024 * 1024), default=16 * 1024 * 1024)
    parser.add_argument("--max-time-ms", type=bounded_int(30_000), default=10_000)
    parser.add_argument("--min-height", type=bounded_int(2**64 - 1, minimum=0), default=0,
                        help="require each verified chain to reach this height (default: 0)")
    parser.add_argument("--compare-ancestry", action="store_true",
                        help="retain separate verified chains and compare their shared heights")
    args = parser.parse_args()
    if len(args.peers) > 8 or len(set(args.peers)) != len(args.peers):
        parser.error("supply one to eight distinct numeric endpoints")
    try:
        args.node = args.node.resolve(strict=True)
        if not args.node.is_file():
            raise ValueError("node path is not a file")
    except (OSError, ValueError) as exc:
        parser.error(str(exc))

    ancestry = None
    if args.compare_ancestry:
        with tempfile.TemporaryDirectory(prefix="cupid-peer-ancestry-") as root:
            directories = [Path(root) / str(i) for i in range(len(args.peers))]
            results = [check_peer(args, peer, directory) for peer, directory in zip(args.peers, directories)]
            ancestry = compare_ancestry(args, results, directories)
    else:
        results = [check_peer(args, peer) for peer in args.peers]
    tips = {(r["verified"]["tip"], r["verified"]["chainwork"], r["verified"]["height"])
            for r in results if r["verified"] is not None}
    if any(r["status"] != "complete" for r in results) or (ancestry and ancestry["status"] == "incomplete"):
        status, exit_code = "incomplete", 2
    elif len(tips) > 1:
        status, exit_code = "divergent", 3
    else:
        status, exit_code = ("single_peer" if len(results) == 1 else "agreement"), 0
    limits = {key: getattr(args, key) for key in
              ("max_passes", "max_blocks", "max_bytes", "max_time_ms")}
    if args.min_height:
        limits["min_height"] = args.min_height
    report = {"network": args.network, "status": status, "distinct_verified_tips": len(tips),
              "limits": limits, "peers": results}
    if ancestry is not None:
        report["ancestry"] = ancestry
    print(json.dumps(report, indent=2))
    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
