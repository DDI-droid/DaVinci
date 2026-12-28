"""Moves 100,000 entities five times, as whole columns; with NumPy where there is one."""
import time

import davinci

w = davinci.connect()
Ball, Speed = w.type("chart::Ball"), w.type("chart::Speed")
try:
    import numpy
except ImportError:
    numpy = None
kept = []


def ms(from_):
    return (time.perf_counter() - from_) * 1000


def move(n, ids, balls, speeds):
    if numpy:
        balls["x"] += speeds["x"] * numpy.float32(0.5)
        balls["y"] += speeds["y"] * numpy.float32(0.5)
        return
    for ball, speed in zip(balls, speeds):
        ball.x += speed.x * 0.5
        ball.y += speed.y * 0.5


for _ in range(5):
    from_ = time.perf_counter()
    w.query(Ball, davinci.const(Speed)).each_chunk(move)
    loop = ms(from_)
    from_ = time.perf_counter()
    w.push()
    push = ms(from_)
    from_ = time.perf_counter()
    assert w.pull()
    print("Python %s NumPy: 100,000 entities in %.2f ms, push %.1f ms, pull %.1f ms" % ("with" if numpy else "without", loop, push, ms(from_)))

if numpy:
    try:
        w.query(Ball).each_chunk(lambda n, ids, balls: kept.append(balls[:3]))
        raise SystemExit("an array was kept")
    except davinci.Error as error:
        assert "copy()" in str(error), error
    try:
        w.query(davinci.const(Ball)).each_chunk(lambda n, ids, balls: balls["x"].fill(0))
        raise SystemExit("a const column was written")
    except ValueError:
        pass
