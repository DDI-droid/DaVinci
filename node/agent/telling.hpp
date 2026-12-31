#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <utility>

#include "agent/host.hpp"
#include "davinci/world.hpp"

namespace dv::code_process {

// Tells agents what their code says as it runs: each part of it at most once a second, in whole, as what comes sooner waits for the next notice.
class Telling {
public:
    Telling(World& w, Host& host) : w_(w), host_(host) {}

    void say(uint16_t agent, const std::string& who, const std::string& text);
    std::function<void(const std::string&, const std::string&)> on_say;
    // What needn't wait any longer; at the end of each step.
    void tell();

private:
    struct Waiting {
        std::string text;
        // How many times it said something, and how many of them had no room.
        size_t said = 0, left_out = 0;
        uint64_t from_step = 0;
    };

    World& w_;
    Host& host_;
    std::map<std::pair<uint16_t, std::string>, Waiting> waiting_;
};

} // namespace dv::code_process
