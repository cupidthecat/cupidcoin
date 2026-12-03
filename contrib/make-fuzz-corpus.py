"""Write public, structurally valid parser seeds without wallet secrets."""
from pathlib import Path
import hashlib
import struct
import sys

destination = Path(sys.argv[1])
destination.mkdir(parents=True, exist_ok=True)
network = 0x43555052
owner = bytes(range(1, 49))
output = struct.pack("<QH", 5_000_000_000, 1) + owner
coinbase = struct.pack("<IIBQQQI", 1, network, 1, 0, 1, 0, 0)
coinbase += struct.pack("<I", 1) + output
payment = struct.pack("<IIBQQQI", 1, network, 0, 0, 0, 0, 1)
payment += owner + struct.pack("<II", 0, 0xffffffff)
payment += struct.pack("<I", 2) + output + output
payment += struct.pack("<I", 1952) + bytes(1952)
payment += struct.pack("<I", 3309) + bytes(3309)
header = struct.pack("<II", 1, network) + bytes(96)
header += struct.pack("<QIQQ", 1_796_169_601, 0x300fffff, 1, 0)
block = header + struct.pack("<II", 1, len(coinbase)) + coinbase
for name, data in (("coinbase", coinbase), ("payment", payment), ("block", block)):
    (destination / name).write_bytes(data)

# An unsigned one-input payment and its hash-authenticated coinbase parent.
tag = b"CupidCoin/txid/v1"
parent_id = hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + coinbase).digest()
unsigned = struct.pack("<IIBQQQI", 1, network, 0, 0, 0, 0, 1)
unsigned += parent_id + struct.pack("<II", 0, 0xffffffff)
unsigned += struct.pack("<I", 1) + output + struct.pack("<II", 0, 0)
request = b"CPRQ" + struct.pack("<II", 2, len(unsigned)) + unsigned
(destination / "payment-request").write_bytes(request + struct.pack("<II", 1, len(coinbase)) + coinbase)

other = bytes(range(49, 97))
other_output = struct.pack("<QH", 5_000_000_000, 1) + other
other_parent = struct.pack("<IIBQQQI", 1, network, 1, 0, 2, 0, 0)
other_parent += struct.pack("<I", 1) + other_output
other_id = hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + other_parent).digest()
unsigned = struct.pack("<IIBQQQI", 1, network, 0, 0, 0, 0, 2)
unsigned += parent_id + struct.pack("<II", 0, 0xffffffff)
unsigned += other_id + struct.pack("<II", 0, 0xffffffff)
unsigned += struct.pack("<I", 2) + output + other_output + bytes(16)
request = b"CPRQ" + struct.pack("<II", 3, len(unsigned)) + unsigned
request += struct.pack("<II", 2, len(coinbase)) + coinbase
request += struct.pack("<I", len(other_parent)) + other_parent
(destination / "multi-owner-payment-request").write_bytes(request)

# The same request encoding with private-test transactions and recomputed parent IDs.
private_network = 0x43555049
private_parent = coinbase[:4] + struct.pack("<I", private_network) + coinbase[8:]
private_other = other_parent[:4] + struct.pack("<I", private_network) + other_parent[8:]
private_unsigned = struct.pack("<IIBQQQI", 1, private_network, 0, 0, 0, 0, 2)
for parent in (private_parent, private_other):
    private_unsigned += hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + parent).digest()
    private_unsigned += struct.pack("<II", 0, 0xffffffff)
private_unsigned += struct.pack("<I", 2) + output + other_output + bytes(16)
private_request = b"CPRQ" + struct.pack("<II", 3, len(private_unsigned)) + private_unsigned
private_request += struct.pack("<II", 2, len(private_parent)) + private_parent
private_request += struct.pack("<I", len(private_other)) + private_other
(destination / "private-test-payment-request").write_bytes(private_request)

# The last leaf of five is promoted twice and has one sibling at the root.
(destination / "witness-proof").write_bytes(struct.pack("<III", 1, 5, 4) + owner)

vectors = Path(__file__).resolve().parents[1] / "tests/data/address-vectors.txt"
sample = next(row.split()[2] for row in vectors.read_text().splitlines() if row.startswith("owner "))
(destination / "address-bech32m").write_bytes(sample.encode("ascii"))
