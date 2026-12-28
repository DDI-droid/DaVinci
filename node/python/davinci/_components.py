"""Python classes for the board's components, made from the board's own description of each."""
import collections
import ctypes
import difflib
import itertools

from . import _library


class Error(Exception):
    """What the board can't do, and why."""


def error():
    return Error(_library.error().decode())


def checked(result):
    if result < 0:
        raise error()
    return result


class _Value(ctypes.Structure):
    __slots__ = ()

    def _fields(self):
        """What is in it by name, arrays as lists."""
        named = ((name, getattr(self, name)) for name, _ in self._fields_ if not name.startswith("_gap"))
        return {name: list(value) if isinstance(value, ctypes.Array) else value for name, value in named}

    def __eq__(self, other):
        return self._fields() == other._fields() if type(other) is type(self) else NotImplemented

    __hash__ = None

    def __repr__(self):
        return "%s(%s)" % (type(self).__name__, ", ".join("%s=%r" % field for field in self._fields().items()))


class Component(_Value):
    """A value of one of the board's components. It is the program's own: w.set puts it on an entity."""

    __slots__ = ()

    def __init__(self, *values, **fields):
        ctypes.memmove(ctypes.addressof(self), self._defaults, len(self._defaults))
        super().__init__(*values, **fields)


class Hash(_Value):
    """What names a payload: the hash of its bytes."""

    __slots__ = ()
    _fields_ = [("lo", ctypes.c_uint64), ("hi", ctypes.c_uint64)]


_KINDS = {
    "f32": ctypes.c_float, "f64": ctypes.c_double, "bool": ctypes.c_bool, "id": ctypes.c_uint64, "hash": Hash,
    "i8": ctypes.c_int8, "i16": ctypes.c_int16, "i32": ctypes.c_int32, "i64": ctypes.c_int64,
    "u8": ctypes.c_uint8, "u16": ctypes.c_uint16, "u32": ctypes.c_uint32, "u64": ctypes.c_uint64,
}  # fmt: skip
_Field = collections.namedtuple("_Field", "path offset kind size count")


def _type_of(field):
    if field.kind == "bytes":
        return ctypes.c_uint8 * (field.size * field.count)
    if field.count == 1:
        return _KINDS[field.kind]
    # An array of C++'s char is text.
    return (ctypes.c_char if field.kind == "i8" else _KINDS[field.kind]) * field.count


def _aligned(offset, kind):
    return -(-offset // ctypes.alignment(kind)) * ctypes.alignment(kind)


def _layout(fields, end=0):
    """These as ctypes lays them out, which is as C++ does; `at.x` and `at.y` become one value `at`."""
    out = []
    for name, group in itertools.groupby(fields, key=lambda field: field.path[0]):
        inside = list(group)
        first = inside[0]
        if len(first.path) == 1:
            kind = _type_of(first)
        else:
            parts = [field._replace(path=field.path[1:]) for field in inside]
            kind = type(name, (_Value,), {"__slots__": (), "_fields_": _layout(parts, first.offset)})
        if first.offset > _aligned(end, kind):
            out.append(("_gap%d" % end, ctypes.c_uint8 * (first.offset - end)))
        out.append((name, kind))
        end = first.offset + ctypes.sizeof(kind)
    return out


def component(name, number):
    """The class for a component of the board."""
    size, defaults = _library.size(number), _library.defaults(number)
    lines = [line.split(" ") for line in _library.fields(number).decode().splitlines()]
    fields = [_Field(path.split("."), int(offset), kind, int(each), int(count)) for path, offset, kind, each, count in lines]
    layout = _layout(sorted(fields, key=lambda field: field.offset))
    rest = size - ctypes.sizeof(type("", (ctypes.Structure,), {"_fields_": layout}))
    if rest > 0:
        layout.append(("_gap", ctypes.c_uint8 * rest))
    made = type(
        name.rsplit("::", 1)[-1],
        (Component,),
        {
            "__slots__": (),
            "__doc__": "The board's component %s." % name,
            "_number": number,
            "_defaults": ctypes.string_at(defaults, size) if defaults else bytes(size),
            "_fields_": layout,
        },
    )
    if ctypes.sizeof(made) != size or any(getattr(made, field.path[0]).offset != field.offset for field in fields if len(field.path) == 1):
        raise Error("the layout of %s can't be had in Python" % name)
    return made


def unknown(name):
    """An error that names the components it may have meant."""
    by_last = collections.defaultdict(list)
    for known in _library.type_names().decode().splitlines():
        by_last[known.rsplit("::", 1)[-1]].append(known)
    near = [known for last in difflib.get_close_matches(name.rsplit("::", 1)[-1], by_last) for known in by_last[last]]
    return Error("the board has no component %r%s" % (name, "; there is " + ", ".join(near) if near else ""))


def is_component(kind):
    return isinstance(kind, type) and issubclass(kind, Component)
