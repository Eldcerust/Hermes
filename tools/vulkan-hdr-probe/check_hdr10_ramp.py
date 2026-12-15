#!/usr/bin/env python3
"""Generate or check a controlled 10-bit luma ramp, using raw yuv420p10le."""

import argparse
import struct
import sys

LUMA_BLACK = 64
LUMA_WHITE = 940
NEUTRAL_CHROMA = 512


def generate(width, height, frames):
    values = [LUMA_BLACK + x * (LUMA_WHITE - LUMA_BLACK) // (width - 1) for x in range(width)]
    row = struct.pack(f"<{width}H", *values)
    chroma = struct.pack("<H", NEUTRAL_CHROMA) * (width * height // 2)
    frame = row * height + chroma
    for _ in range(frames):
        sys.stdout.buffer.write(frame)


def check(width, height, row, start, end):
    frame_size = width * height * 3
    raw = sys.stdin.buffer.read(frame_size)
    if len(raw) != frame_size:
        raise ValueError("The input does not contain a complete yuv420p10le frame.")
    offset = (row * width + start) * 2
    samples = struct.unpack_from(f"<{end - start}H", raw, offset)
    if any(value > 1023 for value in samples):
        raise ValueError("The selected row contains values outside yuv420p10le.")

    span = max(samples) - min(samples)
    distinct = len(set(samples))
    coverage = distinct / (span + 1)
    low_bits = [sum(value % 4 == residue for value in samples) / len(samples) for residue in range(4)]
    reversals = sum(second < first for first, second in zip(samples, samples[1:]))
    passed = span >= 256 and coverage >= 0.90 and reversals == 0 and all(
        0.15 <= fraction <= 0.35 for fraction in low_bits
    )
    print(
        f"{'PASS' if passed else 'FAIL'}: span={span}, distinct={distinct}, "
        f"coverage={coverage:.1%}, reversals={reversals}, "
        f"low bits={', '.join(f'{fraction:.1%}' for fraction in low_bits)}"
    )
    return 0 if passed else 1


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    modes = parser.add_subparsers(dest="mode", required=True)
    generator = modes.add_parser("generate", help="write a ramp to stdout")
    checker = modes.add_parser("check", help="read a decoded frame from stdin")
    for mode in (generator, checker):
        mode.add_argument("width", type=int)
        mode.add_argument("height", type=int)
    generator.add_argument("--frames", type=int, default=1)
    checker.add_argument("--row", type=int)
    checker.add_argument("--start", type=int, default=0)
    checker.add_argument("--end", type=int)
    args = parser.parse_args()

    if args.width <= 0 or args.height <= 0 or args.width % 2 or args.height % 2:
        parser.error("Use positive even dimensions for yuv420p10le.")
    if args.mode == "generate":
        if args.width < LUMA_WHITE - LUMA_BLACK + 1 or args.frames < 1:
            parser.error("The ramp requires at least 877 columns and one frame.")
        generate(args.width, args.height, args.frames)
        return 0

    row = args.height // 2 if args.row is None else args.row
    end = args.width if args.end is None else args.end
    if not 0 <= row < args.height or not 0 <= args.start < end <= args.width:
        parser.error("The selected row and columns must lie within the frame.")
    try:
        return check(args.width, args.height, row, args.start, end)
    except ValueError as error:
        parser.error(str(error))


if __name__ == "__main__":
    sys.exit(main())
