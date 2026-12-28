import sys

import davinci

w = davinci.connect()
Valve = w.type("chart::Valve")
id = int(sys.argv[1])
assert w.get(Valve, id) == Valve(open=False, mode=2, level=0.5, turns=9)
assert w.get(Valve, id).open is False
fresh = Valve()
assert (fresh.open, fresh.mode, fresh.level, fresh.turns) == (True, 1, 0.25, 3), fresh
fresh.open = False
fresh.mode = 0
w.set(id, fresh)
