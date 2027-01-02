#include "agent/agents.hpp"
#include "davinci/copy.hpp"

namespace dv::agents {

void companion_loop(World& w, const ModelFactory&) {
    while (wait(w)) {}
}

} // namespace dv::agents
