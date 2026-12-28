"""The calls of libdavinci.so."""
import ctypes
import os
from ctypes import POINTER, c_char_p, c_double, c_int, c_int64, c_uint32, c_uint64, c_void_p

_PATH = os.path.join(os.path.dirname(os.path.abspath(__file__)), "libdavinci.so")
# The quick calls keep the GIL, as letting go of it takes longer than they do; those that may wait let go.
_QUICK, _WAITING = ctypes.PyDLL(_PATH), ctypes.CDLL(_PATH)
_TYPES = POINTER(c_uint32)
_VALUES = POINTER(c_void_p)
# What a call that gives an id returns when it failed.
FAILED = 2**64 - 1


def _call(library, name, result, *arguments):
    function = library["dv_" + name]
    function.restype, function.argtypes = result, arguments
    return function


connect = _call(_WAITING, "connect", c_int, c_int)
close = _call(_WAITING, "close", c_int)
pull = _call(_WAITING, "pull", c_int)
push = _call(_WAITING, "push", c_int)
wait = _call(_WAITING, "wait", c_int, c_uint64, c_double)

error = _call(_QUICK, "error", c_char_p)
forget = _call(_QUICK, "forget", None)
lost = _call(_QUICK, "lost", c_int)
type_names = _call(_QUICK, "type_names", c_char_p)
type = _call(_QUICK, "type", c_int64, c_char_p)
size = _call(_QUICK, "size", c_uint32, c_uint32)
fields = _call(_QUICK, "fields", c_char_p, c_uint32)
defaults = _call(_QUICK, "defaults", c_void_p, c_uint32)
get = _call(_QUICK, "get", c_int, c_uint32, c_uint64, c_void_p)
set = _call(_QUICK, "set", c_int, c_uint32, c_uint64, c_void_p)
has = _call(_QUICK, "has", c_int, c_uint32, c_uint64)
remove = _call(_QUICK, "remove", c_int, c_uint32, c_uint64)
send = _call(_QUICK, "send", c_int, c_uint32, c_uint64, c_void_p)
create = _call(_QUICK, "create", c_uint64, c_uint64, c_uint32, _TYPES, _VALUES)
destroy = _call(_QUICK, "destroy", c_int, c_uint64)
copy = _call(_QUICK, "copy", c_uint64, c_uint64, c_int, c_uint64)
set_parent = _call(_QUICK, "set_parent", c_int, c_uint64, c_uint64)
alive = _call(_QUICK, "alive", c_int, c_uint64)
root = _call(_QUICK, "root", c_uint64)
parent = _call(_QUICK, "parent", c_uint64, c_uint64)
children = _call(_QUICK, "children", c_int64, c_uint64, POINTER(POINTER(c_uint64)))
on = _call(_QUICK, "on", c_int, c_uint32, c_uint64, c_char_p, c_uint32)
heard = _call(_QUICK, "heard", c_int, POINTER(c_uint32), POINTER(c_uint64), POINTER(c_void_p))
tell_author = _call(_QUICK, "tell_author", c_int, c_char_p)
loop = _call(_QUICK, "loop", c_void_p, c_uint32, _TYPES, c_uint32, c_uint32, _TYPES)
loop_end = _call(_QUICK, "loop_end", None, c_void_p)
loop_count = _call(_QUICK, "loop_count", c_uint64, c_void_p)
next_entity = _call(_QUICK, "next_entity", c_uint64, c_void_p, _VALUES)
next_table = _call(_QUICK, "next_table", c_int64, c_void_p, POINTER(c_void_p), _VALUES)
