#!/usr/bin/env python3
"""
Real-time CSI visualizer for the wifi_csi_monitor project.

Displays magnitude (in dB) and phase (degrees) across subcarriers, updating
whenever a new CSI frame arrives over UDP.
"""

from __future__ import annotations

import argparse
import socket
import sys
from typing import Tuple

import matplotlib.pyplot as plt
import numpy as np

from tools.csi_common import CsiSample


def parse_args() -> argparse.Namespace:
    parser = argparse.ArgumentParser(description="Plot ESP32-S3 CSI frames in real time.")
    parser.add_argument("--bind", default="0.0.0.0", help="Local IPv4 address to bind (default: 0.0.0.0).")
    parser.add_argument("--port", type=int, default=3333, help="UDP port to listen on (default: 3333).")
    parser.add_argument(
        "--phase-unwrap",
        action="store_true",
        help="Unwrap CSI phase to make discontinuities easier to track.",
    )
    parser.add_argument(
        "--pause",
        type=float,
        default=0.05,
        help="UI refresh pause in seconds (default: 0.05). Lower for faster redraws.",
    )
    return parser.parse_args()


def compute_series(sample: CsiSample, unwrap: bool) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    iq_values = np.fromiter(sample.iq_pairs(), dtype=np.complex64)
    if iq_values.size == 0:
        return np.array([]), np.array([]), np.array([])

    subcarriers = np.arange(iq_values.size)
    magnitudes = 20.0 * np.log10(np.abs(iq_values) + 1e-6)
    phases = np.angle(iq_values)
    if unwrap:
        phases = np.unwrap(phases)
    phases = np.degrees(phases)
    return subcarriers, magnitudes, phases


def run_plotter(args: argparse.Namespace) -> None:
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    sock.bind((args.bind, args.port))
    sock.settimeout(1.0)

    print(f"Listening for CSI frames on {args.bind}:{args.port}", file=sys.stderr)

    plt.ion()
    fig, (ax_mag, ax_phase) = plt.subplots(2, 1, sharex=True, figsize=(10, 6))
    fig.canvas.manager.set_window_title("ESP32-S3 CSI Monitor")

    line_mag, = ax_mag.plot([], [], "b.-", linewidth=1, markersize=3)
    line_phase, = ax_phase.plot([], [], "r.-", linewidth=1, markersize=3)

    ax_mag.set_ylabel("Magnitude (dB)")
    ax_phase.set_ylabel("Phase (deg)")
    ax_phase.set_xlabel("Subcarrier Index")

    info_text = ax_mag.text(
        0.01, 0.95, "", transform=ax_mag.transAxes, fontsize=10, verticalalignment="top", bbox=dict(facecolor="white", alpha=0.6)
    )

    while plt.fignum_exists(fig.number):
        try:
            data, addr = sock.recvfrom(4096)
        except socket.timeout:
            plt.pause(args.pause)
            continue
        except OSError as err:
            print(f"[ERROR] Socket error: {err}", file=sys.stderr)
            break

        try:
            sample = CsiSample.from_bytes(data)
        except ValueError as err:
            print(f"[WARN] Failed to decode payload from {addr}: {err}", file=sys.stderr)
            continue

        subcarriers, magnitudes, phases = compute_series(sample, unwrap=args.phase_unwrap)
        if subcarriers.size == 0:
            continue

        line_mag.set_data(subcarriers, magnitudes)
        line_phase.set_data(subcarriers, phases)

        ax_mag.relim()
        ax_mag.autoscale_view()

        ax_phase.relim()
        ax_phase.autoscale_view()

        info_text.set_text(
            f"RSSI: {sample.rssi} dBm    Noise: {sample.noise} dBm    "
            f"Ch: {sample.channel}    Len: {sample.length}    Src: {sample.src}"
        )

        fig.canvas.draw_idle()
        fig.canvas.flush_events()
        plt.pause(args.pause)

    plt.ioff()
    plt.close(fig)
    sock.close()


def main() -> None:
    args = parse_args()
    run_plotter(args)


if __name__ == "__main__":
    main()
