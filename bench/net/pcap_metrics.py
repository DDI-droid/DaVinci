#!/usr/bin/env python3
"""Measure loopback UDP transit time from two classic-PCAP captures.

The first capture is expected to be tcpdump's ``-Q out`` file and the second
its ``-Q in`` file. Datagram identity is the IP version, IP/UDP 4-tuple, and
complete UDP payload. Repeated byte-identical datagrams are deliberately
counted once; for an identity repeated in a capture, its earliest timestamp is
used because the requested identity does not distinguish those transmissions.

The public :func:`measure_pcaps` function returns JSON-serializable metrics;
running this module prints the same result as JSON. Transit percentiles use
linear interpolation at rank ``p * (n - 1)`` and are reported to the nearest
nanosecond (0.001 microsecond). IPv4/IPv6 fragments and IPv6 jumbograms are
ignored: a fragment alone is not a complete UDP datagram, and jumbograms are
outside the QUIC probe's packet-size range.
"""

from __future__ import annotations

import argparse
import json
import os
import struct
import sys
from typing import Dict, Iterator, Optional, Tuple, Union


# Classic pcap magic bytes map to (byte order, timestamp ticks per second).
_PCAP_MAGICS = {
    b"\xd4\xc3\xb2\xa1": ("<", 1_000_000),  # little-endian, microseconds
    b"\xa1\xb2\xc3\xd4": (">", 1_000_000),  # big-endian, microseconds
    b"\x4d\x3c\xb2\xa1": ("<", 1_000_000_000),  # little-endian, nanoseconds
    b"\xa1\xb2\x3c\x4d": (">", 1_000_000_000),  # big-endian, nanoseconds
}

_DLT_EN10MB = 1
_DLT_RAW = 12
_LINKTYPE_RAW = 101
_DLT_LINUX_SLL = 113
_DLT_LINUX_SLL2 = 276
_SUPPORTED_LINKTYPES = {
    _DLT_EN10MB,
    _DLT_RAW,
    _LINKTYPE_RAW,
    _DLT_LINUX_SLL,
    _DLT_LINUX_SLL2,
}

_ETHERTYPE_IPV4 = 0x0800
_ETHERTYPE_IPV6 = 0x86DD
_VLAN_ETHERTYPES = {0x8100, 0x88A8, 0x9100}
_UDP_PROTOCOL = 17
# A regular QUIC UDP packet is far smaller than this. The limit avoids
# allocating gigabytes if a corrupt record length is present in an input file.
_MAX_CAPTURED_RECORD_BYTES = 16 * 1024 * 1024

DatagramKey = Tuple[int, bytes, int, bytes, int, bytes]
PcapPath = Union[str, os.PathLike]
Metrics = Dict[str, Union[int, float, None]]


class PcapFormatError(ValueError):
    """Raised when a classic-PCAP header or record is malformed/unsupported."""


def _packet_bytes_available(
    packet: bytes, required_end: int, capture_truncated: bool, context: str
) -> bool:
    """Return whether the required bytes exist; skip snaplen-truncated frames."""
    if required_end <= len(packet):
        return True
    if capture_truncated:
        return False
    raise PcapFormatError("truncated " + context)


def _locate_network_layer(packet: bytes, linktype: int) -> Optional[Tuple[int, int]]:
    """Return ``(IP version, IP-header offset)`` for a supported link layer."""
    if linktype == _DLT_EN10MB:
        if len(packet) < 14:
            return None
        ethertype = struct.unpack_from("!H", packet, 12)[0]
        offset = 14
        # VLAN tags are common on Ethernet captures even though loopback
        # normally has none. Bound nesting to avoid pathological input.
        for _ in range(8):
            if ethertype not in _VLAN_ETHERTYPES:
                break
            if len(packet) < offset + 4:
                return None
            ethertype = struct.unpack_from("!H", packet, offset + 2)[0]
            offset += 4
        else:
            return None
        if ethertype == _ETHERTYPE_IPV4:
            return 4, offset
        if ethertype == _ETHERTYPE_IPV6:
            return 6, offset
        return None

    if linktype == _DLT_LINUX_SLL:
        if len(packet) < 16:
            return None
        ethertype = struct.unpack_from("!H", packet, 14)[0]
        offset = 16
    elif linktype == _DLT_LINUX_SLL2:
        if len(packet) < 20:
            return None
        ethertype = struct.unpack_from("!H", packet, 0)[0]
        offset = 20
    elif linktype in (_DLT_RAW, _LINKTYPE_RAW):
        if not packet:
            return None
        version = packet[0] >> 4
        if version in (4, 6):
            return version, 0
        return None
    else:  # The global-header validation should make this unreachable.
        return None

    if ethertype == _ETHERTYPE_IPV4:
        return 4, offset
    if ethertype == _ETHERTYPE_IPV6:
        return 6, offset
    return None


def _make_datagram_key(
    packet: bytes,
    version: int,
    source_ip: bytes,
    destination_ip: bytes,
    udp_offset: int,
    udp_length: int,
) -> DatagramKey:
    source_port, destination_port = struct.unpack_from("!HH", packet, udp_offset)
    udp_payload = packet[udp_offset + 8 : udp_offset + udp_length]
    return (
        version,
        source_ip,
        source_port,
        destination_ip,
        destination_port,
        udp_payload,
    )


def _parse_ipv4_udp(
    packet: bytes, offset: int, original_length: int, capture_truncated: bool
) -> Optional[DatagramKey]:
    if not _packet_bytes_available(
        packet, offset + 20, capture_truncated, "IPv4 header"
    ):
        return None
    if packet[offset] >> 4 != 4:
        raise PcapFormatError("EtherType/raw header says IPv4 but version is not 4")

    header_length = (packet[offset] & 0x0F) * 4
    if header_length < 20:
        raise PcapFormatError("invalid IPv4 header length")
    if not _packet_bytes_available(
        packet, offset + header_length, capture_truncated, "IPv4 options/header"
    ):
        return None

    total_length = struct.unpack_from("!H", packet, offset + 2)[0]
    if total_length < header_length:
        raise PcapFormatError("IPv4 total length is shorter than its header")
    if offset + total_length > original_length:
        raise PcapFormatError("IPv4 total length exceeds the captured record's wire length")

    if packet[offset + 9] != _UDP_PROTOCOL:
        return None

    fragment = struct.unpack_from("!H", packet, offset + 6)[0]
    if fragment & 0x3FFF:  # more-fragments flag or a nonzero fragment offset
        return None

    if total_length < header_length + 8:
        raise PcapFormatError("IPv4 UDP packet is shorter than the UDP header")
    udp_offset = offset + header_length
    if not _packet_bytes_available(
        packet, udp_offset + 8, capture_truncated, "UDP header"
    ):
        return None

    udp_length = struct.unpack_from("!H", packet, udp_offset + 4)[0]
    if udp_length < 8:
        raise PcapFormatError("invalid IPv4 UDP length")
    if udp_length > total_length - header_length:
        raise PcapFormatError("IPv4 UDP length exceeds the IP payload")
    if not _packet_bytes_available(
        packet, udp_offset + udp_length, capture_truncated, "complete UDP datagram"
    ):
        return None

    return _make_datagram_key(
        packet,
        4,
        packet[offset + 12 : offset + 16],
        packet[offset + 16 : offset + 20],
        udp_offset,
        udp_length,
    )


def _parse_ipv6_udp(
    packet: bytes, offset: int, original_length: int, capture_truncated: bool
) -> Optional[DatagramKey]:
    if not _packet_bytes_available(
        packet, offset + 40, capture_truncated, "IPv6 header"
    ):
        return None
    if packet[offset] >> 4 != 6:
        raise PcapFormatError("EtherType/raw header says IPv6 but version is not 6")

    payload_length = struct.unpack_from("!H", packet, offset + 4)[0]
    if payload_length == 0:
        # A non-empty IPv6 jumbogram uses a Jumbo Payload option and UDP length
        # zero; it is not part of this probe's supported packet-size range.
        return None
    ip_end = offset + 40 + payload_length
    if ip_end > original_length:
        raise PcapFormatError("IPv6 payload length exceeds the record's wire length")

    next_header = packet[offset + 6]
    cursor = offset + 40

    # Walk the common IPv6 extension headers to find the upper-layer protocol.
    # Fragmented datagrams are skipped below; reassembly is intentionally not
    # attempted because the requested identity is a complete UDP datagram.
    for _ in range(32):
        if next_header == _UDP_PROTOCOL:
            break
        if next_header in (50, 59):  # ESP or No Next Header
            return None

        if next_header == 44:  # Fragment header, always eight bytes
            extension_length = 8
            if cursor + extension_length > ip_end:
                raise PcapFormatError("IPv6 fragment header exceeds the payload")
            if not _packet_bytes_available(
                packet,
                cursor + extension_length,
                capture_truncated,
                "IPv6 fragment header",
            ):
                return None
            fragment = struct.unpack_from("!H", packet, cursor + 2)[0]
            following_header = packet[cursor]
            cursor += extension_length
            next_header = following_header
            if fragment & 0xFFF9:  # nonzero offset or more-fragments flag
                return None
            continue

        if next_header in (0, 43, 60, 135, 139, 140, 51):
            if cursor + 2 > ip_end:
                raise PcapFormatError("incomplete IPv6 extension header")
            if not _packet_bytes_available(
                packet, cursor + 2, capture_truncated, "IPv6 extension header"
            ):
                return None
            following_header = packet[cursor]
            length_field = packet[cursor + 1]
            if next_header == 51:  # Authentication Header, 32-bit words
                extension_length = (length_field + 2) * 4
            else:  # Hop-by-Hop, Routing, Destination, Mobility, HIP, Shim6
                extension_length = (length_field + 1) * 8
            if cursor + extension_length > ip_end:
                raise PcapFormatError("IPv6 extension length exceeds the payload")
            if not _packet_bytes_available(
                packet,
                cursor + extension_length,
                capture_truncated,
                "IPv6 extension header",
            ):
                return None
            cursor += extension_length
            next_header = following_header
            continue

        # Any other upper-layer protocol is not UDP.
        return None
    else:
        if next_header != _UDP_PROTOCOL:
            raise PcapFormatError("too many IPv6 extension headers")

    if cursor + 8 > ip_end:
        raise PcapFormatError("IPv6 UDP packet is shorter than the UDP header")
    if not _packet_bytes_available(
        packet, cursor + 8, capture_truncated, "UDP header"
    ):
        return None

    udp_length = struct.unpack_from("!H", packet, cursor + 4)[0]
    if udp_length == 0:
        # UDP length zero is reserved for IPv6 jumbograms, which are skipped.
        return None
    if udp_length < 8:
        raise PcapFormatError("invalid IPv6 UDP length")
    if udp_length > ip_end - cursor:
        raise PcapFormatError("IPv6 UDP length exceeds the IP payload")
    if not _packet_bytes_available(
        packet, cursor + udp_length, capture_truncated, "complete UDP datagram"
    ):
        return None

    return _make_datagram_key(
        packet,
        6,
        packet[offset + 8 : offset + 24],
        packet[offset + 24 : offset + 40],
        cursor,
        udp_length,
    )


def _extract_udp_datagram(
    packet: bytes, linktype: int, original_length: int
) -> Optional[DatagramKey]:
    capture_truncated = len(packet) < original_length
    network = _locate_network_layer(packet, linktype)
    if network is None:
        return None
    version, offset = network
    if version == 4:
        return _parse_ipv4_udp(packet, offset, original_length, capture_truncated)
    return _parse_ipv6_udp(packet, offset, original_length, capture_truncated)


def _iter_udp_datagrams(path: PcapPath) -> Iterator[Tuple[DatagramKey, int]]:
    """Yield (identity, timestamp_ns) without retaining the capture in memory."""
    display_path = str(path)
    with open(path, "rb") as capture:
        magic = capture.read(4)
        magic_info = _PCAP_MAGICS.get(magic)
        if magic_info is None:
            raise PcapFormatError(
                "{}: not a supported classic-PCAP file (bad/truncated magic)".format(
                    display_path
                )
            )
        byte_order, ticks_per_second = magic_info

        global_tail = capture.read(20)
        if len(global_tail) != 20:
            raise PcapFormatError("{}: truncated global header".format(display_path))
        major, minor, _thiszone, _sigfigs, snaplen, network = struct.unpack(
            byte_order + "HHiIII", global_tail
        )
        if major != 2:
            raise PcapFormatError(
                "{}: unsupported classic-PCAP version {}.{}".format(
                    display_path, major, minor
                )
            )
        if snaplen == 0:
            raise PcapFormatError("{}: snaplen must be nonzero".format(display_path))

        # The upper bits of the classic-PCAP LinkType word may carry link-layer
        # metadata; the DLT/LINKTYPE value itself is in its low 16 bits.
        linktype = network & 0xFFFF
        if linktype not in _SUPPORTED_LINKTYPES:
            raise PcapFormatError(
                "{}: unsupported link type {}".format(display_path, linktype)
            )

        record_number = 0
        while True:
            record_header = capture.read(16)
            if not record_header:
                return
            record_number += 1
            if len(record_header) != 16:
                raise PcapFormatError(
                    "{}: truncated record header {}".format(display_path, record_number)
                )

            seconds, fraction, captured_length, original_length = struct.unpack(
                byte_order + "IIII", record_header
            )
            if fraction >= ticks_per_second:
                raise PcapFormatError(
                    "{}: invalid timestamp fraction in record {}".format(
                        display_path, record_number
                    )
                )
            if captured_length > snaplen:
                raise PcapFormatError(
                    "{}: captured length exceeds snaplen in record {}".format(
                        display_path, record_number
                    )
                )
            if captured_length > original_length:
                raise PcapFormatError(
                    "{}: captured length exceeds wire length in record {}".format(
                        display_path, record_number
                    )
                )
            if captured_length > _MAX_CAPTURED_RECORD_BYTES:
                raise PcapFormatError(
                    "{}: record {} exceeds the {}-byte safety limit".format(
                        display_path, record_number, _MAX_CAPTURED_RECORD_BYTES
                    )
                )

            packet = capture.read(captured_length)
            if len(packet) != captured_length:
                raise PcapFormatError(
                    "{}: truncated packet data in record {}".format(
                        display_path, record_number
                    )
                )

            timestamp_ns = seconds * 1_000_000_000
            if ticks_per_second == 1_000_000:
                timestamp_ns += fraction * 1_000
            else:
                timestamp_ns += fraction

            try:
                identity = _extract_udp_datagram(
                    packet, linktype, original_length
                )
            except PcapFormatError as error:
                raise PcapFormatError(
                    "{}: malformed packet in record {}: {}".format(
                        display_path, record_number, error
                    )
                ) from error
            if identity is not None:
                yield identity, timestamp_ns


def _quantile_us(samples_ns: list, numerator: int, denominator: int) -> Optional[float]:
    """Return the linearly interpolated quantile in microseconds."""
    if not samples_ns:
        return None
    ordered = sorted(samples_ns)
    position_numerator = (len(ordered) - 1) * numerator
    lower_index, remainder = divmod(position_numerator, denominator)
    upper_index = min(lower_index + 1, len(ordered) - 1)
    quantile_ns = ordered[lower_index] + (
        ordered[upper_index] - ordered[lower_index]
    ) * (remainder / denominator)
    return round(quantile_ns / 1_000.0, 3)


def measure_pcaps(egress_pcap: PcapPath, ingress_pcap: PcapPath) -> Metrics:
    """Match unique UDP datagrams across egress and ingress classic-PCAP files.

    ``unique_egress_count`` counts distinct IP/UDP 4-tuple-plus-payload
    identities in the egress file. ``matched_count`` counts those identities
    also seen in the ingress file; identical repeated records count only once.
    A matched identity contributes one transit sample, using the earliest
    timestamp seen for that identity in each file.

    Raises :class:`PcapFormatError` for invalid/unsupported pcap structure or
    malformed decoded IP/UDP headers. Raises :class:`ValueError` if a matched
    datagram has a negative timestamp delta, since it cannot represent a valid
    one-way transit measurement.
    """
    egress_times: Dict[DatagramKey, int] = {}
    for identity, timestamp_ns in _iter_udp_datagrams(egress_pcap):
        previous = egress_times.get(identity)
        if previous is None or timestamp_ns < previous:
            egress_times[identity] = timestamp_ns

    ingress_times: Dict[DatagramKey, int] = {}
    for identity, timestamp_ns in _iter_udp_datagrams(ingress_pcap):
        if identity not in egress_times:
            continue
        previous = ingress_times.get(identity)
        if previous is None or timestamp_ns < previous:
            ingress_times[identity] = timestamp_ns

    transit_ns = []
    for identity, ingress_time in ingress_times.items():
        elapsed = ingress_time - egress_times[identity]
        if elapsed < 0:
            raise ValueError(
                "matched UDP identity has an ingress timestamp before its egress timestamp"
            )
        transit_ns.append(elapsed)

    matched_count = len(ingress_times)
    return {
        "unique_egress_count": len(egress_times),
        "matched_count": matched_count,
        "unmatched_egress_count": len(egress_times) - matched_count,
        "transit_p50_us": _quantile_us(transit_ns, 50, 100),
        "transit_p99_us": _quantile_us(transit_ns, 99, 100),
    }


def main(argv: Optional[list] = None) -> int:
    parser = argparse.ArgumentParser(
        description=(
            "Match UDP datagrams in tcpdump classic-PCAP -Q out and -Q in "
            "captures and report one-way transit percentiles as JSON."
        )
    )
    parser.add_argument("egress_pcap", help="tcpdump capture made with -Q out")
    parser.add_argument("ingress_pcap", help="tcpdump capture made with -Q in")
    args = parser.parse_args(argv)

    try:
        metrics = measure_pcaps(args.egress_pcap, args.ingress_pcap)
    except (OSError, ValueError) as error:
        print("pcap_metrics: {}".format(error), file=sys.stderr)
        return 2

    print(json.dumps(metrics, indent=2, sort_keys=True, allow_nan=False))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
