#include <doctest/doctest.h>
#include <unistd.h>

#include <filesystem>

#include "agent/session_record.hpp"
#include "davinci/bytes.hpp"
#include "davinci/lib/board.hpp"
#include "davinci/framework.hpp"
#include "davinci/payloads.hpp"
#include "davinci/save.hpp"
#include "test_support.hpp"

using namespace dv;
using namespace dv::code_process;

namespace {

constexpr uint64_t kBoardId = 0xB0A2D;

const PayloadBytes& snippets_payload(World& w) {
    const AgentSession* a = nullptr;
    w.query<const AgentSession>().each([&](Handle, const AgentSession& s) { a = &s; });
    REQUIRE(a);
    const PayloadBytes* b = w.payloads().get(a->snippets);
    REQUIRE(b);
    return *b;
}

} // namespace

TEST_CASE("session: kept on an element under the main node's board element, saved and never synced") {
    auto w = World::create(0);
    board::Library lib(*w);
    Id root = lib.open();
    SessionRecord record(*w, root);
    CHECK(record.read() == SessionState{});

    SessionState s{{"struct Velocity { float x, y; };\n", "extern \"C\" int f() { return 1; }\n"}, {77}};
    record.write(s);
    CHECK(record.read() == s);

    Id holder;
    w->query<const AgentSession>().each([&](Handle h, const AgentSession&) { holder = h.id; });
    REQUIRE(holder);
    CHECK(w->parent(holder) == root);
    uint32_t flags = w->store().type(w->type<AgentSession>()).flags;
    CHECK((flags & kTypeNoSync));
    CHECK_FALSE((flags & kTypeNoSave));

    // A second write keeps the one element.
    record.write(SessionState{{"int a = 1;\n"}, {}});
    size_t holders = 0;
    w->query<const AgentSession>().each([&](Handle, const AgentSession&) { ++holders; });
    CHECK(holders == 1);
    CHECK(record.read() == SessionState{{"int a = 1;\n"}, {}});
}

TEST_CASE("session: one saved but unreadable is told apart from none, whatever part of it is unreadable") {
    auto w = World::create(0);
    board::Library lib(*w);
    SessionRecord record(*w, lib.open());
    REQUIRE(record.read() == SessionState{});
    record.write(SessionState{{"int a = 1;\n"}, {3}});
    Id holder;
    w->query<const AgentSession>().each([&](Handle h, const AgentSession&) { holder = h.id; });
    REQUIRE(holder);
    AgentSession good = *w->get<AgentSession>(holder);
    auto put = [&](std::vector<std::byte> bytes) { return w->payloads().put(bytes.data(), bytes.size(), w->board_step()); };

    // A payload the board names but does not have.
    w->set(holder, AgentSession{Hash128{0x1234, 0x5678}, good.disabled});
    CHECK_FALSE(record.read().has_value());
    // A snippet cut short: its length promises more bytes than there are.
    Writer cut;
    cut.str("int a = 1;\n");
    std::vector<std::byte> short_bytes = cut.buf();
    short_bytes.pop_back();
    w->set(holder, AgentSession{put(short_bytes), good.disabled});
    CHECK_FALSE(record.read().has_value());
    // Behavior ids are eight bytes each.
    w->set(holder, AgentSession{good.snippets, put(std::vector<std::byte>(5))});
    CHECK_FALSE(record.read().has_value());
    w->set(holder, good);
    CHECK(record.read() == SessionState{{"int a = 1;\n"}, {3}});
}

TEST_CASE("session: a new snippet only appends to the snippets payload, so the old bytes stay its prefix") {
    auto w = World::create(0);
    board::Library lib(*w);
    SessionRecord record(*w, lib.open());
    SessionState s{{"int a = 1;\n", "int b = 2;\n"}, {}};
    record.write(s);
    const PayloadBytes& first = snippets_payload(*w);
    const std::vector<std::byte> before(first.begin(), first.end());
    s.snippets.push_back("int c = 3;\n");
    record.write(s);
    const PayloadBytes& after = snippets_payload(*w);
    REQUIRE(after.size() > before.size());
    CHECK(std::equal(before.begin(), before.end(), after.begin()));
}

TEST_CASE("session: saved with the board and read back after the board loads, on the real saver") {
    ScratchDir dir;
    SessionState s{{"struct Ball { double r; };\n", "extern \"C\" int g() { return 2; }\n"}, {5, 9}};
    {
        auto w = World::create(0);
        board::Library lib(*w);
        Id root = lib.open();
        save::Saver saver(*w, dir.path, kBoardId);
        SessionRecord(*w, root).write(s);
        w->step();
        w->step();
        saver.flush();
    }
    save::Loaded loaded = save::load(dir.path);
    REQUIRE_MESSAGE(loaded.world, loaded.error);
    World& w = *loaded.world;
    w.payloads().backing = save::payload_reader(dir.path);
    board::Library lib(w);
    Id root = lib.open();
    CHECK(SessionRecord(w, root).read() == s);
}
