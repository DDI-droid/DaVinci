#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "agent/model.hpp"
#include "davinci/world.hpp"

namespace dv::agents::work {

enum class Status : uint8_t { Running, Waiting, Checking, Done, Stopped };
// These records have separate writers: the interaction agent, companion, and interaction agent respectively.
struct Stopped {};
struct Checked {
    Hash128 question, wrong, decided, report, facts;
    uint8_t state = uint8_t(Status::Running), tries = 0, finished = 0;
};
struct Told { Hash128 question, done; uint64_t asked_at = 0; };
struct Answer { uint8_t state = 0; };
struct Asked { uint64_t at = 0; };
struct Work {
    Id ipad;
    Hash128 name, question, wrong, report;
    uint64_t version = 0;
    uint8_t state = uint8_t(Status::Running), finished = 0, tries = 0;
};
// Called on the owning board, outside a query; a null result means the caller must retry or report failure.
Id send_named(World& w, Id main, Id interaction, std::string_view name, std::string_view text);
bool stop_named(World& w, Id interaction, std::string_view name);

// For the tool dispatcher to call for a worker; neither performs an outside action.
bool finish(World& w, Id work, std::string_view report);
enum class OutsideState : uint8_t { Waits, Asked, Checking, Done, Declined };
struct Outside {
    Hash128 action, what;
    uint64_t asked_at = 0;
    uint8_t state = uint8_t(OutsideState::Waits), told = 0;
};
Id outside(World& w, Id work, std::string_view action, std::string_view what);

struct Send { std::string work, text; };
struct Act { std::string op, id, values_json; };
struct Turn {
    std::string say;
    std::vector<Send> send;
    std::vector<Act> act;
    std::vector<std::string> remember, drop, stop;
};
// Rejects a whole malformed turn, including actions in a news turn.
bool parse_turn(std::string_view text, bool news, Turn& turn);
std::string interaction_form(bool news);

// Shared wishes are interaction-agent children; call outside a query on the owning board and retry or report failure on false.
struct Wish { Hash128 text; uint64_t made_step = 0; };
struct WishLine { Id interaction; std::string text; };
bool update_wishes(World& w, Id interaction, std::span<const std::string> remember, std::span<const std::string> drop);
bool wish_lines(World& w, Id board, std::vector<WishLine>& lines);

struct Named { std::string name, is; };
struct FactReview { int64_t n = 0; std::string what, quote, other; };
struct WaitingReview { int64_t n = 0; std::string answer, quote; };
struct Wrong { int64_t n = 0; std::string what; };
struct Look {
    std::vector<Named> named;
    std::vector<FactReview> facts;
    std::string lost, question;
    std::vector<WaitingReview> waiting;
    std::vector<Wrong> wrong;
};
bool parse_look(std::string_view text, Look& look);
std::string look_form();
std::vector<Wrong> supported_wrong(std::span<const Wrong> wrong, size_t facts, bool finished, bool question_open, bool fresh);

// A quotation is supported only when each of its sentences appears in one person's line, in order.
bool stands(std::string_view quote, std::span<const std::string> lines);
// Whether a fact is shown as a choice, including the special current-iPad case.
bool is_choice(bool here_too, std::string_view quote, std::string_view other, std::span<const std::string> lines);

struct Choice { Id work; Hash128 what, value; };
struct ChoiceFact { Id entity; std::string text; bool here_too = false; };
// Replace only this work's choices, after the caller has accepted the look. Call on the owning board outside a query.
bool update_choices(World& w, Id work, std::span<const ChoiceFact> facts, std::span<const FactReview> reviews,
                    std::span<const std::string> person_lines);

struct Stand {
    uint64_t version = 0, person_lines = 0;
    bool finished = false;
    bool operator==(const Stand&) const = default;
};
// Done is possible only for a fresh, finished look with nothing open or wrong.
Status settle(Status current, bool question, bool wrong, bool outside_pending, Stand looked, Stand now);

enum class LookUse { Ignore, FirstQuestion, Fresh };
LookUse look_use(Stand began, Stand now, bool was_open);

// A second, isolated reader is required before accepting a yes for an outside action.
ModelSettings yes_settings(ModelSettings settings);
ModelRequest yes_request(std::string_view action, std::string_view what, std::string_view quote);
enum class Consent { Open, Checking, Agreed, Declined };
inline constexpr std::string_view kDeclined = "not wanted, nothing has been done and nothing is left to cancel";
class YesReader {
public:
    Consent begin(std::string_view answer, std::string_view action, std::string_view what, std::string_view quote,
                  std::span<const std::string> since_asked, std::unique_ptr<Model> model);
    Consent poll();
private:
    std::unique_ptr<Model> model_;
    uint64_t call_ = 0;
    std::string text_;
    Consent state_ = Consent::Open;
    bool error_ = false;
};

} // namespace dv::agents::work

DV_TAG(dv::agents::work::Stopped)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Stopped)
DV_FIELDS(dv::agents::work::Checked, question, wrong, decided, report, facts, state, tries, finished)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Checked)
DV_FIELDS(dv::agents::work::Told, question, done, asked_at)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Told)
DV_FIELDS(dv::agents::work::Answer, state)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Answer)
DV_FIELDS(dv::agents::work::Asked, at)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Asked)
DV_FIELDS(dv::agents::work::Work, ipad, name, question, wrong, report, version, state, finished, tries)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Work)
DV_FIELDS(dv::agents::work::Wish, text, made_step)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Wish)
DV_FIELDS(dv::agents::work::Outside, action, what, asked_at, state, told)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Outside)
DV_FIELDS(dv::agents::work::Choice, work, what, value)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Choice)
