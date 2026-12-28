"""Changes a value after the board let go of its copy, and ends."""
import sys
import time

import davinci

w = davinci.connect()
Ball = w.type("chart::Ball")
id = int(sys.argv[1])
w.set(id, Ball(1))
try:
    while True:
        w.push()
        time.sleep(0.01)
except davinci.Error:
    w.set(id, Ball(2))
