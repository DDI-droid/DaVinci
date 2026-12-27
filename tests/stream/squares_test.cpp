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
        s.changed(i, 100, kRule);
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
    s.changed(3, 106, kRule);
    CHECK(s.for_video(106, kRule) == List{3});
    s.sent_as_video(List{3});
    s.changed(3, 113, kRule);
    CHECK(s.for_video(113, kRule).empty());
    CHECK(s.owed() == List{3});
}

TEST_CASE("squares: one that changes once goes exactly beside others that keep changing, also when it has to wait") {
    Squares s = drawn();
    s.changed(3, 101, kRule);
    s.changed(4, 200, kRule);
    CHECK(s.for_video(200, kRule).empty());
    s.sent_exactly(4);
    s.changed(4, 201, kRule);
    s.changed(5, 201, kRule);
    s.sent_exactly(3);
    CHECK(s.for_video(201, kRule) == List{4});
    s.sent_as_video(List{4});
    CHECK_FALSE(s.current());
    CHECK(s.for_video(202, kRule).empty());
    s.sent_exactly(5);
    CHECK(s.current());
    CHECK_FALSE(s.exact());
}

TEST_CASE("squares: many at once go as video the first time, however many move already") {
    Squares s = drawn();
    for (uint32_t i = 0; i < 4; ++i) s.changed(i, 500, kRule);
    CHECK(s.for_video(500, kRule).empty());
    s.changed(4, 500, kRule);
    CHECK(s.for_video(500, kRule) == List{0, 1, 2, 3, 4});
    s.sent_as_video(List{0, 1, 2, 3, 4});
    for (uint32_t i = 0; i < 9; ++i) s.changed(i, 501, kRule);
    CHECK(s.for_video(501, kRule) == List{0, 1, 2, 3, 4});
    s.changed(9, 501, kRule);
    CHECK(s.for_video(501, kRule).size() == 10);
}

TEST_CASE("squares: what moved goes on moving through a new surface, and rests as it did before") {
    Squares s = drawn();
    s.changed(3, 101, kRule);
    CHECK(s.moving(107, kRule));
    CHECK_FALSE(s.moving(108, kRule));
    s.reset(4);
    for (uint32_t i = 0; i < 4; ++i) s.changed(i, 105, kRule);
    CHECK(s.moving(111, kRule));
    CHECK_FALSE(s.moving(112, kRule));
    s.reset(4);
    for (uint32_t i = 0; i < 4; ++i) s.changed(i, 200, kRule);
    CHECK_FALSE(s.moving(200, kRule));
}

TEST_CASE("squares: what went as video goes exactly once it is still, and only then") {
    Squares s = drawn();
    s.changed(5, 200, kRule);
    s.sent_as_video(List{5});
    CHECK(s.due(206, kRule).empty());
    CHECK(s.due(207, kRule) == List{5});
    s.changed(5, 207, kRule);
    s.sent_as_video(List{5});
    CHECK(s.due(213, kRule).empty());
    s.sent_exactly(5);
    CHECK(s.due(1000, kRule).empty());
}

TEST_CASE("squares: of what is due, those the iPad has older pixels of come before those it has as video") {
    Squares s = drawn();
    for (uint32_t i : {1, 2, 8}) s.changed(i, 200, kRule);
    s.sent_as_video(List{1, 2});
    CHECK(s.due(207, kRule) == List{8, 1, 2});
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
