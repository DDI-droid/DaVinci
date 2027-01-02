#include <doctest/doctest.h>

#include <chrono>

#include "agent/view_state.hpp"

using namespace std::chrono_literals;
using namespace dv;
using namespace dv::agent_view;

TEST_CASE("agent view: state starts without a past and counts observed transitions") {
    const StateClock::Clock::time_point start{};
    StateClock clock;
    agents::History history;
    history.input = 1;
    clock.observe(history, start);
    CHECK(clock.state() == State::Working);
    CHECK_FALSE(clock.since(start + 5s));

    history.talking = 1;
    clock.observe(history, start + 7s);
    CHECK(clock.state() == State::Listening);
    REQUIRE(clock.since(start + 10s));
    CHECK(*clock.since(start + 10s) == 3s);
    clock.observe(history, start + 11s);
    CHECK(*clock.since(start + 12s) == 5s);

    history.talking = 0;
    history.words = Hash128{1, 2};
    clock.observe(history, start + 13s);
    CHECK(clock.state() == State::Listening);
    CHECK(*clock.since(start + 14s) == 7s);
    history.words = {};
    history.answered = history.input;
    clock.observe(history, start + 15s);
    CHECK(clock.state() == State::Free);
    CHECK(*clock.since(start + 18s) == 3s);
}
