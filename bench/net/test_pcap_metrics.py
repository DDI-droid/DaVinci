#!/usr/bin/env python3
"""Unit tests for the GitHub-only QUIC packet-capture analyzer."""

from __future__ import annotations

import socket
import struct
import tempfile
import unittest
from pathlib import Path

from pcap_metrics import PcapFormatError, measure_pcaps


def ipv4_udp_packet(payload: bytes, source_port: int, destination_port: int) -> bytes:
    source = socket.inet_aton("127.0.0.1")
    destination = socket.inet_aton("127.0.0.1")
    udp_length = 8 + len(payload)
    ip_length = 20 + udp_length
    ethernet = bytes(12) + struct.pack("!H", 0x0800)
    ip = struct.pack(
        "!BBHHHBBH4s4s",
        0x45,
        0,
        ip_length,
        1,
        0,
        64,
        17,
        0,
        source,
        destination,
    )
    udp = struct.pack("!HHHH", source_port, destination_port, udp_length, 0)
    return ethernet + ip + udp + payload


def write_pcap(path: Path, packets: list[tuple[int, bytes]]) -> None:
    with path.open("wb") as capture:
        capture.write(struct.pack("<IHHIIII", 0xA1B2C3D4, 2, 4, 0, 0, 65535, 1))
        for timestamp_us, packet in packets:
            seconds, fraction = divmod(timestamp_us, 1_000_000)
            capture.write(struct.pack("<IIII", seconds, fraction, len(packet), len(packet)))
            capture.write(packet)


class PcapMetricsTests(unittest.TestCase):
    def test_matches_outgoing_and_incoming_udp_and_interpolates_percentiles(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            payloads = [b"probe-1", b"probe-2", b"probe-3"]
            egress = [
                (0, ipv4_udp_packet(payloads[0], 50000, 4433)),
                (1_000, ipv4_udp_packet(payloads[1], 50000, 4433)),
                (2_000, ipv4_udp_packet(payloads[2], 50000, 4433)),
            ]
            ingress = [
                (10_000, ipv4_udp_packet(payloads[0], 50000, 4433)),
                (21_000, ipv4_udp_packet(payloads[1], 50000, 4433)),
                (32_000, ipv4_udp_packet(payloads[2], 50000, 4433)),
            ]
            write_pcap(root / "out.pcap", egress)
            write_pcap(root / "in.pcap", ingress)

            metrics = measure_pcaps(root / "out.pcap", root / "in.pcap")

            self.assertEqual(metrics["unique_egress_count"], 3)
            self.assertEqual(metrics["matched_count"], 3)
            self.assertEqual(metrics["unmatched_egress_count"], 0)
            self.assertEqual(metrics["transit_p50_us"], 20_000.0)
            self.assertEqual(metrics["transit_p99_us"], 29_800.0)

    def test_unmatched_egress_is_reported(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            packet = ipv4_udp_packet(b"lost-probe", 50000, 4433)
            write_pcap(root / "out.pcap", [(1_000, packet)])
            write_pcap(root / "in.pcap", [])

            metrics = measure_pcaps(root / "out.pcap", root / "in.pcap")

            self.assertEqual(metrics["unique_egress_count"], 1)
            self.assertEqual(metrics["matched_count"], 0)
            self.assertEqual(metrics["unmatched_egress_count"], 1)
            self.assertIsNone(metrics["transit_p50_us"])
            self.assertIsNone(metrics["transit_p99_us"])

    def test_rejects_invalid_pcap_magic(self) -> None:
        with tempfile.TemporaryDirectory() as temporary:
            root = Path(temporary)
            (root / "bad.pcap").write_bytes(b"not a pcap")
            write_pcap(root / "empty.pcap", [])

            with self.assertRaises(PcapFormatError):
                measure_pcaps(root / "bad.pcap", root / "empty.pcap")


if __name__ == "__main__":
    unittest.main()
