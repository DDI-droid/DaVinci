# before, together and where they differ, side by side: png.py <dir>
import pathlib, struct, sys, zlib
W = 512
def half(h):
    s, e, m = h >> 15, (h >> 10) & 31, h & 1023
    v = m / 1024 * 2 ** -14 if e == 0 else (1 + m / 1024) * 2.0 ** (e - 15)
    return -v if s else v
def light(v): return int(max(0, min(1, v)) ** (1 / 2.2) * 255 + .5)
LUT = [light(half(h)) if (h >> 10) & 31 != 31 else 255 for h in range(65536)]
d = pathlib.Path(sys.argv[1])
for a in sorted(d.glob('*-before.bin')):
    b = a.with_name(a.name.replace('-before', '-together'))
    x, y = (struct.unpack(f'<{W*W*4}H', f.read_bytes()) for f in (a, b))
    rows = b''
    for r in range(W):
        row = bytearray([0])
        for p in (x, y): 
            for c in range(W): row += bytes(LUT[v] for v in p[(r*W+c)*4:(r*W+c)*4+3])
        for c in range(W): 
            i = (r*W+c)*4
            row += b'\xff\xff\xff' if x[i:i+4] != y[i:i+4] else bytes(LUT[v] // 4 for v in x[i:i+3])
        rows += row
    def chunk(t, c): return struct.pack('>I', len(c)) + t + c + struct.pack('>I', zlib.crc32(t + c))
    a.with_name(a.name.replace('-before.bin', '.png')).write_bytes(b'\x89PNG\r\n\x1a\n' + chunk(b'IHDR', struct.pack('>IIBBBBB', W*3, W, 8, 2, 0, 0, 0)) + chunk(b'IDAT', zlib.compress(rows)) + chunk(b'IEND', b''))
