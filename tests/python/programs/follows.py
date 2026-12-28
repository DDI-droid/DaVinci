import sys

import davinci

w = davinci.connect()
Ball = w.type("chart::Ball")
w.set(int(sys.argv[1]), Ball(1))
w.push()
while w.wait():
    pass
