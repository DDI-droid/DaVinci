#!/usr/bin/env python3
"""Samples one device's tbf backlog and its fq_codel's active flow buckets over netlink: lines of monotonic ns, backlog bytes and buckets (-1 without fq_codel),
every few milliseconds, until terminated. Run inside the bottleneck's namespace: qdisc_nl.py DEVICE INTERVAL_US OUTPUT."""

from __future__ import annotations

import pathlib
import signal
import socket
import struct
import sys
import time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import backlog_nl as nl  # noqa: E402  (netlink framing and the tbf backlog)

TCA_XSTATS = 4
TCA_STATS_APP = 4
FQ_CODEL_QDISC = struct.Struct("=IIIIIII")  # type, maxpacket, drop_overlimit, ecn_mark, new_flow_count, new_flows_len, old_flows_len


def buckets_of(xstats: bytes) -> int | None:
    if len(xstats) < FQ_CODEL_QDISC.size:
        return None
    fields = FQ_CODEL_QDISC.unpack_from(xstats)
    return fields[5] + fields[6] if fields[0] == 0 else None


def sample(data: bytes, ifindex: int) -> tuple[int | None, int | None, bool]:
    offset, backlog, buckets, done = 0, None, None, False
    while offset + nl.HEADER.size <= len(data):
        length, kind, _, _, _ = nl.HEADER.unpack_from(data, offset)
        if length < nl.HEADER.size:
            return backlog, buckets, True
        if kind in (nl.NLMSG_DONE, nl.NLMSG_ERROR):
            done = True
        elif kind == nl.RTM_NEWQDISC and nl.TCMSG.unpack_from(data, offset + nl.HEADER.size)[3] == ifindex:
            qdisc_kind, queue, xstats = b"", None, None
            for attr, value in nl.attributes(data, offset + nl.HEADER.size + nl.TCMSG.size, offset + length):
                if attr == nl.TCA_KIND:
                    qdisc_kind = value.rstrip(b"\0")
                elif attr == nl.TCA_STATS2:
                    for inner, stats in nl.attributes(value, 0, len(value)):
                        if inner == nl.TCA_STATS_QUEUE and len(stats) >= nl.QUEUE.size:
                            queue = nl.QUEUE.unpack_from(stats)
                        elif inner == TCA_STATS_APP:
                            xstats = stats
                elif attr == TCA_XSTATS and xstats is None:
                    xstats = value
            if qdisc_kind == b"tbf" and queue is not None:
                backlog = queue[1]
            elif qdisc_kind == b"fq_codel" and xstats is not None:
                buckets = buckets_of(xstats)
        offset += (length + 3) & ~3
    return backlog, buckets, done


def main() -> int:
    device, interval_us, output = sys.argv[1], int(sys.argv[2]), sys.argv[3]
    running = [True]
    signal.signal(signal.SIGTERM, lambda *_: running.__setitem__(0, False))
    ifindex = socket.if_nametoindex(device)
    sock = socket.socket(socket.AF_NETLINK, socket.SOCK_RAW, socket.NETLINK_ROUTE)
    sock.bind((0, 0))
    period = interval_us / 1e6
    sequence = 0
    with open(output, "w", encoding="ascii", buffering=1) as out:
        next_at = time.monotonic()
        while running[0]:
            sequence += 1
            sock.send(nl.HEADER.pack(nl.HEADER.size + nl.TCMSG.size, nl.RTM_GETQDISC, nl.NLM_F_REQUEST | nl.NLM_F_DUMP, sequence, 0) + nl.TCMSG.pack(0, 0, 0, 0, 0, 0, 0))
            stamp = time.monotonic_ns()
            backlog, buckets, done = None, None, False
            while not done:
                found, flows, done = sample(sock.recv(1 << 16), ifindex)
                backlog = found if found is not None else backlog
                buckets = flows if flows is not None else buckets
            if backlog is not None:
                out.write(f"{stamp},{backlog},{-1 if buckets is None else buckets}\n")
            next_at += period
            pause = next_at - time.monotonic()
            if pause > 0:
                time.sleep(pause)
            else:
                next_at = time.monotonic()
    return 0


if __name__ == "__main__":
    sys.exit(main())
