"""A Python program that DaVinci started works on the board, with the same calls as agents' C++.

    import davinci

    w = davinci.connect()
    Ball = w.type("Ball")
    ball = w.create(w.root(), Ball(x=1))
    w.push()

What C++ writes as w.get<Ball>(id) is w.get(Ball, id) here.
"""
from ._components import Error
from ._query import const
from ._world import connect

__all__ = ["Error", "connect", "const"]
