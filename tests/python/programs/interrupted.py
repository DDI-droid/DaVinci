"""A signal comes while it waits for its copy: its handler runs at once, and it waits on."""
import signal
import sys

import davinci

signal.signal(signal.SIGALRM, lambda number, frame: print("the handler ran", flush=True))
signal.setitimer(signal.ITIMER_REAL, 0.3)
w = davinci.connect()
w.set(int(sys.argv[1]), w.type("chart::Ball")(1))
