"""Pushes until the board lets go of its copy, and goes on with a new one."""
import sys
import time

import davinci

w = davinci.connect()
Ball = w.type("chart::Ball")
id = int(sys.argv[1])
w.set(id, Ball(1))
try:
    for _ in range(1000):
        w.push()
        time.sleep(0.01)
    sys.exit("nothing said that its pushes went nowhere")
except davinci.Error as error:
    assert "davinci.connect()" in str(error), error
assert not w.pull()

print("connecting again", flush=True)
w = davinci.connect()
assert w.pull() and w.get(Ball, id) == Ball(1)
w.set(id, Ball(2))
