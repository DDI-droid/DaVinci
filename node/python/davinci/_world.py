"""The program's copy of the board."""
import atexit
import ctypes
import os
import sys
import threading
from ctypes import ArgumentError, byref

from . import _library
from ._components import Component, Error, checked, component, error, is_component, unknown
from ._query import Query

_FOREVER = float("inf")
# The descriptor on which a program that DaVinci started asks for its copy.
_VARIABLE = "DAVINCI_BOARD"
_world = None
# The thread that connected, which is the one that may use the copy.
_thread = None


def connect():
    """The program's own copy of the board: read and changed here, and kept in step with the board by pull and push."""
    global _world, _thread
    if _library.lost():
        _forget()
    if _world is None:
        if _VARIABLE not in os.environ:
            raise Error("only a program that DaVinci started can connect to the board, and this one isn't")
        # It comes back for each signal, so that the program's handlers run.
        while not checked(_library.connect(int(os.environ[_VARIABLE]))):
            pass
        _world, _thread = World(), threading.current_thread()
    return _world


def _forget():
    global _world
    _world = None
    _library.forget()


def _finish():
    # As with a system, the rest is handed in when the program is done, and not when an exception ended it.
    if _world is None or hasattr(sys, "last_type"):
        return
    # A thread that goes on may be using its copy right now.
    if _thread is not threading.current_thread() and _thread.is_alive():
        return
    if _library.close() < 0:
        raise Error("what changed since the last push isn't on the board: %s" % error())


os.register_at_fork(after_in_child=_forget)
atexit.register(_finish)


def _wrong(call, *ids, kind=Component, value=None):
    """The error for an argument of the wrong kind."""
    if not is_component(kind):
        return TypeError("%s: %r is no component; get one with w.type(name)" % (call, kind))
    if value is not None and not isinstance(value, Component):
        return TypeError("%s: %r is no value of a component; make one with w.type(name)()" % (call, value))
    return TypeError("%s: an entity is given by its id, a number, not by %s" % (call, " or ".join(repr(id) for id in ids if not isinstance(id, int))))


def _id(result):
    if result == _library.FAILED:
        raise error()
    return result


class World:
    """A copy of the board. An entity is its id, a number; 0 is none."""

    __slots__ = ("_types", "_observers")

    def __init__(self):
        self._types = {}
        self._observers = []

    def type(self, name):
        """The class for a component or an event of the board, by its name in C++, such as "dv::Placement"."""
        number = _library.type(name.encode())
        if number == -2:
            raise unknown(name)
        checked(number)
        if number not in self._types:
            self._types[number] = component(name, number)
        return self._types[number]

    def pull(self):
        """Brings the copy up to date and runs the functions of `on` for what came; False once the program should stop."""
        return self._hear(checked(_library.pull()))

    def push(self):
        """Hands in what changed on the copy since the last push."""
        checked(_library.push())

    def wait(self, entity=0, seconds=_FOREVER):
        """Sleeps until something changes on the entity, or on any, or an event comes for it, at most so many seconds, then pulls."""
        try:
            went_on = _library.wait(entity, seconds)
        except ArgumentError:
            raise TypeError("wait(entity, seconds): an entity is given by its id; without one it is w.wait(seconds=0.5)") from None
        return self._hear(checked(went_on))

    def _hear(self, went_on):
        observer, id, event = ctypes.c_uint32(), ctypes.c_uint64(), ctypes.c_void_p()
        while _library.heard(byref(observer), byref(id), byref(event)) > 0:
            kind, f = self._observers[observer.value]
            f(self, id.value, kind.from_buffer_copy(ctypes.string_at(event, ctypes.sizeof(kind))))
        return bool(went_on)

    def get(self, kind, id):
        """The entity's value, the program's own to change, or None when it has none. `set` writes it."""
        try:
            number = kind._number
            value = kind.__new__(kind)
            found = _library.get(number, id, byref(value))
        except (AttributeError, ArgumentError, TypeError):
            raise _wrong("get(component, id)", id, kind=kind) from None
        if found < 0:
            raise error()
        return value if found else None

    def set(self, id, value):
        try:
            done = _library.set(value._number, id, byref(value))
        except (AttributeError, ArgumentError, TypeError):
            raise _wrong("set(id, value)", id, value=value) from None
        if done < 0:
            raise error()

    def has(self, kind, id):
        try:
            found = _library.has(kind._number, id)
        except (AttributeError, ArgumentError):
            raise _wrong("has(component, id)", id, kind=kind) from None
        if found < 0:
            raise error()
        return bool(found)

    def remove(self, kind, id):
        try:
            checked(_library.remove(kind._number, id))
        except (AttributeError, ArgumentError):
            raise _wrong("remove(component, id)", id, kind=kind) from None

    def send(self, id, event):
        """An event for the entity, which its observers on the board hear after the next push."""
        try:
            checked(_library.send(event._number, id, byref(event)))
        except (AttributeError, ArgumentError, TypeError):
            raise _wrong("send(id, event)", id, value=event) from None

    def tell_author(self, text):
        """Tells whoever asked for the program something, with the next push."""
        checked(_library.tell_author(text.encode()))

    def create(self, parent=0, *values):
        """A new entity under the parent, with these components; its id."""
        for value in values:
            if not isinstance(value, Component):
                raise _wrong("create(parent, value, ...)", value=value)
        types = (ctypes.c_uint32 * len(values))(*[value._number for value in values])
        at = (ctypes.c_void_p * len(values))(*[ctypes.addressof(value) for value in values])
        try:
            return _id(_library.create(parent, len(values), types, at))
        except ArgumentError:
            raise _wrong("create(parent, value, ...)", parent) from None

    def destroy(self, id):
        try:
            checked(_library.destroy(id))
        except ArgumentError:
            raise _wrong("destroy(id)", id) from None

    def copy(self, id, parent=None):
        """A copy of the entity and all below it, beside it or under another parent; its id."""
        try:
            return _id(_library.copy(id, parent is not None, parent or 0))
        except ArgumentError:
            raise _wrong("copy(id, parent)", id, parent) from None

    def set_parent(self, id, parent):
        try:
            checked(_library.set_parent(id, parent))
        except ArgumentError:
            raise _wrong("set_parent(id, parent)", id, parent) from None

    def alive(self, id):
        return bool(checked(_library.alive(id)))

    def root(self):
        """The board itself, which everything on it is below."""
        return _id(_library.root())

    def parent(self, id):
        return _id(_library.parent(id))

    def children(self, id):
        ids = ctypes.POINTER(ctypes.c_uint64)()
        return ids[: checked(_library.children(id, byref(ids)))]

    def query(self, *kinds):
        """The entities that have all of these components, to loop over with `each` or `each_chunk`."""
        return Query(kinds)

    def on(self, event, *where):
        """on(event, f), on(event, name, f) or on(event, id, name, f): f(w, id, event) for each that a pull brings, for one entity or for all.

        One that has the name already is replaced.
        """
        *named, f = where or (None,)
        name = named.pop() if named else ""
        id = named.pop() if named else 0
        if named or not callable(f) or not isinstance(name, str):
            raise TypeError("on(event, id, name, f): f is a function, name its name, and id one entity; the last two can be left out")
        try:
            checked(_library.on(event._number, id, name.encode(), len(self._observers)))
        except (AttributeError, ArgumentError):
            raise _wrong("on(event, id, name, f)", id, kind=event) from None
        self._observers.append((event, f))
