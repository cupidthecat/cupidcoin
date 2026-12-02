"""Generate public canonical seeds for the on-disk chainstate parsers."""
from pathlib import Path
import struct
import sys

destination = Path(sys.argv[1])
destination.mkdir(parents=True, exist_ok=True)
txid = bytes(range(1, 49))
outpoint = txid + struct.pack("<I", 0)
coin = struct.pack("<QH", 5_000_000_000, 1) + txid + struct.pack("<QB", 1, 1)
empty_delta = struct.pack("<IIII", 1, 0, 0, 0)
created_delta = struct.pack("<III", 1, 0, 1) + outpoint + coin
created_delta += struct.pack("<I", 1) + txid
spent_delta = struct.pack("<II", 1, 1) + outpoint + coin + struct.pack("<II", 0, 1) + txid
for name, payload in (
    ("outpoint", b"\x02" + outpoint),
    ("coin", b"\x01" + coin),
    ("empty-delta", b"\x00" + empty_delta),
    ("created-delta", b"\x00" + created_delta),
    ("spent-delta", b"\x00" + spent_delta),
):
    (destination / name).write_bytes(payload)
