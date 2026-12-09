#!/usr/bin/env python3
"""Check the two QEMU captures from the live Turnip triangle probe."""

import argparse
from pathlib import Path


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path, help="black-background vtest triangle PPM")
    parser.add_argument("first", type=Path, help="first QEMU capture PPM")
    parser.add_argument("second", type=Path, help="second QEMU capture PPM")
    args = parser.parse_args()

    header = b"P6\n320 240\n255\n"
    reference = args.reference.read_bytes()
    if not reference.startswith(header) or len(reference) != len(header) + 320 * 240 * 3:
        parser.error("reference must be a 320x240 RGB PPM")
    rgb = reference[len(header):]
    black, magenta, green = b"\0\0\0", b"\xff\0\xff", b"\0\xff\0"
    pixels = [rgb[i:i + 3] for i in range(0, len(rgb), 3)]
    if set(pixels) != {black, magenta} or pixels.count(magenta) != 21600:
        parser.error("reference must contain the black and magenta Turnip triangle")

    if args.first.read_bytes() != reference:
        parser.error(f"{args.first} differs from the vtest reference")
    green_frame = header + b"".join(green if pixel == black else pixel for pixel in pixels)
    if args.second.read_bytes() != green_frame:
        parser.error(f"{args.second} differs from the expected green-background frame")
    print("Both live Turnip captures match the expected triangle pixel for pixel.")


if __name__ == "__main__":
    main()
