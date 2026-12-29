#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>

#include "agent/host.hpp"

namespace dv::code_process {

// Tells agents which of their drawings some machine can't draw, and which entities get no picture from elsewhere, and why.
class DrawingFailures {
public:
    // Once a step.
    void tell_new(World& w, Host& host);
    // Once a step, after agents' code ran in it: whose change gave each entity its RenderOn.
    void note_askers(World& w);

private:
    // The descriptions told about, by the low half of their hash.
    std::unordered_set<uint64_t> told_;
    // Which agent each entity has its RenderOn from, 0 when none is known.
    std::unordered_map<uint64_t, uint16_t> askers_;
    // What was told of entities without a picture: which one, or 0 for all of them, to which agent, and why.
    std::set<std::tuple<uint64_t, uint16_t, std::string>> without_picture_;
};

} // namespace dv::code_process
