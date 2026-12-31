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

// The entities that have a T.
template <class T> std::vector<Id> all_with(World& w) {
    std::vector<Id> all;
    w.query<const T>().each([&](Handle h, const T&) { all.push_back(h.id); });
    return all;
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
    s.processor = 2;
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

    const std::vector<Id> holder = all_with<AgentSession>(*w), snippets = all_with<AgentSnippet>(*w);
    REQUIRE(holder.size() == 1);
    CHECK(w->parent(holder[0]) == root);
    REQUIRE(snippets.size() == 2);
    CHECK(w->parent(snippets[0]) == holder[0]);
    for (const TypeId type : {w->type<AgentSession>(), w->type<AgentSnippet>()}) {
        const uint32_t flags = w->store().type(type).flags;
        CHECK((flags & kTypeNoSync));
        CHECK_FALSE((flags & kTypeNoSave));
    }

    // Written again, the session keeps its entity, and only the snippets it has now have one.
    write_all(record, session_of({"int a = 1;\n"}));
    CHECK(all_with<AgentSession>(*w) == holder);
    CHECK(all_with<AgentSnippet>(*w).size() == 1);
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
    const Id holder = all_with<AgentSession>(*w).at(0), snippet = all_with<AgentSnippet>(*w).at(0);
    const AgentSession good = *w->get<AgentSession>(holder);
    const AgentSnippet whole = *w->get<AgentSnippet>(snippet);
    auto put = [&](std::vector<std::byte> bytes) { return w->payloads().put(bytes.data(), bytes.size(), w->board_step()); };

    const PayloadBytes& all = *w->payloads().get(whole.snippet);
    const std::vector<std::byte> short_bytes(all.begin(), all.end() - 1);
    // A payload the board names but does not have.
    w->set(snippet, AgentSnippet{Hash128{0x1234, 0x5678}});
    CHECK_FALSE(record.read().has_value());
    // A snippet cut short: its length promises more bytes than there are.
    w->set(snippet, AgentSnippet{put(short_bytes)});
    CHECK_FALSE(record.read().has_value());
    w->set(snippet, whole);
    // Behavior ids are eight bytes each.
    w->set(holder, AgentSession{put(std::vector<std::byte>(5)), good.systems});
    CHECK_FALSE(record.read().has_value());
    w->set(holder, good);
    CHECK(record.read() == session_of({"int a = 1;\n"}, {3}));
}

TEST_CASE("session: a new snippet is all there is to save, however many there are") {
    auto w = World::create(0);
    board::Library lib(*w);
    SessionRecord record(*w, lib.open());
    SessionState s = compiled_session();
    write_all(record, s);
    const size_t before = w->payloads().bytes();
    s.snippets.push_back({"int c = 3;\n", 7, {std::byte(3)}});
    record.write(s, SessionPart::LastSnippet);
    CHECK(record.read() == s);
    CHECK(w->payloads().bytes() - before < 100);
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
