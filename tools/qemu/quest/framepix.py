#!/usr/bin/env python3
"""Verify a native scanout run and reconstruct its guest frame as a PPM."""

import argparse
from pathlib import Path
import re


def read_frame(serial, frame=1):
    lines = serial.read_bytes().splitlines()
    result = re.compile(
        rb"virtio-gpu: native context scanout passed "
        rb"\((320x240|640x480) (gradient via CP_MEMCPY|Turnip triangle via native replay)\)"
    )
    matches = [match for line in lines if (match := result.fullmatch(line))]
    if len(matches) != 1:
        raise ValueError("expected one successful native scanout in the serial log")
    width, height = map(int, matches[0][1].split(b"x"))
    triangle = matches[0][2].startswith(b"Turnip triangle")
    markers = [(i, line) for i, line in enumerate(lines) if line.startswith(b"FRAMEBEGIN ")]
    if markers:
        if [line for _, line in markers] != [b"FRAMEBEGIN 1", b"FRAMEBEGIN 2"]:
            raise ValueError("expected frame markers 1 and 2 in order")
        start = markers[frame - 1][0] + 1
        end = markers[1][0] if frame == 1 else len(lines)
        lines = lines[start:end]
    elif frame != 1:
        raise ValueError("serial log does not contain a second frame")
    segments = [line[len(b"FRAMEPIX"):] for line in lines if line.startswith(b"FRAMEPIX")]
    if len(segments) != width * height // 16:
        raise ValueError(f"expected {width * height // 16} FRAMEPIX lines, got {len(segments)}")
    hex_line = re.compile(rb"[0-9a-f]{128}")
    if any(not hex_line.fullmatch(segment) for segment in segments):
        raise ValueError("invalid or truncated FRAMEPIX line")

    words = bytes.fromhex(b"".join(segments).decode("ascii"))
    rgb = bytearray()
    colored = 0
    for i in range(width * height):
        y, x = divmod(i, width)
        argb = words[4 * i:4 * i + 4]
        if triangle:
            if argb == b"\xff\xff\x00\xff":
                colored += 1
            elif argb != b"\xff\x00\x00\x00":
                raise ValueError(f"unexpected triangle pixel ({x}, {y}): {argb.hex()}")
        else:
            red, green = x * 255 // (width - 1), y * 255 // (height - 1)
            expected = bytes((255, red, green, 128) if frame == 1 else (255, 255 - red, 255 - green, 127))
            if argb != expected:
                raise ValueError(f"pixel ({x}, {y}) is {argb.hex()}, expected {expected.hex()}")
        rgb.extend(argb[1:])
    if triangle and colored != 21600:
        raise ValueError(f"expected 21600 magenta pixels, got {colored}")
    return width, height, rgb


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("serial", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--frame", type=int, choices=(1, 2), default=1)
    args = parser.parse_args()
    try:
        width, height, rgb = read_frame(args.serial, args.frame)
        args.output.write_bytes(f"P6\n{width} {height}\n255\n".encode("ascii") + rgb)
    except (OSError, ValueError) as error:
        parser.exit(1, f"{error}\n")
    print(f"Verified {width * height} pixels ({width}x{height}), wrote {args.output}")


if __name__ == "__main__":
    main()
