#pragma once

#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "agent/forms.hpp"
#include "agent/model.hpp"
#include "agent/work.hpp"

// What the program decides about a companion's look, without a model.
namespace dv::agents::work {

// Whether each sentence of a quote is there: its words, in order, in one of the lines.
bool stands(std::string_view quote, std::span<const std::string> lines);
// Whether nobody asked for a fact as it is, so that the person gets to see it. here_too: that a thing is on the iPad they're at.
bool is_choice(bool here_too, std::string_view quote, std::string_view other, std::span<const std::string> lines);
// Only what names a fact or, once the work says it's finished, something missing; nothing while a question is open or the look is old.
std::vector<Wrong> supported_wrong(std::span<const Wrong> wrong, size_t facts, bool finished, bool question_open, bool fresh);

// How far a work is, as a look sees it. changes: messages to it, edits for it and answers about going outside.
struct Stand {
    uint64_t changes = 0, person_lines = 0;
    bool finished = false;
    bool operator==(const Stand&) const = default;
};
enum class LookUse { Ignore, FirstQuestion, Fresh };
// Of a look that things went on beside, only the work's first question counts.
LookUse look_use(Stand began, Stand now, bool was_open);
State settle(bool question, bool wrong, bool outside_open, Stand looked, Stand now);

// Before anything goes outside, a second reader who knows only the question and the person's words has to find the same yes.
ModelSettings yes_settings(ModelSettings settings);
ModelRequest yes_request(std::string_view action, std::string_view what, std::string_view quote);
class YesReader {
public:
    // answer and quote are the companion's; lines: what the person has said since they were asked.
    Consent begin(std::string_view answer, std::string_view action, std::string_view what, std::string_view quote,
                  std::span<const std::string> lines, std::unique_ptr<Model> model);
    // Open and not active: it found none.
    Consent poll();
    bool active() const { return bool(model_); }

private:
    std::unique_ptr<Model> model_;
    uint64_t call_ = 0;
    std::string text_;
    Consent state_ = Consent::Open;
    bool error_ = false;
};
inline constexpr std::string_view kDeclined = "not wanted, nothing has been done and nothing is left to cancel";

} // namespace dv::agents::work
