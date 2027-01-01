#include <doctest/doctest.h>

#include "agent/played_model.hpp"
#include "davinci/history_chain.hpp"
#include "davinci/payloads.hpp"
#include "davinci/render/shader.hpp"
#include "davinci/save.hpp"
#include "scratch_dir.hpp"
#include "test_world.hpp"

using namespace dv;

struct AgentChainRoot { Hash128 head; };
DV_FIELDS(AgentChainRoot, head)

TEST_CASE("agent history: chunks keep their previous payload and reject truncation") {
    const history_chain::Entry before{{1, 2}, Id{3}, 4, 5, "words"};
    const auto bytes = history_chain::encode(before);
    REQUIRE(history_chain::is_chain(bytes));
    const auto after = history_chain::decode(bytes);
    REQUIRE(after);
    CHECK(after->previous == before.previous);
    CHECK(after->from == before.from);
    CHECK(after->call == before.call);
    CHECK(after->kind == before.kind);
    CHECK(after->text == before.text);
    const auto named = render::named_payloads(bytes);
    REQUIRE(named.size() == 1);
    CHECK(named[0] == before.previous);
    CHECK_FALSE(history_chain::decode({bytes.data(), bytes.size() - 1}));
}

TEST_CASE("agent history: a long payload chain survives board saving") {
    ScratchDir dir;
    auto world = test_world(0);
    Hash128 head;
    constexpr int count = 4096;
    for (int i = 0; i < count; ++i) {
        const auto bytes = history_chain::encode({head, {}, uint64_t(i), 0, "entry"});
        head = world->payloads().put(bytes.data(), bytes.size(), world->step_number());
    }
    const Id root = world->create({}, AgentChainRoot{head});
    {
        save::Config config;
        config.snapshot_every = 2;
        config.keep_snapshots = 1;
        config.sync_every = 1;
        config.packs.pack_bytes = 4096;
        save::Saver saver(*world, dir.path, 1, config);
        for (int i = 0; i < 3; ++i) {
            const auto bytes = history_chain::encode({head, {}, uint64_t(count + i), 0, "entry"});
            head = world->payloads().put(bytes.data(), bytes.size(), world->step_number());
            world->set(root, AgentChainRoot{head});
            world->step();
            saver.flush();
        }
    }
    const auto load = save::payload_reader(dir.path);
    for (int i = count + 2; i >= 0; --i) {
        std::vector<std::byte> bytes;
        REQUIRE(load(head, bytes));
        const auto entry = history_chain::decode(bytes);
        REQUIRE(entry);
        CHECK(entry->call == uint64_t(i));
        head = entry->previous;
    }
    CHECK_FALSE(bool(head));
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
    first.history = {3, 4};
    const uint64_t a = model->start(first);
    first.input = 2;
    const uint64_t b = model->start(first);
    model->cancel(a);
    const auto early = model->poll();
    REQUIRE(early.size() == 2);
    CHECK(early[0].call == b);
    CHECK(early[0].piece.kind == agents::ModelEventKind::Error);
    CHECK(early[0].request->history == (Hash128{3, 4}));
    agents::release(*model, 1);
    const auto late = model->poll();
    REQUIRE(late.size() == 2);
    CHECK(late[0].call == a);
    CHECK(late[0].piece.text == "late");
    CHECK_FALSE(model->active());
    CHECK_FALSE(agents::decode_script({bytes.data(), bytes.size() - 1}, decoded));
}
