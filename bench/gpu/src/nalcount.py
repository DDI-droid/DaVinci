# Counts HEVC NAL units per (nuh_layer_id, type) to confirm an alpha auxiliary layer is present.
import collections, sys
d = open(sys.argv[1], "rb").read()
c = collections.Counter()
i = 0
while True:
    i = d.find(b"\x00\x00\x01", i)
    if i < 0 or i + 4 >= len(d):
        break
    h0, h1 = d[i + 3], d[i + 4]
    c[((h0 & 1) << 5 | h1 >> 3, (h0 >> 1) & 0x3F)] += 1
    i += 3
print(sys.argv[1], len(d), "bytes", " ".join(f"L{l}/T{t}:{n}" for (l, t), n in sorted(c.items())))
