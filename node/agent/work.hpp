#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "davinci/world.hpp"

// What the person's wishes became. Every component here has one writer, named beside it; nobody else sets it.
namespace dv::agents::work {

// A piece of work, an entity of its own under the agent that has it; handed over, it gets another parent. Written by whoever makes it.
struct Work {
    // The interaction agent's iPad that it's for.
    Id ipad;
    char name[64] = {};
    // False for what an agent thought of itself.
    uint8_t from_person = 0;
};
// The interaction agent.
struct Stopped {};

enum class State : uint8_t { Running, Waiting, Checking, Done };
// The companion.
struct Checked {
    // Texts; decided, wrong and choices have one line each. facts: what the companion needs again after a restart.
    Hash128 question, choices, wrong, decided, report, facts;
    // When the newest line of a person that the last look knew was said.
    uint64_t lines_ms = 0;
    // Goes up each time the work is done.
    uint64_t done = 0;
    uint8_t state = uint8_t(State::Running), tries = 0, was_open = 0, finished = 0;
};
// The interaction agent: what the person has heard of it.
struct Told {
    Hash128 question;
    uint64_t question_ms = 0, done = 0;
    uint8_t asked = 0;
};

// Something for outside the board, under its work: bought, sent, published or deleted. The tool `outside`.
struct Outside { Hash128 action, what; };
enum class Consent : uint8_t { Open, Agreed, Declined };
// The companion, on the same entity.
struct Answer { uint8_t consent = 0; };
// The interaction agent, on the same entity: how often the news had it, and when the person was asked, 0 before.
struct Asked {
    uint64_t at_ms = 0;
    uint8_t told = 0;
};

// How a person wants things from now on, under their interaction agent, which writes it.
struct Wish {
    Hash128 text;
    uint64_t made_step = 0;
};
struct WishLine {
    Id interaction;
    std::string text;
};

// These only put components in place and send nothing. Names are compared by their words; a stopped work has no name any more.
Id find(World& w, std::string_view name);
std::string name(World& w, Id work);
Id make(World& w, Id agent, std::string_view name, Id ipad, bool from_person);
// Gives the child the agent's work of that name; without a name, a new one called after the description, for the iPad of the agent's current work.
Id hand_over(World& w, Id agent, Id child, std::string_view name, std::string_view description);
// The one the agent's newest message about a work names.
Id current(World& w, Id agent);
// Null for an unknown action; the one there is when it was asked for already.
Id outside(World& w, Id work, std::string_view action, std::string_view what);

// False while a wish's text isn't here yet; nothing is changed then.
bool update_wishes(World& w, Id interaction, std::span<const std::string> remember, std::span<const std::string> drop);
bool wish_lines(World& w, Id board, std::vector<WishLine>& lines);

} // namespace dv::agents::work

DV_FIELDS(dv::agents::work::Work, ipad, name, from_person)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Work)
DV_TAG(dv::agents::work::Stopped)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Stopped)
DV_FIELDS(dv::agents::work::Checked, question, choices, wrong, decided, report, facts, lines_ms, done, state, tries, was_open, finished)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Checked)
DV_FIELDS(dv::agents::work::Told, question, question_ms, done, asked)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Told)
DV_FIELDS(dv::agents::work::Outside, action, what)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Outside)
DV_FIELDS(dv::agents::work::Answer, consent)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Answer)
DV_FIELDS(dv::agents::work::Asked, at_ms, told)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Asked)
DV_FIELDS(dv::agents::work::Wish, text, made_step)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Wish)
