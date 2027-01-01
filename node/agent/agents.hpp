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

struct InputVersion { uint64_t value = 0; };
struct ModelConfig { Hash128 script; uint32_t parallel = 1; };
struct ModelStarted { uint64_t at_ns = 0, messages = 0, words = 0; uint32_t slot = 0, conversations = 0; };
struct ModelGate { uint64_t value = 0; };
struct ModelProduced { uint64_t messages = 0, words = 0; uint32_t index = 0; };
struct Completed { Hash128 script; uint64_t messages = 0, words = 0; };
struct Receipts { Hash128 head; uint64_t count = 0; };
struct PendingTool { Hash128 head; uint64_t count = 0; };
struct RecoverTool { uint8_t unused = 0; };
struct Conversation { Hash128 head; uint64_t count = 0, revision = 0; uint8_t talking = 0; };
struct ConversationEvent { Hash128 text; uint8_t speaker = 0, final = 0, talking = 0; };
struct ModelOutput {
    Id target;
    Hash128 text, script;
    uint64_t messages = 0, words = 0, call = 0;
    uint32_t slot = 0, index = 0;
    uint8_t kind = 0;
};
struct CheckedOutput { ModelOutput output; };

bool send(World& w, Id target, Id from, std::string_view text, uint64_t call = 0, uint8_t kind = 0);
bool converse(World& w, Id interaction, std::string_view text, uint8_t speaker, bool final, bool talking);
void loop(World& w, Id agent);
void install(World& w);
std::optional<std::vector<history_chain::Entry>> history(World& w, Id entity);
std::optional<std::vector<history_chain::Entry>> conversation(World& w, Id entity);
std::optional<std::vector<history_chain::Entry>> receipts(World& w, Id entity);

} // namespace dv::agents

DV_FIELDS(dv::agents::Identity, ipad, name)
DV_SPARSE_LOCAL_SAVED(dv::agents::Identity)
DV_FIELDS(dv::agents::History, head, count)
DV_SPARSE_LOCAL_SAVED(dv::agents::History)
DV_FIELDS(dv::agents::Message, from, text, call, kind)
DV_FIELDS(dv::agents::InputVersion, value)
DV_SPARSE_LOCAL_SAVED(dv::agents::InputVersion)
DV_FIELDS(dv::agents::ModelConfig, script, parallel)
DV_SPARSE_LOCAL_SAVED(dv::agents::ModelConfig)
DV_FIELDS(dv::agents::ModelStarted, at_ns, messages, words, slot, conversations)
DV_LOCAL(dv::agents::ModelStarted)
DV_FIELDS(dv::agents::ModelGate, value)
DV_LOCAL(dv::agents::ModelGate)
DV_FIELDS(dv::agents::ModelProduced, messages, words, index)
DV_LOCAL(dv::agents::ModelProduced)
DV_FIELDS(dv::agents::Completed, script, messages, words)
DV_SPARSE_LOCAL_SAVED(dv::agents::Completed)
DV_FIELDS(dv::agents::Receipts, head, count)
DV_SPARSE_LOCAL_SAVED(dv::agents::Receipts)
DV_FIELDS(dv::agents::PendingTool, head, count)
DV_SPARSE_LOCAL_SAVED(dv::agents::PendingTool)
DV_FIELDS(dv::agents::RecoverTool, unused)
DV_FIELDS(dv::agents::Conversation, head, count, revision, talking)
DV_SPARSE_LOCAL_SAVED(dv::agents::Conversation)
DV_FIELDS(dv::agents::ConversationEvent, text, speaker, final, talking)
DV_FIELDS(dv::agents::ModelOutput, target, text, script, messages, words, call, slot, index, kind)
DV_FIELDS(dv::agents::CheckedOutput, output)
