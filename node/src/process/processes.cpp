#include "davinci/process/processes.hpp"

namespace dv::process {

Processes::Processes(World& w, SupervisorSettings) { register_types(w); }

Processes::~Processes() = default;

} // namespace dv::process
