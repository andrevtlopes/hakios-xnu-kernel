#!/usr/bin/env python3
"""Check the two QEMU captures from the live Turnip triangle probe."""

import argparse
from pathlib import Path
import re


def check_trace(lines):
    assignments = []
    flushes = []
    for index, line in enumerate(lines):
        match = re.search(r"virtio_gpu_cmd_set_scanout_blob id 0, res (0x[0-9a-f]+), w 320, h 240,", line)
        if match:
            assignments.append((index, match[1]))
        match = re.search(r"virtio_gpu_cmd_res_flush res (0x[0-9a-f]+), w 320, h 240,", line)
        if match:
            flushes.append((index, match[1]))

    resources = [resource for _, resource in assignments]
    if len(resources) != 3 or resources[0] != resources[2] or resources[0] == resources[1]:
        raise ValueError("expected three scanout assignments alternating between two resources")
    if [resource for _, resource in flushes] != resources:
        raise ValueError("scanout flushes did not match the assignments")
    if any(assignment[0] >= flush[0] for assignment, flush in zip(assignments, flushes)) or any(
        flush[0] >= assignment[0] for flush, assignment in zip(flushes, assignments[1:])
    ):
        raise ValueError("each assignment must be followed by its flush before the next assignment")

    restored = next((i for i in range(flushes[-1][0] + 1, len(lines))
                     if "virtio_gpu_cmd_set_scanout id 0, res 0x1," in lines[i]), None)
    if restored is None:
        raise ValueError("console scanout was not restored after the final flush")
    unrefs = []
    for resource in resources[:2]:
        dropped = next((i for i in range(restored + 1, len(lines))
                        if lines[i].endswith(f"virtio_gpu_cmd_res_unref res {resource}")), None)
        if dropped is None:
            raise ValueError(f"resource {resource} was not retired after releasing scanout")
        unrefs.append(dropped)
    if not any(any(f"virtio_gpu_cmd_res_create_blob res {resource}," in line for resource in resources[:2])
               for line in lines[max(unrefs) + 1:]):
        raise ValueError("no replacement allocation reused a retired scanout resource ID")
    return resources


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("reference", type=Path, help="black-background vtest triangle PPM")
    parser.add_argument("first", type=Path, help="first QEMU capture PPM")
    parser.add_argument("second", type=Path, help="second QEMU capture PPM")
    parser.add_argument("--alternating-trace", type=Path, help="QEMU trace for the alternating scanout test")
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
    if args.alternating_trace:
        try:
            resources = check_trace(args.alternating_trace.read_text().splitlines())
        except ValueError as error:
            parser.error(str(error))
        print(f"Scanout alternated {' → '.join(resources)}, returned to the console, and reused a retired slot.")


if __name__ == "__main__":
    main()
