#pragma once

namespace dv::agent_process {

// Compiles agents' C++ for the board process that started this one, on the calling thread, until that ends; none of it runs here.
[[noreturn]] void run_agent_process(int argc, char** argv);

} // namespace dv::agent_process
