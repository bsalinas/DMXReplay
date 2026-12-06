#!/usr/bin/env python3
"""Decode raw DMX sequence files to CSV."""

import argparse
import csv
import sys
from pathlib import Path

CHANNEL_COUNT = 512
FRAME_SIZE = CHANNEL_COUNT + 1


def parse_channels(value):
    channels = []
    seen = set()
    for part in value.split(","):
        bounds = part.strip().split("-")
        if len(bounds) not in (1, 2) or not all(item.isascii() and item.isdigit() for item in bounds):
            raise argparse.ArgumentTypeError("use channel numbers or ranges, e.g. 1-4,512")
        start = int(bounds[0])
        end = int(bounds[-1])
        if not 1 <= start <= end <= CHANNEL_COUNT:
            raise argparse.ArgumentTypeError("channel numbers must be 1-512 and ranges must be ascending")
        for channel in range(start, end + 1):
            if channel not in seen:
                channels.append(channel)
                seen.add(channel)
    return channels


def positive_frame(value):
    try:
        frame = int(value)
    except ValueError as exc:
        raise argparse.ArgumentTypeError("frame number must be a positive integer") from exc
    if frame < 1:
        raise argparse.ArgumentTypeError("frame number must be a positive integer")
    return frame


def decode(source, output, channels, start_frame, end_frame, changes_only):
    source.seek(0, 2)
    size = source.tell()
    if size == 0 or size % FRAME_SIZE:
        raise ValueError(f"file size {size} must be a nonzero multiple of {FRAME_SIZE} bytes")
    frame_count = size // FRAME_SIZE
    if start_frame > frame_count:
        raise ValueError(f"start frame {start_frame} exceeds file's {frame_count} frames")
    if end_frame is not None and (end_frame < start_frame or end_frame > frame_count):
        raise ValueError(f"end frame must be between {start_frame} and {frame_count}")

    source.seek(0)
    for number in range(1, frame_count + 1):
        frame = source.read(FRAME_SIZE)
        if len(frame) != FRAME_SIZE:
            raise ValueError(f"frame {number} is truncated")
        if frame[0] != 0:
            raise ValueError(f"frame {number} has nonzero start code 0x{frame[0]:02X}")

    writer = csv.writer(output, lineterminator="\n")
    writer.writerow(["frame", "start_code"] + [f"channel_{channel}" for channel in channels])
    source.seek((start_frame - 1) * FRAME_SIZE)
    previous_values = None
    last_frame = end_frame if end_frame is not None else frame_count
    for number in range(start_frame, last_frame + 1):
        frame = source.read(FRAME_SIZE)
        if len(frame) != FRAME_SIZE:
            raise ValueError(f"frame {number} is truncated")
        values = tuple(frame[channel] for channel in channels)
        if not changes_only or previous_values is None or values != previous_values:
            writer.writerow([number, frame[0], *values])
        previous_values = values


def main(argv=None):
    parser = argparse.ArgumentParser(
        description="Decode 513-byte DMX frames to CSV. Frame and channel numbers start at 1."
    )
    parser.add_argument("file", type=Path, help="input .bin sequence file")
    parser.add_argument("--channels", type=parse_channels, default=list(range(1, CHANNEL_COUNT + 1)),
                        help="channels to show, e.g. 1-4,512 (default: all)")
    parser.add_argument("--start-frame", type=positive_frame, default=1, help="first frame (inclusive)")
    parser.add_argument("--end-frame", type=positive_frame, help="last frame (inclusive)")
    parser.add_argument("--changes-only", action="store_true",
                        help="show the first selected frame and later changes in selected channels")
    args = parser.parse_args(argv)
    try:
        with args.file.open("rb") as source:
            decode(source, sys.stdout, args.channels, args.start_frame, args.end_frame, args.changes_only)
    except (OSError, ValueError) as exc:
        print(f"Error: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
