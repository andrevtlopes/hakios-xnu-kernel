#!/usr/bin/env python3
"""Verify a native scanout run and reconstruct its guest frame as a PPM."""

import argparse
from pathlib import Path
import re


def read_frame(serial):
    lines = serial.read_bytes().splitlines()
    result = re.compile(
        rb"virtio-gpu: native context scanout passed \((320x240|640x480) gradient via CP_MEMCPY\)"
    )
    matches = [match for line in lines if (match := result.fullmatch(line))]
    if len(matches) != 1:
        raise ValueError("expected one successful native scanout in the serial log")
    width, height = map(int, matches[0][1].split(b"x"))
    segments = [line[len(b"FRAMEPIX"):] for line in lines if line.startswith(b"FRAMEPIX")]
    if len(segments) != width * height // 16:
        raise ValueError(f"expected {width * height // 16} FRAMEPIX lines, got {len(segments)}")
    hex_line = re.compile(rb"[0-9a-f]{128}")
    if any(not hex_line.fullmatch(segment) for segment in segments):
        raise ValueError("invalid or truncated FRAMEPIX line")

    words = bytes.fromhex(b"".join(segments).decode("ascii"))
    rgb = bytearray()
    for i in range(width * height):
        y, x = divmod(i, width)
        argb = words[4 * i:4 * i + 4]
        expected = bytes((255, x * 255 // (width - 1), y * 255 // (height - 1), 128))
        if argb != expected:
            raise ValueError(f"pixel ({x}, {y}) is {argb.hex()}, expected {expected.hex()}")
        rgb.extend(argb[1:])
    return width, height, rgb


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        width, height, rgb = read_frame(args.serial)
        args.output.write_bytes(f"P6\n{width} {height}\n255\n".encode("ascii") + rgb)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(f"Verified {width * height} pixels ({width}x{height}), wrote {args.output}")


if __name__ == "__main__":
    main()
