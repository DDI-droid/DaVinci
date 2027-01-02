#include <doctest/doctest.h>

#include "agent/agents.hpp"
#include "agent/played_model.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/lib/machines.hpp"
#include "davinci/lib/picking.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/description.hpp"
#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "test_world.hpp"

using namespace dv;

TEST_CASE("agent history: ten thousand unplaced entries survive saving and leave with their agent") {
    ScratchDir dir;
    Id agent, last;
    constexpr uint64_t count = 10000;
    {
        auto world = test_world(0);
        board::Library library(*world);
        const Id root = library.open();
        agent = world->create(root, agents::Identity{});
        const Hash128 text = world->payloads().put("entry", 5, world->step_number());
        for (uint64_t i = 0; i < count; ++i)
            last = world->create(agent, agents::Entry{last, agent, i, text, uint8_t(agents::Kind::Message)});
        world->set(agent, agents::History{last, count});
        world->step();
        CHECK(machines::in_own_tree(*world, last));
        CHECK((world->store().type(world->type<agents::Entry>()).flags & kTypeNoSync) != 0);
        CHECK_FALSE(world->has<Placement>(last));
        CHECK_FALSE(world->has<WorldPlacement>(last));
        CHECK_FALSE(world->has<Bounds>(last));
        CHECK_FALSE(world->has<RenderDescription>(last));
        CHECK_FALSE(world->has<input::HitShape>(last));
        CHECK_FALSE(library.order().find(last));
        for (const auto& hit : library.picking().at({0, 0}, world->step_number(), input::Source::Finger, 0)) CHECK(hit.element.id != last);
        save::Saver saver(*world, dir.path, 1);
        world->step();
        saver.flush();
    }
    save::Loaded loaded = save::load(dir.path);
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    World& world = *loaded.world;
    world.payloads().backing = save::payload_reader(dir.path);
    const agents::History* history = world.get<agents::History>(agent);
    REQUIRE(history);
    CHECK(history->count == count);
    Id next = history->last;
    for (uint64_t i = count; i > 0; --i) {
        REQUIRE(world.alive(next));
        CHECK(world.parent(next) == agent);
        const agents::Entry* entry = world.get<agents::Entry>(next);
        REQUIRE(entry);
        CHECK(entry->call == i - 1);
        CHECK(entry->from == agent);
        const PayloadBytes* text = world.payloads().fetch(entry->text, world.step_number());
        REQUIRE(text);
        CHECK(text->size() == 5);
        next = entry->previous;
    }
    CHECK_FALSE(bool(next));
    board::Library library(world);
    library.open();
    world.destroy(agent);
    world.step();
    CHECK_FALSE(world.alive(last));
    size_t remaining = 0;
    world.query<const agents::Entry>().each([&](Id, const agents::Entry&) { ++remaining; });
    CHECK(remaining == 0);
}

TEST_CASE("agent model: scripted start failures do not consume an answer") {
    agents::ModelScript source;
    source.fail_starts = 2;
    source.calls = {{{0, agents::ModelEventKind::Text, {}, "answer"}}};
    const auto bytes = agents::encode_script(source);
    agents::ModelScript decoded;
    REQUIRE(agents::decode_script(bytes, decoded));
    CHECK(decoded.fail_starts == 2);
    auto model = agents::played_model(std::move(decoded));
    agents::ModelRequest request;
    request.input = 1;
    CHECK(model->start(request) == 0);
    CHECK(model->start(request) == 0);
    const auto call = model->start(request);
    REQUIRE(call);
    const auto events = model->poll();
    REQUIRE(events.size() == 2);
    CHECK(events[0].call == call);
    CHECK(events[0].piece.text == "answer");
    CHECK(events[1].piece.kind == agents::ModelEventKind::End);
}

TEST_CASE("agent model: concurrent snapshots and cancelled late pieces") {
    agents::ModelScript source;
    source.late_after_cancel = true;
    source.calls = {{{0, agents::ModelEventKind::Text, {}, "late", 1}}, {{0, agents::ModelEventKind::Error, {}, "error"}}};
    const auto bytes = agents::encode_script(source);
    agents::ModelScript decoded;
    REQUIRE(agents::decode_script(bytes, decoded));
    auto model = agents::played_model(std::move(decoded));
    agents::ModelRequest first;
    first.input = 1;
    first.history = Id{3};
    const uint64_t a = model->start(first);
    first.input = 2;
    const uint64_t b = model->start(first);
    model->cancel(a);
    const auto early = model->poll();
    REQUIRE(early.size() == 2);
    CHECK(early[0].call == b);
    CHECK(early[0].piece.kind == agents::ModelEventKind::Error);
    CHECK(early[0].request->history == Id{3});
    agents::release(*model, 1);
    const auto late = model->poll();
    REQUIRE(late.size() == 2);
    CHECK(late[0].call == a);
    CHECK(late[0].piece.text == "late");
    CHECK_FALSE(model->active());
    CHECK_FALSE(agents::decode_script({bytes.data(), bytes.size() - 1}, decoded));
}
