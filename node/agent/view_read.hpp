#pragma once

#include <cstddef>
#include <string>
#include <vector>

#include "agent/agents.hpp"

namespace dv::agent_view {

struct AgentInfo {
    Id id, parent, ipad;
    std::string name;
    agents::History history;
};
struct ReadEntry {
    Id id, from;
    uint64_t call = 0;
    uint8_t kind = 0;
    std::string text;
};
struct Page {
    std::vector<ReadEntry> entries;
    Id next;
    bool waiting = false;
};

inline std::vector<AgentInfo> list(World&) { return {}; }
inline Page read(World&, Id, Id, Id, size_t) { return {}; }

} // namespace dv::agent_view
