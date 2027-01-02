#pragma once

#include <string>
#include <string_view>
#include <vector>

#include "agent/history.hpp"

// The board and what was said, as lines that a model reads. All return false while a text isn't here yet.
namespace dv::agents {

struct FieldLine { std::string field, now, was; };

// "#123 (Text)"; a model names a thing by that number.
std::string thing(World& w, Id id);
Id thing_named(std::string_view text);
// Of one component, the fields that differ from `before`, or from a new one's where there was none. Not what DaVinci's systems work out.
bool field_lines(World& w, Id id, TypeId type, const std::byte* before, std::vector<FieldLine>& out);
// What is on the board and on that iPad alone, `first` first, at most so many things.
bool board_text(World& w, Id ipad, const std::vector<Id>& first, size_t most, std::string& out);
// "iPad 2"
std::string ipad_name(Id ipad);

// What everybody said and heard, the standing wishes, the board and the iPads; `own`: with what the interaction agents did, in brackets.
bool common_text(World& w, const Histories& histories, Id ipad, const std::vector<Id>& first, bool own, std::string& out);

} // namespace dv::agents
