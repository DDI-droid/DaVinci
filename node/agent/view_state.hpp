#pragma once

#include <chrono>
#include <optional>

#include "agent/agents.hpp"

namespace dv::agent_view {

enum class State { Free, Listening, Working };

class StateClock {
public:
    using Clock = std::chrono::steady_clock;
    void observe(const agents::History& history, Clock::time_point now) {
        const State next = history.talking || history.words ? State::Listening
            : history.input != history.answered ? State::Working : State::Free;
        if (seen_ && state_ != next) started_ = now;
        state_ = next;
        seen_ = true;
    }
    State state() const { return state_; }
    std::optional<Clock::duration> since(Clock::time_point now) const {
        return started_ ? std::optional<Clock::duration>(now - *started_) : std::nullopt;
    }

private:
    State state_ = State::Free;
    bool seen_ = false;
    std::optional<Clock::time_point> started_;
};

} // namespace dv::agent_view
