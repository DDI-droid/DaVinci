#!/usr/bin/env python3
"""Samples one device's tbf backlog over netlink: lines of monotonic ns and backlog bytes, every few milliseconds, until terminated.
Run inside the bottleneck's namespace: backlog_nl.py DEVICE INTERVAL_US OUTPUT."""

from __future__ import annotations

import signal
import socket
import struct
import sys
import time

RTM_NEWQDISC, RTM_GETQDISC = 36, 38
NLMSG_ERROR, NLMSG_DONE = 2, 3
NLM_F_REQUEST, NLM_F_DUMP = 0x1, 0x300
TCA_KIND, TCA_STATS2 = 1, 7
TCA_STATS_QUEUE = 3
HEADER = struct.Struct("=LHHLL")
TCMSG = struct.Struct("=BBHiLLL")
RTA = struct.Struct("=HH")
QUEUE = struct.Struct("=LLLLL")  # gnet_stats_queue: qlen, backlog, drops, requeues, overlimits


def attributes(data: bytes, start: int, end: int):
    while start + RTA.size <= end:
        length, kind = RTA.unpack_from(data, start)
        if length < RTA.size:
            return
        yield kind & 0x3FFF, data[start + RTA.size:start + length]
        start += (length + 3) & ~3


def tbf_backlog(data: bytes, ifindex: int) -> tuple[int | None, bool]:
    offset, found, done = 0, None, False
    while offset + HEADER.size <= len(data):
        length, kind, _, _, _ = HEADER.unpack_from(data, offset)
        if length < HEADER.size:
            return found, True
        if kind in (NLMSG_DONE, NLMSG_ERROR):
            done = True
        elif kind == RTM_NEWQDISC and TCMSG.unpack_from(data, offset + HEADER.size)[3] == ifindex:
            qdisc_kind, queue = b"", None
            for attr, value in attributes(data, offset + HEADER.size + TCMSG.size, offset + length):
                if attr == TCA_KIND:
                    qdisc_kind = value.rstrip(b"\0")
                elif attr == TCA_STATS2:
                    for inner, stats in attributes(value, 0, len(value)):
                        if inner == TCA_STATS_QUEUE and len(stats) >= QUEUE.size:
                            queue = QUEUE.unpack_from(stats)
            if qdisc_kind == b"tbf" and queue is not None:
                found = queue[1]
        offset += (length + 3) & ~3
    return found, done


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
            sock.send(HEADER.pack(HEADER.size + TCMSG.size, RTM_GETQDISC, NLM_F_REQUEST | NLM_F_DUMP, sequence, 0) + TCMSG.pack(0, 0, 0, 0, 0, 0, 0))
            stamp = time.monotonic_ns()
            backlog, done = None, False
            while not done:
                found, done = tbf_backlog(sock.recv(1 << 16), ifindex)
                if found is not None:
                    backlog = found
            if backlog is not None:
                out.write(f"{stamp},{backlog}\n")
            next_at += period
            pause = next_at - time.monotonic()
            if pause > 0:
                time.sleep(pause)
            else:
                next_at = time.monotonic()
    return 0


if __name__ == "__main__":
    sys.exit(main())
