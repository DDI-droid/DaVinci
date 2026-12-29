// expect: no matching member function for call to 'remove_system'
#include "agent/api.hpp"

dv::code_process::system("removes", [](dv::World& w) { w.remove_system("dv.ink.shape"); });
