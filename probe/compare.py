# Which pictures of two runs are the same, byte for byte: compare.py <dir before> <dir after>
import array, pathlib, sys
a, b = map(pathlib.Path, sys.argv[1:])
same, other = 0, []
for f in sorted(a.glob("*.rgba32f")):
    g = b / f.name
    if not g.exists(): continue
    x, y = f.read_bytes(), g.read_bytes()
    if x == y: same += 1; continue
    p, q = array.array('f', x), array.array('f', y)
    n = sum(p[i:i+4] != q[i:i+4] for i in range(0, len(p), 4))
    other.append(f"{f.name}: {n} pixels differ, by {max(abs(s - t) for s, t in zip(p, q)):.4f} at most")
print(f"COMPARE {same} pictures are the same as before, {len(other)} are not", *other, sep="\nCOMPARE ")
