#pragma once

#include <chrono>
#include <optional>

#include "agent/agents.hpp"

namespace dv::agent_view {

enum class State { Free, Listening, Working };

class StateClock {
public:
    using Clock = std::chrono::steady_clock;
    void observe(const agents::History&, Clock::time_point) {}
    State state() const { return State::Free; }
    std::optional<Clock::duration> since(Clock::time_point) const { return std::nullopt; }
};

} // namespace dv::agent_view
