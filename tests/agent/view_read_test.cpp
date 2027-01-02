#include <doctest/doctest.h>
#include <cstdio>

#include "agent/view_read.hpp"
#include "davinci/payloads.hpp"
#include "../test_world.hpp"

using namespace dv;
using namespace dv::agent_view;

TEST_CASE("agent view read: independent newest-first pages stop at the requested entry") {
    auto w = test_world(0);
    const Id root = w->create();
    agents::Identity identity;
    std::snprintf(identity.name, sizeof(identity.name), "%s", "worker");
    const Id agent = w->create(root, identity);
    const Hash128 body = w->payloads().put("hello", 5, w->step_number());
    Id last, stop;
    for (int i = 0; i < 7; ++i) {
        last = w->create(agent, agents::Entry{last, root, uint64_t(i), body, uint8_t(agents::Kind::Answer)});
        if (i == 1) stop = last;
    }
    w->set(agent, agents::History{last, 7});
    const auto agents = list(*w);
    REQUIRE(agents.size() == 1);
    CHECK(agents[0].id == agent);
    CHECK(agents[0].parent == root);
    CHECK(agents[0].name == "worker");
    const Page first = read(*w, agent, {}, stop, 2);
    REQUIRE(first.entries.size() == 2);
    CHECK(first.entries[0].call == 6);
    CHECK(first.entries[0].text == "hello");
    CHECK(first.entries[1].call == 5);
    REQUIRE(first.next);
    const Page second = read(*w, agent, first.next, stop, 2);
    REQUIRE(second.entries.size() == 2);
    CHECK(second.entries[0].call == 4);
    CHECK(second.entries[1].call == 3);
    const Page third = read(*w, agent, second.next, stop, 2);
    REQUIRE(third.entries.size() == 1);
    CHECK(third.entries[0].call == 2);
    CHECK_FALSE(bool(third.next));
    const Page other = read(*w, agent, {}, stop, 2);
    REQUIRE(other.entries.size() == 2);
    CHECK(other.entries[0].id == first.entries[0].id);
}

TEST_CASE("agent view read: large entry is sent without truncation in bounded parts") {
    auto w = test_world(0);
    const Id agent = w->create({}, agents::Identity{});
    const std::string text(140000, 'x');
    const Hash128 hash = w->payloads().put(text.data(), text.size(), w->step_number());
    const Id entry = w->create(agent, agents::Entry{{}, agent, 0, hash, uint8_t(agents::Kind::Answer)});
    w->set(agent, agents::History{entry, 1});
    std::string joined;
    Id next;
    size_t offset = 0;
    for (int i = 0; i < 3; ++i) {
        const Page page = read(*w, agent, next, {}, 20, offset);
        REQUIRE(page.entries.size() == 1);
        CHECK(page.entries[0].text.size() <= 65536);
        joined += page.entries[0].text;
        next = page.next;
        offset = page.next_offset;
    }
    CHECK(joined == text);
    CHECK_FALSE(bool(next));
}
