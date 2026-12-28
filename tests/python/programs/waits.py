import sys
import time

import davinci

w = davinci.connect()
Ball = w.type("chart::Ball")
id = int(sys.argv[1])

# Until its own time is over, though nothing happens.
from_ = time.monotonic()
assert w.wait(id, 0.25)
assert 0.25 <= time.monotonic() - from_ < 5

w.set(id, Ball(1))
w.push()
from_ = time.monotonic()
while w.get(Ball, id).x == 1:
    assert w.wait(id)
assert w.get(Ball, id).x == 2
assert time.monotonic() - from_ > 0.4
