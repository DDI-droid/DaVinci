#include <atomic>
#include <chrono>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <doctest/doctest.h>

#include "agent/act.hpp"
#include "agent/agents.hpp"
#include "davinci/copy.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"

using namespace dv;

namespace converse_test {
struct Example { Vec3 colour; Hash128 text; Id other; bool enabled = false; };
}
DV_FIELDS(converse_test::Example, colour, text, other, enabled)

namespace {
struct StreamState { std::atomic<bool> release{false}; std::atomic<unsigned> starts{0}; };

class StreamModel : public agents::Model {
public:
    explicit StreamModel(std::shared_ptr<StreamState> state) : state_(std::move(state)) {}
    uint64_t start(std::shared_ptr<const agents::ModelRequest> request) override {
        request_ = std::move(request); ++state_->starts; return 1;
    }
    void cancel(uint64_t) override { cancelled_ = true; }
    std::vector<agents::ModelEvent> poll() override {
        if (cancelled_ || finished_) return {};
        if (!first_) {
            first_ = true;
            return {{1, request_, {agents::ModelEventKind::Text, {}, "{\"say\":\"hello\""}},
                    {1, request_, {agents::ModelEventKind::Speech, {}, "hello"}}};
        }
        if (!state_->release) return {};
        finished_ = true;
        return {{1, request_, {agents::ModelEventKind::Text, {}, ",\"send\":[],\"act\":[],\"remember\":[],\"drop\":[],\"stop\":[]}"}},
                {1, request_, {agents::ModelEventKind::End, {}, {}}}};
    }
    bool active() const override { return !cancelled_ && !finished_; }
private:
    std::shared_ptr<StreamState> state_;
    std::shared_ptr<const agents::ModelRequest> request_;
    bool first_ = false, finished_ = false, cancelled_ = false;
};

bool has_kind(World& w, Id agent, agents::Kind kind) {
    const agents::History* history = w.get<agents::History>(agent);
    Id id = history ? history->last : Id{};
    while (id) {
        const agents::Entry* entry = w.get<agents::Entry>(id);
        if (!entry) return false;
        if (entry->kind == uint8_t(kind)) return true;
        id = entry->previous;
    }
    return false;
}

template<class F> bool step_until(World& w, F condition) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!condition() && std::chrono::steady_clock::now() < deadline) {
        w.step();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return condition();
}
}

TEST_CASE("converse: streamed speech is delivered before the form finishes") {
    auto w = World::create(0);
    agents::install(*w);
    const Id ipad = w->create();
    agents::Identity identity; identity.ipad = ipad; identity.hand = 1;
    const Id agent = w->create({}, identity);
    auto state = std::make_shared<StreamState>();
    agents::ModelFactory factory = [state](std::span<const std::byte>) { return std::make_unique<StreamModel>(state); };
    w->system("system_ipad_1_interaction_agent", [agent, factory](World& copy) {
        agents::converse_loop(copy, agent, factory);
    }, asynchronous, Author{kLocalDevice, 1});
    REQUIRE(agents::converse(*w, agent, "hello", 0, true, false));
    REQUIRE(step_until(*w, [&] { return has_kind(*w, agent, agents::Kind::Speech); }));
    CHECK(state->starts == 1);
    CHECK_FALSE(has_kind(*w, agent, agents::Kind::End));
    state->release = true;
    CHECK(step_until(*w, [&] { return has_kind(*w, agent, agents::Kind::End); }));
}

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
