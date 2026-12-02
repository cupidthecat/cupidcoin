"""Compare Core with a recursive power-of-two split of the ordered witnesses."""
import hashlib
import struct
import subprocess
import sys


def tagged(name, payload):
    tag = ("CupidCoin/" + name + "/v1").encode("ascii")
    return hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + payload).digest()


def witness(nonce):
    fields = struct.pack("<IIBQQQII", 1, 0x43555052, 1, 0, 42, nonce, 0, 1)
    output = struct.pack("<QH", 100, 1) + bytes([0xA5]) * 48
    return tagged("wtxid", fields + output)


def subtree(leaves, position):
    if len(leaves) == 1:
        return leaves[0], []
    split = 1 << ((len(leaves) - 1).bit_length() - 1)
    left, left_path = subtree(leaves[:split], position)
    right, right_path = subtree(leaves[split:], position - split)
    root = tagged("merkle-node", left + right)
    if 0 <= position < split:
        return root, left_path + [right]
    if split <= position < len(leaves):
        return root, right_path + [left]
    return root, []


def vectors():
    for count in [*range(1, 18), 31, 32, 33, 255, 256, 257, 4095, 4096]:
        leaves = [tagged("merkle-leaf", witness(i)) for i in range(count)]
        positions = range(count) if count <= 33 else sorted({0, count // 2, count - 2, count - 1})
        for index in positions:
            top, path = subtree(leaves, index)
            root = tagged("merkle-root", struct.pack("<I", count) + top)
            encoded = struct.pack("<III", 1, count, index) + b"".join(path)
            yield f"{count} {index} {witness(index).hex()} {root.hex()} {encoded.hex()}"


if __name__ == "__main__":
    subprocess.run([sys.argv[1]], input="\n".join(vectors()) + "\n", text=True, check=True)
