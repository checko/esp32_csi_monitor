"""
Shared utilities for decoding ESP32-S3 CSI UDP payloads.
"""

from __future__ import annotations

from dataclasses import dataclass
from typing import Iterable, List
import struct

CSI_HEADER_STRUCT = struct.Struct("<QbbBBBBH6s6s")


@dataclass
class CsiSample:
    ts_us: int
    rssi: int
    noise: int
    channel: int
    secondary: int
    src: str
    dst: str
    length: int
    first_word_invalid: bool
    data: List[int]

    def preview(self, count: int) -> str:
        subset = self.data[:count]
        return ", ".join(str(v) for v in subset)

    def iq_pairs(self) -> Iterable[complex]:
        pairs = len(self.data) // 2
        for idx in range(pairs):
            i_val = self.data[2 * idx]
            q_val = self.data[2 * idx + 1]
            yield complex(i_val, q_val)

    @classmethod
    def from_bytes(cls, payload: bytes) -> "CsiSample":
        if len(payload) < CSI_HEADER_STRUCT.size:
            raise ValueError("Payload too short for CSI header")

        ts_us, rssi, noise, channel, secondary, first_invalid, _reserved, length, src_mac, dst_mac = CSI_HEADER_STRUCT.unpack_from(
            payload
        )
        expected_len = CSI_HEADER_STRUCT.size + length
        if len(payload) < expected_len:
            raise ValueError(f"CSI payload truncated: expected {expected_len} bytes, got {len(payload)}")

        data = list(struct.unpack_from(f"<{length}b", payload, CSI_HEADER_STRUCT.size))
        return cls(
            ts_us=ts_us,
            rssi=rssi,
            noise=noise,
            channel=channel,
            secondary=secondary,
            src=mac_to_str(src_mac),
            dst=mac_to_str(dst_mac),
            length=length,
            first_word_invalid=bool(first_invalid),
            data=data,
        )


def mac_to_str(raw: bytes) -> str:
    return ":".join(f"{byte:02x}" for byte in raw)
