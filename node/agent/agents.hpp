#pragma once

#include <string_view>

#include "agent/model.hpp"
#include "davinci/world.hpp"

namespace dv::agents {

enum class Kind : uint8_t { Message, Words, Said, Heard, Answer, Tool, Result, Handoff, Speech, Error, End, Reasoning, Stop };

struct Identity {
    Id ipad;
    char name[64] = {};
    Hash128 model;
    uint8_t replace_on_input = 0;
    uint16_t hand = 0;
};

struct Entry {
    Id previous, from;
    uint64_t call = 0;
    Hash128 text;
    uint8_t kind = 0;
    Hash128 provider_state;
    uint64_t tokens_fresh = 0, tokens_cached = 0, tokens_written = 0, tokens_output = 0;
    uint8_t usage_available = 0;
    Hash128 pictures;
    uint64_t made_ms = 0;
    // The work a message is about, if it's about one.
    Id work;
};

struct History {
    Id last;
    uint64_t count = 0, input = 0, answered = 0;
    Hash128 words;
    uint8_t talking = 0, stopped = 0;
    uint64_t stops = 0, stop_input = 0;
};

struct Message {
    Id from, target;
    Hash128 text;
    uint64_t call = 0, input = 0;
    uint8_t kind = 0, talking = 0;
    Hash128 provider_state;
    uint64_t tokens_fresh = 0, tokens_cached = 0, tokens_written = 0, tokens_output = 0;
    uint8_t usage_available = 0;
    Hash128 pictures;
    Id work;
};

bool send(World& w, Id target, Id from, std::string_view text, uint64_t call = 0, uint8_t kind = uint8_t(Kind::Message),
          std::span<const ModelPicture> pictures = {}, Id work = {});
bool converse(World& w, Id interaction, std::string_view text, uint8_t speaker, bool final, bool talking);
// Call where agent creation is serialized; zero means that no hand number remains.
uint16_t next_hand(World& w);
// The main agent and its subagents; an iPad's interaction agent; the companion of every work of the board.
void loop(World& w, Id agent, const ModelFactory& model);
void converse_loop(World& w, Id agent, const ModelFactory& model);
void companion_loop(World& w, const ModelFactory& model);
void install(World& w);

} // namespace dv::agents

DV_FIELDS(dv::agents::Identity, ipad, name, model, replace_on_input, hand)
DV_SPARSE_LOCAL_SAVED(dv::agents::Identity)
DV_FIELDS(dv::agents::Entry, previous, from, call, text, kind, provider_state, tokens_fresh, tokens_cached, tokens_written, tokens_output, usage_available, pictures, made_ms, work)
DV_SPARSE_LOCAL_SAVED(dv::agents::Entry)
DV_FIELDS(dv::agents::History, last, count, input, answered, words, talking, stopped, stops, stop_input)
DV_SPARSE_LOCAL_SAVED(dv::agents::History)
DV_FIELDS(dv::agents::Message, from, target, text, call, input, kind, talking, provider_state, tokens_fresh, tokens_cached, tokens_written, tokens_output, usage_available, pictures, work)
