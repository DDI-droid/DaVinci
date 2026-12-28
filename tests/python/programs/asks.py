"""Asks for 40 copies at once by itself, as a faulty program may: over sockets that are open, or full, so that no answer fits."""
import os
import socket
import sys
import time

full = sys.argv[1] == "full"
channel = socket.socket(fileno=int(os.environ["DAVINCI_BOARD"]))
kept = []
for _ in range(40):
    own, boards = socket.socketpair(socket.AF_UNIX, socket.SOCK_SEQPACKET)
    if full:
        boards.setblocking(False)
        try:
            while True:
                boards.send(bytes(1024))
        except BlockingIOError:
            boards.setblocking(True)
    socket.send_fds(channel, [b"\1"], [boards.fileno()])
    kept.append(own)
print("asked", flush=True)
time.sleep(3 if full else 60)
