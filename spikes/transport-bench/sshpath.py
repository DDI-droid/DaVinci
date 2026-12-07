#!/usr/bin/env python3
# Same frame stream through the SSH session's stdio (the only laptop<->n2 path the VPN passes).
# Latency = frame-id echo RTT on n2's clock minus idle minRTT/2, so WSL's drifting clock never enters.
import json, statistics, struct, subprocess, sys, threading, time

RDIR = "~/Documents/Anshul/davinci/spikes/transport-bench"
PINGS = 200


def sizes(n):
    x, m, out = 1, (1 << 64) - 1, []
    for i in range(n):
        x = (x + 0x9E3779B97F4A7C15) & m
        z = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & m
        z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & m
        u = ((z ^ (z >> 31)) >> 11) / 9007199254740992.0
        out.append(int(250000 * (0.95 + 0.1 * u)) if i % 120 == 0 else int(55000 * (0.8 + 0.4 * u)))
    return out


def read_exact(f, n):
    b = bytearray()
    while len(b) < n:
        c = f.read(n - len(b))
        if not c:
            raise EOFError
        b += c
    return bytes(b)


def write_all(f, b):
    mv = memoryview(b)
    while mv:
        mv = mv[f.write(mv):]


def server(secs):
    i, o = sys.stdin.buffer.raw, sys.stdout.buffer.raw

    def echo():
        for _ in range(PINGS):
            t0 = struct.unpack("<q", read_exact(i, 8))[0]
            write_all(o, struct.pack("<qq", t0, time.monotonic_ns()))

    echo()
    n, pad = secs * 60, b"\xaa" * 300000
    s, acks = sizes(n), [0] * n

    def acker():
        for _ in range(n):
            k = struct.unpack("<I", read_exact(i, 4))[0]
            acks[k] = time.monotonic_ns()

    th = threading.Thread(target=acker)
    th.start()
    m0 = time.monotonic_ns() + 100_000_000
    for k in range(n):
        d = (m0 + k * 16666667 - time.monotonic_ns()) / 1e9
        if d > 0:
            time.sleep(d)
        write_all(o, struct.pack("<II", k, s[k]) + pad[: s[k]])
    th.join()
    echo()
    write_all(o, struct.pack(f"<{n}q", *[a - (m0 + k * 16666667) for k, a in enumerate(acks)]))


def client(secs, out):
    p = subprocess.Popen(["ssh", "-F", "/tmp/sshcfg", "-o", "BatchMode=yes", "sutradhar-n2", f"python3 {RDIR}/sshpath.py server {secs}"],
                         stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0)

    def probe():
        r = []
        for _ in range(PINGS):
            t0 = time.monotonic_ns()
            p.stdin.write(struct.pack("<q", t0))
            read_exact(p.stdout, 16)
            r.append((time.monotonic_ns() - t0) / 1e6)
            time.sleep(0.02)
        return sorted(r)

    pre = probe()
    n = secs * 60
    for _ in range(n):
        fid, size = struct.unpack("<II", read_exact(p.stdout, 8))
        read_exact(p.stdout, size)
        p.stdin.write(struct.pack("<I", fid))
    post = probe()
    rtt = [x / 1e6 for x in struct.unpack(f"<{n}q", read_exact(p.stdout, 8 * n))]
    p.stdin.close()
    p.wait()
    half, both = min(pre[0], post[0]) / 2, sorted(pre + post)
    lat = sorted(x - half for x in rtt)
    pk = lambda xs, q: xs[min(len(xs) - 1, int(round(q / 100 * (len(xs) - 1))))]
    idr = sorted(rtt[k] - half for k in range(0, n, 120))
    res = dict(frames=n, p50=round(pk(lat, 50), 2), p99=round(pk(lat, 99), 2), max=round(lat[-1], 2), stdev=round(statistics.pstdev(lat), 2),
               p99_minus_p50=round(pk(lat, 99) - pk(lat, 50), 2), idr_p50=round(pk(idr, 50), 2),
               idle_rtt_min=round(min(pre[0], post[0]), 2), idle_rtt_p50=round(pk(both, 50), 2), idle_rtt_p99=round(pk(both, 99), 2),
               windows_p50=[round(pk(sorted(rtt[w:w + 600]), 50) - half, 1) for w in range(0, n, 600)])
    json.dump(dict(res=res, rtt=rtt, pre=pre, post=post), open(out, "w"))
    print(json.dumps(res))


if __name__ == "__main__":
    server(int(sys.argv[2])) if sys.argv[1] == "server" else client(int(sys.argv[2]), sys.argv[3])
