#!/usr/bin/env python3
"""Measure QR symbols for the same regtest recipient and decode rendered pixels."""
import argparse
import hashlib
from importlib.metadata import version
import json
from pathlib import Path
import runpy
import struct

from PIL import Image, ImageFilter
import zxingcpp


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("qrcodegen", type=Path, help="pinned Nayuki Python encoder")
    args = parser.parse_args()
    if hashlib.sha256(args.qrcodegen.read_bytes()).hexdigest() != (
            "d09f22750a8d5adfb1643e64c5cd7071b8f02c1d04858f814ca9a7cc6f1f0b23"):
        raise ValueError("unexpected QR encoder revision")
    qr = runpy.run_path(str(args.qrcodegen))
    root = Path(__file__).resolve().parents[1]
    fixture = (root / "tests/data/address-vectors.txt").read_text().splitlines()
    _, commitment, typed = next(row.split() for row in fixture if row.startswith("owner "))
    tag = b"CupidCoin/address/v1"
    digest = hashlib.sha3_384(struct.pack("<I", len(tag)) + tag + struct.pack("<IH", 0x43555052, 1)
                              + bytes.fromhex(commitment)).hexdigest()
    legacy = "cpr1" + commitment + digest[:12]
    samples = []
    for label, text in (("legacy", legacy), ("bech32m-lower", typed), ("bech32m-upper", typed.upper())):
        symbol = qr["QrCode"].encode_segments(qr["QrSegment"].make_segments(text), qr["QrCode"].Ecc.MEDIUM,
                                              boostecl=False)
        n = symbol.get_size()
        pixels = Image.new("L", (n + 8, n + 8), 255)
        for y in range(n):
            for x in range(n):
                if symbol.get_module(x, y):
                    pixels.putpixel((x + 4, y + 4), 0)
        raster = pixels.resize(((n + 8) * 3, (n + 8) * 3), Image.Resampling.NEAREST)
        variants = {"clean": raster, "quarter_turn": raster.transpose(Image.Transpose.ROTATE_90),
                    "reduced_contrast_blur": raster.point(lambda p: 60 + p * 130 // 255)
                                                   .filter(ImageFilter.GaussianBlur(0.65))}
        for name, image in variants.items():
            result = zxingcpp.read_barcode(image)
            if result is None or not result.valid or result.text != text:
                raise ValueError(f"QR recovery failed for {label} {name}")
        samples.append(dict(format=label, characters=len(text), qr_version=symbol.get_version(),
                            modules=n, raster_pixels=raster.width, decoded=list(variants)))
    print(json.dumps(dict(owner=commitment, pillow=version("Pillow"), zxing_cpp=version("zxing-cpp"),
                          samples=samples), indent=2))


if __name__ == "__main__":
    main()
