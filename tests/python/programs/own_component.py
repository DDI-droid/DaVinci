import sys

import davinci

w = davinci.connect()
Run = w.type("Run")
id, root = int(sys.argv[1]), int(sys.argv[2])

run = w.get(Run, id)
assert (run.at.x, run.at.y, run.at.z) == (1, 2, 3), run
assert run.rate == 0.25 and run.kind == 3 and run.name == b"first", run
assert run.chart == root == w.root(), run
assert (run.picture.lo, run.picture.hi) == (7, 8), run
assert list(run.scores) == [0, 0, -5], run

run.at.y = 20
run.rate /= 2
run.kind = 9
run.name = b"second"
run.chart = id
run.picture.lo = 9
run.scores[0] = 4
w.set(id, run)
assert w.get(Run, id) == run
assert w.get(Run, id) != Run()

# What isn't given starts as in C++.
fresh = Run(scores=(1, 2, 3))
assert fresh.rate == 0.5 and fresh.kind == 3 and fresh.name == b"", fresh
w.create(id, fresh)
