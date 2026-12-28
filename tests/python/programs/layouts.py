"""Uses a component that gets another field meanwhile."""
import sys

import davinci

w = davinci.connect()
Shape = w.type("Shape")
id = int(sys.argv[1])
assert w.get(Shape, id) == Shape(1)
w.set(id, Shape(2))
w.push()

try:
    while w.get(Shape, id):
        assert w.wait(id, 10)
except davinci.Error as error:
    assert 'w.type("Shape")' in str(error), error
Shape = w.type("Shape")
shape = w.get(Shape, id)
assert (shape.width, shape.height) == (3, 7), shape
shape.height = 8
w.set(id, shape)
