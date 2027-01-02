#pragma once
#include <map>
#include <string>

#include "agent/model.hpp"
#include "davinci/world.hpp"

namespace dv::agent_process {

// The agents' own systems, which are DaVinci's C++, by the names that the board process runs them by.
using Systems = std::map<std::string, World::SystemFn>;

// Compiles agents' C++ for the board process that started this one, on the calling thread, until that ends; none of it runs here.
[[noreturn]] void run_agent_process(int argc, char** argv, const Systems& systems = {}, const agents::ModelFactory& model = {}, agents::ModelRoutes* routes = nullptr);

} // namespace dv::agent_process
