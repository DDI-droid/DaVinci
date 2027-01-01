#include <doctest/doctest.h>

#include "agent/model.hpp"
#include "davinci/history_chain.hpp"
#include "davinci/render/shader.hpp"

using namespace dv;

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

TEST_CASE("agent model: concurrent snapshots and cancelled late pieces") {
    agents::ModelScript source;
    source.late_after_cancel = true;
    source.calls = {{{0, agents::ModelEventKind::Text, {}, "late", 1}}, {{0, agents::ModelEventKind::Error, {}, "error"}}};
    const auto bytes = agents::encode_script(source);
    agents::ModelScript decoded;
    REQUIRE(agents::decode_script(bytes, decoded));
    auto model = agents::played_model(std::move(decoded));
    agents::ModelRequest first;
    first.messages = 1;
    first.history = {3, 4};
    const uint64_t a = model->start(first);
    first.slot = 1;
    const uint64_t b = model->start(first);
    model->cancel(a);
    const auto early = model->poll();
    REQUIRE(early.size() == 2);
    CHECK(early[0].call == b);
    CHECK(early[0].piece.kind == agents::ModelEventKind::Error);
    CHECK(early[0].request.history == (Hash128{3, 4}));
    model->release(1);
    const auto late = model->poll();
    REQUIRE(late.size() == 2);
    CHECK(late[0].call == a);
    CHECK(late[0].piece.text == "late");
    CHECK_FALSE(model->active());
    CHECK_FALSE(agents::decode_script({bytes.data(), bytes.size() - 1}, decoded));
}
