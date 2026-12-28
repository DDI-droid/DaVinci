import sys

import davinci

w = davinci.connect()
Ball, Speed, Asleep, Chosen = (w.type("chart::" + name) for name in ("Ball", "Speed", "Asleep", "Chosen"))
parent = int(sys.argv[1])

ball = w.create(parent, Ball(x=3), Speed())
assert w.alive(ball) and w.parent(ball) == parent and w.children(parent) == [ball]
assert w.has(Ball, ball) and not w.has(Asleep, ball) and w.get(Asleep, ball) is None
w.set(ball, Asleep())
w.set(ball, Chosen(11))

copy = w.copy(ball)
assert w.parent(copy) == parent and w.get(Ball, copy) == Ball(3, 0)
w.set_parent(copy, ball)
assert w.children(ball) == [copy]
under = w.copy(copy, parent)
assert w.parent(under) == parent

w.remove(Speed, ball)
assert not w.has(Speed, ball)

# Every component of a query is written back, but not a const one.
seen = []


def move(id, a_ball, speed):
    seen.append(id)
    a_ball.x += 1
    speed.x = 99


w.query(Ball, davinci.const(Speed)).each(move)
assert sorted(seen) == sorted([copy, under])
assert w.get(Ball, copy).x == 4 and w.get(Speed, copy).x == 1
assert w.query(Ball).count() == 3 and w.query(Ball).without(Speed).count() == 1
assert w.query(Chosen).count() == 3 and w.query(Ball).without(Chosen).count() == 0

# In a loop what makes or deletes waits for its end, as in C++.
w.query(Ball).without(Speed).each(lambda id, a_ball: w.destroy(under) or w.has(Ball, under) or sys.exit("deleted inside the loop"))
assert not w.alive(under) and not w.has(Ball, under)

w.set(copy, Ball(3, 0))
w.set(ball, Ball(x=5))
gone = w.create()
w.push()
w.destroy(gone)
assert not w.alive(gone)
