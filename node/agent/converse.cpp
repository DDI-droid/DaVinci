#include "agent/agents.hpp"

namespace dv::agents {

void converse_loop(World& w, Id agent, const ModelFactory& model) { loop(w, agent, model); }

} // namespace dv::agents
