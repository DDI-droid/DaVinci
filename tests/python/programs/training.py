"""A training run that shows its loss on the board while it goes on."""
import sys

import davinci

w = davinci.connect()
LossCurve = w.type("chart::LossCurve")
chart = int(sys.argv[1])
curve = w.get(LossCurve, chart)
for step in range(1000):
    curve.values[step] = 1 / (step + 1)
    curve.count = step + 1
    w.set(chart, curve)
    w.push()
