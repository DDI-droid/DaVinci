#include <string>

#include <doctest/doctest.h>

#include "agent/act.hpp"
#include "agent/agents.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

using namespace dv;

namespace converse_test {
struct Example { Vec3 colour; Hash128 text; Id other; bool enabled = false; };
}
DV_FIELDS(converse_test::Example, colour, text, other, enabled)

TEST_CASE("converse: reflected edits are atomic and reject protected targets") {
    auto w = World::create(0);
    const Id item = w->create({}, Placement{}, converse_test::Example{});
    REQUIRE(item);
    std::string why;
    REQUIRE(agents::set_field(*w, item, "Placement.pos", "10, 20, 0", why));
    CHECK(w->get<Placement>(item)->pos.x == 10);
    CHECK(w->get<Placement>(item)->pos.y == 20);
    REQUIRE(agents::set_field(*w, item, "dv::converse_test::Example.colour", "0.2, 0.4, 0.6", why));
    CHECK(w->get<converse_test::Example>(item)->colour.y == doctest::Approx(0.4));
    REQUIRE(agents::set_field(*w, item, "converse_test::Example.text", "\"hello\"", why));
    const auto* payload = w->payloads().get(w->get<converse_test::Example>(item)->text);
    REQUIRE(payload);
    CHECK(std::string(reinterpret_cast<const char*>(payload->data()), payload->size()) == "hello");
    CHECK_FALSE(agents::set_field(*w, item, "Placement.pos", "1, invalid, 3", why));
    CHECK(w->get<Placement>(item)->pos.x == 10);
    CHECK_FALSE(agents::set_field(*w, item, "Placement.unknown", "1", why));
    REQUIRE(agents::set_field(*w, item, "converse_test::Example.enabled", "true", why));
    CHECK(w->get<converse_test::Example>(item)->enabled);
    REQUIRE(agents::set_field(*w, item, "converse_test::Example.other", "#17", why));
    CHECK(w->get<converse_test::Example>(item)->other == Id{17});
    CHECK_FALSE(agents::set_field(*w, item, "converse_test::Example.enabled", "1", why));
    CHECK(w->get<converse_test::Example>(item)->enabled);
    w->component<Bounds>(Storage::Table, kTypeNoSync | kTypeNoSave);
    w->set(item, Bounds{});
    CHECK_FALSE(agents::set_field(*w, item, "Bounds.min", "1, 2, 3", why));
    const Id agent = w->create({}, agents::Identity{});
    CHECK_FALSE(agents::set_field(*w, agent, "agents::Identity.hand", "5", why));
    const Id machine = w->create({}, IPad{}, Placement{});
    CHECK_FALSE(agents::set_field(*w, machine, "Placement.pos", "1, 2, 3", why));
    std::string description;
    CHECK_FALSE(agents::apply_act(*w, {"delete", "#" + std::to_string(machine.v), "", ""}, description));
    CHECK(w->alive(machine));
    CHECK(description.find("couldn't:") == 0);
    REQUIRE(agents::apply_act(*w, {"delete", "#" + std::to_string(item.v), "", ""}, description));
    CHECK_FALSE(w->alive(item));
}
