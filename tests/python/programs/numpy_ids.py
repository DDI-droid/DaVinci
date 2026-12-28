"""Works with ids and whole numbers as NumPy has them, and without NumPy with others that aren't Python's own."""
import sys

import davinci

try:
    from numpy import int64, uint64
except ImportError:

    class uint64:
        def __init__(self, number):
            self.number = number

        def __index__(self):
            return self.number

    int64 = uint64

w = davinci.connect()
Ball, Speed, Chosen, Go, Run = (w.type("chart::" + name) for name in ("Ball", "Speed", "Chosen", "Go", "Run"))
id = int(sys.argv[1])

given = []
w.query(Ball).each_chunk(lambda n, ids, balls: given.append(ids[0]))
w.set(given[0], Ball(2))
assert w.get(Ball, given[0]) == w.get(Ball, id) == Ball(2)

ball, root = uint64(id), uint64(w.root())
assert w.alive(ball) and w.has(Ball, ball) and w.parent(ball) == w.root()
w.set(ball, Speed())
w.remove(Speed, ball)
assert not w.has(Speed, id)
child = w.create(ball, Chosen(int64(3)))
assert w.children(ball) == [child] and w.get(Chosen, child).number == 3
twin, under = w.copy(uint64(child)), w.copy(uint64(child), root)
assert w.parent(twin) == id and w.parent(under) == w.root()
w.set_parent(uint64(twin), uint64(under))
assert w.parent(twin) == under
w.destroy(uint64(twin))
w.destroy(uint64(under))
assert not w.alive(under)

run = Run(chart=ball, kind=int64(4))
run.picture.lo = uint64(5)
run.scores[1] = int64(-6)
assert (run.chart, run.kind, run.picture.lo, run.scores[1]) == (id, 4, 5, -6), run
for wrong in (1.5, "4"):
    try:
        run.kind = wrong
        sys.exit("%r became a whole number" % wrong)
    except TypeError:
        pass

w.on(Go, ball, "go", lambda w, id, go: None)
w.send(ball, Go(int64(6)))
assert w.wait(ball, 0)
