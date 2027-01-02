#pragma once

#include <span>
#include <string>
#include <string_view>
#include <vector>

// The two forms that are filled in by a model, as JSON schemas and read back.
namespace dv::agents::work {

struct Send { std::string work, text; };
// field and value as the board's text has them: "Placement.pos", "10, 20, 0"; empty for a delete.
struct Act { std::string op, id, field, value; };
// What the interaction agent does at once.
struct Turn {
    std::string say;
    std::vector<Send> send;
    std::vector<Act> act;
    std::vector<std::string> remember, drop, stop;
};
// News from the works lets it only say and send: nothing changes without a person's words.
std::string interaction_form(bool news);
// Refuses the whole of a form that isn't as asked for.
bool parse_turn(std::string_view text, bool news, Turn& turn);

struct Named { std::string name, is; };
struct FactReview { int64_t n = 0; std::string what, quote, other; };
struct WaitingReview { int64_t n = 0; std::string answer, quote; };
struct Wrong { int64_t n = 0; std::string what; };
// What the companion sees in a work.
struct Look {
    std::vector<Named> named;
    std::vector<FactReview> facts;
    std::string lost, question;
    std::vector<WaitingReview> waiting;
    std::vector<Wrong> wrong;
};
std::string look_form();
bool parse_look(std::string_view text, Look& look);

} // namespace dv::agents::work
