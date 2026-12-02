# Copyright (c) 2026 The CupidCoin developers. Distributed under the MIT license.
"""Compare Core's fixed-width targets and chain work with Python integers."""
import random
import subprocess
import sys


def encode(target):
    width = (target.bit_length() + 7) // 8
    digits = target.to_bytes(width, "big")
    if digits[0] & 0x80:
        digits = b"\0" + digits
    return (len(digits) << 24) | int.from_bytes(digits[:3].ljust(3, b"\0"), "big")


def reference(bits):
    exponent, field = divmod(bits, 1 << 24)
    if field & (1 << 23):
        return "- -"
    numerator = field * 256**exponent
    target = numerator // 256**3
    if not 0 < target < 2**384 or encode(target) != bits:
        return "- -"
    work = 2**384 // (target + 1)
    return f"{target:096x} {work:0128x}"


def main(program):
    rng = random.Random(384)
    words = set()
    # Exercise every exponent with the neighboring magnitudes at each bit boundary.
    fields = {0, (1 << 24) - 1, 0x7ffffe, 0xff00, 0xffff00}
    for bit in range(24):
        fields.update((1 << bit) + delta for delta in (-1, 0, 1))
    for exponent in range(256):
        for field in fields:
            for sign in (0, 1 << 23):
                words.add((exponent << 24) | field | sign)
    for _ in range(8192):
        words.add(rng.getrandbits(32))
        width = rng.randrange(1, 385)
        target = rng.getrandbits(width) | (1 << (width - 1))
        words.add(encode(target))
    vectors = "".join(f"{word:08x} {reference(word)}\n" for word in sorted(words))
    subprocess.run([program], input=vectors, text=True, check=True)


if __name__ == "__main__":
    main(sys.argv[1])
