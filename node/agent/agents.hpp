#pragma once

#include <optional>
#include <string_view>
#include <vector>

#include "davinci/history_chain.hpp"
#include "davinci/world.hpp"

namespace dv::agents {

// The iPad this interaction agent serves, or none for the main board agent.
struct Identity {
    Id ipad;
    char name[64] = {};
};

struct History {
    Hash128 head;
    uint64_t count = 0;
};

struct Message {
    Id from;
    Hash128 text;
    uint64_t call = 0;
    uint8_t kind = 0;
};

bool send(World& w, Id target, Id from, std::string_view text, uint64_t call = 0, uint8_t kind = 0);
void install(World& w);
std::optional<std::vector<history_chain::Entry>> history(World& w, Id entity);

} // namespace dv::agents

DV_FIELDS(dv::agents::Identity, ipad, name)
DV_SPARSE_LOCAL_SAVED(dv::agents::Identity)
DV_FIELDS(dv::agents::History, head, count)
DV_SPARSE_LOCAL_SAVED(dv::agents::History)
DV_FIELDS(dv::agents::Message, from, text, call, kind)
