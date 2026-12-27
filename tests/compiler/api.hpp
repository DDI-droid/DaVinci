#pragma once
#include <functional>
#include <string>

#include "davinci/world.hpp"

// What the tests' snippets call from their top level, compiled into the process that runs them.
namespace test {

// The tests run it by name.
void system(std::string name, std::function<void(dv::World&)> fn);

} // namespace test

// As agent/api.hpp has it.
namespace dv::code_process {

Hash128 shader(World& w, const char* slang);

} // namespace dv::code_process
