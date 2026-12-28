"""What each call costs, the best of five rounds."""
import platform
import sys
import time

import davinci

w = davinci.connect()
Ball, Speed = w.type("chart::Ball"), w.type("chart::Speed")
id = int(sys.argv[1])
ball = Ball(1, 2)
number = [0]


def cost(name, call, times=20000):
    best = float("inf")
    for _ in range(5):
        from_ = time.perf_counter_ns()
        for _ in range(times):
            call()
        best = min(best, (time.perf_counter_ns() - from_) / times)
    print("Python %s: %s %.0f ns" % (platform.python_version(), name, best))


def change():
    number[0] += 1
    ball.x = number[0]
    w.set(id, ball)


def change_and_push():
    change()
    w.push()


cost("an empty call", lambda: None)
cost("get", lambda: w.get(Ball, id))
cost("set", lambda: w.set(id, ball))
cost("has", lambda: w.has(Speed, id))
cost("alive", lambda: w.alive(id))
cost("create and destroy", lambda: w.destroy(w.create(id, ball)), 2000)
cost("set and push", change_and_push, 200)
cost("pull", w.pull, 200)
