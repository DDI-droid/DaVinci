"""Pushes 100,000 values twice, and is killed when the second push is as far as it is told."""
import signal
import sys
import time

import davinci


def set_all(x):
    w.query(Ball).each(lambda id, ball: setattr(ball, "x", x))


w = davinci.connect()
Ball = w.type("chart::Ball")
set_all(1)
from_ = time.monotonic()
w.push()
seconds = time.monotonic() - from_
set_all(2)
signal.setitimer(signal.ITIMER_REAL, seconds * float(sys.argv[1]))
w.push()
print("the push was done before its end came", flush=True)
time.sleep(60)
