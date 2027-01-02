#pragma once

#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "agent/model.hpp"
#include "davinci/world.hpp"

namespace dv::agents::work {

enum class Status : uint8_t { Running, Waiting, Checking, Done, Stopped };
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

// A quotation is supported only when each of its sentences appears in one person's line, in order.
bool stands(std::string_view quote, std::span<const std::string> lines);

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

DV_FIELDS(dv::agents::work::Work, ipad, name, question, wrong, report, version, state, finished, tries)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Work)
DV_FIELDS(dv::agents::work::Outside, action, what, asked_at, state, told)
DV_SPARSE_LOCAL_SAVED(dv::agents::work::Outside)
