#pragma once
#include <string>
#include <utility>
#include <vector>

#include "compiler/code.hpp"
#include "davinci/world.hpp"

namespace dv::code_process {

// The board's type of this name, which it gets if it has none; kNoType, and a report, where it has other fields: only AgentComponents::change() gives it those.
TypeId bring_type(World& w, const TypeDesc& d);

// The components and events that agents' code gave the board, and what becomes of them when it gives them other fields.
class AgentComponents {
public:
    explicit AgentComponents(World& w) : w_(w) {}
    std::vector<compiler::Component> all() const;
    // Whether a snippet gives one other fields than the board does, beside those it's known to change.
    bool differ(const std::vector<compiler::Record>& defined, const std::vector<TypeDesc>& changed) const;
    // Why the board can't give them these fields without losing anything; empty when it can.
    std::string why_not(const std::vector<TypeDesc>& changed) const;
    // Every value the board has gets the new fields.
    void change(const std::vector<TypeDesc>& changed);
    // What it changed since it was last asked.
    std::vector<TypeDesc> take_changed() { return std::exchange(changed_, {}); }

private:
    World& w_;
    std::vector<TypeDesc> changed_;
};

} // namespace dv::code_process
