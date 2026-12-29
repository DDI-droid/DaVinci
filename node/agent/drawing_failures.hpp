#pragma once
#include <cstdint>
#include <set>
#include <string>
#include <unordered_set>
#include <utility>

#include "agent/host.hpp"

namespace dv::code_process {

// Tells agents which of their drawings some machine can't draw, and which entities get no picture from elsewhere, and why.
class DrawingFailures {
public:
    // Once a step.
    void tell_new(World& w, Host& host);

private:
    // The descriptions told about, by the low half of their hash.
    std::unordered_set<uint64_t> told_;
    // The entities without a picture told about, each with why.
    std::set<std::pair<uint64_t, std::string>> without_picture_;
};

} // namespace dv::code_process
