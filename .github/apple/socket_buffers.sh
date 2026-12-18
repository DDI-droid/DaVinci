#!/usr/bin/env bash
# Raises the runner's socket buffer limit as far as its kernel lets it toward the 32 MB the stack asks for; the kernel refuses a limit past its own ceiling.
for size in 67108864 50331648 33554432 16777216 8388608; do
    sudo sysctl -w kern.ipc.maxsockbuf=$size 2> /dev/null && break
done
sysctl kern.ipc.maxsockbuf kern.ipc.nmbclusters net.inet.udp.recvspace net.inet.udp.maxdgram
