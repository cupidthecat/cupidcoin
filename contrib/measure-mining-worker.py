#!/usr/bin/env python3
"""Measure repeated TCP verification during a deterministic long nonce search."""

import argparse
import json
from pathlib import Path
import select
import socket
import statistics
import subprocess
import tempfile
import time


def stop(process):
    if process.poll() is None:
        process.terminate()
    try:
        return process.communicate(timeout=10)
    except subprocess.TimeoutExpired:
        process.kill()
        process.communicate(timeout=5)
        raise


def measure(fixture, worker):
    with tempfile.TemporaryDirectory(prefix="cupid-worker-hard-") as scratch:
        directory = Path(scratch)
        source, follower = directory / "node", directory / "peer"
        source.mkdir(mode=0o700)
        with socket.socket() as reservation:
            reservation.bind(("127.0.0.1", 0))
            endpoint = f"127.0.0.1:{reservation.getsockname()[1]}"
        node = subprocess.Popen([fixture, "serve", source, endpoint], stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, text=True)
        try:
            ready, _, _ = select.select([node.stdout], [], [], 10)
            if not ready or node.stdout.readline().strip() != "ready":
                raise RuntimeError("synthetic mining service did not start")
            sync = [fixture, "sync", follower, endpoint]
            start = time.monotonic()
            miner = subprocess.Popen([worker, "--network", "regtest", "--datadir", source, "mine-worker", "1"],
                                     stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
            sync_times = []
            try:
                while miner.poll() is None:
                    if time.monotonic() - start > 240:
                        raise RuntimeError("hard mining fixture exceeded 240 seconds")
                    before = time.monotonic()
                    report = subprocess.check_output(sync, text=True, timeout=12).split()
                    if report[0] == "1" and miner.poll() is None:
                        sync_times.append(time.monotonic() - before)
                    time.sleep(0.25)
                out, errors = miner.communicate(timeout=5)
                elapsed = time.monotonic() - start
                if miner.returncode:
                    raise RuntimeError(f"mining worker failed: {errors}")
            finally:
                if miner.poll() is None:
                    stop(miner)
            mined = json.loads(out)
            selected = subprocess.check_output(sync, text=True, timeout=12).split()
            if (selected != ["2", mined["block"]] or mined["nonce"] != 45_364_299 or
                    mined["batches"] != 693 or len(sync_times) < 2):
                raise RuntimeError("hard proof or concurrent verification did not match the fixture")
        finally:
            final, errors = stop(node)
            if node.returncode:
                raise RuntimeError(f"fixture node failed: {errors}")
        if final.split() != selected:
            raise RuntimeError("the two verified tips differ")
        return dict(mined, elapsed_seconds=round(elapsed, 3),
                    verified_syncs_while_mining=len(sync_times),
                    median_sync_seconds=round(statistics.median(sync_times), 4),
                    max_sync_seconds=round(max(sync_times), 4))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("fixture", type=Path)
    parser.add_argument("worker", type=Path)
    args = parser.parse_args()
    print(json.dumps(measure(args.fixture.resolve(strict=True), args.worker.resolve(strict=True)), indent=2))
