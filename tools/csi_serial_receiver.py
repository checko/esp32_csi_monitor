#!/usr/bin/env python3
"""
UART CSI receiver for the wifi_csi_monitor firmware.

Listens on a serial port for CSV/base64-encoded CSI frames and renders
human-readable summaries.
"""

from __future__ import annotations

import argparse
import base64
import struct
import sys
from typing import Optional

import serial
from serial import SerialException

from tools.csi_common import CsiSample, describe_sample


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Receive ESP32-S3 CSI samples over UART.")
    parser.add_argument("--port", default="/dev/ttyUSB0", help="Serial port connected to the ESP32-S3.")
    parser.add_argument("--baud", type=int, default=921600, help="UART baud rate (default: 921600).")
    parser.add_argument(
        "--preview-count",
        type=int,
        default=16,
        help="Number of raw CSI values to display per sample (default: 16).",
    )
    parser.add_argument(
        "--iq-stats",
        action="store_true",
        help="Compute aggregate statistics across complex I/Q pairs.",
    )
    parser.add_argument(
        "--timeout",
        type=float,
        default=1.0,
        help="Serial read timeout in seconds (default: 1.0).",
    )
    return parser.parse_args()


def line_to_sample(line: str) -> Optional[CsiSample]:
    if not line.startswith("CSI,"):
        return None

    parts = line.split(",", 10)
    if len(parts) != 11:
        raise ValueError(f"Unexpected field count: {len(parts)}")

    (
        _prefix,
        ts_us,
        rssi,
        noise,
        channel,
        secondary,
        first_invalid,
        length,
        src_mac,
        dst_mac,
        b64_payload,
    ) = parts

    ts_val = int(ts_us)
    rssi_val = int(rssi)
    noise_val = int(noise)
    channel_val = int(channel)
    secondary_val = int(secondary)
    first_invalid_val = bool(int(first_invalid))
    length_val = int(length)

    raw_bytes = base64.b64decode(b64_payload)
    if len(raw_bytes) != length_val:
        raise ValueError(f"CSI payload length mismatch ({len(raw_bytes)} != {length_val})")

    data = list(struct.unpack(f"<{length_val}b", raw_bytes))

    return CsiSample(
        ts_us=ts_val,
        rssi=rssi_val,
        noise=noise_val,
        channel=channel_val,
        secondary=secondary_val,
        src=src_mac,
        dst=dst_mac,
        length=length_val,
        first_word_invalid=first_invalid_val,
        data=data,
    )


def run_serial(args: argparse.Namespace) -> None:
    try:
        ser = serial.Serial(args.port, baudrate=args.baud, timeout=args.timeout)
    except SerialException as err:
        print(f"[ERROR] Unable to open {args.port}: {err}", file=sys.stderr)
        return

    print(f"Listening for CSI frames on {args.port} @ {args.baud} baud", file=sys.stderr)

    try:
        while True:
            try:
                raw = ser.readline()
            except SerialException as err:
                print(f"[ERROR] Serial error: {err}", file=sys.stderr)
                break

            if not raw:
                continue

            try:
                line = raw.decode("utf-8", errors="ignore").strip()
            except UnicodeDecodeError:
                continue

            if not line:
                continue

            try:
                sample = line_to_sample(line)
            except ValueError as err:
                print(f"[WARN] {err}: {line[:80]}", file=sys.stderr)
                continue

            if sample is None:
                continue

            summary = describe_sample(sample, args.preview_count, args.iq_stats)
            print(summary)
    except KeyboardInterrupt:
        print("\nStopping receiver.", file=sys.stderr)
    finally:
        ser.close()


def main() -> None:
    args = parse_args()
    run_serial(args)


if __name__ == "__main__":
    main()
