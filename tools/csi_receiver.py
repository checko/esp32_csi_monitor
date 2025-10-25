#!/usr/bin/env python3
"""
CSI receiver utility for wifi_csi_monitor firmware.

Listens for JSON lines over UDP, parses CSI payloads, and prints concise,
human-readable summaries with optional previews of the raw subcarrier data.
"""

from __future__ import annotations

import argparse
import socket
import statistics
import sys
from tools.csi_common import CsiSample


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Receive ESP32-S3 CSI samples over UDP.")
    parser.add_argument(
        "--bind",
        default="0.0.0.0",
        help="Local IPv4 address to bind (default: 0.0.0.0).",
    )
    parser.add_argument(
        "--port",
        type=int,
        default=3333,
        help="UDP port to listen on (default: 3333).",
    )
    parser.add_argument(
        "--preview-count",
        type=int,
        default=16,
        help="Number of raw CSI values to display per sample (default: 16).",
    )
    parser.add_argument(
        "--show-raw",
        action="store_true",
        help="Print the raw packet bytes (hex) after the summary.",
    )
    parser.add_argument(
        "--iq-stats",
        action="store_true",
        help="Compute aggregate statistics across complex I/Q pairs.",
    )
    return parser.parse_args()


def describe_sample(sample: CsiSample, preview_count: int, show_iq_stats: bool) -> str:
    preview = sample.preview(preview_count)
    ts_s = sample.ts_us / 1_000_000.0
    pieces = [
        f"t={ts_s:.6f}s",
        f"src={sample.src}",
        f"dst={sample.dst}",
        f"rssi={sample.rssi}dBm",
        f"noise={sample.noise}dBm",
        f"len={sample.length}",
        f"ch={sample.channel}",
        f"sec={sample.secondary}",
        f"invalid_first={sample.first_word_invalid}",
        f"data[0:{preview_count}]={preview}",
    ]

    if show_iq_stats and sample.data:
        iq_values = list(sample.iq_pairs())
        if iq_values:
            magnitudes = [abs(val) for val in iq_values]
            mean_mag = statistics.fmean(magnitudes)
            stdev_mag = statistics.pstdev(magnitudes) if len(magnitudes) > 1 else 0.0
            nonzero_pairs = sum(1 for val in iq_values if val.real or val.imag)
            stats_parts = [
                f"|IQ|_mean={mean_mag:.2f}",
                f"|IQ|_stdev={stdev_mag:.2f}",
                f"nonzero_pairs={nonzero_pairs}",
            ]
            pieces.extend(stats_parts)
    return " | ".join(pieces)


def run_server(args: argparse.Namespace) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((args.bind, args.port))
    print(f"Listening for CSI frames on {args.bind}:{args.port}", file=sys.stderr)

    try:
        while True:
            data, addr = sock.recvfrom(8192)
            try:
                sample = CsiSample.from_bytes(data)
            except (ValueError, struct.error) as err:
                print(f"[WARN] Failed to decode payload from {addr}: {err}", file=sys.stderr)
                continue

            summary = describe_sample(sample, args.preview_count, args.iq_stats)
            print(summary)
            if args.show_raw:
                print(data.hex())
    except KeyboardInterrupt:
        print("\nStopping receiver.", file=sys.stderr)
    finally:
        sock.close()


def main() -> None:
    args = parse_args()
    run_server(args)


if __name__ == "__main__":
    main()
