import sys

import davinci

w = davinci.connect()
Ball = w.type("chart::Ball")
id = int(sys.argv[1])
w.set(id, Ball(1))
w.push()
w.set(id, Ball(2))
raise RuntimeError("no such model")
