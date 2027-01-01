#pragma once

#include <optional>
#include <string_view>
#include <vector>

#include "agent/model.hpp"
#include "davinci/history_chain.hpp"
#include "davinci/world.hpp"

namespace dv::agents {

enum class Kind : uint8_t { Message, Words, Said, Heard, Answer, Tool, Result, Handoff, Speech, Error, End };

struct Identity {
    Id ipad;
    char name[64] = {};
    Hash128 script;
    uint32_t parallel = 1;
};

struct History { Hash128 head; uint64_t count = 0; };

struct Message {
    Id from, target;
    Hash128 text;
    uint64_t call = 0, basis = 0;
    uint32_t slot = 0, index = 0;
    uint8_t kind = 0, talking = 0;
};

bool send(World& w, Id target, Id from, std::string_view text, uint64_t call = 0, uint8_t kind = uint8_t(Kind::Message));
bool converse(World& w, Id interaction, std::string_view text, uint8_t speaker, bool final, bool talking);
void loop(World& w, Id agent, const ModelFactory& model);
void install(World& w);
std::optional<std::vector<history_chain::Entry>> history(World& w, Id entity);
std::optional<std::vector<history_chain::Entry>> conversation(World& w, Id entity);
bool input(uint8_t kind);
bool talking(const std::vector<history_chain::Entry>& entries);

} // namespace dv::agents

DV_FIELDS(dv::agents::Identity, ipad, name, script, parallel)
DV_SPARSE_LOCAL_SAVED(dv::agents::Identity)
DV_FIELDS(dv::agents::History, head, count)
DV_SPARSE_LOCAL_SAVED(dv::agents::History)
DV_FIELDS(dv::agents::Message, from, target, text, call, basis, slot, index, kind, talking)
