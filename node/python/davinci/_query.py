"""Loops over the entities that have some components."""
import ctypes
import functools
import weakref

from . import _library
from ._components import Error, checked, error, is_component


class const:
    """A component that a query only reads, as in w.query(Ball, const(Speed))."""

    __slots__ = ("kind",)

    def __init__(self, kind):
        self.kind = kind


@functools.lru_cache(maxsize=None)
def _numpy():
    try:
        import numpy
    except ImportError:
        return None
    return numpy


@functools.lru_cache(maxsize=None)
def _dtype(kind):
    return _numpy().dtype(kind)


def _numbers(kinds):
    for kind in kinds:
        if not is_component(kind):
            raise TypeError("a query is over components; %r is none; get one with w.type(name)" % (kind,))
    return (ctypes.c_uint32 * len(kinds))(*[kind._number for kind in kinds])


def _column(kind, rows, address, written, handed_out):
    """The values of a column where they are; NumPy's when it is installed. What is only read can't be written."""
    if not ctypes.sizeof(kind):
        return None
    values = (kind * rows).from_address(address)
    handed_out.append(weakref.ref(values))
    if _numpy():
        column = _numpy().ndarray(rows, _dtype(kind), values)
        column.flags.writeable = written
        return column
    return values if written else type(values).from_buffer_copy(values)


class Query:
    __slots__ = ("_kinds", "_types", "_written", "_without")

    def __init__(self, kinds):
        self._kinds = [kind.kind if isinstance(kind, const) else kind for kind in kinds]
        self._types = _numbers(self._kinds)
        self._written = sum(1 << k for k, kind in enumerate(kinds) if not isinstance(kind, const))
        self._without = []

    def without(self, kind):
        """Only entities that don't have this one."""
        _numbers([kind])
        self._without.append(kind)
        return self

    def count(self):
        loop = self._loop()
        try:
            return _library.loop_count(loop)
        finally:
            _library.loop_end(loop)

    def each(self, f):
        """f(id, value, ...) for each entity. What f changes in a value is written, unless the component is const."""
        loop = self._loop()
        at = (ctypes.c_void_p * len(self._kinds))()
        try:
            values = []
            while True:
                following = [kind.__new__(kind) for kind in self._kinds]
                at[:] = [ctypes.addressof(value) for value in following]
                # Writes the last entity's values back, so those have to be there still.
                id = _library.next_entity(loop, at)
                values = following
                if not id:
                    return
                f(id, *values)
        finally:
            _library.loop_end(loop)

    def each_chunk(self, f):
        """f(n, ids, column, ...) once for each run of n entities, with whole columns to read and write: NumPy arrays, or without NumPy ctypes ones."""
        loop = self._loop()
        ids, columns = ctypes.c_void_p(), (ctypes.c_void_p * len(self._kinds))()
        try:
            while True:
                rows = checked(_library.next_table(loop, ids, columns))
                if not rows:
                    return
                self._chunk(f, rows, ids.value, columns)
        finally:
            _library.loop_end(loop)

    def _chunk(self, f, rows, ids, columns):
        handed_out = []
        arrays = [_ids(rows, ids, handed_out)]
        arrays += [_column(kind, rows, at, bool(self._written >> k & 1), handed_out) for k, (kind, at) in enumerate(zip(self._kinds, columns))]
        f(rows, *arrays)
        arrays.clear()
        if any(array() is not None for array in handed_out):
            raise Error("a column is there only as long as the function of each_chunk runs: keep a copy of it, as column.copy() makes")

    def _loop(self):
        without = _numbers(self._without)
        loop = _library.loop(len(self._types), self._types, self._written, len(without), without)
        if not loop:
            raise error()
        return loop


def _ids(rows, address, handed_out):
    values = (ctypes.c_uint64 * rows).from_address(address)
    if not _numpy():
        return type(values).from_buffer_copy(values)
    handed_out.append(weakref.ref(values))
    ids = _numpy().ndarray(rows, "u8", values)
    ids.flags.writeable = False
    return ids
