"""Hands in its last value when it is asked to stop, as a training run saves itself."""
import signal
import sys

import davinci

w = davinci.connect()
Ball = w.type("chart::Ball")
id = int(sys.argv[1])
signal.signal(signal.SIGTERM, lambda number, frame: sys.exit(0))

w.set(id, Ball(1))
w.push()
w.set(id, Ball(2))
while w.wait(id):
    pass
