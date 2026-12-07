#!/usr/bin/env python3
# Joins sender frame logs with receiver packet logs; prints per-frame latency, jitter and loss over all given runs.
import csv, json, statistics, struct, sys

NONE = 0xFFFFFFFF


def frames_udp(recs):
    g = {}
    for t, fid, idx, cnt, _ in recs:
        f = g.setdefault(fid, [cnt, {}])
        f[1].setdefault(idx, t)
    out = {}
    for fid, (cnt, first) in g.items():
        out[fid] = (min(first.values()), max(first.values()) if len(first) == cnt else None)
    return out, sum(len(f[1]) for f in g.values())


def frames_rtp(recs):
    g, ts0 = {}, None
    for t, ts, seq, mk, fid in recs:
        f = g.setdefault(ts, {"seqs": {}, "start": None, "end": None, "fid": NONE})
        f["seqs"].setdefault(seq, t)
        if fid != NONE:
            f["start"], f["fid"] = seq, fid
            ts0 = (ts - fid * 1500) & 0xFFFFFFFF if ts0 is None else ts0
        if mk:
            f["end"] = seq
    out = {}
    for ts, f in g.items():
        fid = f["fid"] if f["fid"] != NONE else ((ts - ts0) & 0xFFFFFFFF) // 1500
        ok = f["start"] is not None and f["end"] is not None and len(f["seqs"]) == ((f["end"] - f["start"]) & 0xFFFF) + 1
        v = f["seqs"].values()
        out[fid] = (min(v), max(v) if ok else None)
    return out, sum(len(f["seqs"]) for f in g.values())


def pct(xs, p):
    return xs[min(len(xs) - 1, int(round(p / 100 * (len(xs) - 1))))]


def run(kind, send_csv, recv_bin):
    sent = [(int(r["frame_id"]), int(r["before_ns"]), int(r["after_ns"]), int(r["size"])) for r in csv.DictReader(open(send_csv))]
    data = open(recv_bin, "rb").read()
    recs = list(struct.iter_unpack("<qIIII", data))
    frames, npk = (frames_udp if kind == "udp" else frames_rtp)(recs)
    lat, idr, first, jit, call, prev = [], [], [], [], [], None
    j = 0.0
    lost = 0
    for fid, before, after, size in sent:
        call.append((after - before) / 1e6)
        f = frames.get(fid)
        if not f or f[1] is None:
            lost += 1
            prev = None
            continue
        l = (f[1] - before) / 1e6
        lat.append(l)
        first.append((f[0] - before) / 1e6)
        if fid % 120 == 0:
            idr.append(l)
        if prev is not None:
            j += (abs((f[1] - prev[1]) - (before - prev[0])) / 1e6 - j) / 16
            jit.append(j)
        prev = (before, f[1])
    exp_pk = sum((s + 1199) // 1200 for _, _, _, s in sent)
    return dict(lat=lat, idr=idr, first=first, jit=jit, call=call, lost=lost, n=len(sent), npk=npk, exp_pk=exp_pk)


def main():
    kind, pairs = sys.argv[1], sys.argv[2:]
    rs = [run(kind, pairs[i], pairs[i + 1]) for i in range(0, len(pairs), 2)]
    lat = sorted(x for r in rs for x in r["lat"])
    idr = sorted(x for r in rs for x in r["idr"])
    call = sorted(x for r in rs for x in r["call"])
    n, lost = sum(r["n"] for r in rs), sum(r["lost"] for r in rs)
    out = dict(
        frames=n, frame_loss_pct=round(100 * lost / n, 3),
        pkts=sum(r["npk"] for r in rs), pkts_expected_udp_model=sum(r["exp_pk"] for r in rs),
        p50=round(pct(lat, 50), 3), p99=round(pct(lat, 99), 3), p999=round(pct(lat, 99.9), 3), max=round(lat[-1], 3),
        stdev=round(statistics.pstdev(lat), 3), p99_minus_p50=round(pct(lat, 99) - pct(lat, 50), 3),
        rfc3550_jitter_mean=round(statistics.mean(x for r in rs for x in r["jit"]), 3),
        idr_p50=round(pct(idr, 50), 3), idr_max=round(idr[-1], 3),
        first_pkt_p50=round(pct(sorted(x for r in rs for x in r["first"]), 50), 3),
        send_call_p50=round(pct(call, 50), 3), send_call_max=round(call[-1], 3),
    )
    print(json.dumps(out))


if __name__ == "__main__":
    main()
