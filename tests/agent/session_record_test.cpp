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

void write_all(SessionRecord& record, const SessionState& s) {
    for (const SessionPart part : {SessionPart::Snippets, SessionPart::Disabled, SessionPart::Systems}) record.write(s, part);
}

// A session as a board has it: sources with an author, their compiled code, and the build that is for.
SessionState compiled_session() {
    SessionState s;
    s.snippets = {{"struct Ball { double r; };\n", 7, std::vector<std::byte>(1000, std::byte(1))}, {"extern \"C\" int g() { return 2; }\n", 0, {std::byte(2)}}};
    s.disabled = {5, 9};
    s.build = "a build";
    return s;
}

} // namespace

TEST_CASE("session: kept on an entity of the main node's under the board's root, saved and never synced") {
    auto w = World::create(0);
    board::Library lib(*w);
    Id root = lib.open();
    SessionRecord record(*w, root);
    CHECK(record.read() == SessionState{});

    const SessionState s = compiled_session();
    write_all(record, s);
    CHECK(record.read() == s);

    Id holder;
    w->query<const AgentSession>().each([&](Handle h, const AgentSession&) { holder = h.id; });
    REQUIRE(holder);
    CHECK(w->parent(holder) == root);
    uint32_t flags = w->store().type(w->type<AgentSession>()).flags;
    CHECK((flags & kTypeNoSync));
    CHECK_FALSE((flags & kTypeNoSave));

    // A second write keeps the one entity.
    write_all(record, session_of({"int a = 1;\n"}));
    size_t holders = 0;
    w->query<const AgentSession>().each([&](Handle, const AgentSession&) { ++holders; });
    CHECK(holders == 1);
    CHECK(record.read() == session_of({"int a = 1;\n"}));
}

TEST_CASE("session: only the part that changed is written, so a system's run puts no snippet again") {
    auto w = World::create(0);
    board::Library lib(*w);
    SessionRecord record(*w, lib.open());
    const SessionState first = compiled_session();
    write_all(record, first);
    SessionState now = first;
    now.snippets.clear();
    now.disabled.clear();
    now.gone = {"dv.ink"};
    record.write(now, SessionPart::Systems);
    SessionState kept = first;
    kept.gone = now.gone;
    CHECK(record.read() == kept);
    record.write(now, SessionPart::Disabled);
    kept.disabled.clear();
    CHECK(record.read() == kept);
}

TEST_CASE("session: one saved but unreadable is told apart from none, whatever part of it is unreadable") {
    auto w = World::create(0);
    board::Library lib(*w);
    SessionRecord record(*w, lib.open());
    REQUIRE(record.read() == SessionState{});
    write_all(record, session_of({"int a = 1;\n"}, {3}));
    Id holder;
    w->query<const AgentSession>().each([&](Handle h, const AgentSession&) { holder = h.id; });
    REQUIRE(holder);
    AgentSession good = *w->get<AgentSession>(holder);
    auto put = [&](std::vector<std::byte> bytes) { return w->payloads().put(bytes.data(), bytes.size(), w->board_step()); };

    std::vector<std::byte> short_bytes = snippets_payload(*w);
    short_bytes.pop_back();
    // A payload the board names but does not have.
    w->set(holder, AgentSession{Hash128{0x1234, 0x5678}, good.disabled});
    CHECK_FALSE(record.read().has_value());
    // A snippet cut short: its length promises more bytes than there are.
    w->set(holder, AgentSession{put(short_bytes), good.disabled});
    CHECK_FALSE(record.read().has_value());
    // Behavior ids are eight bytes each.
    w->set(holder, AgentSession{good.snippets, put(std::vector<std::byte>(5))});
    CHECK_FALSE(record.read().has_value());
    w->set(holder, good);
    CHECK(record.read() == session_of({"int a = 1;\n"}, {3}));
}

TEST_CASE("session: a new snippet only appends to the snippets payload, so the old bytes stay its prefix") {
    auto w = World::create(0);
    board::Library lib(*w);
    SessionRecord record(*w, lib.open());
    SessionState s = compiled_session();
    write_all(record, s);
    const PayloadBytes& first = snippets_payload(*w);
    const std::vector<std::byte> before(first.begin(), first.end());
    s.snippets.push_back({"int c = 3;\n", 7, {std::byte(3)}});
    record.write(s, SessionPart::Snippets);
    const PayloadBytes& after = snippets_payload(*w);
    REQUIRE(after.size() > before.size());
    CHECK(std::equal(before.begin(), before.end(), after.begin()));
}

TEST_CASE("session: saved with the board and read back after the board loads, on the real saver") {
    ScratchDir dir;
    const SessionState s = compiled_session();
    {
        auto w = World::create(0);
        board::Library lib(*w);
        Id root = lib.open();
        save::Saver saver(*w, dir.path, kBoardId);
        SessionRecord record(*w, root);
        write_all(record, s);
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
