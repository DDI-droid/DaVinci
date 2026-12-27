#include <doctest/doctest.h>

#include <numeric>

#include "src/stream/squares.hpp"

// Which way a square goes, and when: the rule between video and exact squares.
using dv::stream::Squares;
using dv::stream::SwitchRule;

namespace {

using List = std::vector<uint32_t>;

constexpr SwitchRule kRule{6, 4};

// Ten squares the iPad has exactly, drawn at step 100.
Squares drawn() {
    Squares s;
    s.reset(10);
    for (uint32_t i = 0; i < 10; ++i) {
        s.changed(i, 100);
        s.sent_exactly(i);
    }
    return s;
}

} // namespace

TEST_CASE("squares: a new surface owes every one, and is whole once each came") {
    Squares s;
    s.reset(3);
    CHECK(s.owed() == List{0, 1, 2});
    CHECK_FALSE(s.whole());
    s.sent_exactly(0);
    s.sent_as_video(List{1});
    CHECK_FALSE(s.whole());
    s.sent_exactly(2);
    CHECK(s.whole());
    CHECK_FALSE(s.exact());
    CHECK(s.owed().empty());
    s.sent_exactly(1);
    CHECK(s.exact());
}

TEST_CASE("squares: one that changes now and then goes exactly; one that changes again soon goes as video") {
    Squares s = drawn();
    CHECK(s.as_video(List{3}, 101, kRule));
    CHECK(s.as_video(List{3}, 106, kRule));
    CHECK_FALSE(s.as_video(List{3}, 107, kRule));
    s.changed(3, 200);
    CHECK_FALSE(s.as_video(List{4}, 201, kRule));
    CHECK(s.as_video(List{3, 4}, 201, kRule));
}

TEST_CASE("squares: many at once go as video the first time") {
    const Squares s = drawn();
    CHECK_FALSE(s.as_video(List{0, 1, 2, 3}, 500, kRule));
    CHECK(s.as_video(List{0, 1, 2, 3, 4}, 500, kRule));
    CHECK_FALSE(s.as_video(List{}, 500, kRule));
}

TEST_CASE("squares: what went as video goes exactly once it is still, and only then") {
    Squares s = drawn();
    s.changed(5, 200);
    s.sent_as_video(List{5});
    CHECK(s.due(206, kRule).empty());
    CHECK(s.due(207, kRule) == List{5});
    s.changed(5, 207);
    s.sent_as_video(List{5});
    CHECK(s.due(213, kRule).empty());
    s.sent_exactly(5);
    CHECK(s.due(1000, kRule).empty());
}

TEST_CASE("squares: those that got lost are owed again, whatever they were") {
    Squares s = drawn();
    s.lose(List{2, 7});
    CHECK(s.owed() == List{2, 7});
    CHECK(s.due(101, kRule) == List{2, 7});
    CHECK_FALSE(s.whole());
    s.lose();
    List all(10);
    std::iota(all.begin(), all.end(), 0);
    CHECK(s.owed() == all);
}
