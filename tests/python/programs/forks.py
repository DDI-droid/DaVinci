import os
import sys

import davinci

w = davinci.connect()
Ball = w.type("chart::Ball")
id = int(sys.argv[1])
child = os.fork()
if child == 0:
    try:
        w.get(Ball, id)
        os._exit(2)
    except davinci.Error as error:
        assert "connect" in str(error), error
    own = davinci.connect()
    ball = own.get(own.type("chart::Ball"), id)
    ball.x = 1
    own.set(id, ball)
    own.push()
    os._exit(0)
assert os.waitpid(child, 0)[1] == 0
while w.get(Ball, id).x != 1:
    assert w.wait(id, 10)
ball = w.get(Ball, id)
ball.y = 2
w.set(id, ball)
