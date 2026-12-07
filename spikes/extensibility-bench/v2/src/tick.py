# Same tick in CPython: plain loops (brute, grid) or the bulk op sequence through ctypes into libdvbulk.so.
import ctypes
import math
import struct
import sys
import time

NS, GW = 1000, 75
mode = sys.argv[1]
nb = int(sys.argv[2]) if len(sys.argv) > 2 else 0
ticks = int(sys.argv[3]) if len(sys.argv) > 3 else 0
lib_path = sys.argv[4] if len(sys.argv) > 4 else None
DT = 1.0 / 60.0


def f32(v):
    return struct.unpack('f', struct.pack('f', v))[0]


def init(nb):
    seed = 12345

    def rnd():
        nonlocal seed
        seed = (seed * 1664525 + 1013904223) & 0xFFFFFFFF
        return (seed >> 8) / 16777216.0

    bx, by, bvx, bvy, br = [], [], [], [], []
    for _ in range(nb):
        bx.append(rnd() * 1000.0)
        by.append(rnd() * 1000.0)
        bvx.append((rnd() - 0.5) * 10.0)
        bvy.append(0.0)
        br.append(2.0 + rnd() * 3.0)
    segs = []
    for _ in range(NS):
        ax = rnd() * 1000.0
        ay = rnd() * 1000.0
        sbx = ax + (rnd() - 0.5) * 100.0
        sby = ay + (rnd() - 0.5) * 100.0
        segs.append((ax, ay, sbx, sby))
    return bx, by, bvx, bvy, br, segs


def tick_brute(bx, by, bvx, bvy, br, segs, dt):
    g, e = -9.8, 0.5
    sqrt = math.sqrt
    for i in range(len(bx)):
        x, y, vx, vy, r = bx[i], by[i], bvx[i], bvy[i], br[i]
        vy += g * dt
        x += vx * dt
        y += vy * dt
        for ax, ay, sbx, sby in segs:
            dx = sbx - ax
            dy = sby - ay
            t = ((x - ax) * dx + (y - ay) * dy) / (dx * dx + dy * dy)
            if t < 0.0:
                t = 0.0
            elif t > 1.0:
                t = 1.0
            nx = x - (ax + t * dx)
            ny = y - (ay + t * dy)
            d2 = nx * nx + ny * ny
            if d2 < r * r and d2 > 1e-12:
                d = sqrt(d2)
                nx /= d
                ny /= d
                pen = r - d
                x += nx * pen
                y += ny * pen
                vn = vx * nx + vy * ny
                if vn < 0.0:
                    vx -= (1.0 + e) * vn * nx
                    vy -= (1.0 + e) * vn * ny
        bx[i], by[i], bvx[i], bvy[i] = x, y, vx, vy


def cell(v):
    f = (v + 100.0) * 0.0625
    if f < 0.0:
        f = 0.0
    elif f > GW - 1:
        f = GW - 1.0
    return int(f)


def build_grid(segs):
    sx = [(ax, ay, sbx - ax, sby - ay, (sbx - ax) ** 2 + (sby - ay) ** 2) for ax, ay, sbx, sby in segs]
    cells = [[] for _ in range(GW * GW)]
    for j, (ax, ay, dx, dy, _) in enumerate(sx):
        ex, ey = ax + dx, ay + dy
        for cy in range(cell(min(ay, ey)), cell(max(ay, ey)) + 1):
            for cx in range(cell(min(ax, ex)), cell(max(ax, ex)) + 1):
                cells[cy * GW + cx].append(j)
    return sx, cells


def tick_grid(bx, by, bvx, bvy, br, sx, cells, stamp, q, dt):
    g, k = -9.8, -1.5
    sqrt = math.sqrt
    for i in range(len(bx)):
        vx = bvx[i]
        vy = bvy[i] + g * dt
        x = bx[i] + vx * dt
        y = by[i] + vy * dt
        r = br[i]
        x0, y0, vx0, vy0 = x, y, vx, vy
        q += 1
        for cy in range(cell(y0 - r), cell(y0 + r) + 1):
            row = cy * GW
            for cx in range(cell(x0 - r), cell(x0 + r) + 1):
                for j in cells[row + cx]:
                    if stamp[j] == q:
                        continue
                    stamp[j] = q
                    ax, ay, dx, dy, l2 = sx[j]
                    t = ((x0 - ax) * dx + (y0 - ay) * dy) / l2
                    if t < 0.0:
                        t = 0.0
                    elif t > 1.0:
                        t = 1.0
                    nx = x0 - (t * dx + ax)
                    ny = y0 - (t * dy + ay)
                    d2 = nx * nx + ny * ny
                    if d2 < r * r and d2 > 1e-12:
                        d = sqrt(d2)
                        nx /= d
                        ny /= d
                        pen = r - d
                        x += nx * pen
                        y += ny * pen
                        vn = vx0 * nx + vy0 * ny
                        if vn < 0.0:
                            imp = vn * k
                            vx += imp * nx
                            vy += imp * ny
        bx[i], by[i], bvx[i], bvy[i] = x, y, vx, vy
    return q


(X, Y, VX, VY, R, SAX, SAY, SBX, SBY, SDX, SDY, SL2, PB, PS, PX, PY, PR, QAX, QAY, QDX, QDY, QL2, UX, UY, T, CX, CY, NX, NY, D2, TMP, R2,
 CI, CB, CNX, CNY, CD2, CR, CD, PEN, CVX, CVY, VN, IMP) = range(44)


def load_lib(path):
    lib = ctypes.CDLL(path)
    I, F = ctypes.c_int, ctypes.c_float
    sigs = {
        'dv_add_s': (None, [I, F]), 'dv_axpy': (None, [I, F, I]), 'dv_sub': (None, [I, I, I]), 'dv_add': (None, [I, I, I]),
        'dv_mul': (None, [I, I, I]), 'dv_div': (None, [I, I, I]), 'dv_scale': (None, [I, I, F]), 'dv_clamp': (None, [I, F, F]),
        'dv_sqrt': (None, [I, I]), 'dv_gather': (None, [I, I, I]), 'dv_scatter_add': (None, [I, I, I]), 'dv_select_lt0': (None, [I, I, I]),
        'dv_select_idx': (I, [I, I, F, I]), 'dv_grid_make': (I, [I, I, I, I]), 'dv_grid_pairs': (I, [I, I, I, I, I]),
        'dv_noop': (I, [I]), 'bulk_setup': (None, [I, I]), 'bulk_checksum': (ctypes.c_double, []), 'bulk_calls': (ctypes.c_long, []),
    }
    for name, (res, args) in sigs.items():
        fn = getattr(lib, name)
        fn.restype = res
        fn.argtypes = args
    return lib


def bulk_prepare(L):
    L.dv_sub(SDX, SBX, SAX)
    L.dv_sub(SDY, SBY, SAY)
    L.dv_mul(TMP, SDX, SDX)
    L.dv_mul(SL2, SDY, SDY)
    L.dv_add(SL2, TMP, SL2)
    L.dv_grid_make(SAX, SAY, SDX, SDY)


def make_bulk_tick(L):
    add_s, axpy, sub, add, mul, div = L.dv_add_s, L.dv_axpy, L.dv_sub, L.dv_add, L.dv_mul, L.dv_div
    scale, clamp, sqrt, gather, scatter_add = L.dv_scale, L.dv_clamp, L.dv_sqrt, L.dv_gather, L.dv_scatter_add
    select_lt0, select_idx, grid_pairs = L.dv_select_lt0, L.dv_select_idx, L.dv_grid_pairs
    dt32 = f32(DT)
    gdt = f32(f32(-9.8) * dt32)
    k = -1.5

    def tick():
        add_s(VY, gdt)
        axpy(X, dt32, VX)
        axpy(Y, dt32, VY)
        grid_pairs(X, Y, R, PB, PS)
        gather(PX, X, PB)
        gather(PY, Y, PB)
        gather(PR, R, PB)
        gather(QAX, SAX, PS)
        gather(QAY, SAY, PS)
        gather(QDX, SDX, PS)
        gather(QDY, SDY, PS)
        gather(QL2, SL2, PS)
        sub(UX, PX, QAX)
        mul(UX, UX, QDX)
        sub(UY, PY, QAY)
        mul(UY, UY, QDY)
        add(T, UX, UY)
        div(T, T, QL2)
        clamp(T, 0.0, 1.0)
        mul(CX, T, QDX)
        add(CX, CX, QAX)
        sub(NX, PX, CX)
        mul(CY, T, QDY)
        add(CY, CY, QAY)
        sub(NY, PY, CY)
        mul(D2, NX, NX)
        mul(TMP, NY, NY)
        add(D2, D2, TMP)
        mul(R2, PR, PR)
        select_idx(CI, D2, 1e-12, R2)
        gather(CB, PB, CI)
        gather(CNX, NX, CI)
        gather(CNY, NY, CI)
        gather(CD2, D2, CI)
        gather(CR, PR, CI)
        sqrt(CD, CD2)
        div(CNX, CNX, CD)
        div(CNY, CNY, CD)
        sub(PEN, CR, CD)
        mul(TMP, CNX, PEN)
        scatter_add(X, CB, TMP)
        mul(TMP, CNY, PEN)
        scatter_add(Y, CB, TMP)
        gather(CVX, VX, CB)
        gather(CVY, VY, CB)
        mul(CVX, CVX, CNX)
        mul(CVY, CVY, CNY)
        add(VN, CVX, CVY)
        scale(IMP, VN, k)
        select_lt0(IMP, VN, IMP)
        mul(TMP, IMP, CNX)
        scatter_add(VX, CB, TMP)
        mul(TMP, IMP, CNY)
        scatter_add(VY, CB, TMP)

    return tick


def report(label, ms, cs1, cs3, calls):
    s = sorted(ms)
    n = len(s)
    p99 = s[min(n - 1, max(0, math.ceil(0.99 * n) - 1))]
    print('TICK2 %-20s nb=%-6d ticks=%-3d p50=%10.3fms p99=%10.3fms mean=%10.3fms cs1=%.4f cs3=%.4f calls/tick=%d' %
          (label, nb, n, s[(n - 1) // 2], p99, sum(s) / n, cs1, cs3, calls))


def bench(label, step, checksum, calls_fn=None):
    ms, cs1, cs3 = [], 0.0, 0.0
    c0 = calls_fn() if calls_fn else 0
    for t in range(ticks):
        t0 = time.perf_counter()
        step()
        ms.append((time.perf_counter() - t0) * 1000.0)
        if t == 0:
            cs1 = checksum()
        if t == 2:
            cs3 = checksum()
    report(label, ms, cs1, cs3, (calls_fn() - c0) // ticks if calls_fn else -1)


if mode == 'brute':
    bx, by, bvx, bvy, br, segs = init(nb)
    bench('python-brute', lambda: tick_brute(bx, by, bvx, bvy, br, segs, DT), lambda: sum(bx[i] + by[i] for i in range(nb)))
elif mode == 'grid':
    bx, by, bvx, bvy, br, segs = init(nb)
    sx, cells = build_grid(segs)
    state = {'q': 0, 'stamp': [0] * NS}

    def step():
        state['q'] = tick_grid(bx, by, bvx, bvy, br, sx, cells, state['stamp'], state['q'], DT)

    bench('python-grid', step, lambda: sum(bx[i] + by[i] for i in range(nb)))
elif mode == 'bulk':
    L = load_lib(lib_path)
    L.bulk_setup(nb, NS)
    bulk_prepare(L)
    bench('python-ctypes-bulk', make_bulk_tick(L), L.bulk_checksum, L.bulk_calls)
elif mode == 'callbench':
    L = load_lib(lib_path)
    N = 1000000
    noop, add_s = L.dv_noop, L.dv_add_s
    t0 = time.perf_counter()
    for i in range(N):
        pass
    base = time.perf_counter() - t0
    t0 = time.perf_counter()
    for i in range(N):
        noop(i)
    a = time.perf_counter() - t0
    t0 = time.perf_counter()
    for i in range(N):
        add_s(IMP, 0.5)
    b = time.perf_counter() - t0
    print('CALL python-ctypes: dv_noop(int)->int %.0f ns/call, dv_add_s(int,float) on empty column %.0f ns/call (loop overhead %.0f ns subtracted)' %
          ((a - base) * 1e9 / N, (b - base) * 1e9 / N, base * 1e9 / N))
