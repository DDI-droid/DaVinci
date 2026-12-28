import sys
import threading

import davinci

w = davinci.connect()
Ball, Speed, Chosen = w.type("chart::Ball"), w.type("chart::Speed"), w.type("chart::Chosen")
ball = int(sys.argv[1])
gone = w.create()
w.destroy(gone)


def wrong(kind, *says):
    """That what follows is a mistake of this kind, and what the exception says."""

    class Expect:
        def __enter__(self):
            pass

        def __exit__(self, raised, error, trace):
            assert raised and issubclass(raised, kind), (raised, error)
            for part in says:
                assert part in str(error), (part, str(error))
            print("%s: %s" % (raised.__name__, error))
            return True

    return Expect()


with wrong(davinci.Error, "Bal", "chart::Ball"):
    w.type("Bal")
for call in (
    lambda: w.get(Ball, gone),
    lambda: w.set(gone, Ball()),
    lambda: w.remove(Ball, gone),
    lambda: w.destroy(gone),
    lambda: w.copy(gone),
    lambda: w.set_parent(gone, ball),
    lambda: w.set_parent(ball, gone),
    lambda: w.create(gone),
    lambda: w.send(gone, Ball()),
):
    with wrong(davinci.Error, str(gone), "gone"):
        call()
with wrong(TypeError, "w.type"):
    w.set(ball, 3.5)
with wrong(TypeError, "component"):
    w.get(ball, Ball)
with wrong(TypeError, "id"):
    w.get(Ball, "ball")
with wrong(TypeError):
    Ball(x="fast")
with wrong(AttributeError, "z"):
    Ball().z = 1
with wrong(AttributeError, "z"):
    Ball(z=1)
child = w.create(ball)
with wrong(davinci.Error, "below"):
    w.set_parent(ball, child)
with wrong(davinci.Error, "loop"):
    w.query(Ball).each(lambda id, a_ball: w.pull())
with wrong(davinci.Error, "loop"):
    w.query(Ball).each(lambda id, a_ball: w.push())
with wrong(ZeroDivisionError):
    w.query(Ball).each(lambda id, a_ball: 1 / 0)
with wrong(davinci.Error, "tables"):
    w.query(Chosen).each_chunk(lambda n, ids, chosen: None)
with wrong(TypeError, "seconds"):
    w.wait(0.5)

said = []


def elsewhere():
    with wrong(davinci.Error, "thread"):
        w.get(Ball, ball)
    said.append(True)


thread = threading.Thread(target=elsewhere)
thread.start()
thread.join()
assert said

# After all of them the copy is as good as before.
w.set(ball, Ball(1, 2))
assert w.pull() and w.get(Ball, ball) == Ball(1, 2)
assert davinci.connect() is w
