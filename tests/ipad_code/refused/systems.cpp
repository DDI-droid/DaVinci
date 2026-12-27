// expect: no member named 'remove_system' in 'dv::World'
#include "agent/api.hpp"

dv::code_process::system("removes", [](dv::World& w) { w.remove_system("dv.ink.shape"); });
