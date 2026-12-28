import sys

import davinci

w = davinci.connect()
Go, Done = w.type("chart::Go"), w.type("chart::Done")
id = int(sys.argv[1])
heard = []

w.on(Go, id, "replaced", lambda w, id, go: heard.append(-1))
w.on(Go, id, "replaced", lambda w, id, go: heard.append(go.number))
w.on(Go, lambda w, id, go: heard.append(go.number * 1000))
w.send(id, Done())
w.push()
while heard.count(41) == 0:
    assert w.wait(id, 10)
assert sorted(heard) == [41, 41000, 100000], heard
w.send(id, Done(heard[heard.index(41)] + 1, 0.5))
